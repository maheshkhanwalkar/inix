/* The printf family, on top of the shared formatting engine. */
#include <stdarg.h>
#include <unistd.h>
#include <lib/libc/format.h>
#include "local.h"

static void put_file(void *ctx, char c)
{
	fputc(c, ctx);
}

int vfprintf(FILE *f, const char *fmt, va_list ap)
{
	return vformat(put_file, f, fmt, ap);
}

int fprintf(FILE *f, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int n = vfprintf(f, fmt, ap);
	va_end(ap);
	return n;
}

int vprintf(const char *fmt, va_list ap)
{
	return vfprintf(stdout, fmt, ap);
}

int printf(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int n = vfprintf(stdout, fmt, ap);
	va_end(ap);
	return n;
}

int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
	return vsnformat(buf, size, fmt, ap);
}

int snprintf(char *buf, size_t size, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int n = vsnformat(buf, size, fmt, ap);
	va_end(ap);
	return n;
}

int vsprintf(char *buf, const char *fmt, va_list ap)
{
	return vsnformat(buf, (size_t)-1 >> 1, fmt, ap);
}

int sprintf(char *buf, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int n = vsprintf(buf, fmt, ap);
	va_end(ap);
	return n;
}

/* dprintf: format into a small buffer, writing whenever it fills. */
struct dbuf {
	int fd;
	int len;
	char buf[256];
};

static void put_fd(void *ctx, char c)
{
	struct dbuf *d = ctx;
	d->buf[d->len++] = c;
	if (d->len == sizeof(d->buf)) {
		write(d->fd, d->buf, d->len);
		d->len = 0;
	}
}

int vdprintf(int fd, const char *fmt, va_list ap)
{
	struct dbuf d = { .fd = fd };
	int n = vformat(put_fd, &d, fmt, ap);
	if (d.len)
		write(fd, d.buf, d.len);
	return n;
}

int dprintf(int fd, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int n = vdprintf(fd, fmt, ap);
	va_end(ap);
	return n;
}
