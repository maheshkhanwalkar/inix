/*
 * gzip, gunzip, zcat: compress and decompress files (RFC 1952).
 *
 *   gzip [-cdfkqtv1-9] [file ...]
 *   gunzip [-cfkqtv] [file ...]        (gzip -d)
 *   zcat [file ...]                    (gzip -dc)
 *
 * file becomes file.gz (and back), keeping its mode and times, and is
 * removed unless -k; with no files, or -, standard input to standard
 * output.  A .gz of several members decompresses to them all, one after
 * another, as gzip's does.  The name it was made from is stored, but
 * not used when decompressing.
 */
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include "deflate.h"

#define FTEXT    0x01
#define FHCRC    0x02
#define FEXTRA   0x04
#define FNAME    0x08
#define FCOMMENT 0x10

static bool to_stdout, decompress, force, keep, quiet, test, verbose;
static int level = 6;
static const char *prog = "gzip";

static void warnx_(const char *fmt, const char *a, const char *b)
{
	if (quiet)
		return;
	fprintf(stderr, "%s: ", prog);
	fprintf(stderr, fmt, a, b);
	fputc('\n', stderr);
}

static void put32(FILE *f, uint32_t v)
{
	for (int i = 0; i < 4; i++)
		putc(v >> (8 * i) & 0xff, f);
}

static int get32(FILE *f, uint32_t *v)
{
	*v = 0;
	for (int i = 0; i < 4; i++) {
		int c = getc(f);
		if (c == EOF)
			return -1;
		*v |= (uint32_t)c << (8 * i);
	}
	return 0;
}

static int compress(FILE *in, FILE *out, const char *name, time_t mtime)
{
	putc(0x1f, out);
	putc(0x8b, out);
	putc(8, out);                           /* deflate */
	putc(name ? FNAME : 0, out);
	put32(out, mtime);
	putc(level == 9 ? 2 : level == 1 ? 4 : 0, out);
	putc(3, out);                           /* Unix */
	if (name)
		fwrite(name, 1, strlen(name) + 1, out);
	struct flate_sum sum = { 0, 0 };
	if (deflate_stream(in, out, level, &sum) < 0)
		return -1;
	put32(out, sum.crc);
	put32(out, sum.size);
	return ferror(out) ? -1 : 0;
}

/* Skip a zero-terminated header field. */
static int skip_string(FILE *in)
{
	int c;
	while ((c = getc(in)) != 0)
		if (c == EOF)
			return -1;
	return 0;
}

/* Each member in turn; *err says what went wrong. */
static int expand(FILE *in, FILE *out, const char **err)
{
	for (int member = 0;; member++) {
		int m1 = getc(in);
		if (m1 == EOF && member > 0)
			return 0;
		int m2 = getc(in);
		if (m1 != 0x1f || m2 != 0x8b) {
			if (member > 0) {
				/* (Trailing garbage, such as tar's padding: as gzip, a warning.) */
				*err = NULL;
				return 0;
			}
			*err = "not in gzip format";
			return -1;
		}
		int method = getc(in), flags = getc(in);
		uint32_t mtime;
		if (method != 8 || flags == EOF || (flags & 0xe0) || get32(in, &mtime) < 0) {
			*err = method != 8 ? "unknown method" : "bad header";
			return -1;
		}
		getc(in);                       /* extra flags */
		getc(in);                       /* OS */
		if (flags & FEXTRA) {
			int lo = getc(in), hi = getc(in);
			if (hi == EOF) {
				*err = "bad header";
				return -1;
			}
			for (int n = lo | hi << 8; n > 0; n--)
				if (getc(in) == EOF) {
					*err = "bad header";
					return -1;
				}
		}
		if (((flags & FNAME) && skip_string(in) < 0) ||
		    ((flags & FCOMMENT) && skip_string(in) < 0)) {
			*err = "bad header";
			return -1;
		}
		if (flags & FHCRC) {
			getc(in);
			getc(in);
		}
		struct flate_sum sum = { 0, 0 };
		if (inflate_stream(in, out, &sum, err) < 0)
			return -1;
		uint32_t crc, size;
		if (get32(in, &crc) < 0 || get32(in, &size) < 0) {
			*err = "unexpected end of file";
			return -1;
		}
		if (crc != sum.crc) {
			*err = "crc error";
			return -1;
		}
		if (size != (uint32_t)sum.size) {
			*err = "length error";
			return -1;
		}
		if (ferror(out)) {
			*err = strerror(errno);
			return -1;
		}
	}
}

static bool has_suffix(const char *s, const char *suffix)
{
	size_t n = strlen(s), m = strlen(suffix);
	return n > m && strcmp(s + n - m, suffix) == 0;
}

