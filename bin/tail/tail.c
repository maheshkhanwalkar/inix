/*
 * tail: print the last lines (or bytes) of files.
 *
 *   tail [-f] [-n [+]count | -c [+]count] [file ...]
 *
 * +count starts from that line (byte), counting from 1.  -f: go on
 * printing what is added to the (last) file, until interrupted.
 *
 * A file that can be sought is read from its end, a block at a time,
 * back to the lines wanted; anything else (a pipe) is read through,
 * keeping the last count lines in a ring.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static long count = 10;
static bool from_start, bytes, follow;

static void copy_rest(int fd)
{
	char buf[8192];
	ssize_t n;
	while ((n = read(fd, buf, sizeof(buf))) > 0)
		fwrite(buf, 1, n, stdout);
	fflush(stdout);
}

/* Where the last count lines (bytes) of a file of size bytes start. */
static off_t start_of_tail(int fd, off_t size)
{
	if (bytes)
		return size > count ? size - count : 0;
	if (count == 0)
		return size;
	char buf[8192];
	off_t pos = size;
	long lines = 0;
	while (pos > 0) {
		size_t n = pos > (off_t)sizeof(buf) ? sizeof(buf) : (size_t)pos;
		pos -= n;
		if (pread(fd, buf, n, pos) != (ssize_t)n)
			return 0;
		for (size_t i = n; i-- > 0;) {
			/* (The newline that ends the file ends the last line.) */
			if (buf[i] != '\n' || pos + (off_t)i == size - 1)
				continue;
			if (++lines == count)
				return pos + i + 1;
		}
	}
	return 0;
}

/* The last lines of something that cannot be sought: a ring of them. */
static void tail_stream(FILE *f)
{
	if (bytes) {
		char *ring = malloc(count + 1);
		long n = 0;
		int c;
		while ((c = getc(f)) != EOF)
			ring[n++ % (count ? count : 1)] = c;
		long have = n < count ? n : count;
		for (long i = n - have; i < n; i++)
			putchar(ring[i % count]);
		free(ring);
		return;
	}
	char **ring = calloc(count + 1, sizeof(*ring));
	long n = 0;
	char *line = NULL;
	size_t cap = 0;
	while (getline(&line, &cap, f) > 0) {
		if (count == 0)
			continue;
		free(ring[n % count]);
		ring[n % count] = strdup(line);
		n++;
	}
	long have = n < count ? n : count;
	for (long i = n - have; i < n; i++)
		fputs(ring[i % count], stdout);
	for (long i = 0; i < count; i++)
		free(ring[i]);
	free(ring);
	free(line);
}

/* +count: skip to there, then copy. */
static void tail_from(FILE *f)
{
	long skip = count > 0 ? count - 1 : 0;
	int c;
	while (skip > 0 && (c = getc(f)) != EOF)
		if (bytes || c == '\n')
			skip--;
	while ((c = getc(f)) != EOF)
		putchar(c);
}

static void tail(int fd, const char *name)
{
	struct stat st;
	if (!from_start && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
		lseek(fd, start_of_tail(fd, st.st_size), SEEK_SET);
		copy_rest(fd);
		return;
	}
	FILE *f = fdopen(dup(fd), "r");
	if (!f) {
		perror(name);
		return;
	}
	if (from_start)
		tail_from(f);
	else
		tail_stream(f);
	fflush(stdout);
	/* (Where the stream got to: -f goes on from there.) */
	lseek(fd, ftello(f), SEEK_SET);
	fclose(f);
}

static void usage(void)
{
	fprintf(stderr, "usage: tail [-f] [-n [+]count | -c [+]count] [file ...]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	int c, status = 0;

	while ((c = getopt(argc, argv, "fn:c:")) != -1) {
		switch (c) {
		case 'f':
			follow = true;
			break;
		case 'n':
		case 'c': {
			bytes = c == 'c';
			from_start = optarg[0] == '+';
			char *end;
			count = strtol(optarg + (optarg[0] == '+' || optarg[0] == '-'), &end, 10);
			if (*end || count < 0)
				usage();
			break;
		}
		default:
			usage();
		}
	}
	int nfiles = argc - optind, fd = 0;
	if (nfiles == 0) {
		tail(0, "standard input");
	}
	for (int i = optind; i < argc; i++) {
		fd = open(argv[i], O_RDONLY);
		if (fd < 0) {
			fprintf(stderr, "tail: %s: %s\n", argv[i], strerror(errno));
			status = 1;
			continue;
		}
		if (nfiles > 1)
			printf("%s==> %s <==\n", i > optind ? "\n" : "", argv[i]);
		tail(fd, argv[i]);
		if (i + 1 < argc)
			close(fd);
	}
	if (follow && fd >= 0) {
		/* Whatever is written after: a look every quarter second. */
		for (;;) {
			copy_rest(fd);
			usleep(250 * 1000);
		}
	}
	return status;
}
