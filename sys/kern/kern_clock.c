/*
 * The clock: the periodic interrupt, the events timed by it (threads
 * sleeping, processes' timers), and the time.
 */
#include <sys/cpu.h>
#include <sys/errno.h>
#include <sys/iommu.h>
#include <sys/kernel.h>
#include <sys/kmem.h>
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
	if (this_cpu()->id == 0) {
		ticks++;
		if (ticks % (hz / 10 ? hz / 10 : 1) == 0)
			iommu_poll();   /* DMA blocked, ten times a second */
	}
	sched_clock();
}

/* ------------------------------------------------------------ timers */

/* The armed timers of every process, soonest first. */
static TAILQ_HEAD(, ktimer) timerq = TAILQ_HEAD_INITIALIZER(timerq);

static void timer_off(struct ktimer *t)
{
	if (t->t_when) {
		TAILQ_REMOVE(&timerq, t, t_link);
		t->t_when = 0;
	}
}

static void timer_at(struct ktimer *t, uint64_t when)
{
	struct ktimer *q;

	timer_off(t);
	t->t_when = when ? when : 1;
	TAILQ_FOREACH(q, &timerq, t_link)
		if (q->t_when > t->t_when)
			break;
	if (q)
		TAILQ_INSERT_BEFORE(q, t, t_link);
	else
		TAILQ_INSERT_TAIL(&timerq, t, t_link);
	if (TAILQ_FIRST(&timerq) == t)
		clock_wakeup_at(t->t_when);
}

/*
 * A timer expired: its signal, unless the last one is still pending,
 * which then counts one more overrun.
 */
static void timer_fire(struct ktimer *t)
{
	struct proc *p = t->t_proc;
	struct thread *td = NULL;

	if (p->p_flags & P_EXITING)
		return;
	if (t->t_id < 0) {
		psignal(p, SIGALRM);
		return;
	}
	if (t->t_notify == SIGEV_NONE)
		return;
	if (t->t_notify == SIGEV_THREAD_ID) {
		td = thread_lookup(t->t_tid);
		if (td && (td->td_proc != p || td->td_state == TDS_ZOMBIE))
			td = NULL;      /* (gone: to the process, then) */
	}
	struct ksiginfo *ki = sigpending_info(p, td, t->t_signo);
	if (ki && ki->code == SI_TIMER && ki->timer == t->t_id) {
		if (ki->overrun < 0x7fffffff)
			ki->overrun++;
		return;
	}
	ksignal(p, td, t->t_signo, &(struct ksiginfo){ .code = SI_TIMER, .timer = t->t_id,
							.value = t->t_value });
}

void proc_timers_clear(struct proc *p)
{
	timer_off(&p->p_itimer);
	p->p_itimer.t_interval = 0;
	for (int i = 0; i < TIMER_MAX; i++) {
		if (p->p_timers[i]) {
			timer_off(p->p_timers[i]);
			kmem_free(p->p_timers[i], sizeof(struct ktimer));
			p->p_timers[i] = NULL;
		}
	}
}

void timer_taken(struct proc *p, const struct ksiginfo *ki)
{
	if (ki->timer >= 0 && ki->timer < TIMER_MAX && p->p_timers[ki->timer])
		p->p_timers[ki->timer]->t_overrun = ki->overrun;
}

/*
 * From the clock interrupt, on any CPU: wake the sleepers whose time has
 * come and fire the timers that expired.  Returns when the next event is
 * due.
 */
uint64_t clock_events(uint64_t now)
{
	struct ktimer *t;

	while ((t = TAILQ_FIRST(&timerq)) && t->t_when <= now) {
		uint64_t at = t->t_when, every = t->t_interval;
		timer_off(t);
		timer_fire(t);
		if (every)
			timer_at(t, at + every > now ? at + every : now + every);
	}
	uint64_t wake = sched_wakeups(now);
	return t && t->t_when < wake ? t->t_when : wake;
}

