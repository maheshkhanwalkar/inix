/*
 * The clock: the periodic interrupt, the events timed by it (threads
 * sleeping, processes' timers), and the time of day.
 */
#include <sys/clock.h>
#include <sys/cpu.h>
#include <sys/errno.h>
#include <sys/iommu.h>
#include <sys/kernel.h>
#include <sys/klog.h>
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

static unsigned tod_flags;              /* CLOCK_F_SET, CLOCK_F_SYNCED */

#define RTC_SAVE_S      1800            /* how often to keep the hardware clock */

void hardclock(void)
{
	if (this_cpu()->id == 0) {
		ticks++;
		if (ticks % (hz / 10 ? hz / 10 : 1) == 0)
			iommu_poll();   /* DMA blocked, ten times a second */
		/* (Slewing alone would leave it behind, or ahead.) */
		if ((tod_flags & CLOCK_F_SYNCED) && ticks % (RTC_SAVE_S * hz) == 0)
			resettodr();
		klog_tick();     /* new log records: tell the readers */
	}
	sched_clock();
}

/* -------------------------------------------------------- time of day */

/*
 * The time of day is the machine's at boot (boottime_ns(), from the
 * firmware) and the time since, plus what we have been told since:
 * tod_adj, the steps and the slews done, and the slew under way, of
 * slew_ns from slew_from on.  That one is a function of nanouptime, so
 * it needs no ticking: it runs CLOCK_SLEW_PPM fast or slow, the clock
 * still going forwards, until it is made up.
 */
static int64_t tod_adj;
static int64_t slew_ns;
static uint64_t slew_from;

#define SLEW_DIV        (1000000 / CLOCK_SLEW_PPM)      /* ns of time for each ns slewed */

/* What of the slew under way is done by now. */
static int64_t slewed(uint64_t now)
{
	uint64_t want = slew_ns < 0 ? -(uint64_t)slew_ns : (uint64_t)slew_ns;
	uint64_t done = (now - slew_from) / SLEW_DIV;
	if (done > want)
		done = want;
	return slew_ns < 0 ? -(int64_t)done : (int64_t)done;
}

int64_t realtime_base(uint64_t now)
{
	return boottime_ns() + tod_adj + slewed(now);
}

int64_t realtime(void)
{
	uint64_t now = nanouptime();
	return realtime_base(now) + (int64_t)now;
}

/* Keep the hardware clock (to the nearest second), as BSD's resettodr. */
void resettodr(void)
{
	if (rtc_present())
		rtc_settime((realtime() + 500000000) / 1000000000);
}

/* Stopping: write the time back if it was set, else the hardware's is as good. */
void clock_shutdown(void)
{
	if (tod_flags & CLOCK_F_SET)
		resettodr();
}

/* A date (UTC) as seconds since 1970, as BSD's clock_ymdhms_to_secs. */
int64_t clock_ymdhms_to_secs(const struct clock_ymdhms *dt)
{
	/* Hinnant's days_from_civil. */
	int64_t y = dt->dt_year - (dt->dt_mon <= 2);
	int64_t era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
	int64_t doy = (153 * (dt->dt_mon > 2 ? dt->dt_mon - 3 : dt->dt_mon + 9) + 2) / 5 +
		      dt->dt_day - 1;
	int64_t days = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
	return days * 86400 + dt->dt_hour * 3600 + dt->dt_min * 60 + dt->dt_sec;
}

