/*
 * Signals, futexes and clocks.  Inix's signal and futex calls are
 * Linux's (the same numbers, structures and sets), so these mostly
 * pass through.
 */
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <sys/time.h>
#include <inix/sys.h>
#include "lx.h"

long lx_rt_sigaction(int sig, const void *act, void *old, size_t size)
{
	return sys_sigaction(sig, act, old, size);
}

long lx_rt_sigprocmask(int how, const void *set, void *old, size_t size)
{
	return sys_sigprocmask(how, set, old, size);
}

long lx_rt_sigpending(void *set, size_t size)
{
	return sys_sigpending(set, size);
}

long lx_rt_sigsuspend(const void *mask, size_t size)
{
	return sys_sigsuspend(mask, size);
}

long lx_rt_sigtimedwait(const void *set, siginfo_t *info, const struct timespec *timeout,
			size_t size)
{
	return sys_sigtimedwait(set, info, timeout, size);
}

long lx_sigaltstack(const stack_t *ss, stack_t *old)
{
	return sys_sigaltstack(ss, old);
}

/* The kernel's interval timer is Linux's ITIMER_REAL, with the same structure. */
long lx_getitimer(int which, struct itimerval *value)
{
	return sys_getitimer(which, value);
}

long lx_setitimer(int which, const struct itimerval *value, struct itimerval *old)
{
	return sys_setitimer(which, value, old);
}

/*
 * A timer, the kernel's (struct ksigevent is musl's and the kernel's
 * alike).  The kernel has the real-time and monotonic clocks; there is
 * no CPU time kept for the CPU time clocks.
 */
long lx_timer_create(int clock, const void *ksigevent, int *id)
{
	switch (clock) {
	case CLOCK_REALTIME_COARSE:
		clock = CLOCK_REALTIME;
		break;
	case CLOCK_MONOTONIC_RAW:
	case CLOCK_MONOTONIC_COARSE:
		clock = CLOCK_MONOTONIC;
		break;
	}
	long r = sys_timer_create(clock, ksigevent);
	if (r < 0)
		return r;
	*id = r;
	return 0;
}

long lx_timer_settime(int id, int flags, const struct itimerspec *value, struct itimerspec *old)
{
	return sys_timer_settime(id, flags, value, old);
}

long lx_timer_gettime(int id, struct itimerspec *value)
{
	return sys_timer_gettime(id, value);
}

long lx_timer_getoverrun(int id)
{
	return sys_timer_getoverrun(id);
}

long lx_timer_delete(int id)
{
	return sys_timer_delete(id);
}

long lx_kill(int pid, int sig)
{
	return sys_kill(pid, sig);
}

long lx_tkill(int tid, int sig)
{
	return sys_tkill(tid, sig);
}

/* Tids are unique across processes, so the process only checks. */
long lx_tgkill(int pid, int tid, int sig)
{
	return pid == sys_getpid() ? sys_tkill(tid, sig) : -ESRCH;
}

long lx_futex(volatile uint32_t *addr, int op, uint32_t val, long timeout_or_n,
	      volatile uint32_t *addr2, uint32_t val3)
{
	return sys_futex(addr, op, val, timeout_or_n, addr2, val3);
}

long lx_set_tid_address(volatile uint32_t *addr)
{
	return sys_set_tid_address(addr);
}

/* ---------------------------------------------------------- clocks */

#define NS 1000000000ll

/*
 * The time of a clock in ns.  The real time is the boot time and the
 * time since; there is no CPU time kept, so the CPU time clocks give
 * the time since boot, which is at least more than any.
 */
static long clock_ns(clockid_t clock, int64_t *ns)
{
	struct sys_sysinfo si;

	switch (clock) {
	case CLOCK_REALTIME:
	case CLOCK_REALTIME_COARSE:
		sys_sysinfo(&si);
		*ns = si.boot_time_ns + (int64_t)si.uptime_ns;
		return 0;
	case CLOCK_MONOTONIC:
	case CLOCK_MONOTONIC_RAW:
	case CLOCK_MONOTONIC_COARSE:
	case CLOCK_BOOTTIME:
		*ns = sys_clock();
		return 0;
	case CLOCK_PROCESS_CPUTIME_ID:
		*ns = sys_cputime(CPUTIME_PROC);
		return 0;
	case CLOCK_THREAD_CPUTIME_ID:
		*ns = sys_cputime(CPUTIME_THREAD);
		return 0;
	default:
		return -EINVAL;
	}
}

long lx_clock_gettime(clockid_t clock, struct timespec *ts)
{
	int64_t ns;
	long r = clock_ns(clock, &ns);
	if (r == 0)
		*ts = (struct timespec){ .tv_sec = ns / NS, .tv_nsec = ns % NS };
	return r;
}

long lx_clock_getres(clockid_t clock, struct timespec *ts)
{
	int64_t ns;
	long r = clock_ns(clock, &ns);
	if (r == 0 && ts)
		*ts = (struct timespec){ .tv_nsec = 1 };
	return r;
}

/* Setting the clock is the time server's (timed): not ours. */
long lx_clock_settime(clockid_t clock, const struct timespec *ts)
{
	return -EPERM;
}

/*
 * Sleep the time req (or until it, with TIMER_ABSTIME).  When a signal
 * cuts it short, rem gets what was left of a relative sleep.
 */
long lx_clock_nanosleep(clockid_t clock, int flags, const struct timespec *req,
			struct timespec *rem)
{
	int64_t now, want;

	if (req->tv_nsec < 0 || req->tv_nsec >= NS || req->tv_sec < 0)
		return -EINVAL;
	long r = clock_ns(clock, &now);
	if (r < 0)
		return r;
	want = req->tv_sec * NS + req->tv_nsec;
	if (flags & TIMER_ABSTIME)
		want = want > now ? want - now : 0;
	uint64_t until = sys_clock() + want;
	if (want && (r = sys_sleep(want)) == -EINTR && rem && !(flags & TIMER_ABSTIME)) {
		int64_t left = (int64_t)(until - sys_clock());
		if (left < 0)
			left = 0;
		*rem = (struct timespec){ .tv_sec = left / NS, .tv_nsec = left % NS };
	}
	return r < 0 ? r : 0;
}

long lx_nanosleep(const struct timespec *req, struct timespec *rem)
{
	return lx_clock_nanosleep(CLOCK_MONOTONIC, 0, req, rem);
}

long lx_sched_yield(void)
{
	return sys_yield();
}
