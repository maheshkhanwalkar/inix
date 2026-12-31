/*
 * dd: copy, a block at a time.
 *
 *   dd [if=file] [of=file] [bs=n] [ibs=n] [obs=n] [count=n] [skip=n]
 *      [seek=n] [conv=notrunc,sync,noerror,fsync] [status=none|progress]
 *
 * Reads blocks of ibs bytes (bs sets both sizes; 512 if not given)
 * from if (standard input), and writes them in blocks of obs to of
 * (standard output), skipping skip input blocks first and seeking past
 * seek output blocks.  Sizes may end in K, M or G (powers of 1024), or
 * be products: 2x512.  At the end, the counts of whole and partial
 * blocks in and out, and the bytes copied, go to standard error.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

static long long ibs = 512, obs = 512, count = -1, skip, seek;
static bool notrunc, sync_blocks, noerror, do_fsync, quiet, progress;
static long long in_full, in_part, out_full, out_part, bytes;
static struct timespec started;

/* fmt has two %s: arg, then what errno says. */
static void die(const char *fmt, const char *arg)
{
	fprintf(stderr, "dd: ");
	fprintf(stderr, fmt, arg, strerror(errno));
	fputc('\n', stderr);
	exit(1);
}

static long long number(const char *s, const char *what)
{
	char *end;
	long long v = strtoll(s, &end, 10);
	if (end == s || v < 0)
		goto bad;
	switch (*end) {
	case 'K': case 'k': v <<= 10; end++; break;
	case 'M': v <<= 20; end++; break;
	case 'G': v <<= 30; end++; break;
	case 'b': v *= 512; end++; break;
	}
	if (*end == 'x')
		return v * number(end + 1, what);
	if (*end == '\0')
		return v;
bad:
	fprintf(stderr, "dd: bad %s: %s\n", what, s);
	exit(2);
}

static double elapsed(void)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (now.tv_sec - started.tv_sec) + (now.tv_nsec - started.tv_nsec) / 1e9;
}

static void report(void)
{
	if (quiet)
		return;
	double t = elapsed();
	fprintf(stderr, "%lld+%lld records in\n%lld+%lld records out\n", in_full, in_part,
		out_full, out_part);
	fprintf(stderr, "%lld bytes copied, %.3f s, %.1f MB/s\n", bytes, t,
		t > 0 ? bytes / t / 1e6 : 0.0);
}

static void write_out(int fd, const char *buf, size_t n)
{
	while (n > 0) {
		ssize_t w = write(fd, buf, n);
		if (w < 0 && errno == EINTR)
			continue;
		if (w == 0)
			errno = ENOSPC;         /* (nothing written: no room) */
		if (w <= 0)
			die("%s: %s", "write");
		if ((long long)w == obs)
			out_full++;
		else
			out_part++;
		bytes += w;
		buf += w;
		n -= w;
	}
}