/* What a timer is now: the time left (0: disarmed), and its interval. */
static void timer_get(const struct ktimer *t, uint64_t *left, uint64_t *interval)
{
	uint64_t now = nanouptime();
	*left = t->t_when > now ? t->t_when - now : t->t_when ? 1 : 0;
	*interval = t->t_interval;
}

/* ---------------------------------------------------- system calls */

long sys_clock(struct trap_frame *f)
{
	return nanouptime();
}

/* Times past a century are as good as never: no overflow. */
#define FOREVER_S       (100 * 365 * 86400ull)

static uint64_t tv_ns(const struct timeval *tv)
{
	if ((uint64_t)tv->tv_sec > FOREVER_S)
		return FOREVER_S * 1000000000;
	return tv->tv_sec * 1000000000ull + tv->tv_usec * 1000ull;
}

static uint64_t ts_ns(const struct timespec *ts)
{
	if ((uint64_t)ts->tv_sec > FOREVER_S)
		return FOREVER_S * 1000000000;
	return ts->tv_sec * 1000000000ull + ts->tv_nsec;
}

static struct timeval ns_tv(uint64_t ns)
{
	ns = (ns + 999) / 1000;         /* (rounded up: armed is never 0) */
	return (struct timeval){ ns / 1000000, ns % 1000000 };
}

static struct timespec ns_ts(uint64_t ns)
{
	return (struct timespec){ ns / 1000000000, ns % 1000000000 };
}

static bool bad_tv(const struct timeval *tv)
{
	return tv->tv_sec < 0 || tv->tv_usec < 0 || tv->tv_usec >= 1000000;
}

static bool bad_ts(const struct timespec *ts)
{
	return ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000;
}

static struct itimerval itimer_get(struct proc *p)
{
	uint64_t left, interval;
	timer_get(&p->p_itimer, &left, &interval);
	return (struct itimerval){ ns_tv(interval), ns_tv(left) };
}

/* (which, struct itimerval *): as getitimer. */
long sys_getitimer(struct trap_frame *f)
{
	if (frame_arg(f, 0) != ITIMER_REAL)
		return -EINVAL;
	struct itimerval v = itimer_get(curproc);
	return copyout(&v, (void *)frame_arg(f, 1), sizeof(v)) ? -EFAULT : 0;
}

/* (which, const struct itimerval *new, struct itimerval *old): as setitimer. */
long sys_setitimer(struct trap_frame *f)
{
	struct proc *p = curproc;
	struct itimerval new, old = itimer_get(p);
	struct ktimer *t = &p->p_itimer;

	if (frame_arg(f, 0) != ITIMER_REAL)
		return -EINVAL;
	if (copyin((void *)frame_arg(f, 1), &new, sizeof(new)))
		return -EFAULT;
	if (bad_tv(&new.it_value) || bad_tv(&new.it_interval))
		return -EINVAL;
	if (frame_arg(f, 2) && copyout(&old, (void *)frame_arg(f, 2), sizeof(old)))
		return -EFAULT;
	uint64_t value = tv_ns(&new.it_value);
	t->t_proc = p;
	t->t_id = -1;
	t->t_interval = value ? tv_ns(&new.it_interval) : 0;
	if (value)
		timer_at(t, nanouptime() + value);
	else
		timer_off(t);
	return 0;
}

static struct ktimer *timer_of(long id)
{
	return id >= 0 && id < TIMER_MAX ? curproc->p_timers[id] : NULL;
}

