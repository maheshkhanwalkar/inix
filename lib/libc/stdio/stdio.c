/* Buffered streams. */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "local.h"

static char stdin_buf[BUFSIZ], stdout_buf[BUFSIZ];

static FILE files[3] = {
	{ .fd = 0, .flags = F_READ | F_STATIC, .mode = _IOLBF,
	  .buf = stdin_buf, .size = BUFSIZ, .unget = EOF, .next = &files[1] },
	{ .fd = 1, .flags = F_WRITE | F_STATIC, .mode = _IOLBF,
	  .buf = stdout_buf, .size = BUFSIZ, .wpos = stdout_buf, .unget = EOF,
	  .next = &files[2] },
	{ .fd = 2, .flags = F_WRITE | F_STATIC, .mode = _IONBF, .unget = EOF },
};

FILE *stdin = &files[0], *stdout = &files[1], *stderr = &files[2];
FILE *__stdio_files = &files[0];

static int parse_mode(const char *mode)
{
	int flags;
	switch (mode[0]) {
	case 'r': flags = O_RDONLY; break;
	case 'w': flags = O_WRONLY | O_CREAT | O_TRUNC; break;
	case 'a': flags = O_WRONLY | O_CREAT | O_APPEND; break;
	default: return -1;
	}
	if (strchr(mode, '+'))
		flags = (flags & ~(O_RDONLY | O_WRONLY)) | O_RDWR;
	return flags;
}

FILE *fdopen(int fd, const char *mode)
{
	int oflags = parse_mode(mode);
	if (oflags < 0) {
		errno = EINVAL;
		return NULL;
	}
	FILE *f = calloc(1, sizeof(*f) + BUFSIZ);
	if (!f)
		return NULL;
	f->fd = fd;
	f->buf = (char *)(f + 1);
	f->size = BUFSIZ;
	f->wpos = f->buf;
	f->mode = isatty(fd) ? _IOLBF : _IOFBF;
	f->unget = EOF;
	int acc = oflags & O_ACCMODE;
	if (acc == O_RDONLY || acc == O_RDWR)
		f->flags |= F_READ;
	if (acc == O_WRONLY || acc == O_RDWR)
		f->flags |= F_WRITE;
	f->next = __stdio_files;
	__stdio_files = f;
	return f;
}

FILE *fopen(const char *path, const char *mode)
{
	int oflags = parse_mode(mode);
	if (oflags < 0) {
		errno = EINVAL;
		return NULL;
	}
	int fd = open(path, oflags, 0666);
	if (fd < 0)
		return NULL;
	FILE *f = fdopen(fd, mode);
	if (!f)
		close(fd);
	return f;
}

int fclose(FILE *f)
{
	int r = fflush(f);
	if (close(f->fd) < 0)
		r = EOF;
	if (f->flags & F_STATIC) {
		f->flags &= ~(F_READ | F_WRITE);
		return r;
	}
	for (FILE **pp = &__stdio_files; *pp; pp = &(*pp)->next) {
		if (*pp == f) {
			*pp = f->next;
			break;
		}
	}
	free(f);
	return r;
}

int setvbuf(FILE *f, char *buf, int mode, size_t size)
{
	fflush(f);
	f->mode = mode;
	if (buf && size) {
		f->buf = buf;
		f->size = size;
		f->wpos = buf;
		f->rpos = f->rend = NULL;
	}
	return 0;
}

int __stdio_flush_write(FILE *f)
{
	char *p = f->buf;
	while (p < f->wpos) {
		ssize_t n = write(f->fd, p, f->wpos - p);
		if (n <= 0) {
			f->flags |= F_ERR;
			f->wpos = f->buf;
			return EOF;
		}
		p += n;
	}
	f->wpos = f->buf;
	return 0;
}

int fflush(FILE *f)
{
	if (!f) {
		int r = 0;
		for (f = __stdio_files; f; f = f->next)
			if (fflush(f))
				r = EOF;
		return r;
	}
	if (f->buf && f->wpos > f->buf)
		return __stdio_flush_write(f);
	/* Discard read-ahead (we cannot seek back on most of our files). */
	f->rpos = f->rend = NULL;
	return 0;
}

size_t fwrite(const void *ptr, size_t size, size_t nmemb, FILE *f)
{
	const char *p = ptr;
	size_t len = size * nmemb;

	if (!len)
		return 0;
	if (!(f->flags & F_WRITE)) {
		f->flags |= F_ERR;
		errno = EBADF;
		return 0;
	}
	f->rpos = f->rend = NULL;
	if (f->mode == _IONBF || !f->buf) {
		size_t done = 0;
		while (done < len) {
			ssize_t n = write(f->fd, p + done, len - done);
			if (n <= 0) {
				f->flags |= F_ERR;
				break;
			}
			done += n;
		}
		return done / size;
	}
	for (size_t i = 0; i < len; i++) {
		*f->wpos++ = p[i];
		if (f->wpos == f->buf + f->size ||
		    (f->mode == _IOLBF && p[i] == '\n')) {
			if (__stdio_flush_write(f))
				return i / size;
		}
	}
	return nmemb;
}

