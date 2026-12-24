/* init: the first process (see init.c). */
#ifndef _INIT_H_
#define _INIT_H_

#include <stdbool.h>
#include <stddef.h>

/* initrd.c */
void initrd_init(void);
const void *initrd_find(const char *path, size_t *size);

/* init.c: unmount everything, then restart or stop; returns only on failure. */
long shutdown_system(unsigned how);
/* init.c: keep a login window on the display (and show it), or no more. */
long login_window(bool on);

/* ns.c: the name service. */
void ns_serve(int ep) __attribute__((noreturn));
void ns_add(const char *name, size_t len, int handle);

#endif