/* (clock, const struct ksigevent * or NULL): as timer_create, -> the timer's id. */
long sys_timer_create(struct trap_frame *f)
{
	struct proc *p = curproc;
	long clock = frame_arg(f, 0);
	uintptr_t uev = frame_arg(f, 1);
	struct ksigevent ev = { .sigev_signo = SIGALRM, .sigev_notify = SIGEV_SIGNAL };
	int id;

	if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC && clock != CLOCK_BOOTTIME)
		return -EINVAL;
	if (uev && copyin((void *)uev, &ev, sizeof(ev)))
		return -EFAULT;
	switch (ev.sigev_notify) {
	case SIGEV_THREAD_ID: {
		struct thread *td = thread_lookup(ev.sigev_tid);
		if (!td || td->td_proc != p)
			return -EINVAL;
	}
		/* fall through */
	case SIGEV_SIGNAL:
		if (ev.sigev_signo <= 0 || ev.sigev_signo >= NSIG)
			return -EINVAL;
		break;
	case SIGEV_NONE:
		break;
	default:
		return -EINVAL;
	}
	for (id = 0; id < TIMER_MAX && p->p_timers[id]; id++)
		continue;
	if (id == TIMER_MAX)
		return -EAGAIN;
	struct ktimer *t = kmem_zalloc(sizeof(*t));
	if (!t)
		return -EAGAIN;
	*t = (struct ktimer){
		.t_proc = p, .t_id = id, .t_realtime = clock == CLOCK_REALTIME,
		.t_notify = ev.sigev_notify, .t_signo = ev.sigev_signo, .t_tid = ev.sigev_tid,
		.t_value = uev ? ev.sigev_value : (uint64_t)id,
	};
	p->p_timers[id] = t;
	return id;
}

static struct itimerspec timer_spec(const struct ktimer *t)
{
	uint64_t left, interval;
	timer_get(t, &left, &interval);
	return (struct itimerspec){ ns_ts(interval), ns_ts(left) };
}

/*
 * (id, flags, const struct itimerspec *new, struct itimerspec *old): as
 * timer_settime.  An absolute time on the real-time clock is taken as
 * the boot time and the time since: the clock set later moves nothing.
 */
long sys_timer_settime(struct trap_frame *f)
{
	struct ktimer *t = timer_of(frame_arg(f, 0));
	struct itimerspec new, old;

	if (!t)
		return -EINVAL;
	if (copyin((void *)frame_arg(f, 2), &new, sizeof(new)))
		return -EFAULT;
	if (bad_ts(&new.it_value) || bad_ts(&new.it_interval))
		return -EINVAL;
	old = timer_spec(t);
	if (frame_arg(f, 3) && copyout(&old, (void *)frame_arg(f, 3), sizeof(old)))
		return -EFAULT;
	uint64_t value = ts_ns(&new.it_value), now = nanouptime(), when;
	if (!value) {
		timer_off(t);
		t->t_interval = 0;
		return 0;
	}
	if (frame_arg(f, 1) & TIMER_ABSTIME) {
		int64_t at = (int64_t)value - (t->t_realtime ? boottime_ns() : 0);
		when = at > (int64_t)now ? (uint64_t)at : now;
	} else {
		when = now + value;
	}
	t->t_interval = ts_ns(&new.it_interval);
	timer_at(t, when);
	return 0;
}

/* (id, struct itimerspec *): as timer_gettime. */
long sys_timer_gettime(struct trap_frame *f)
{
	struct ktimer *t = timer_of(frame_arg(f, 0));
	if (!t)
		return -EINVAL;
	struct itimerspec v = timer_spec(t);
	return copyout(&v, (void *)frame_arg(f, 1), sizeof(v)) ? -EFAULT : 0;
}

/* (id): as timer_getoverrun. */
long sys_timer_getoverrun(struct trap_frame *f)
{
	struct ktimer *t = timer_of(frame_arg(f, 0));
	return t ? t->t_overrun : -EINVAL;
}

/* (id): as timer_delete.  (A signal of its still pending stays.) */
long sys_timer_delete(struct trap_frame *f)
{
	long id = frame_arg(f, 0);
	struct ktimer *t = timer_of(id);
	if (!t)
		return -EINVAL;
	timer_off(t);
	kmem_free(t, sizeof(*t));
	curproc->p_timers[id] = NULL;
	return 0;
}
