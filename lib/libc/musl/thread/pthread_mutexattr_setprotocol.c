/*
 * A mutex's protocol: whether its owner takes on the priority of the
 * threads waiting for it (PTHREAD_PRIO_INHERIT), lest a thread of low
 * priority holding it be kept from running by others of middling.
 *
 * musl's makes such a mutex a priority-inheriting futex of Linux's
 * (FUTEX_LOCK_PI), and refuses (ENOSYS) where there are none.  Inix
 * has none, and no priorities to lend either: its scheduler gives every
 * thread its turn alike.  So the protocol is taken, and the mutex is an
 * ordinary one, which is all inheriting would come to here.  (Programs
 * ask for it as a matter of course: PipeWire, for each of its loops.)
 * PTHREAD_PRIO_PROTECT, a priority ceiling, is not supported, as in
 * musl.
 */
#include "pthread_impl.h"

int pthread_mutexattr_setprotocol(pthread_mutexattr_t *a, int protocol)
{
	switch (protocol) {
	case PTHREAD_PRIO_NONE:
	case PTHREAD_PRIO_INHERIT:
		a->__attr &= ~8;        /* (musl's mark of a PI futex: never) */
		return 0;
	case PTHREAD_PRIO_PROTECT:
		return ENOTSUP;
	default:
		return EINVAL;
	}
}
