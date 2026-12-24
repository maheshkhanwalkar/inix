/*
 * What Inix's own functions (lib/libc/inix) need of the C library
 * they are part of, whichever it is.
 */
#ifndef _LIBC_INIX_LIBC_H_
#define _LIBC_INIX_LIBC_H_

#include <stddef.h>

extern int __ns_handle, __boot_handle;  /* passed by our parent (start.c) */

long __seterr(long r);                  /* r < 0: errno = -r, return -1; else r */
int __read_file(const char *path, void **data, size_t *len);   /* whole, malloc'ed */

#endif
