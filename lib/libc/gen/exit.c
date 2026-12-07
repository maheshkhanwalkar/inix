#include <stdio.h>
#include <stdlib.h>
#include <inix/sys.h>
#include "fd.h"

#define ATEXIT_MAX 32

static void (*atexit_fns[ATEXIT_MAX])(void);
static int natexit;

int atexit(void (*fn)(void))
{
	if (natexit == ATEXIT_MAX)
		return -1;
	atexit_fns[natexit++] = fn;
	return 0;
}

void exit(int status)
{
	while (natexit > 0)
		atexit_fns[--natexit]();
	fflush(NULL);
	__fd_close_all();       /* so servers can release our open files */
	_exit(status);
}

void _exit(int status)
{
	sys_exit(status);
}

void abort(void)
{
	sys_debug_write("abort()\n", 8);
	_exit(134);
}

void __assert_fail(const char *expr, const char *file, int line)
{
	fprintf(stderr, "assertion \"%s\" failed: %s:%d\n", expr, file, line);
	abort();
}
