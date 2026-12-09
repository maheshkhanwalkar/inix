/* err, warn and friends (see <err.h>). */
#include <err.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const char *__progname;

const char *getprogname(void)
{
	return __progname;
}

/* "prog: message[: error]\n", in one write so lines do not mix. */
static void message(int errnum, const char *fmt, va_list ap)
{
	char buf[512];
	size_t n = snprintf(buf, sizeof(buf), "%s: ", __progname);
	if (fmt && n < sizeof(buf))
		n += vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
	if (errnum && n < sizeof(buf))
		n += snprintf(buf + n, sizeof(buf) - n, "%s%s", fmt ? ": " : "", strerror(errnum));
	if (n >= sizeof(buf) - 1)
		n = sizeof(buf) - 2;
	buf[n++] = '\n';
	fflush(stdout);
	fwrite(buf, 1, n, stderr);
}

void vwarn(const char *fmt, va_list ap) { message(errno, fmt, ap); }
void vwarnx(const char *fmt, va_list ap) { message(0, fmt, ap); }
void verr(int status, const char *fmt, va_list ap) { vwarn(fmt, ap); exit(status); }
void verrx(int status, const char *fmt, va_list ap) { vwarnx(fmt, ap); exit(status); }

void warn(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vwarn(fmt, ap);
	va_end(ap);
}

void warnx(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vwarnx(fmt, ap);
	va_end(ap);
}

void err(int status, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	verr(status, fmt, ap);
}

void errx(int status, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	verrx(status, fmt, ap);
}
