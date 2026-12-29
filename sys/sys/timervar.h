/* Timers inside the kernel (see kern_clock.c). */
#ifndef _SYS_TIMERVAR_H_
#define _SYS_TIMERVAR_H_

#include <sys/notifyvar.h>
#include <sys/queue.h>
#include <sys/types.h>

struct proc;
struct ksiginfo;

/*
 * A process's timer: its interval timer (ITIMER_REAL), or one of those
 * of SYS_timer_create.  Each counts in nanouptime.
 */
struct ktimer {
	TAILQ_ENTRY(ktimer) t_link;     /* in the queue of timers, while armed */
	struct proc *t_proc;
	uint64_t t_when;                /* when it expires (nanouptime), 0: disarmed */
	uint64_t t_interval;            /* ... and then every so often (ns), 0: once */
	int t_id;                       /* the timer's id, -1: ITIMER_REAL (SIGALRM) */
	bool t_realtime;                /* on CLOCK_REALTIME (absolute times) */
	bool t_abs;                     /* ... and set for a time of day: it moves
					   when the clock steps */
	int t_notify;                   /* SIGEV_* */
	int t_signo;
	int t_tid;                      /* SIGEV_THREAD_ID: the thread */
	uint64_t t_value;               /* for the signal's si_value */
	int t_overrun;                  /* the overruns of its last signal taken */
	uint64_t t_fired;               /* SIGEV_COUNT: expirations not yet taken */
	struct notify_set t_watch;      /* ... and who to tell of the next */
};

/* A process going away (or exec'ing): no more timers, the alarm too if 'alarm'. */
void proc_timers_clear(struct proc *p, bool alarm);

/* A timer's signal was taken: remember its overruns (timer_getoverrun). */
void timer_taken(struct proc *p, const struct ksiginfo *ki);

#endif
