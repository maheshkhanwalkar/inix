/*
 * Threads (see <inix/thread.h>): detached pthreads, so that the C
 * library knows them (their own errno, thread-local storage, locks).
 */
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <inix/thread.h>
#include "pthread_impl.h"

struct start {
	void (*fn)(void *);
	void *arg;
};

static void *run(void *p)
{
	struct start s = *(struct start *)p;
	free(p);
	s.fn(s.arg);
	return NULL;
}

long thread_create(void (*fn)(void *), void *arg, size_t stack_size)
{
	struct start *s = malloc(sizeof(*s));
	pthread_attr_t attr;
	pthread_t t;

	if (!s)
		return -ENOMEM;
	*s = (struct start){ fn, arg };
	pthread_attr_init(&attr);
	if (stack_size)
		pthread_attr_setstacksize(&attr, stack_size);
	int err = pthread_create(&t, &attr, run, s);
	pthread_attr_destroy(&attr);
	if (err) {
		free(s);
		return -err;
	}
	/* (Joinable until its tid is read: a detached thread may be gone at once.) */
	long tid = t->tid;
	pthread_detach(t);
	return tid;
}
