/*
 * A shared library for dyntest: functions and data the program uses,
 * thread-local data, a constructor, and libc's functions used from here.
 * Its thread-local data are more than the dynamic linker keeps room for
 * at first, so the main thread is moved to a block of its own before
 * the program starts (as Mesa's are).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int dyn_counter = 40;                   /* (the program's, and ours) */
__thread int dyn_tls = 7;               /* each thread's own */
__thread char dyn_tls_big[4096];        /* (see above) */
static int constructed;

__attribute__((constructor)) static void dyn_init(void)
{
	constructed = 1;
}

int dyn_constructed(void)
{
	return constructed;
}

int dyn_add(int a, int b)
{
	dyn_counter++;
	return a + b;
}

int *dyn_tls_addr(void)
{
	return &dyn_tls;
}

/* The big thread-local block: zeroed, and this thread's to write. */
int dyn_tls_big_ok(void)
{
	for (size_t i = 0; i < sizeof(dyn_tls_big); i++)
		if (dyn_tls_big[i])
			return 0;
	memset(dyn_tls_big, 0xa5, sizeof(dyn_tls_big));
	return dyn_tls_big[4095] == (char)0xa5;
}

/* A string made by libc's functions, from here. */
char *dyn_greeting(const char *name)
{
	char buf[64];
	snprintf(buf, sizeof(buf), "hello, %s", name);
	return strdup(buf);
}