/* Refill the read buffer; returns false at end of file or on error. */
static bool refill(FILE *f)
{
	if (!(f->flags & F_READ)) {
		f->flags |= F_ERR;
		return false;
	}
	/* Reading from an interactive stream flushes stdout first. */
	if (f->mode != _IOFBF)
		fflush(stdout);
	if (f->wpos > f->buf)
		__stdio_flush_write(f);
	ssize_t n = read(f->fd, f->buf, f->size);
	if (n <= 0) {
		f->flags |= n == 0 ? F_EOF : F_ERR;
		return false;
	}
	f->rpos = f->buf;
	f->rend = f->buf + n;
	return true;
}

int fgetc(FILE *f)
{
	if (f->unget != EOF) {
		int c = f->unget;
		f->unget = EOF;
		return c;
	}
	if (f->rpos == f->rend && !refill(f))
		return EOF;
	return (unsigned char)*f->rpos++;
}

int ungetc(int c, FILE *f)
{
	if (c == EOF || f->unget != EOF)
		return EOF;
	f->unget = (unsigned char)c;
	f->flags &= ~F_EOF;
	return c;
}

size_t fread(void *ptr, size_t size, size_t nmemb, FILE *f)
{
	char *p = ptr;
	size_t len = size * nmemb, done = 0;

	while (done < len) {
		if (f->unget != EOF || f->rpos < f->rend) {
			int c = fgetc(f);
			p[done++] = c;
			continue;
		}
		/* Large reads bypass the buffer. */
		if (len - done >= f->size) {
			ssize_t n = read(f->fd, p + done, len - done);
			if (n <= 0) {
				f->flags |= n == 0 ? F_EOF : F_ERR;
				break;
			}
			done += n;
			continue;
		}
		if (!refill(f))
			break;
	}
	return size ? done / size : 0;
}

char *fgets(char *buf, int size, FILE *f)
{
	int i = 0;
	while (i < size - 1) {
		int c = fgetc(f);
		if (c == EOF)
			break;
		buf[i++] = c;
		if (c == '\n')
			break;
	}
	if (i == 0)
		return NULL;
	buf[i] = '\0';
	return buf;
}

ssize_t getline(char **line, size_t *cap, FILE *f)
{
	size_t n = 0;
	int c;
	while ((c = fgetc(f)) != EOF) {
		if (n + 2 > *cap) {
			size_t ncap = *cap ? *cap * 2 : 128;
			char *p = realloc(*line, ncap);
			if (!p)
				return -1;
			*line = p;
			*cap = ncap;
		}
		(*line)[n++] = c;
		if (c == '\n')
			break;
	}
	if (n == 0)
		return -1;
	(*line)[n] = '\0';
	return n;
}

int fputc(int c, FILE *f)
{
	unsigned char ch = c;
	return fwrite(&ch, 1, 1, f) == 1 ? ch : EOF;
}

int fputs(const char *s, FILE *f)
{
	size_t n = strlen(s);
	return fwrite(s, 1, n, f) == n ? 0 : EOF;
}

int puts(const char *s)
{
	if (fputs(s, stdout) == EOF)
		return EOF;
	return fputc('\n', stdout) == EOF ? EOF : 0;
}

int getchar(void) { return fgetc(stdin); }
int putchar(int c) { return fputc(c, stdout); }
int feof(FILE *f) { return !!(f->flags & F_EOF); }
int ferror(FILE *f) { return !!(f->flags & F_ERR); }
void clearerr(FILE *f) { f->flags &= ~(F_EOF | F_ERR); }
int fileno(FILE *f) { return f->fd; }

int fseek(FILE *f, long off, int whence)
{
	fflush(f);
	f->unget = EOF;
	f->flags &= ~F_EOF;
	return lseek(f->fd, off, whence) < 0 ? -1 : 0;
}

void rewind(FILE *f)
{
	fseek(f, 0, SEEK_SET);
	clearerr(f);
}

long ftell(FILE *f)
{
	off_t pos = lseek(f->fd, 0, SEEK_CUR);
	if (pos < 0)
		return -1;
	return pos - (f->rend - f->rpos) + (f->wpos - f->buf) - (f->unget != EOF);
}

void perror(const char *msg)
{
	if (msg && *msg)
		fprintf(stderr, "%s: %s\n", msg, strerror(errno));
	else
		fprintf(stderr, "%s\n", strerror(errno));
}
