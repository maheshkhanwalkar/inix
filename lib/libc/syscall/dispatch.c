/*
 * Inix's system interface under musl.
 *
 * musl makes Linux's system calls, and each comes here (see
 * lib/libc/arch/<machine>/syscall_arch.h), with Linux's number and
 * arguments.  This does what Linux would, with Inix's system calls and
 * servers, and returns the result or a negative errno, as Linux does:
 * so musl is used as it is, and what it builds on is one switch.
 *
 * Linux's calls that are older forms of others (open, of openat) become
 * the newer; those that Inix has nothing for fail with ENOSYS, as on a
 * Linux without them, and musl copes (falls back, or reports it).  A
 * few that only advise succeed without doing anything.
 *
 * This file sees only musl's headers: Inix's SYS_* are other numbers.
 * The functions it calls (lx.h) are in the files by subject.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include "lx.h"
#include "pthread_impl.h"

#define P(x)    ((void *)(x))

/*
 * Linux's older calls that newer architectures (aarch64: asm-generic)
 * never had, so that musl never makes them there: numbers no call has.
 */
#ifndef SYS_dup2
#define SYS_dup2 (-1)
#endif
#ifndef SYS_pipe
#define SYS_pipe (-2)
#endif
#ifndef SYS_open
#define SYS_open (-3)
#endif
#ifndef SYS_creat
#define SYS_creat (-4)
#endif
#ifndef SYS_stat
#define SYS_stat (-5)
#endif
#ifndef SYS_lstat
#define SYS_lstat (-6)
#endif
#ifndef SYS_readlink
#define SYS_readlink (-7)
#endif
#ifndef SYS_access
#define SYS_access (-8)
#endif
#ifndef SYS_chmod
#define SYS_chmod (-9)
#endif
#ifndef SYS_chown
#define SYS_chown (-10)
#endif
#ifndef SYS_lchown
#define SYS_lchown (-11)
#endif
#ifndef SYS_mkdir
#define SYS_mkdir (-12)
#endif
#ifndef SYS_rmdir
#define SYS_rmdir (-13)
#endif
#ifndef SYS_unlink
#define SYS_unlink (-14)
#endif
#ifndef SYS_rename
#define SYS_rename (-15)
#endif
#ifndef SYS_link
#define SYS_link (-16)
#endif
#ifndef SYS_symlink
#define SYS_symlink (-17)
#endif
#ifndef SYS_pause
#define SYS_pause (-18)
#endif
#ifndef SYS_epoll_create
#define SYS_epoll_create (-19)
#endif
#ifndef SYS_epoll_wait
#define SYS_epoll_wait (-20)
#endif
#ifndef SYS_poll
#define SYS_poll (-21)
#endif
#ifndef SYS_select
#define SYS_select (-22)
#endif

/* For Inix's own functions (lib/libc/inix/libc.h): errno from a result. */
long __seterr(long r)
{
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return r;
}

long __syscall_dispatch(long n, long a, long b, long c, long d, long e, long f);

/*
 * A write to a pipe or socket whose reader is gone: SIGPIPE to the
 * thread that wrote, as Linux sends it.  Returns -EPIPE, for the write
 * to fail with if the signal is caught or ignored.
 */
long lx_epipe(void)
{
	lx_tkill(__pthread_self()->tid, SIGPIPE);
	return -EPIPE;
}

/*
 * Inside a system call that is a cancellation point (see
 * musl/thread/pthread_cancel.c): this thread's cp_key, as
 * thread-specific data, not thread-local (__thread), which libc may
 * not have: libc.so, the dynamic linker as well, gives itself none.
 * (Without a key, which only a program that has used them all is
 * without, a blocked call is not cancelled until it returns.)
 */
static pthread_key_t cp_key;
static pthread_once_t cp_once = PTHREAD_ONCE_INIT;
static volatile int cp_ready;

static void cp_init(void)
{
	cp_ready = pthread_key_create(&cp_key, NULL) == 0;
}

hidden int __inix_in_cp(void)
{
	return cp_ready && pthread_getspecific(cp_key);
}