/* Seconds since 1970 as a date (UTC), as BSD's clock_secs_to_ymdhms. */
void clock_secs_to_ymdhms(int64_t secs, struct clock_ymdhms *dt)
{
	int64_t days = secs / 86400, rem = secs % 86400;
	if (rem < 0) {
		rem += 86400;
		days--;
	}
	dt->dt_wday = (int)((days % 7 + 11) % 7);       /* (1970-01-01 was a Thursday) */
	dt->dt_hour = rem / 3600;
	dt->dt_min = rem / 60 % 60;
	dt->dt_sec = rem % 60;

	/* Hinnant's civil_from_days. */
	days += 719468;
	int64_t era = (days >= 0 ? days : days - 146096) / 146097;
	int64_t doe = days - era * 146097;
	int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	int64_t mp = (5 * doy + 2) / 153;
	dt->dt_day = (int)(doy - (153 * mp + 2) / 5 + 1);
	dt->dt_mon = (int)(mp < 10 ? mp + 3 : mp - 9);
	dt->dt_year = (int)(yoe + era * 400 + (dt->dt_mon <= 2));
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
	if (t->t_notify == SIGEV_COUNT) {
		t->t_fired++;
		notify_fire(&t->t_watch, ~0ull);
		return;
	}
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

void proc_timers_clear(struct proc *p, bool alarm)
{
	if (alarm) {
		timer_off(&p->p_itimer);
		p->p_itimer.t_interval = 0;
	}
	for (int i = 0; i < TIMER_MAX; i++) {
		if (p->p_timers[i]) {
			timer_off(p->p_timers[i]);
			notify_clear(&p->p_timers[i]->t_watch);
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

/*
 * The clock stepped by d ns at now: the timers set for a time of day
 * expire d sooner (or at once), and go back in the queue in order.
 */
static void clock_stepped(int64_t d, uint64_t now)
{
	TAILQ_HEAD(, ktimer) moved = TAILQ_HEAD_INITIALIZER(moved);
	struct ktimer *t, *next;

	TAILQ_FOREACH_SAFE(t, &timerq, t_link, next) {
		if (t->t_abs) {
			TAILQ_REMOVE(&timerq, t, t_link);
			TAILQ_INSERT_TAIL(&moved, t, t_link);
		}
	}
	while ((t = TAILQ_FIRST(&moved))) {
		TAILQ_REMOVE(&moved, t, t_link);
		int64_t at = (int64_t)t->t_when - d;
		t->t_when = 0;                  /* (not in the queue now) */
		timer_at(t, at > (int64_t)now ? (uint64_t)at : now);
	}
}

/* ---------------------------------------------------- system calls */

long sys_clock(struct trap_frame *f)
{
	return nanouptime();
}

long sys_realtime(struct trap_frame *f)
{
	return realtime();
}

/*
 * (CLOCK_*, ns, struct clock_state * or NULL): change the time of day,
 * which only who may (SPAWN_CLOCK) may, and report the clock's state.
 * Stepping writes the hardware clock too.  Reading it takes long (and
 * on amd64 waits out its updates), so that is the machine's root's.
 */
long sys_clock_adjust(struct trap_frame *f)
{
	long op = frame_arg(f, 0);
	int64_t ns = (int64_t)frame_arg(f, 1), now_rt;
	uint64_t now = nanouptime();
	struct clock_state st = { .slew_was = slew_ns - slewed(now) };

	if (op == CLOCK_READ_RTC ? !cred_is_root(&curproc->p_cred) :
	    op && !(curproc->p_flags & P_CLOCK))
		return -EPERM;
	switch (op) {
	case 0:
	case CLOCK_READ_RTC:
		break;
	case CLOCK_STEP:
		/* (Not before 1970, nor past 2262.) */
		if (__builtin_add_overflow(realtime_base(now) + (int64_t)now, ns, &now_rt) ||
		    now_rt < 0)
			return -EINVAL;
		tod_adj += ns;
		tod_flags |= CLOCK_F_SET;
		clock_stepped(ns, now);
		resettodr();
		break;
	case CLOCK_SLEW:
		if (ns > CLOCK_SLEW_MAX || ns < -CLOCK_SLEW_MAX)
			return -EINVAL;
		tod_adj += slewed(now);         /* (what is done of the last stays done) */
		slew_ns = ns;
		slew_from = now;
		tod_flags |= CLOCK_F_SET;
		break;
	case CLOCK_SYNCED:
		tod_flags = ns ? tod_flags | CLOCK_F_SYNCED : tod_flags & ~CLOCK_F_SYNCED;
		break;
	default:
		return -EINVAL;
	}
	st.realtime = realtime_base(now) + (int64_t)now;
	st.slew_left = slew_ns - slewed(now);
	st.flags = tod_flags | (rtc_present() ? CLOCK_F_RTC : 0);
	st.rtc = op == CLOCK_READ_RTC && rtc_present() ? rtc_gettime() : 0;
	if (frame_arg(f, 2) && copyout(&st, (void *)frame_arg(f, 2), sizeof(st)))
		return -EFAULT;
	return 0;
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
	case SIGEV_COUNT:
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
 * timer_settime.  A timer set for a time of day moves with the clock
 * when it steps (clock_stepped), as POSIX has it; a slew moves nothing.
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
	t->t_fired = 0;         /* (SIGEV_COUNT: set anew, the old ones are gone) */
	uint64_t value = ts_ns(&new.it_value), now = nanouptime(), when;
	if (!value) {
		timer_off(t);
		t->t_interval = 0;
		return 0;
	}
	t->t_abs = (frame_arg(f, 1) & TIMER_ABSTIME) && t->t_realtime;
	if (frame_arg(f, 1) & TIMER_ABSTIME) {
		int64_t at = (int64_t)value - (t->t_realtime ? realtime_base(now) : 0);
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
	notify_clear(&t->t_watch);
	kmem_free(t, sizeof(*t));
	curproc->p_timers[id] = NULL;
	return 0;
}

/*
 * (id) -> the expirations of a SIGEV_COUNT timer since they were last
 * taken (0: none), which are now taken: a timerfd's read.
 */
long sys_timer_take(struct trap_frame *f)
{
	struct ktimer *t = timer_of(frame_arg(f, 0));
	if (!t || t->t_notify != SIGEV_COUNT)
		return -EINVAL;
	uint64_t n = t->t_fired;
	t->t_fired = 0;
	return n > INT64_MAX ? INT64_MAX : (long)n;
}

/*
 * (id, endpoint, bits) -> the expirations not yet taken, as timer_take
 * but leaving them; and with bits, the endpoint is notified with them
 * at the next expiration (once): a timerfd's poll.  (Watched even when
 * some are there: an edge-triggered epoll wants to hear of the next.)
 */
long sys_timer_watch(struct trap_frame *f)
{
	struct ktimer *t = timer_of(frame_arg(f, 0));
	uint64_t bits = frame_arg(f, 2);

	if (!t || t->t_notify != SIGEV_COUNT)
		return -EINVAL;
	if (bits) {
		struct kobj *ep = handle_get(curproc, frame_arg(f, 1), KOBJ_ENDPOINT, NULL);
		if (!ep)
			return -EBADF;
		notify_add(&t->t_watch, ep, bits, ~0ull);
	}
	return t->t_fired > INT64_MAX ? INT64_MAX : (long)t->t_fired;
}
