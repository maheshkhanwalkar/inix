/*
 * Processes: ids, exit, waiting for children, signals sent, credentials,
 * limits and the like.
 *
 * Inix waits for a process through a handle to it; children started by
 * posix_spawn are kept with theirs until waitpid has reported their
 * exit, so that the kernel keeps them until then.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/sysinfo.h>
#include <sys/times.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <inix/sys.h>
#include "fd.h"
#include "lock.h"
#include "lx.h"

/* ------------------------------------------------------- children */

struct child {
	int pid;
	int handle;
	struct child *next;
};

static struct child *children;
static volatile int children_lock[1];
static struct child *spare;             /* for fork's child: made before it */

void child_add(int pid, int handle)
{
	struct child *c = malloc(sizeof(*c));
	if (!c) {
		sys_handle_close(handle);       /* (waitpid still reports it, while it lasts) */
		return;
	}
	*c = (struct child){ pid, handle, NULL };
	LOCK(children_lock);
	c->next = children;
	children = c;
	UNLOCK(children_lock);
}

/*
 * fork (fork.c): an entry for its child is made beforehand (-1), as it
 * cannot be once malloc's lock is taken; false if there is no memory.
 * The child (1) is not its parent's children's parent: it lets go of
 * them.
 */
bool child_atfork(int who)
{
	if (who < 0) {
		if (!spare)
			spare = malloc(sizeof(*spare));
		return spare != NULL;
	}
	if (who > 0) {
		children_lock[0] = 0;
		for (struct child *c = children, *next; c; c = next) {
			next = c->next;
			sys_handle_close(c->handle);
			free(c);
		}
		children = NULL;
	}
	return true;
}

/* fork's child, pid, and our handle to it: in the entry made before. */
void child_add_forked(int pid, int handle)
{
	struct child *c = spare;
	spare = NULL;
	*c = (struct child){ pid, handle, NULL };
	LOCK(children_lock);
	c->next = children;
	children = c;
	UNLOCK(children_lock);
}

/* An exit was reported: its handle is not needed any more. */
static void child_gone(int pid)
{
	struct child **p, *c = NULL;

	LOCK(children_lock);
	for (p = &children; *p; p = &(*p)->next) {
		if ((*p)->pid == pid) {
			c = *p;
			*p = c->next;
			break;
		}
	}
	UNLOCK(children_lock);
	if (c) {
		sys_handle_close(c->handle);
		free(c);
	}
}

long lx_wait4(int pid, int *status, int options, struct rusage *ru)
{
	int st = 0;

	if (options & ~(WNOHANG | WUNTRACED | WCONTINUED))
		return -EINVAL;
	long r = sys_waitpid(pid, options, &st);
	if (r > 0 && (WIFEXITED(st) || WIFSIGNALED(st)))
		child_gone(r);
	if (r > 0 && status)
		*status = st;
	if (ru)
		memset(ru, 0, sizeof(*ru));
	return r;
}

/*
 * P_PIDFD waits for a pidfd's process as P_PID would for its pid; with
 * the pidfd non-blocking, not at all (EAGAIN if it has not exited), as
 * Linux's.
 */
long lx_waitid(idtype_t type, id_t id, siginfo_t *info, int options)
{
	int st, pid = type == P_PID ? (int)id : type == P_PGID ? -(int)id : -1;
	bool again = false;

	if (type == P_PIDFD) {
		struct ofile *of = fd_get((int)id);
		if (!of)
			return -EBADF;
		pid = of->type == OF_PROC ? of->pid : 0;
		again = (of_flags(of) & O_NONBLOCK) && !(options & WNOHANG);
		of_put(of);
		if (!pid)
			return -EINVAL;
	} else if (type != P_PID && type != P_PGID && type != P_ALL) {
		return -EINVAL;
	}
	if (!(options & (WEXITED | WSTOPPED | WCONTINUED)) ||
	    (options & ~(WEXITED | WSTOPPED | WCONTINUED | WNOHANG)))
		return -EINVAL;     /* (WNOWAIT is not kept to) */
	long r = lx_wait4(pid, &st, (options & WNOHANG) | (again ? WNOHANG : 0) |
			  (options & WSTOPPED ? WUNTRACED : 0) | (options & WCONTINUED), NULL);
	if (r < 0)
		return r;
	if (r == 0 && again)
		return -EAGAIN;
	if (info) {
		memset(info, 0, sizeof(*info));
		if (r > 0) {
			info->si_signo = SIGCHLD;
			info->si_pid = r;
			info->si_code = WIFEXITED(st) ? CLD_EXITED : WIFSIGNALED(st) ? CLD_KILLED :
					WIFSTOPPED(st) ? CLD_STOPPED : CLD_CONTINUED;
			info->si_status = WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ?
					  WTERMSIG(st) : WIFSTOPPED(st) ? WSTOPSIG(st) : SIGCONT;
		}
	}
	return 0;
}

