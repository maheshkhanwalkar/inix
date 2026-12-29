/*
 * Endpoints to notify once, when something happens to a kernel object
 * that a process waits on through epoll or poll: a timer expires (a
 * timerfd), a signal becomes pending (a signalfd).  Each entry holds a
 * reference to its endpoint and the bits to send it, and, for signals,
 * the set it waits for.  Firing notifies the entries that match and
 * drops them.
 *
 * A notification is only a hint (the waiter asks again what is ready),
 * so a set that is full drops its oldest entry, and an entry nobody
 * waits on any more costs one wakeup at most.
 */
#ifndef _SYS_NOTIFYVAR_H_
#define _SYS_NOTIFYVAR_H_

#include <sys/types.h>

#define NOTIFY_MAX 8

struct kobj;

struct notify_set {
	struct kobj *ep[NOTIFY_MAX];    /* (NULL: free) */
	uint64_t bits[NOTIFY_MAX];
	uint64_t mask[NOTIFY_MAX];      /* what it waits for (a timer's: ~0) */
};

/* Notify ep with bits at the next notify_fire for one of mask; once. */
void notify_add(struct notify_set *s, struct kobj *ep, uint64_t bits, uint64_t mask);

/* What happened ('what' bits): notify those waiting for any of it.
 * (Frees nothing: it runs in the clock interrupt too.) */
void notify_fire(struct notify_set *s, uint64_t what);

/* Drop every entry, unnotified (the object goes away). */
void notify_clear(struct notify_set *s);

#endif
