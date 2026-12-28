/*
 * A shared library for dyntest: functions and data the program uses,
 * thread-local data, a constructor, and libc's functions used from here.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int dyn_counter = 40;                   /* (the program's, and ours) */
__thread int dyn_tls = 7;               /* each thread's own */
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

/* A string made by libc's functions, from here. */
char *dyn_greeting(const char *name)
{
	char buf[64];
	snprintf(buf, sizeof(buf), "hello, %s", name);
	return strdup(buf);
}