/*
 * pidfd_open: a process descriptor (proc_fd's), with its own handle, for
 * a child of ours, where Linux's is for any process.  Inix gives a
 * process's handle to its parent, so another's is ESRCH, as is a child
 * already waited for.  It is always close-on-exec, as Linux's is.
 */
long lx_pidfd_open(int pid, unsigned flags)
{
	long h = -ESRCH;

	if (flags & ~O_NONBLOCK)        /* (PIDFD_NONBLOCK) */
		return -EINVAL;
	LOCK(children_lock);
	for (struct child *c = children; c; c = c->next) {
		if (c->pid == pid) {
			h = sys_handle_dup(c->handle, 0);
			break;
		}
	}
	UNLOCK(children_lock);
	if (h < 0)
		return h;
	struct ofile *of = of_new(OF_PROC, h, O_RDONLY | (flags & O_NONBLOCK));
	if (!of) {
		sys_handle_close(h);
		return -ENOMEM;
	}
	of->pid = pid;
	return fd_install(of, 0, true);
}

/* A process descriptor (proc_fd): reading waits for its exit, and gives the status. */
long proc_read(struct ofile *of, void *buf, size_t n)
{
	if (n < sizeof(int))
		return -EINVAL;
	long st = sys_wait(of->handle, 0);      /* (a signal: EINTR) */
	if (st < 0)
		return st;
	*(int *)buf = st;
	return sizeof(int);
}

/* ------------------------------------------------------ ids, exit */

long lx_getppid(void)
{
	struct proc_info pi;
	long pid = sys_getpid();
	return sys_proc_info(pid - 1, &pi) == pid ? pi.ppid : 0;
}

long lx_getpid(void)
{
	return sys_getpid();
}

long lx_getpgid(int pid)
{
	return sys_getpgid(pid);
}

long lx_setpgid(int pid, int pgid)
{
	return sys_setpgid(pid, pgid);
}

/*
 * Threads' names, the kernel's (thread_name), by tid: for musl's
 * pthread_setname_np and pthread_getname_np, which on Linux write and
 * read /proc/self/task/<tid>/comm.  0 or an errno, as they return.
 */
int __inix_thread_name(int tid, char *name, bool set)
{
	return -sys_thread_name(tid, name, set);
}

/*
 * prctl: this thread's name (PR_SET_NAME cuts it to 15 characters, as
 * Linux does), and what is so here already.  Nothing can trace a
 * process or dump its core (it is never "dumpable"), and no program
 * gains privileges by exec (there are no set-user-id programs).  The
 * rest: EINVAL.
 */
long lx_prctl(int option, unsigned long arg)
{
	char name[16];

	switch (option) {
	case PR_SET_NAME:
		strlcpy(name, (const char *)arg, sizeof(name));
		return sys_thread_name(0, name, true);
	case PR_GET_NAME:
		return sys_thread_name(0, (char *)arg, false);
	case PR_SET_DUMPABLE:
		return arg <= 1 ? 0 : -EINVAL;
	case PR_GET_DUMPABLE:
		return 0;
	case PR_SET_NO_NEW_PRIVS:
		return arg == 1 ? 0 : -EINVAL;
	case PR_GET_NO_NEW_PRIVS:
		return 1;
	default:
		return -EINVAL;
	}
}

long lx_setsid(void)
{
	return sys_setsid();
}

long lx_getsid(int pid)
{
	return sys_getsid(pid);
}

/* musl ends a thread so, once its stack is not needed (see __unmapself.S). */
long lx_exit(int status)
{
	sys_thread_exit();
}

/*
 * The process ends (exit and _exit both).  As the kernel would on Unix,
 * we close the descriptors, so that the servers know the files are no
 * longer ours: a pipe's reader sees the end, say.  (A vfork child's are
 * its own table's: vfork.c.)
 */
long lx_exit_group(int status)
{
	fd_close_all();
	sys_exit(status & 0xff);
}

