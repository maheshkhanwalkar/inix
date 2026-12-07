/* init: the first process (see init.c). */
#ifndef _INIT_H_
#define _INIT_H_

#include <stddef.h>

/* initrd.c */
void initrd_init(void);
const void *initrd_find(const char *path, size_t *size);

/* ns.c: the name service. */
void ns_serve(int ep) __attribute__((noreturn));
void ns_add(const char *name, size_t len, int handle);

#endif
