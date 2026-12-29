/*
 * Endpoints to notify once (see <sys/notifyvar.h>).
 *
 * notify_fire runs in the clock interrupt too (a timer expiring), which
 * is kept short: it notifies and marks the entry spent (mask 0), and the
 * reference, the last of which kills the endpoint and wakes its
 * callers, is dropped later, by notify_add or notify_clear, in a
 * system call.
 */
#include <sys/kobj.h>
#include <sys/notifyvar.h>

static void drop(struct notify_set *s, int i)
{
	kobj_unref(s->ep[i]);
	s->ep[i] = NULL;
}

void notify_add(struct notify_set *s, struct kobj *ep, uint64_t bits, uint64_t mask)
{
	int i, free = -1;

	for (i = 0; i < NOTIFY_MAX; i++) {
		if (s->ep[i] && !s->mask[i])
			drop(s, i);             /* spent */
		if (s->ep[i] == ep && s->bits[i] == bits) {
			s->mask[i] |= mask;     /* (the same waiter: one entry) */
			return;
		}
		if (!s->ep[i] && free < 0)
			free = i;
	}
	if (free < 0) {
		/* Full: one goes, which then misses a hint. */
		drop(s, 0);
		free = 0;
	}
	kobj_ref(ep);
	s->ep[free] = ep;
	s->bits[free] = bits;
	s->mask[free] = mask;
}

void notify_fire(struct notify_set *s, uint64_t what)
{
	for (int i = 0; i < NOTIFY_MAX; i++) {
		if (s->ep[i] && (s->mask[i] & what)) {
			ipc_notify_obj(s->ep[i], s->bits[i]);
			s->mask[i] = 0;
		}
	}
}

void notify_clear(struct notify_set *s)
{
	for (int i = 0; i < NOTIFY_MAX; i++)
		if (s->ep[i])
			drop(s, i);
}
