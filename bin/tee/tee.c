/* tee: copy standard input to standard output and to files.  -a: append. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define MAX_FILES 64

static int write_all(int fd, const char *s, size_t n)
{
	while (n > 0) {
		ssize_t w = write(fd, s, n);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return -1;
		s += w;
		n -= w;
	}
	return 0;
}

int main(int argc, char **argv)
{
	int c, flags = O_WRONLY | O_CREAT | O_TRUNC, status = 0;
	int fds[MAX_FILES + 1];
	const char *names[MAX_FILES + 1];
	int n = 0;

	while ((c = getopt(argc, argv, "ai")) != -1) {
		switch (c) {
		case 'a': flags = O_WRONLY | O_CREAT | O_APPEND; break;
		case 'i': signal(SIGINT, SIG_IGN); break;
		default:
			fprintf(stderr, "usage: tee [-ai] [file ...]\n");
			return 2;
		}
	}
	fds[n] = 1;
	names[n++] = "standard output";
	for (int i = optind; i < argc; i++) {
		if (n > MAX_FILES) {
			fprintf(stderr, "tee: too many files\n");
			return 2;
		}
		int fd = open(argv[i], flags, 0666);
		if (fd < 0) {
			fprintf(stderr, "tee: %s: %s\n", argv[i], strerror(errno));
			status = 1;
			continue;
		}
		fds[n] = fd;
		names[n++] = argv[i];
	}
	char buf[8192];
	ssize_t got;
	while ((got = read(0, buf, sizeof(buf))) != 0) {
		if (got < 0) {
			if (errno == EINTR)
				continue;
			perror("tee: standard input");
			return 1;
		}
		for (int i = 0; i < n; i++) {
			if (fds[i] >= 0 && write_all(fds[i], buf, got) < 0) {
				fprintf(stderr, "tee: %s: %s\n", names[i], strerror(errno));
				fds[i] = -1;    /* (the others still get it) */
				status = 1;
			}
		}
	}
	for (int i = 1; i < n; i++)
		if (fds[i] >= 0 && close(fds[i]) < 0)
			status = 1;
	return status;
}
