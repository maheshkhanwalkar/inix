/*
 * printf-style formatting engine shared by the loader, the kernel and libc.
 * Output goes through a callback so callers can target a buffer, a serial
 * port or a stream.  Floating point is there for libc only: the kernel
 * and the loader have none.
 */
#ifndef _LIB_LIBC_FORMAT_H_
#define _LIB_LIBC_FORMAT_H_

#include <stdarg.h>
#include <stddef.h>

typedef void (*format_putc_fn)(void *ctx, char c);

/* Returns the number of characters produced. */
int vformat(format_putc_fn out, void *ctx, const char *fmt, va_list ap);

/* snprintf-like helpers built on vformat. */
int vsnformat(char *buf, size_t size, const char *fmt, va_list ap);
int snformat(char *buf, size_t size, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));

#endif