/* ------------------------------------------------------ credentials */

/* Real, effective and saved ids are the same: there is no set-user-id. */
long lx_getuid(void)
{
	struct cred cr;
	sys_getcred(&cr);
	return cr.uid;
}

long lx_getgid(void)
{
	struct cred cr;
	sys_getcred(&cr);
	return cr.gid;
}

long lx_getresid(unsigned *r, unsigned *e, unsigned *s, bool group)
{
	struct cred cr;
	sys_getcred(&cr);
	*r = *e = *s = group ? cr.gid : cr.uid;
	return 0;
}

long lx_getgroups(int n, gid_t *list)
{
	struct cred cr;
	sys_getcred(&cr);
	if (n == 0)
		return cr.ngroups;
	if ((unsigned)n < cr.ngroups)
		return -EINVAL;
	for (unsigned i = 0; i < cr.ngroups; i++)
		list[i] = cr.groups[i];
	return cr.ngroups;
}

/* Changing ids: root may; others may only "change" to what they are. */
static long set_ids(long uid, long gid, long ngroups, const gid_t *groups)
{
	struct cred cr;
	sys_getcred(&cr);
	struct cred new = cr;
	if (uid != -1)
		new.uid = uid;
	if (gid != -1)
		new.gid = gid;
	if (ngroups >= 0) {
		if (ngroups > CRED_NGROUPS)
			return -EINVAL;
		new.ngroups = ngroups;
		for (long i = 0; i < ngroups; i++)
			new.groups[i] = groups[i];
	}
	if (!memcmp(&new, &cr, sizeof(cr)))
		return 0;
	return cr.uid == 0 ? sys_setcred(&new) : -EPERM;
}

long lx_setresuid(long r, long e, long s)
{
	if ((r != -1 && e != -1 && r != e) || (s != -1 && e != -1 && s != e))
		return -EINVAL;     /* (they are one id here) */
	return set_ids(e != -1 ? e : r != -1 ? r : s, -1, -1, NULL);
}

long lx_setresgid(long r, long e, long s)
{
	if ((r != -1 && e != -1 && r != e) || (s != -1 && e != -1 && s != e))
		return -EINVAL;
	return set_ids(-1, e != -1 ? e : r != -1 ? r : s, -1, NULL);
}

long lx_setgroups(long n, const gid_t *list)
{
	return n < 0 ? -EINVAL : set_ids(-1, -1, n, list);
}

/* ------------------------------------------------------ the system */

/* The host's name: /etc/hostname's first line (hostname(1)), or "inix". */
static void host_name(char *out, size_t size)
{
	strlcpy(out, "inix", size);
	long fd = lx_open("/etc/hostname", O_RDONLY, 0);
	if (fd < 0)
		return;
	char buf[65];
	long n = lx_read(fd, buf, sizeof(buf) - 1);
	lx_close(fd);
	if (n <= 0)
		return;
	buf[n] = '\0';
	buf[strcspn(buf, "\n")] = '\0';
	if (buf[0])
		strlcpy(out, buf, size);
}

long lx_uname(struct utsname *u)
{
	struct sys_sysinfo si;
	sys_sysinfo(&si);
	memset(u, 0, sizeof(*u));
	strcpy(u->sysname, si.sysname);
	host_name(u->nodename, sizeof(u->nodename));
	strcpy(u->release, si.release);
	strcpy(u->version, si.release);
	strcpy(u->machine, si.machine);
	return 0;
}

long lx_sysinfo(struct sysinfo *info)
{
	struct sys_sysinfo si;
	sys_sysinfo(&si);
	*info = (struct sysinfo){ .uptime = si.uptime_ns / 1000000000, .totalram = si.mem_total,
				  .freeram = si.mem_free,
				  .bufferram = (uint64_t)si.mem_cached_kib << 10, .procs = si.nprocs, .mem_unit = 1 };
	return 0;
}

/* Every CPU, for sysconf(_SC_NPROCESSORS_ONLN). */
long lx_sched_getaffinity(int pid, size_t size, unsigned long *mask)
{
	struct sys_sysinfo si;
	sys_sysinfo(&si);
	size_t n = (si.ncpus + 8 * sizeof(long) - 1) / (8 * sizeof(long)) * sizeof(long);
	if (size < n)
		return -EINVAL;
	memset(mask, 0, n);
	for (unsigned i = 0; i < si.ncpus; i++)
		mask[i / (8 * sizeof(long))] |= 1ul << (i % (8 * sizeof(long)));
	return n;
}

