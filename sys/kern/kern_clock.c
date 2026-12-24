/*
 * The clock: the periodic interrupt, the events timed by it (threads
 * sleeping, processes' interval timers), and the time.
 */
#include <sys/cpu.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/signalvar.h>
#include <sys/sysproto.h>
#include <sys/time.h>
#include <vm/vm_map.h>
#include <machine/frame.h>

const int hz = CONFIG_HZ;
volatile uint64_t ticks;

void hardclock(void)
{
	if (this_cpu()->id == 0)
		ticks++;
	sched_clock();
}

/* ------------------------------------------------- interval timers */

/* The processes whose ITIMER_REAL is on, soonest first. */
static TAILQ_HEAD(, proc) alarmq = TAILQ_HEAD_INITIALIZER(alarmq);

static void alarm_off(struct proc *p)
{
	if (p->p_alarm) {
		TAILQ_REMOVE(&alarmq, p, p_alarmq);
		p->p_alarm = 0;
	}
}

static void alarm_at(struct proc *p, uint64_t when)
{
	struct proc *q;

	alarm_off(p);
	p->p_alarm = when;
	TAILQ_FOREACH(q, &alarmq, p_alarmq)
		if (q->p_alarm > when)
			break;
	if (q)
		TAILQ_INSERT_BEFORE(q, p, p_alarmq);
	else
		TAILQ_INSERT_TAIL(&alarmq, p, p_alarmq);
	if (TAILQ_FIRST(&alarmq) == p)
		clock_wakeup_at(when);
}

/* A process going away (or replaced): no more timer. */
void proc_alarm_clear(struct proc *p)
{
	alarm_off(p);
	p->p_alarm_interval = 0;
}

/*
 * From the clock interrupt, on any CPU: wake the sleepers whose time has
 * come and send SIGALRM for the timers that expired.  Returns when the
 * next event is due.
 */
uint64_t clock_events(uint64_t now)
{
	struct proc *p;

	while ((p = TAILQ_FIRST(&alarmq)) && p->p_alarm <= now) {
		uint64_t at = p->p_alarm, every = p->p_alarm_interval;
		alarm_off(p);
		if (!(p->p_flags & P_EXITING))
			psignal(p, SIGALRM);
		if (every)
			alarm_at(p, at + every > now ? at + every : now + every);
	}
	uint64_t wake = sched_wakeups(now);
	return p && p->p_alarm < wake ? p->p_alarm : wake;
}

/* ---------------------------------------------------- system calls */

long sys_clock(struct trap_frame *f)
{
	return nanouptime();
}

static uint64_t tv_ns(const struct timeval *tv)
{
	return tv->tv_sec * 1000000000ull + tv->tv_usec * 1000ull;
}

static struct timeval ns_tv(uint64_t ns)
{
	return (struct timeval){ ns / 1000000000, ns % 1000000000 / 1000 };
}

/* What ITIMER_REAL is now: the time left, and the interval. */
static struct itimerval alarm_get(struct proc *p)
{
	uint64_t now = nanouptime();
	uint64_t left = p->p_alarm > now ? p->p_alarm - now : p->p_alarm ? 1000 : 0;
	return (struct itimerval){ ns_tv(p->p_alarm_interval), ns_tv(left) };
}

/* (which, struct itimerval *): as getitimer. */
long sys_getitimer(struct trap_frame *f)
{
	if (frame_arg(f, 0) != ITIMER_REAL)
		return -EINVAL;
	struct itimerval v = alarm_get(curproc);
	return copyout(&v, (void *)frame_arg(f, 1), sizeof(v)) ? -EFAULT : 0;
}

/* (which, const struct itimerval *new, struct itimerval *old): as setitimer. */
long sys_setitimer(struct trap_frame *f)
{
	struct itimerval new, old = alarm_get(curproc);
	struct proc *p = curproc;

	if (frame_arg(f, 0) != ITIMER_REAL)
		return -EINVAL;
	if (copyin((void *)frame_arg(f, 1), &new, sizeof(new)))
		return -EFAULT;
	if (new.it_value.tv_sec < 0 || new.it_value.tv_usec < 0 ||
	    new.it_value.tv_usec >= 1000000 || new.it_interval.tv_sec < 0 ||
	    new.it_interval.tv_usec < 0 || new.it_interval.tv_usec >= 1000000)
		return -EINVAL;
	if (frame_arg(f, 2) && copyout(&old, (void *)frame_arg(f, 2), sizeof(old)))
		return -EFAULT;
	uint64_t value = tv_ns(&new.it_value);
	p->p_alarm_interval = value ? tv_ns(&new.it_interval) : 0;
	if (value)
		alarm_at(p, nanouptime() + value);
	else
		alarm_off(p);
	return 0;
}