int main(int argc, char **argv)
{
	const char *in_path = NULL, *out_path = NULL;

	for (int i = 1; i < argc; i++) {
		char *eq = strchr(argv[i], '=');
		if (!eq) {
			fprintf(stderr, "dd: not an operand: %s\n", argv[i]);
			return 2;
		}
		*eq = '\0';
		const char *k = argv[i], *v = eq + 1;
		if (!strcmp(k, "if"))
			in_path = v;
		else if (!strcmp(k, "of"))
			out_path = v;
		else if (!strcmp(k, "bs"))
			ibs = obs = number(v, "bs");
		else if (!strcmp(k, "ibs"))
			ibs = number(v, "ibs");
		else if (!strcmp(k, "obs"))
			obs = number(v, "obs");
		else if (!strcmp(k, "count"))
			count = number(v, "count");
		else if (!strcmp(k, "skip"))
			skip = number(v, "skip");
		else if (!strcmp(k, "seek"))
			seek = number(v, "seek");
		else if (!strcmp(k, "status")) {
			quiet = !strcmp(v, "none");
			progress = !strcmp(v, "progress");
		} else if (!strcmp(k, "conv")) {
			char *list = strdup(v);
			for (char *c = strtok(list, ","); c; c = strtok(NULL, ",")) {
				if (!strcmp(c, "notrunc"))
					notrunc = true;
				else if (!strcmp(c, "sync"))
					sync_blocks = true;
				else if (!strcmp(c, "noerror"))
					noerror = true;
				else if (!strcmp(c, "fsync"))
					do_fsync = true;
				else {
					fprintf(stderr, "dd: unknown conv: %s\n", c);
					return 2;
				}
			}
		} else {
			fprintf(stderr, "dd: unknown operand: %s\n", k);
			return 2;
		}
	}
	if (ibs == 0 || obs == 0) {
		fprintf(stderr, "dd: a block size of 0\n");
		return 2;
	}
	int in = 0, out = 1;
	if (in_path && (in = open(in_path, O_RDONLY)) < 0)
		die("%s: %s", in_path);
	if (out_path &&
	    (out = open(out_path, O_WRONLY | O_CREAT | (notrunc || seek ? 0 : O_TRUNC), 0666)) < 0)
		die("%s: %s", out_path);
	if (out_path && seek && !notrunc) {
		/* (seek= without notrunc: what was past the seek point goes.) */
		struct stat st;
		if (fstat(out, &st) == 0 && S_ISREG(st.st_mode))
			ftruncate(out, seek * obs);
	}
	if (skip && lseek(in, skip * ibs, SEEK_CUR) < 0) {
		/* (Not seekable: read through.) */
		char *junk = malloc(ibs);
		for (long long k = 0; k < skip; k++)
			if (read(in, junk, ibs) <= 0)
				break;
		free(junk);
	}
	if (seek && lseek(out, seek * obs, SEEK_CUR) < 0)
		die("%s: %s", "seek");

	clock_gettime(CLOCK_MONOTONIC, &started);
	char *ibuf = malloc(ibs), *obuf = malloc(obs);
	if (!ibuf || !obuf)
		die("%s: %s", "memory");
	size_t ofill = 0;
	double last_progress = 0;
	int status = 0;                 /* 1 after a read error (with noerror too, as GNU dd) */
	for (long long blk = 0; count < 0 || blk < count; blk++) {
		ssize_t n = read(in, ibuf, ibs);
		if (n < 0 && errno == EINTR) {
			blk--;
			continue;
		}
		if (n < 0) {
			fprintf(stderr, "dd: read: %s\n", strerror(errno));
			status = 1;
			if (!noerror)
				break;
			/* Past the bad block; with sync, zeros in its place. */
			lseek(in, ibs, SEEK_CUR);
			in_part++;
			if (!sync_blocks)
				continue;
			memset(ibuf, 0, ibs);
			n = ibs;
		} else if (n == 0) {
			break;
		} else {
			if (n == ibs)
				in_full++;
			else
				in_part++;
			if (sync_blocks && n < ibs) {
				memset(ibuf + n, 0, ibs - n);
				n = ibs;
			}
		}
		/* Into the output blocks. */
		for (ssize_t done = 0; done < n;) {
			size_t take = n - done < (ssize_t)(obs - ofill) ? (size_t)(n - done) : obs - ofill;
			memcpy(obuf + ofill, ibuf + done, take);
			ofill += take;
			done += take;
			if ((long long)ofill == obs) {
				write_out(out, obuf, ofill);
				ofill = 0;
			}
		}
		if (progress && elapsed() - last_progress >= 1) {
			last_progress = elapsed();
			fprintf(stderr, "\r%lld bytes, %.0f s, %.1f MB/s ", bytes, last_progress,
				bytes / last_progress / 1e6);
		}
	}
	if (ofill)
		write_out(out, obuf, ofill);
	if (do_fsync && fsync(out) < 0)
		die("%s: %s", "fsync");
	if (progress)
		fputc('\n', stderr);
	report();
	return status;
}
