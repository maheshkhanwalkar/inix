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

/*
 * log.c: a message to the system log, at a syslog(3) level; one syslogd
 * cannot have yet waits.  log_flush sends those waiting (true if none
 * is left); log_pending says whether any are.
 */
void log_msg(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
bool log_flush(void);
bool log_pending(void);

/* ns.c: the name service, on endpoint ep. */
void ns_init(int ep);
void ns_serve(void) __attribute__((noreturn));
void ns_add(const char *name, size_t len, int handle);

#endif