hidden long __syscall_dispatch_cp(long n, long a, long b, long c, long d, long e, long f)
{
	pthread_once(&cp_once, cp_init);
	if (cp_ready)
		pthread_setspecific(cp_key, (void *)1);
	long r = __syscall_dispatch(n, a, b, c, d, e, f);
	if (cp_ready)
		pthread_setspecific(cp_key, NULL);
	return r;
}

long __syscall_dispatch(long n, long a, long b, long c, long d, long e, long f)
{
	switch (n) {
	/* Descriptors and files (fd.c, io.c). */
	case SYS_close:         return lx_close(a);
	case SYS_dup:           return lx_dup(a);
	case SYS_dup2:          return lx_dup2(a, b);
	case SYS_dup3:          return lx_dup3(a, b, c);
	case SYS_fcntl:         return lx_fcntl(a, b, c);
	case SYS_read:          return lx_read(a, P(b), c);
	case SYS_write:         return lx_write(a, P(b), c);
	case SYS_pread64:       return lx_pread64(a, P(b), c, d);
	case SYS_pwrite64:      return lx_pwrite64(a, P(b), c, d);
	case SYS_readv:         return lx_readv(a, P(b), c);
	case SYS_writev:        return lx_writev(a, P(b), c);
	case SYS_preadv:        return lx_preadv(a, P(b), c, d);
	case SYS_pwritev:       return lx_pwritev(a, P(b), c, d);
	case SYS_lseek:         return lx_lseek(a, b, c);
	case SYS_fstat:         return lx_fstat(a, P(b));
	case SYS_ftruncate:     return lx_ftruncate(a, b);
	case SYS_fallocate:     return lx_fallocate(a, b, c, d);
	case SYS_fsync:
	case SYS_fdatasync:
	case SYS_syncfs:        return lx_fsync(a);
	case SYS_getdents64:    return lx_getdents64(a, P(b), c);
	case SYS_ioctl:         return lx_ioctl(a, b, c);
	case SYS_pipe:          return lx_pipe2(P(a), 0);
	case SYS_pipe2:         return lx_pipe2(P(a), b);
	case SYS_flock:         return lx_flock(a, b);
	case SYS_fadvise64:     return 0;

	/* Paths (path.c). */
	case SYS_open:          return lx_open(P(a), b, c);
	case SYS_openat:        return lx_openat(a, P(b), c, d);
	case SYS_creat:         return lx_open(P(a), O_CREAT | O_WRONLY | O_TRUNC, b);
	case SYS_stat:          return lx_stat(P(a), P(b));
	case SYS_lstat:         return lx_lstat(P(a), P(b));
	case SYS_newfstatat:    return lx_newfstatat(a, P(b), P(c), d);
	case SYS_readlink:      return lx_readlink(P(a), P(b), c);
	case SYS_readlinkat:    return lx_readlinkat(a, P(b), P(c), d);
	case SYS_access:        return lx_faccessat(AT_FDCWD, P(a), b, 0);
	case SYS_faccessat:     return lx_faccessat(a, P(b), c, 0);
	case SYS_faccessat2:    return lx_faccessat(a, P(b), c, d);
	case SYS_chmod:         return lx_fchmodat(AT_FDCWD, P(a), b);
	case SYS_fchmod:        return lx_fchmod(a, b);
	case SYS_fchmodat:      return lx_fchmodat(a, P(b), c);
	case SYS_chown:         return lx_fchownat(AT_FDCWD, P(a), b, c, 0);
	case SYS_lchown:        return lx_fchownat(AT_FDCWD, P(a), b, c, AT_SYMLINK_NOFOLLOW);
	case SYS_fchown:        return lx_fchown(a, b, c);
	case SYS_fchownat:      return lx_fchownat(a, P(b), c, d, e);
	case SYS_utimensat:     return lx_utimensat(a, P(b), P(c), d);
	case SYS_mkdir:         return lx_mkdirat(AT_FDCWD, P(a), b);
	case SYS_mkdirat:       return lx_mkdirat(a, P(b), c);
	case SYS_rmdir:         return lx_unlinkat(AT_FDCWD, P(a), AT_REMOVEDIR);
	case SYS_unlink:        return lx_unlinkat(AT_FDCWD, P(a), 0);
	case SYS_unlinkat:      return lx_unlinkat(a, P(b), c);
	case SYS_rename:        return lx_renameat2(AT_FDCWD, P(a), AT_FDCWD, P(b), 0);
	case SYS_renameat:      return lx_renameat2(a, P(b), c, P(d), 0);
	case SYS_renameat2:     return lx_renameat2(a, P(b), c, P(d), e);
	case SYS_link:          return lx_linkat(AT_FDCWD, P(a), AT_FDCWD, P(b), 0);
	case SYS_linkat:        return lx_linkat(a, P(b), c, P(d), e);
	case SYS_symlink:       return lx_symlinkat(P(a), AT_FDCWD, P(b));
	case SYS_symlinkat:     return lx_symlinkat(P(a), b, P(c));
	case SYS_umask:         return lx_umask(a);
	case SYS_prctl:         return lx_prctl(a, b);
	case SYS_chdir:         return lx_chdir(P(a));
	case SYS_fchdir:        return lx_fchdir(a);
	case SYS_getcwd:        return lx_getcwd(P(a), b);
	case SYS_statfs:        return lx_statfs(P(a), P(b));
	case SYS_fstatfs:       return lx_fstatfs(a, P(b));
	case SYS_truncate:      return lx_truncate(P(a), b);
	case SYS_sync:          return lx_sync();

	/* Memory (mem.c). */
	case SYS_mmap:          return lx_mmap(P(a), b, c, d, e, f);
	case SYS_munmap:        return lx_munmap(P(a), b);
	case SYS_mprotect:      return lx_mprotect(P(a), b, c);
	case SYS_mremap:        return lx_mremap(P(a), b, c, d, P(e));
	case SYS_brk:           return lx_brk(P(a));
	case SYS_madvise:       return lx_madvise(P(a), b, c);
	case SYS_memfd_create:  return lx_memfd_create(P(a), b);
	case SYS_msync:
	case SYS_mlock:
	case SYS_munlock:
	case SYS_mlockall:
	case SYS_munlockall:    return 0;       /* (memory is never paged out) */

	/* Processes (proc.c). */
	case SYS_getpid:        return lx_getpid();
	case SYS_getppid:       return lx_getppid();
	case SYS_gettid:        return __pthread_self()->tid;
	case SYS_getpgid:       return lx_getpgid(a);
	case SYS_getsid:        return lx_getsid(a);
	case SYS_setpgid:       return lx_setpgid(a, b);
	case SYS_setsid:        return lx_setsid();
	case SYS_execve:        return lx_execve(P(a), P(b), P(c));
#ifdef SYS_fork
	case SYS_fork:          return lx_fork();
#endif
	case SYS_clone:         /* (musl's _Fork, where there is no SYS_fork) */
		return a == SIGCHLD && !b ? lx_fork() : -ENOSYS;
	case SYS_exit:          lx_exit(a);
	case SYS_exit_group:    lx_exit_group(a);
	case SYS_wait4:         return lx_wait4(a, P(b), c, P(d));
	case SYS_waitid:        return lx_waitid(a, b, P(c), d);
	case SYS_pidfd_open:    return lx_pidfd_open(a, b);
	case SYS_getuid:
	case SYS_geteuid:       return lx_getuid();
	case SYS_getgid:
	case SYS_getegid:       return lx_getgid();
	case SYS_getresuid:     return lx_getresid(P(a), P(b), P(c), false);
	case SYS_getresgid:     return lx_getresid(P(a), P(b), P(c), true);
	case SYS_getgroups:     return lx_getgroups(a, P(b));
	case SYS_setuid:        return lx_setresuid(-1, (int)a, -1);
	case SYS_setgid:        return lx_setresgid(-1, (int)a, -1);
	case SYS_setreuid:      return lx_setresuid((int)a, (int)b, -1);
	case SYS_setregid:      return lx_setresgid((int)a, (int)b, -1);
	case SYS_setresuid:     return lx_setresuid((int)a, (int)b, (int)c);
	case SYS_setresgid:     return lx_setresgid((int)a, (int)b, (int)c);
	case SYS_setgroups:     return lx_setgroups(a, P(b));
	case SYS_uname:         return lx_uname(P(a));
	case SYS_sysinfo:       return lx_sysinfo(P(a));
	case SYS_sched_getaffinity: return lx_sched_getaffinity(a, b, P(c));
	case SYS_sched_yield:   return lx_sched_yield();
	case SYS_sched_getscheduler: return lx_sched_getscheduler(a);
	case SYS_sched_getparam: return lx_sched_getparam(a, P(b));
	case SYS_sched_setscheduler: return lx_sched_setscheduler(a, b, P(c));
	case SYS_sched_setparam: return lx_sched_setscheduler(a, SCHED_OTHER, P(b));
	case SYS_sched_get_priority_max: return lx_sched_get_priority(a, true);
	case SYS_sched_get_priority_min: return lx_sched_get_priority(a, false);
	case SYS_prlimit64:     return lx_prlimit64(a, b, P(c), P(d));
	case SYS_getrlimit:     return lx_prlimit64(0, a, NULL, P(b));
	case SYS_setrlimit:     return lx_prlimit64(0, a, P(b), NULL);
	case SYS_getrusage:     return lx_getrusage(a, P(b));
	case SYS_times:         return lx_times(P(a));
	case SYS_getrandom:     return lx_getrandom(P(a), b, c);
	case SYS_set_robust_list: return 0;     /* (robust mutexes are not recovered) */

	/* Signals, futexes, clocks (signal.c). */
	case SYS_rt_sigaction:  return lx_rt_sigaction(a, P(b), P(c), d);
	case SYS_rt_sigprocmask: return lx_rt_sigprocmask(a, P(b), P(c), d);
	case SYS_rt_sigpending: return lx_rt_sigpending(P(a), b);
	case SYS_rt_sigsuspend: return lx_rt_sigsuspend(P(a), b);
	case SYS_rt_sigtimedwait: return lx_rt_sigtimedwait(P(a), P(b), P(c), d);
	case SYS_sigaltstack:   return lx_sigaltstack(P(a), P(b));
	case SYS_pause: {
		sigset_t mask;
		lx_rt_sigprocmask(SIG_BLOCK, NULL, &mask, _NSIG / 8);
		return lx_rt_sigsuspend(&mask, _NSIG / 8);
	}
	case SYS_getitimer:     return lx_getitimer(a, P(b));
	case SYS_setitimer:     return lx_setitimer(a, P(b), P(c));
	case SYS_timer_create:  return lx_timer_create(a, P(b), P(c));
	case SYS_timer_settime: return lx_timer_settime(a, b, P(c), P(d));
	case SYS_timer_gettime: return lx_timer_gettime(a, P(b));
	case SYS_timer_getoverrun: return lx_timer_getoverrun(a);
	case SYS_timer_delete:  return lx_timer_delete(a);
	case SYS_kill:          return lx_kill(a, b);
	case SYS_tkill:         return lx_tkill(a, b);
	case SYS_tgkill:        return lx_tgkill(a, b, c);
	case SYS_futex:         return lx_futex(P(a), b, c, d, P(e), f);
	case SYS_set_tid_address: return lx_set_tid_address(P(a));
	case SYS_clock_gettime: return lx_clock_gettime(a, P(b));
	case SYS_clock_getres:  return lx_clock_getres(a, P(b));
	case SYS_clock_settime: return lx_clock_settime(a, P(b));
	case SYS_clock_adjtime: return lx_clock_adjtime(a, P(b));
#ifdef SYS_adjtimex
	case SYS_adjtimex:      return lx_clock_adjtime(CLOCK_REALTIME, P(a));
#endif
	case SYS_clock_nanosleep: return lx_clock_nanosleep(a, b, P(c), P(d));
	case SYS_nanosleep:     return lx_nanosleep(P(a), P(b));

	/* Waiting for files (epoll.c). */
	case SYS_epoll_create:  return lx_epoll_create(a);
	case SYS_epoll_create1: return lx_epoll_create1(a);
	case SYS_epoll_ctl:     return lx_epoll_ctl(a, b, c, P(d));
	case SYS_epoll_wait:    return lx_epoll_wait(a, P(b), c, d);
	case SYS_epoll_pwait:   return lx_epoll_pwait(a, P(b), c, d, P(e), f);
	case SYS_poll:          return lx_poll(P(a), b, c);
	case SYS_ppoll:         return lx_ppoll(P(a), b, P(c), P(d), e);
	case SYS_select:        return lx_select(a, P(b), P(c), P(d), P(e));
	case SYS_pselect6:      return lx_pselect6(a, P(b), P(c), P(d), P(e), P(f));

	/* Descriptors no server serves (fdobj.c). */
#ifdef SYS_eventfd
	case SYS_eventfd:       return lx_eventfd(a);
#endif
	case SYS_eventfd2:      return lx_eventfd2(a, b);
	case SYS_timerfd_create: return lx_timerfd_create(a, b);
#ifdef SYS_inotify_init
	case SYS_inotify_init:  return lx_inotify_init();
#endif
	case SYS_inotify_init1: return lx_inotify_init1(a);
	case SYS_inotify_add_watch: return lx_inotify_add_watch(a, P(b), c);
	case SYS_inotify_rm_watch: return lx_inotify_rm_watch(a, b);
	case SYS_timerfd_settime: return lx_timerfd_settime(a, b, P(c), P(d));
	case SYS_timerfd_gettime: return lx_timerfd_gettime(a, P(b));
#ifdef SYS_signalfd
	case SYS_signalfd:      return lx_signalfd(a, P(b), c);
#endif
	case SYS_signalfd4:     return lx_signalfd4(a, P(b), c, d);

	/* Sockets (socket.c). */
	case SYS_socket:        return lx_socket(a, b, c);
	case SYS_socketpair:    return lx_socketpair(a, b, c, P(d));
	case SYS_bind:          return lx_bind(a, P(b), c);
	case SYS_connect:       return lx_connect(a, P(b), c);
	case SYS_listen:        return lx_listen(a, b);
	case SYS_accept:        return lx_accept(a, P(b), P(c));
	case SYS_accept4:       return lx_accept4(a, P(b), P(c), d);
	case SYS_sendto:        return lx_sendto(a, P(b), c, d, P(e), f);
	case SYS_recvfrom:      return lx_recvfrom(a, P(b), c, d, P(e), P(f));
	case SYS_sendmsg:       return lx_sendmsg(a, P(b), c);
	case SYS_recvmsg:       return lx_recvmsg(a, P(b), c);
	case SYS_shutdown:      return lx_shutdown(a, b);
	case SYS_getsockname:   return lx_getsockname(a, P(b), P(c));
	case SYS_getpeername:   return lx_getpeername(a, P(b), P(c));
	case SYS_setsockopt:    return lx_setsockopt(a, b, c, P(d), e);
	case SYS_getsockopt:    return lx_getsockopt(a, b, c, P(d), P(e));

	/*
	 * Extended attributes: no file system keeps any, so each call says
	 * so as a Linux file system without them does (EOPNOTSUPP), which
	 * programs copying a file's attributes (cp -a, shutil) pass over,
	 * where ENOSYS is an error to them.
	 */
	case SYS_setxattr:
	case SYS_lsetxattr:
	case SYS_fsetxattr:
	case SYS_getxattr:
	case SYS_lgetxattr:
	case SYS_fgetxattr:
	case SYS_listxattr:
	case SYS_llistxattr:
	case SYS_flistxattr:
	case SYS_removexattr:
	case SYS_lremovexattr:
	case SYS_fremovexattr:
		return -EOPNOTSUPP;

	default:
		return -ENOSYS;
	}
}
