/*
 * Error messages for commands (as in BSD): "prog: message: error\n" on
 * standard error.  The err functions then exit with 'status'; the x
 * forms leave out the description of errno.
 */
#ifndef _ERR_H_
#define _ERR_H_

#include <stdarg.h>
#include <sys/cdefs.h>

__dead void err(int status, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
__dead void errx(int status, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void warn(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void warnx(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

__dead void verr(int status, const char *fmt, va_list ap);
__dead void verrx(int status, const char *fmt, va_list ap);
void vwarn(const char *fmt, va_list ap);
void vwarnx(const char *fmt, va_list ap);

#endif
