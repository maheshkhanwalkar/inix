/*
 * The system calls of Linux that Inix's system interface makes (see
 * dispatch.c), one function each, named lx_<Linux's name>.  Each takes
 * Linux's arguments and returns what Linux would: a result, or a
 * negative errno.  None touches errno.
 *
 * This header uses only the C library's own headers, so dispatch.c can
 * include it without Inix's (whose SYS_* names are not Linux's).
 */
#ifndef _LIBC_SYSCALL_LX_H_
#define _LIBC_SYSCALL_LX_H_

#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>

struct epoll_event;
struct sched_param;
struct flock;
struct itimerval;
struct itimerspec;
struct iovec;
struct rlimit;
struct rusage;
struct stat;
struct statfs;
struct sysinfo;
struct timeval;
struct tms;
struct utsname;

/* fd.c */
long lx_close(int fd);
long lx_dup(int fd);
long lx_dup2(int fd, int newfd);
long lx_dup3(int fd, int newfd, int flags);
long lx_fcntl(int fd, int cmd, long arg);

/* io.c */
long lx_read(int fd, void *buf, size_t n);
long lx_write(int fd, const void *buf, size_t n);
long lx_pread64(int fd, void *buf, size_t n, off_t off);
long lx_pwrite64(int fd, const void *buf, size_t n, off_t off);
long lx_readv(int fd, const struct iovec *iov, int cnt);
long lx_writev(int fd, const struct iovec *iov, int cnt);
long lx_preadv(int fd, const struct iovec *iov, int cnt, off_t off);
long lx_pwritev(int fd, const struct iovec *iov, int cnt, off_t off);
long lx_lseek(int fd, off_t off, int whence);
long lx_fstat(int fd, struct stat *st);
long lx_ftruncate(int fd, off_t len);
long lx_fallocate(int fd, int mode, off_t off, off_t len);
long lx_fsync(int fd);
long lx_getdents64(int fd, void *buf, size_t n);
long lx_ioctl(int fd, unsigned long req, long arg);
long lx_pipe2(int fds[2], int flags);
long lx_fcntl_lock(int fd, int cmd, struct flock *fl);
long lx_flock(int fd, int how);

/* path.c */
long lx_open(const char *path, int flags, mode_t mode);
long lx_openat(int dirfd, const char *path, int flags, mode_t mode);
long lx_stat(const char *path, struct stat *st);
long lx_lstat(const char *path, struct stat *st);
long lx_newfstatat(int dirfd, const char *path, struct stat *st, int flags);
long lx_readlink(const char *path, char *buf, size_t n);
long lx_readlinkat(int dirfd, const char *path, char *buf, size_t n);
long lx_faccessat(int dirfd, const char *path, int mode, int flags);
long lx_fchmod(int fd, mode_t mode);
long lx_fchmodat(int dirfd, const char *path, mode_t mode);
long lx_fchown(int fd, uid_t uid, gid_t gid);
long lx_fchownat(int dirfd, const char *path, uid_t uid, gid_t gid, int flags);
long lx_utimensat(int dirfd, const char *path, const struct timespec times[2], int flags);
long lx_mkdirat(int dirfd, const char *path, mode_t mode);
long lx_unlinkat(int dirfd, const char *path, int flags);
long lx_renameat2(int olddir, const char *old, int newdir, const char *new, unsigned flags);
long lx_linkat(int olddir, const char *old, int newdir, const char *new, int flags);
long lx_symlinkat(const char *target, int dirfd, const char *path);
long lx_umask(mode_t mask);
long lx_chdir(const char *path);
long lx_fchdir(int fd);
long lx_getcwd(char *buf, size_t size);
long lx_statfs(const char *path, struct statfs *sf);
long lx_sync(void);
long lx_fstatfs(int fd, struct statfs *sf);
long lx_truncate(const char *path, off_t len);

/* mem.c */
long lx_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off);
long lx_munmap(void *addr, size_t len);
long lx_mprotect(void *addr, size_t len, int prot);
long lx_mremap(void *old, size_t oldlen, size_t newlen, int flags, void *new);
long lx_brk(void *end);
long lx_madvise(void *addr, size_t len, int advice);
long lx_memfd_create(const char *name, unsigned flags);

/* proc.c */
long lx_wait4(int pid, int *status, int options, struct rusage *ru);
long lx_waitid(idtype_t type, id_t id, siginfo_t *info, int options);
long lx_pidfd_open(int pid, unsigned flags);
long lx_getppid(void);
long lx_getpgid(int pid);
long lx_getsid(int pid);
_Noreturn long lx_exit_group(int status);
long lx_getuid(void);
long lx_getgid(void);
long lx_getresid(unsigned *r, unsigned *e, unsigned *s, bool group);
long lx_getgroups(int n, gid_t *list);
long lx_setresuid(long r, long e, long s);
long lx_setresgid(long r, long e, long s);
long lx_setgroups(long n, const gid_t *list);
long lx_uname(struct utsname *u);
long lx_sysinfo(struct sysinfo *info);
long lx_sched_getaffinity(int pid, size_t size, unsigned long *mask);
long lx_sched_getscheduler(int tid);
long lx_sched_getparam(int tid, struct sched_param *param);
long lx_sched_setscheduler(int tid, int policy, const struct sched_param *param);
long lx_sched_get_priority(int policy, bool max);
long lx_prlimit64(int pid, int resource, const struct rlimit *new, struct rlimit *old);
long lx_getrusage(int who, struct rusage *ru);
long lx_times(struct tms *t);
long lx_getrandom(void *buf, size_t n, unsigned flags);
long lx_getpid(void);
long lx_setpgid(int pid, int pgid);
long lx_setsid(void);
long lx_prctl(int option, unsigned long arg);
_Noreturn long lx_exit(int status);     /* the thread */

