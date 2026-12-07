/* Internal stdio definitions. */
#ifndef _LIBC_STDIO_LOCAL_H_
#define _LIBC_STDIO_LOCAL_H_

#include <stdio.h>

#define F_READ   0x01
#define F_WRITE  0x02
#define F_EOF    0x04
#define F_ERR    0x08
#define F_STATIC 0x10           /* not malloc'ed (stdin, stdout, stderr) */

/*
 * A stream is a buffer in front of a file descriptor.  The buffer holds
 * either unread input (rpos..rend) or unwritten output (buf..wpos), never
 * both: switching direction flushes it.
 */
struct __FILE {
	int fd;
	unsigned flags;
	int mode;                   /* _IOFBF, _IOLBF or _IONBF */
	char *buf;
	size_t size;
	char *rpos, *rend;
	char *wpos;
	int unget;                  /* pushed back character, or EOF */
	struct __FILE *next;        /* all open streams, for fflush(NULL) */
};

extern FILE *__stdio_files;
int __stdio_flush_write(FILE *f);

#endif