/*
 * Scheduling policies: Inix has one, Linux's SCHED_OTHER, at priority 0,
 * for every thread.  What a thread may ask for is what Linux lets a
 * user without RLIMIT_RTPRIO have: the others of its kind (SCHED_BATCH,
 * SCHED_IDLE, all the same here), not real time (EPERM).  The priority
 * ranges are Linux's, for programs that ask them before trying.
 */
long lx_sched_getscheduler(int tid)
{
	return tid < 0 ? -EINVAL : SCHED_OTHER;
}

long lx_sched_getparam(int tid, struct sched_param *param)
{
	if (tid < 0 || !param)
		return -EINVAL;
	param->sched_priority = 0;
	return 0;
}

long lx_sched_setscheduler(int tid, int policy, const struct sched_param *param)
{
	if (tid < 0 || !param)
		return -EINVAL;
	switch (policy & ~SCHED_RESET_ON_FORK) {
	case SCHED_OTHER:
	case SCHED_BATCH:
	case SCHED_IDLE:
		return param->sched_priority == 0 ? 0 : -EINVAL;
	case SCHED_FIFO:
	case SCHED_RR:
		return param->sched_priority >= 1 && param->sched_priority <= 99 ? -EPERM : -EINVAL;
	default:
		return -EINVAL;
	}
}

long lx_sched_get_priority(int policy, bool max)
{
	switch (policy) {
	case SCHED_OTHER:
	case SCHED_BATCH:
	case SCHED_IDLE:
		return 0;
	case SCHED_FIFO:
	case SCHED_RR:
		return max ? 99 : 1;
	default:
		return -EINVAL;
	}
}

/*
 * Our resource limits, which the kernel keeps (<sys/rlimit.h>).  Only
 * our own: there is no setting another process's.  Descriptors are
 * ours to hold to RLIMIT_NOFILE, as many as our table has at most.
 */
long lx_prlimit64(int pid, int resource, const struct rlimit *new, struct rlimit *old)
{
	struct krlimit k, prev;
	if (pid && pid != sys_getpid())
		return -EPERM;
	if (new)
		k = (struct krlimit){ new->rlim_cur, new->rlim_max };
	long r = sys_rlimit(resource, new ? &k : NULL, &prev);
	if (r < 0)
		return r;
	if (old) {
		*old = (struct rlimit){ prev.cur, prev.max };
		if (resource == RLIMIT_NOFILE) {
			old->rlim_cur = prev.cur < FD_MAX ? prev.cur : FD_MAX;
			old->rlim_max = prev.max < FD_MAX ? prev.max : FD_MAX;
		}
	}
	if (new && resource == RLIMIT_NOFILE)
		fd_set_limit(k.cur);
	return 0;
}

/*
 * CPU time: ours, a thread's, or our children's that are gone.  The
 * kernel does not tell user time from system time: it is all user time.
 */
long lx_getrusage(int who, struct rusage *ru)
{
	int which = who == RUSAGE_SELF ? CPUTIME_PROC : who == RUSAGE_THREAD ? CPUTIME_THREAD
		  : who == RUSAGE_CHILDREN ? CPUTIME_CHILDREN : -1;
	if (which < 0)
		return -EINVAL;
	long ns = sys_cputime(which);
	if (ns < 0)
		return ns;
	memset(ru, 0, sizeof(*ru));
	ru->ru_utime = (struct timeval){ .tv_sec = ns / 1000000000, .tv_usec = ns / 1000 % 1000000 };
	return 0;
}

#define CLK_TCK_NS (1000000000 / 100)           /* sysconf(_SC_CLK_TCK) ticks */

long lx_times(struct tms *t)
{
	if (t)
		*t = (struct tms){ .tms_utime = sys_cputime(CPUTIME_PROC) / CLK_TCK_NS,
				   .tms_cutime = sys_cputime(CPUTIME_CHILDREN) / CLK_TCK_NS };
	return sys_clock() / CLK_TCK_NS;
}

/* What getrandom asks of the kernel, 256 bytes at a time. */
long lx_getrandom(void *buf, size_t n, unsigned flags)
{
	size_t done = 0;
	while (done < n) {
		long r = sys_getrandom((char *)buf + done, n - done < 256 ? n - done : 256);
		if (r <= 0)
			return done ? (long)done : r;
		done += r;
	}
	return done;
}