/* One file (or "-"); 0, or 1 after an error. */
static int do_file(const char *path)
{
	bool std_in = strcmp(path, "-") == 0;
	FILE *in = std_in ? stdin : fopen(path, "rb");
	if (!in) {
		warnx_("%s: %s", path, strerror(errno));
		return 1;
	}
	struct stat st = { 0 };
	if (!std_in) {
		fstat(fileno(in), &st);
		if (S_ISDIR(st.st_mode)) {
			warnx_("%s: %s", path, "is a directory");
			fclose(in);
			return 1;
		}
	}

	/* Where it goes. */
	char outpath[4096] = "";
	FILE *out = stdout;
	bool to_file = !std_in && !to_stdout && !test;
	if (to_file) {
		if (decompress) {
			if (has_suffix(path, ".gz"))
				snprintf(outpath, sizeof(outpath), "%.*s", (int)(strlen(path) - 3), path);
			else if (has_suffix(path, ".tgz"))
				snprintf(outpath, sizeof(outpath), "%.*s.tar", (int)(strlen(path) - 4), path);
			else {
				warnx_("%s: %s", path, "unknown suffix -- ignored");
				fclose(in);
				return 1;
			}
		} else {
			if (has_suffix(path, ".gz") && !force) {
				warnx_("%s: %s", path, "already has .gz suffix -- unchanged");
				fclose(in);
				return 1;
			}
			snprintf(outpath, sizeof(outpath), "%s.gz", path);
		}
		int fd = open(outpath, O_WRONLY | O_CREAT | (force ? O_TRUNC : O_EXCL), 0600);
		if (fd < 0) {
			warnx_("%s: %s", outpath, errno == EEXIST ? "already exists (-f to replace it)" :
				   strerror(errno));
			fclose(in);
			return 1;
		}
		out = fdopen(fd, "wb");
	} else if (!decompress && !test && isatty(STDOUT_FILENO) && !force) {
		warnx_("%s%s", "compressed data not written to a terminal (-f to force)", "");
		if (!std_in)
			fclose(in);
		return 1;
	}
	if (test)
		out = fopen("/dev/null", "wb");

	int r;
	const char *err = NULL;
	if (decompress || test) {
		r = expand(in, out, &err);
	} else {
		char *copy = strdup(path);
		r = compress(in, out, std_in ? NULL : basename(copy), std_in ? 0 : st.st_mtime);
		free(copy);
		if (r < 0)
			err = ferror(in) ? strerror(errno) : "write error";
	}
	if (fflush(out) == EOF && r == 0) {
		r = -1;
		err = strerror(errno);
	}
	if (!std_in)
		fclose(in);
	if (r < 0) {
		warnx_("%s: %s", path, err ? err : "error");
		if (to_file) {
			fclose(out);
			unlink(outpath);
		}
		return 1;
	}
	if (err)
		warnx_("%s: %s", path, "trailing garbage ignored");
	if (to_file) {
		fchmod(fileno(out), st.st_mode & 07777);
		struct timespec times[2] = { st.st_atim, st.st_mtim };
		futimens(fileno(out), times);
		if (fclose(out) == EOF) {
			warnx_("%s: %s", outpath, strerror(errno));
			unlink(outpath);
			return 1;
		}
		if (verbose)
			fprintf(stderr, "%s: replaced with %s\n", path, outpath);
		if (!keep)
			unlink(path);
	} else if (test) {
		fclose(out);
		if (verbose)
			fprintf(stderr, "%s: OK\n", path);
	}
	return 0;
}

int main(int argc, char **argv)
{
	char *name = basename(argv[0]);
	if (strcmp(name, "gunzip") == 0) {
		prog = "gunzip";
		decompress = true;
	} else if (strcmp(name, "zcat") == 0) {
		prog = "zcat";
		decompress = to_stdout = true;
	}
	int c;
	while ((c = getopt(argc, argv, "cdfkqtv123456789")) != -1) {
		switch (c) {
		case 'c': to_stdout = true; break;
		case 'd': decompress = true; break;
		case 'f': force = true; break;
		case 'k': keep = true; break;
		case 'q': quiet = true; break;
		case 't': test = true; break;
		case 'v': verbose = true; break;
		case '?':
			fprintf(stderr, "usage: %s [-cdfkqtv1-9] [file ...]\n", prog);
			return 2;
		default: level = c - '0'; break;
		}
	}
	if (optind == argc)
		return do_file("-");
	int status = 0;
	for (int i = optind; i < argc; i++)
		status |= do_file(argv[i]);
	return status;
}