/* signal.c */
long lx_rt_sigaction(int sig, const void *act, void *old, size_t size);
long lx_rt_sigprocmask(int how, const void *set, void *old, size_t size);
long lx_rt_sigpending(void *set, size_t size);
long lx_rt_sigsuspend(const void *mask, size_t size);
long lx_rt_sigtimedwait(const void *set, siginfo_t *info, const struct timespec *timeout,
			size_t size);
long lx_sigaltstack(const stack_t *ss, stack_t *old);
long lx_getitimer(int which, struct itimerval *value);
long lx_setitimer(int which, const struct itimerval *value, struct itimerval *old);
long lx_timer_create(int clock, const void *ksigevent, int *id);
long lx_timer_settime(int id, int flags, const struct itimerspec *value, struct itimerspec *old);
long lx_timer_gettime(int id, struct itimerspec *value);
long lx_timer_getoverrun(int id);
long lx_timer_delete(int id);
long lx_kill(int pid, int sig);
long lx_tkill(int tid, int sig);
long lx_epipe(void);           /* dispatch.c */
long lx_tgkill(int pid, int tid, int sig);
long lx_futex(volatile uint32_t *addr, int op, uint32_t val, long timeout_or_n,
	      volatile uint32_t *addr2, uint32_t val3);
long lx_set_tid_address(volatile uint32_t *addr);
long lx_clock_gettime(clockid_t clock, struct timespec *ts);
long lx_clock_getres(clockid_t clock, struct timespec *ts);
long lx_clock_settime(clockid_t clock, const struct timespec *ts);
struct timex;
long lx_clock_adjtime(clockid_t clock, struct timex *tx);
long lx_clock_nanosleep(clockid_t clock, int flags, const struct timespec *req,
			struct timespec *rem);
long lx_nanosleep(const struct timespec *req, struct timespec *rem);
long lx_sched_yield(void);

/* fdobj.c */
long lx_eventfd(unsigned value);
long lx_eventfd2(unsigned value, int flags);
long lx_timerfd_create(int clock, int flags);
long lx_timerfd_settime(int fd, int flags, const struct itimerspec *value,
			struct itimerspec *old);
long lx_timerfd_gettime(int fd, struct itimerspec *value);
long lx_signalfd(int fd, const sigset_t *mask, size_t size);
long lx_signalfd4(int fd, const sigset_t *mask, size_t size, int flags);

/* notify.c */
long lx_inotify_init(void);
long lx_inotify_init1(int flags);
long lx_inotify_add_watch(int fd, const char *path, unsigned mask);
long lx_inotify_rm_watch(int fd, int wd);

/* epoll.c */
long lx_epoll_create(int size);
long lx_epoll_create1(int flags);
long lx_epoll_ctl(int epfd, int op, int fd, struct epoll_event *event);
long lx_epoll_wait(int epfd, struct epoll_event *events, int max, int timeout);
long lx_epoll_pwait(int epfd, struct epoll_event *events, int max, int timeout,
		    const sigset_t *mask, size_t masksize);
long lx_poll(struct pollfd *fds, nfds_t n, int timeout);
long lx_ppoll(struct pollfd *fds, nfds_t n, const struct timespec *ts, const sigset_t *mask,
	      size_t masksize);
long lx_select(int n, fd_set *rd, fd_set *wr, fd_set *ex, struct timeval *tv);
long lx_pselect6(int n, fd_set *rd, fd_set *wr, fd_set *ex, const struct timespec *ts,
		 const void *data);

/* socket.c */
long lx_socket(int domain, int type, int protocol);
long lx_socketpair(int domain, int type, int protocol, int fds[2]);
long lx_bind(int fd, const struct sockaddr *addr, socklen_t len);
long lx_connect(int fd, const struct sockaddr *addr, socklen_t len);
long lx_listen(int fd, int backlog);
long lx_accept(int fd, struct sockaddr *addr, socklen_t *len);
long lx_accept4(int fd, struct sockaddr *addr, socklen_t *len, int flags);
long lx_sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to,
	       socklen_t tolen);
long lx_recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from,
		 socklen_t *fromlen);
long lx_sendmsg(int fd, const struct msghdr *msg, int flags);
long lx_recvmsg(int fd, struct msghdr *msg, int flags);
long lx_shutdown(int fd, int how);
long lx_getsockname(int fd, struct sockaddr *addr, socklen_t *len);
long lx_getpeername(int fd, struct sockaddr *addr, socklen_t *len);
long lx_setsockopt(int fd, int level, int opt, const void *val, socklen_t len);
long lx_getsockopt(int fd, int level, int opt, void *val, socklen_t *len);

/* proc.c: a child posix_spawn started, kept by its handle until waited for */
void child_add(int pid, int handle);
bool child_atfork(int who);
void child_add_forked(int pid, int handle);

/* fd.c, fork.c: fork, and keeping libc's own state right across it */
void fd_atfork(int who);
long lx_fork(void);

/* spawn.c: the kernel's exec */
long lx_execve(const char *path, char *const argv[], char *const envp[]);

/* vfork.c: a vfork child, which runs on its parent's memory until it execs or exits */
bool vfork_child(void);
void vfork_hold(void *p);
void vfork_hold_map(void *p, size_t maplen);
void vfork_unhold(void *p);

#endif
