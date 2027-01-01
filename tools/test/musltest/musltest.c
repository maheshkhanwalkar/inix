/*
 * musltest: the C library (musl over Inix's system interface,
 * lib/libc/syscall) at work: start-up, stdio, memory, files and
 * directories, threads and thread-local storage, signals, processes,
 * pipes and poll, non-blocking files, time, local sockets.  Prints "ok" or "FAIL" for each check.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <stddef.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <poll.h>
#include <pty.h>
#include <pthread.h>
#include <semaphore.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/timex.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <inix/auth.h>
#include <inix/inet.h>

extern char **environ;

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	failures += !ok;
}

/* ------------------------------------------------------- start-up */

static int constructed;

__attribute__((constructor)) static void construct(void)
{
	constructed = 42;
}

static void startup(int argc, char **argv)
{
	check("start: argv[0]", argc >= 1 && argv[0] && strstr(argv[0], "musltest"));
	check("start: constructors ran", constructed == 42);
	check("start: getpid", getpid() > 1);
	check("start: environment", environ != NULL);
	struct utsname u;
	check("uname", uname(&u) == 0 && strcmp(u.sysname, "Inix") == 0);
}

/* ---------------------------------------------- stdio and memory */

static int by_value(const void *a, const void *b)
{
	return *(const int *)a - *(const int *)b;
}

static void library(void)
{
	char buf[64];
	snprintf(buf, sizeof(buf), "%d %s %.3f %x", -12, "str", 3.14159, 255);
	check("snprintf", strcmp(buf, "-12 str 3.142 ff") == 0);
	check("strtod", strtod("2.5e3", NULL) == 2500.0);
	int v[] = { 5, 3, 9, 1 };
	qsort(v, 4, sizeof(v[0]), by_value);
	check("qsort", v[0] == 1 && v[3] == 9);

	char *small = malloc(10), *big = malloc(4 << 20);
	check("malloc", small && big);
	memset(big, 0xab, 4 << 20);
	free(small);
	big = realloc(big, 8 << 20);
	check("realloc keeps the contents", big && (unsigned char)big[(4 << 20) - 1] == 0xab);
	free(big);
	void *m = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check("mmap anonymous", m != MAP_FAILED && ((char *)m)[100] == 0);
	check("munmap", munmap(m, 1 << 16) == 0);
	errno = 0;
	check("strerror", strcmp(strerror(ENOENT), "No such file or directory") == 0);
}

/* -------------------------------------------- memory protection */

static sigjmp_buf fault_jmp;
static volatile void *fault_addr;

static void on_fault(int sig, siginfo_t *si, void *uc)
{
	fault_addr = si->si_addr;
	siglongjmp(fault_jmp, 1);
}

/* Whether touching p (reading, or writing) faults. */
static bool faults(volatile char *p, bool write)
{
	fault_addr = NULL;
	if (sigsetjmp(fault_jmp, 1))
		return fault_addr == p;
	if (write)
		*p = 1;
	else
		(void)*p;
	return false;
}

static void protection(void)
{
	struct sigaction sa = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO };
	sigaction(SIGSEGV, &sa, NULL);

	char *m = mmap(NULL, 4 * 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check("mmap PROT_NONE", m != MAP_FAILED);
	check("PROT_NONE: no access", faults(m, false));
	check("mprotect: writable", mprotect(m + 4096, 4096, PROT_READ | PROT_WRITE) == 0 &&
	      !faults(m + 4096, true) && m[4096] == 1);
	check("mprotect: the pages around unchanged", faults(m, false) && faults(m + 8192, false));
	check("mprotect: read-only", mprotect(m + 4096, 4096, PROT_READ) == 0 &&
	      faults(m + 4096, true) && !faults(m + 4096, false) && m[4096] == 1);
	check("mprotect: a hole is ENOMEM", mprotect(m + 4 * 4096, 4096, PROT_READ) < 0 &&
	      errno == ENOMEM);
	check("munmap: part of a mapping", munmap(m + 4096, 4096) == 0 &&
	      mprotect(m, 4096, PROT_READ) == 0 && !faults(m, false));
	check("munmap: the rest", munmap(m, 4 * 4096) == 0);
	check("mremap in place: ENOMEM where mapped, EFAULT where not",
	      (m = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)) != MAP_FAILED &&
	      mremap(m, 4096, 8192, 0) == MAP_FAILED && errno == ENOMEM && munmap(m, 4096) == 0 &&
	      mremap(m, 4096, 8192, 0) == MAP_FAILED && errno == EFAULT);

	sa.sa_handler = SIG_DFL;
	sa.sa_flags = 0;
	sigaction(SIGSEGV, &sa, NULL);
}

static void *stack_bottom(void *arg)
{
	pthread_attr_t a;
	void *base;
	size_t size;
	pthread_getattr_np(pthread_self(), &a);
	pthread_attr_getstack(&a, &base, &size);
	*(char **)arg = base;
	return NULL;
}

/*
 * A thread's stack has a guard page below it.  And the main thread's
 * is found (by mremap, a page at a time), holding what it has on it.
 */
static void guard(void)
{
	char *base = NULL, here;
	pthread_t t;

	stack_bottom(&base);
	pthread_attr_t a;
	void *b;
	size_t size = 0;
	pthread_getattr_np(pthread_self(), &a);
	pthread_attr_getstack(&a, &b, &size);
	check("the main thread's stack", base == b && size >= 64 * 1024 &&
	      base < &here && &here < base + size);

	struct sigaction sa = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO };

	pthread_create(&t, NULL, stack_bottom, &base);
	pthread_join(t, NULL);
	/* (Its memory is cached for the next thread, so still mapped.) */
	sigaction(SIGSEGV, &sa, NULL);
	check("threads: a guard page below the stack", base && faults(base - 1, false));
	sa.sa_handler = SIG_DFL;
	sa.sa_flags = 0;
	sigaction(SIGSEGV, &sa, NULL);
}

/* ---------------------------------------------- files and directories */

static void files(void)
{
	const char *dir = "/tmp/musltest.d", *file = "/tmp/musltest.d/f";
	struct stat st;

	rmdir(dir);
	check("mkdir", mkdir(dir, 0755) == 0);
	FILE *f = fopen(file, "w");
	check("fopen to write", f != NULL);
	if (!f)
		return;
	fprintf(f, "hello %d\n", 7);
	check("fclose", fclose(f) == 0);
	check("stat: size", stat(file, &st) == 0 && st.st_size == 8 && S_ISREG(st.st_mode));

	char line[32] = "";
	f = fopen(file, "r");
	check("fgets reads it back", f && fgets(line, sizeof(line), f) && !strcmp(line, "hello 7\n"));
	if (f)
		fclose(f);

	int fd = open(file, O_RDWR | O_APPEND);
	check("write appends", fd >= 0 && write(fd, "x", 1) == 1 && lseek(fd, 0, SEEK_END) == 9);
	int fd2 = dup(fd);
	check("dup shares the offset", fd2 >= 0 && lseek(fd2, 0, SEEK_CUR) == 9);
	close(fd2);
	check("fstat", fstat(fd, &st) == 0 && st.st_size == 9);
	struct timespec ts[2] = { { 1000000, 0 }, { 2000000, 0 } };
	check("utimensat", utimensat(AT_FDCWD, file, ts, 0) == 0 && stat(file, &st) == 0 &&
	      st.st_atime == 1000000 && st.st_mtime == 2000000);
	ts[0].tv_nsec = UTIME_OMIT;
	ts[1].tv_nsec = UTIME_NOW;
	check("futimens: now, and unchanged", futimens(fd, ts) == 0 && fstat(fd, &st) == 0 &&
	      st.st_atime == 1000000 && st.st_mtime > time(NULL) - 60);
	/* (No extended attributes, said as a file system without them says.) */
	char names[64];
	errno = 0;
	check("listxattr: EOPNOTSUPP", listxattr(file, names, sizeof(names)) < 0 &&
	      errno == EOPNOTSUPP);
	errno = 0;
	check("fsetxattr: EOPNOTSUPP", fsetxattr(fd, "user.x", "1", 1, 0) < 0 &&
	      errno == EOPNOTSUPP);
	close(fd);

	char cwd[PATH_MAX];
	check("chdir, getcwd", chdir(dir) == 0 && getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, dir));
	check("relative open", access("f", R_OK) == 0);
	int dfd = open("/tmp", O_RDONLY | O_DIRECTORY);
	check("openat from a directory", dfd >= 0 && faccessat(dfd, "musltest.d/f", F_OK, 0) == 0);
	close(dfd);
	check("rename", rename("f", "g") == 0 && access("g", F_OK) == 0 && access("f", F_OK) < 0);

	DIR *d = opendir(".");
	bool seen = false;
	struct dirent *e;
	while (d && (e = readdir(d)))
		seen |= strcmp(e->d_name, "g") == 0;
	check("readdir", d && seen);
	if (d)
		closedir(d);

	chdir("/");
	check("unlink", unlink("/tmp/musltest.d/g") == 0);
	check("rmdir", rmdir(dir) == 0);
	errno = 0;
	check("ENOENT", open("/tmp/no/such", O_RDONLY) < 0 && errno == ENOENT);
}

/* ------------------------------------------------------- threads */

static _Thread_local int tls = 5;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int counter, ready;

static void *worker(void *arg)
{
	tls += (int)(long)arg;          /* (its own copy) */
	for (int i = 0; i < 1000; i++) {
		pthread_mutex_lock(&lock);
		counter++;
		pthread_mutex_unlock(&lock);
	}
	pthread_mutex_lock(&lock);
	ready++;
	pthread_cond_signal(&cond);
	pthread_mutex_unlock(&lock);
	return (void *)(long)tls;
}

static void threads(void)
{
	pthread_t t[4];
	bool made = true;
	for (long i = 0; i < 4; i++)
		made &= pthread_create(&t[i], NULL, worker, (void *)i) == 0;
	check("pthread_create", made);
	pthread_mutex_lock(&lock);
	while (ready < 4)
		pthread_cond_wait(&cond, &lock);
	pthread_mutex_unlock(&lock);
	bool tls_ok = true;
	for (long i = 0; i < 4; i++) {
		void *r;
		pthread_join(t[i], &r);
		tls_ok &= (long)r == 5 + i;
	}
	check("mutexes", counter == 4000);
	check("condition variables", ready == 4);
	check("thread-local storage", tls_ok && tls == 5);
}

/*
 * Scheduling, as a user without real-time rights has it on Linux (all
 * Inix has): SCHED_OTHER at 0, real time refused.  A priority-inheriting
 * mutex is an ordinary one (no PI futexes), not refused (PipeWire's).
 */
static void scheduling(void)
{
	struct sched_param sp = { .sched_priority = 7 };
	int policy = -1;
	check("pthread_getschedparam: SCHED_OTHER, 0",
	      pthread_getschedparam(pthread_self(), &policy, &sp) == 0 &&
	      policy == SCHED_OTHER && sp.sched_priority == 0);
	sp.sched_priority = 10;
	check("real time is refused",
	      pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == EPERM);
	sp.sched_priority = 0;
	check("SCHED_OTHER is allowed",
	      pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp) == 0);
	check("priority ranges", sched_get_priority_max(SCHED_FIFO) == 99 &&
	      sched_get_priority_min(SCHED_RR) == 1 && sched_get_priority_max(SCHED_OTHER) == 0);

	pthread_mutexattr_t ma;
	pthread_mutex_t m;
	pthread_mutexattr_init(&ma);
	bool pi = pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT) == 0 &&
		  pthread_mutex_init(&m, &ma) == 0 && pthread_mutex_lock(&m) == 0 &&
		  pthread_mutex_trylock(&m) == EBUSY && pthread_mutex_unlock(&m) == 0;
	check("priority-inheriting mutexes", pi);
	check("priority-protected ones are not",
	      pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_PROTECT) == ENOTSUP);
}

/* Waits on the pipe arg[0], named or not, until it is closed. */
static void *named(void *arg)
{
	char c;
	read(*(int *)arg, &c, 1);
	return NULL;
}

/* Threads' names: this one's, and another's. */
static void names(void)
{
	char name[16] = "", other[16] = "";
	int p[2];
	pthread_t t;

	check("pthread_setname_np: this thread", pthread_setname_np(pthread_self(), "main-thread") == 0 &&
	      prctl(PR_GET_NAME, (unsigned long)name) == 0 && strcmp(name, "main-thread") == 0);
	check("prctl PR_SET_NAME: cut to 15 characters",
	      prctl(PR_SET_NAME, (unsigned long)"a-name-longer-than-fifteen") == 0 &&
	      pthread_getname_np(pthread_self(), name, sizeof(name)) == 0 &&
	      strcmp(name, "a-name-longer-t") == 0);
	check("pthread_setname_np: too long", pthread_setname_np(pthread_self(),
	      "a-name-longer-than-fifteen") == ERANGE);
	pipe(p);
	pthread_create(&t, NULL, named, &p[0]);
	check("pthread_setname_np: another thread", pthread_setname_np(t, "worker") == 0 &&
	      pthread_getname_np(t, other, sizeof(other)) == 0 && strcmp(other, "worker") == 0 &&
	      pthread_getname_np(pthread_self(), name, sizeof(name)) == 0 &&
	      strcmp(name, "a-name-longer-t") == 0);
	close(p[1]);
	pthread_join(t, NULL);
	close(p[0]);
	pthread_setname_np(pthread_self(), "musltest");
}

/* Blocks reading the pipe arg[0]; with arg[1] set, cancellation disabled. */
static void *reader(void *arg)
{
	int *a = arg;
	char c;
	if (a[1])
		pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
	long n = read(a[0], &c, 1);
	return (void *)n;
}

static void cancellation(void)
{
	int p[2], arg[2];
	pthread_t t;
	void *r = NULL;

	pipe(p);
	arg[0] = p[0];
	arg[1] = 0;
	pthread_create(&t, NULL, reader, arg);
	usleep(100000);                 /* (blocked in read by now) */
	pthread_cancel(t);
	pthread_join(t, &r);
	check("pthread_cancel: a thread blocked in read", r == PTHREAD_CANCELED);

	arg[1] = 1;
	pthread_create(&t, NULL, reader, arg);
	usleep(100000);
	pthread_cancel(t);
	usleep(100000);
	write(p[1], "x", 1);
	pthread_join(t, &r);
	check("pthread_cancel: disabled, read goes on", r == (void *)1);
	close(p[0]);
	close(p[1]);
}

/* ---------------------------------------------- non-blocking files */

static void nonblocking(void)
{
	int fds[2], m, s;
	static char big[100000];
	char c;

	check("pipe2 O_NONBLOCK: an empty pipe", pipe2(fds, O_NONBLOCK) == 0 &&
	      read(fds[0], &c, 1) < 0 && errno == EAGAIN);
	/* Writes put in what fits, then fail. */
	ssize_t n = write(fds[1], big, sizeof(big));
	check("O_NONBLOCK: a write puts in what fits", n > 0 && n < (ssize_t)sizeof(big));
	check("O_NONBLOCK: then EAGAIN", write(fds[1], big, 1) < 0 && errno == EAGAIN);
	ssize_t got = 0, r;
	while ((r = read(fds[0], big, sizeof(big))) > 0)
		got += r;
	check("O_NONBLOCK: all of it read, then EAGAIN", got == n && r < 0 && errno == EAGAIN);
	close(fds[1]);
	check("O_NONBLOCK: end of file", read(fds[0], &c, 1) == 0);
	close(fds[0]);

	check("openpty", openpty(&m, &s, NULL, NULL, NULL) == 0);
	fcntl(m, F_SETFL, O_NONBLOCK);
	fcntl(s, F_SETFL, O_NONBLOCK);
	check("O_NONBLOCK: a pty's master", read(m, &c, 1) < 0 && errno == EAGAIN);
	check("O_NONBLOCK: a pty's slave", read(s, &c, 1) < 0 && errno == EAGAIN);
	close(s);
	close(m);
}

/* ---------------------------------------------- signals, processes */

static volatile sig_atomic_t got;

static void handler(int sig)
{
	got = sig;
}

static void *write_later(void *arg)
{
	usleep(100000);
	write(*(int *)arg, "z", 1);
	return NULL;
}

/* One descriptor in two entries, its input waited for in the first (as ssh polls). */
static void poll_twice(void)
{
	int fds[2];
	pthread_t t;
	if (pipe(fds) < 0)
		return;
	struct pollfd pf[2] = { { .fd = fds[0], .events = POLLIN }, { .fd = fds[0] } };
	pthread_create(&t, NULL, write_later, &fds[1]);
	check("poll: one descriptor twice, woken for the first entry's events",
	      poll(pf, 2, 3000) == 1 && (pf[0].revents & POLLIN) && pf[1].revents == 0);
	pthread_join(t, NULL);
	close(fds[0]);
	close(fds[1]);
}

static void pidfds(void);

static void processes(void)
{
	struct sigaction sa = { .sa_handler = handler };
	sigaction(SIGUSR1, &sa, NULL);
	raise(SIGUSR1);
	check("sigaction, raise", got == SIGUSR1);

	pid_t pid;
	int status;
	char *argv[] = { "sh", "-c", "exit 3", NULL };
	check("posix_spawn", posix_spawn(&pid, "/bin/sh", NULL, NULL, argv, environ) == 0);
	check("waitpid: its status", waitpid(pid, &status, 0) == pid &&
	      WIFEXITED(status) && WEXITSTATUS(status) == 3);
	check("system", system("true") == 0);

	FILE *p = popen("echo piped", "r");
	char line[32] = "";
	check("popen", p && fgets(line, sizeof(line), p) && !strcmp(line, "piped\n"));
	if (p)
		check("pclose", pclose(p) == 0);

	int fds[2];
	check("pipe", pipe(fds) == 0);
	struct pollfd pf = { .fd = fds[0], .events = POLLIN };
	check("poll: nothing yet", poll(&pf, 1, 50) == 0);
	write(fds[1], "z", 1);
	check("poll: readable", poll(&pf, 1, 1000) == 1 && (pf.revents & POLLIN));
	close(fds[0]);
	close(fds[1]);
	poll_twice();
	nonblocking();
	pidfds();
}

/* A child watched as libxev does: a non-blocking pidfd, polled, then waitid. */
static void pidfds(void)
{
	pid_t pid = fork();
	if (pid == 0) {
		usleep(200000);
		_exit(5);
	}
	int fd = syscall(SYS_pidfd_open, pid, O_NONBLOCK);
	check("pidfd_open", fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
	siginfo_t si = { 0 };
	errno = 0;
	check("waitid P_PIDFD: EAGAIN before the exit",
	      waitid(P_PIDFD, fd, &si, WEXITED) < 0 && errno == EAGAIN);
	struct pollfd pf = { .fd = fd, .events = POLLIN };
	check("pidfd: readable once exited", poll(&pf, 1, 5000) == 1 && (pf.revents & POLLIN));
	check("waitid P_PIDFD: its status", waitid(P_PIDFD, fd, &si, WEXITED) == 0 &&
	      si.si_pid == pid && si.si_code == CLD_EXITED && si.si_status == 5);
	close(fd);
	errno = 0;
	check("pidfd_open: a child waited for is ESRCH",
	      syscall(SYS_pidfd_open, pid, 0) < 0 && errno == ESRCH);
	errno = 0;
	check("pidfd_open: not a child is ESRCH",
	      syscall(SYS_pidfd_open, getppid(), 0) < 0 && errno == ESRCH);
}

/* ---------------------------------------------------------- locks */

#define LOCKFILE "/tmp/musltest.lock"

static int lock_fd(void)
{
	return open(LOCKFILE, O_RDWR | O_CREAT, 0644);
}

/*
 * The child's side (musltest lock how): "try", a write lock where the
 * parent holds one; "wait" for it; "hold" one and die holding it; "take"
 * one, which must be free.
 */
static int lock_child(const char *how)
{
	int fd = lock_fd();
	struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 10 };
	if (!strcmp(how, "try")) {
		struct flock q = fl;
		bool busy = fcntl(fd, F_SETLK, &fl) < 0 && errno == EAGAIN;
		bool told = fcntl(fd, F_GETLK, &q) == 0 && q.l_type == F_WRLCK &&
			    q.l_pid == getppid();
		bool other = (fl.l_start = 20, fcntl(fd, F_SETLK, &fl) == 0);
		bool flock_busy = flock(fd, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK;
		return busy && told && other && flock_busy ? 0 : 1;
	}
	if (!strcmp(how, "wait"))
		return fcntl(fd, F_SETLKW, &fl) == 0 ? 0 : 1;
	if (!strcmp(how, "hold"))
		_exit(fcntl(fd, F_SETLK, &fl) == 0 ? 0 : 1);
	if (!strcmp(how, "take"))
		return fcntl(fd, F_SETLK, &fl) == 0 ? 0 : 1;
	return 2;
}

static pid_t start_child(const char *self, const char *how)
{
	pid_t pid = -1;
	char *argv[] = { (char *)self, "lock", (char *)how, NULL };
	posix_spawn(&pid, self, NULL, NULL, argv, environ);
	return pid;
}

static int child_status(pid_t pid)
{
	int status;
	return waitpid(pid, &status, 0) == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void locks(const char *self)
{
	int fd = lock_fd();
	struct flock fl = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 10 };

	check("fcntl F_SETLK", fcntl(fd, F_SETLK, &fl) == 0);
	check("flock LOCK_EX", flock(fd, LOCK_EX | LOCK_NB) == 0);
	check("locks: another process finds them held",
	      child_status(start_child(self, "try")) == 0);

	pid_t waiter = start_child(self, "wait");
	usleep(200000);
	check("locks: F_SETLKW waits", waitpid(waiter, NULL, WNOHANG) == 0);
	fl.l_type = F_UNLCK;
	fcntl(fd, F_SETLK, &fl);
	check("locks: ... until the lock is let go", child_status(waiter) == 0);

	check("locks: a process dies holding one", child_status(start_child(self, "hold")) == 0);
	fl.l_type = F_WRLCK;
	bool freed = false;
	for (int i = 0; i < 20 && !freed; i++) {
		freed = fcntl(fd, F_SETLK, &fl) == 0;
		if (!freed)
			usleep(50000);
	}
	check("locks: ... and it is freed", freed);
	/* A process's locks go when it closes any descriptor of the file (FILE_CLOSE). */
	close(lock_fd());
	check("locks: closing another descriptor lets them go",
	      child_status(start_child(self, "take")) == 0);
	close(fd);
	unlink(LOCKFILE);
}

/* ---------------------------------------------------------- network */

static void network(void)
{
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *ai;
	char name[IF_NAMESIZE], text[INET6_ADDRSTRLEN];
	struct inet_conf conf;

	check("getaddrinfo localhost", getaddrinfo("localhost", "80", &hints, &ai) == 0 &&
	      ((struct sockaddr_in *)ai->ai_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK) &&
	      ((struct sockaddr_in *)ai->ai_addr)->sin_port == htons(80));
	freeaddrinfo(ai);
	unsigned i = if_nametoindex("en0");
	check("if_nametoindex, if_indextoname",
	      i != 0 && if_indextoname(i, name) && !strcmp(name, "en0"));
	check("inet_getconf: a name server", inet_getconf(&conf) == 0 && conf.dns[0] != 0);
	/* (Asks the name server, which may not reach the outside world: for the log.) */
	int r = getaddrinfo("example.com", NULL, &hints, &ai);
	printf("info getaddrinfo example.com: %s\n", r ? gai_strerror(r) :
	       inet_ntop(AF_INET, &((struct sockaddr_in *)ai->ai_addr)->sin_addr, text, sizeof(text)));
	if (r == 0)
		freeaddrinfo(ai);
}

/* -------------------------------------------- shared memory, futexes */

/* Memory shared with a child (a memfd): two futex words, and a semaphore. */
struct shared {
	_Atomic uint32_t ready, value;
	sem_t sem;
};

#define FUTEX_WAIT      0       /* (Linux's: <linux/futex.h>) */
#define FUTEX_WAKE      1

static long futex(_Atomic uint32_t *addr, int op, uint32_t val, const struct timespec *t)
{
	return syscall(SYS_futex, addr, op, val, t);    /* (no private flag: shared) */
}

/* The child: say it is ready, wait for the value, then for the semaphore. */
static int futex_child(void)
{
	struct shared *s = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, 0, 0);
	struct timespec limit = { 5, 0 };
	if (s == MAP_FAILED)
		return 2;
	s->ready = 1;
	futex(&s->ready, FUTEX_WAKE, 1, NULL);
	while (s->value == 0)
		if (futex(&s->value, FUTEX_WAIT, 0, &limit) < 0 && errno == ETIMEDOUT)
			return 3;
	if (sem_wait(&s->sem) < 0)
		return 4;
	return s->value == 7 ? 0 : 1;
}

static void shared_memory(const char *self)
{
	int fd = memfd_create("musltest", 0);
	struct shared *s;
	struct timespec limit = { 5, 0 };

	check("memfd for a child", fd >= 0 && ftruncate(fd, 4096) == 0 &&
	      (s = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) != MAP_FAILED);
	sem_init(&s->sem, 1, 0);
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, fd, 0);
	pid_t pid = -1;
	char *argv[] = { (char *)self, "futex", NULL };
	posix_spawn(&pid, self, &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	while (s->ready == 0)
		if (futex(&s->ready, FUTEX_WAIT, 0, &limit) < 0 && errno == ETIMEDOUT)
			break;
	check("shared futex: the child woke us", s->ready == 1);
	usleep(50000);                  /* (for it to wait) */
	s->value = 7;
	long woken = futex(&s->value, FUTEX_WAKE, 1, NULL);
	printf("info shared futex: woke %ld\n", woken);
	usleep(50000);
	sem_post(&s->sem);
	check("shared futex, process-shared semaphore: the child saw them", child_status(pid) == 0);
	munmap(s, 4096);
	close(fd);
}

/* ------------------------------------------------- local sockets */

static void *local_client(void *arg)
{
	struct sockaddr_un *sun = arg;
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	if (connect(s, (struct sockaddr *)sun, sizeof(*sun)) == 0)
		write(s, "ping", 4);
	char c;
	read(s, &c, 1);                 /* (until the server closes) */
	close(s);
	return NULL;
}

/* The child for local_sockets: echo what comes on standard input. */
static int echo_child(void)
{
	char buf[64];
	ssize_t n = read(0, buf, sizeof(buf));
	return write(0, buf, n > 0 ? n : 0) == n ? 0 : 1;
}

static void passing(void);

static void local_sockets(const char *self)
{
	int sv[2];
	char buf[64];
	struct ucred cr;
	socklen_t len = sizeof(cr);

	/* socketpair: both ways, with a child; end of file once it is gone. */
	check("socketpair", socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0);
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, sv[1], 0);
	pid_t pid = -1;
	char *argv[] = { (char *)self, "echo", NULL };
	posix_spawn(&pid, self, &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	close(sv[1]);
	check("socketpair: with a child",
	      write(sv[0], "hello", 5) == 5 && read(sv[0], buf, sizeof(buf)) == 5 &&
	      !memcmp(buf, "hello", 5));
	check("socketpair: the child's status", child_status(pid) == 0);
	check("socketpair: end of file once the peer is gone", read(sv[0], buf, sizeof(buf)) == 0);
	check("socketpair: EPIPE", send(sv[0], "x", 1, MSG_NOSIGNAL) < 0 && errno == EPIPE);
	got = 0;
	signal(SIGPIPE, handler);
	check("socketpair: SIGPIPE", write(sv[0], "x", 1) < 0 && errno == EPIPE && got == SIGPIPE);
	signal(SIGPIPE, SIG_DFL);
	close(sv[0]);

	check("socketpair: SO_PEERCRED",
	      socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 &&
	      getsockopt(sv[0], SOL_SOCKET, SO_PEERCRED, &cr, &len) == 0 &&
	      cr.pid == getpid() && cr.uid == getuid());
	int type, flags = fcntl(sv[1], F_GETFL);
	len = sizeof(type);
	fcntl(sv[1], F_SETFL, flags | O_NONBLOCK);
	check("socketpair: nonblocking read", read(sv[1], buf, 1) < 0 && errno == EAGAIN);
	struct pollfd pfd = { .fd = sv[1], .events = POLLIN };
	write(sv[0], "z", 1);
	check("socketpair: poll", poll(&pfd, 1, 1000) == 1 && (pfd.revents & POLLIN));
	check("socketpair: SO_TYPE", getsockopt(sv[0], SOL_SOCKET, SO_TYPE, &type, &len) == 0 &&
	      type == SOCK_STREAM);
	close(sv[0]);
	close(sv[1]);

	/* Datagrams keep their boundaries. */
	check("socketpair: datagrams", socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0 &&
	      send(sv[0], "ab", 2, 0) == 2 && send(sv[0], "cde", 3, 0) == 3 &&
	      recv(sv[1], buf, sizeof(buf), 0) == 2 && recv(sv[1], buf, sizeof(buf), 0) == 3 &&
	      !memcmp(buf, "cde", 3));
	close(sv[0]);
	close(sv[1]);

	/* A named stream socket: bind, listen, accept. */
	struct sockaddr_un sun = { .sun_family = AF_UNIX, .sun_path = "/tmp/musltest.sock" };
	int l = socket(AF_UNIX, SOCK_STREAM, 0);
	check("bind, listen", bind(l, (struct sockaddr *)&sun, sizeof(sun)) == 0 && listen(l, 4) == 0);
	check("bind: EADDRINUSE", bind(socket(AF_UNIX, SOCK_STREAM, 0), (struct sockaddr *)&sun,
				       sizeof(sun)) < 0 && errno == EADDRINUSE);
	pthread_t t;
	pthread_create(&t, NULL, local_client, &sun);
	int a = accept(l, NULL, NULL);
	check("accept, connect", a >= 0 && read(a, buf, 4) == 4 && !memcmp(buf, "ping", 4));
	struct sockaddr_un name;
	len = sizeof(name);
	check("getsockname", getsockname(a, (struct sockaddr *)&name, &len) == 0 &&
	      name.sun_family == AF_UNIX && !strcmp(name.sun_path, sun.sun_path));
	close(a);
	pthread_join(t, NULL);
	close(l);
	struct sockaddr_un gone = sun;
	int c = socket(AF_UNIX, SOCK_STREAM, 0);
	check("connect: the name goes with its socket",
	      connect(c, (struct sockaddr *)&gone, sizeof(gone)) < 0 && errno == ENOENT);
	close(c);

	/* Named datagram sockets: the sender's name comes with each. */
	struct sockaddr_un da = { .sun_family = AF_UNIX, .sun_path = "\0musltest-a" };
	struct sockaddr_un db = { .sun_family = AF_UNIX, .sun_path = "\0musltest-b" };
	socklen_t dlen = offsetof(struct sockaddr_un, sun_path) + 11;
	int x = socket(AF_UNIX, SOCK_DGRAM, 0), y = socket(AF_UNIX, SOCK_DGRAM, 0);
	bind(x, (struct sockaddr *)&da, dlen);
	bind(y, (struct sockaddr *)&db, dlen);
	len = sizeof(name);
	check("sendto, recvfrom",
	      sendto(x, "dg", 2, 0, (struct sockaddr *)&db, dlen) == 2 &&
	      recvfrom(y, buf, sizeof(buf), 0, (struct sockaddr *)&name, &len) == 2 &&
	      len == dlen && !memcmp(name.sun_path, da.sun_path, 11));
	close(x);
	close(y);
	passing();
}

/* Send descriptors in n (SCM_RIGHTS) with a byte, over socket s. */
static int send_fds(int s, const int *fds, int n, char byte)
{
	char ctl[CMSG_SPACE(4 * sizeof(int))] = { 0 };
	struct iovec io = { &byte, 1 };
	struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = ctl,
			    .msg_controllen = CMSG_SPACE(n * sizeof(int)) };
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(n * sizeof(int));
	memcpy(CMSG_DATA(c), fds, n * sizeof(int));
	return sendmsg(s, &m, 0);
}

/* Receive a byte and up to 4 descriptors: how many, into fds. */
static int recv_fds(int s, int *fds, char *byte, int flags)
{
	char ctl[CMSG_SPACE(4 * sizeof(int))];
	struct iovec io = { byte, 1 };
	struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = ctl,
			    .msg_controllen = sizeof(ctl) };
	if (recvmsg(s, &m, flags) != 1)
		return -1;
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	if (!c || c->cmsg_type != SCM_RIGHTS)
		return 0;
	int n = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
	memcpy(fds, CMSG_DATA(c), n * sizeof(int));
	return n;
}

/* Descriptors passed over local sockets (SCM_RIGHTS), as tmux's client gives its terminal. */
static void passing(void)
{
	int sv[2], p[2], got[4] = { -1, -1, -1, -1 };
	char byte = 0, buf[16] = "";

	socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
	pipe(p);
	check("SCM_RIGHTS: a pipe's write end sent", send_fds(sv[0], &p[1], 1, 'a') == 1);
	close(p[1]);
	check("... and received", recv_fds(sv[1], got, &byte, MSG_CMSG_CLOEXEC) == 1 &&
	      byte == 'a' && got[0] >= 0);
	check("... close-on-exec, as asked", fcntl(got[0], F_GETFD) == FD_CLOEXEC);
	check("... it writes into the pipe", write(got[0], "hi", 2) == 2 &&
	      read(p[0], buf, sizeof(buf)) == 2 && !memcmp(buf, "hi", 2));
	close(got[0]);
	check("... and the pipe ends with the last of it", read(p[0], buf, sizeof(buf)) == 0);
	close(p[0]);

	/* Bytes before and after stay apart from the passing; two at once. */
	pipe(p);
	int two[2] = { p[0], p[1] };
	write(sv[0], "xy", 2);
	send_fds(sv[0], two, 2, 'b');
	write(sv[0], "z", 1);
	check("a stream: what came before is read alone", read(sv[1], buf, sizeof(buf)) == 2 &&
	      !memcmp(buf, "xy", 2));
	check("then the byte with two descriptors", recv_fds(sv[1], got, &byte, 0) == 2 &&
	      byte == 'b');
	check("then the rest", read(sv[1], buf, sizeof(buf)) == 1 && buf[0] == 'z');
	check("the two work", write(got[1], "q", 1) == 1 && read(got[0], buf, 1) == 1 &&
	      buf[0] == 'q');
	close(got[0]);
	close(got[1]);

	/* Read without asking: they are closed, not kept. */
	send_fds(sv[0], &p[1], 1, 'c');
	close(p[1]);
	check("read(): the byte, its descriptor closed", read(sv[1], buf, 1) == 1 && buf[0] == 'c' &&
	      read(p[0], buf, sizeof(buf)) == 0);
	close(p[0]);
	close(sv[0]);
	close(sv[1]);

	/* A socket passed, over a datagram pair. */
	int dv[2], inner[2];
	socketpair(AF_UNIX, SOCK_DGRAM, 0, dv);
	socketpair(AF_UNIX, SOCK_STREAM, 0, inner);
	send_fds(dv[0], &inner[1], 1, 'd');
	close(inner[1]);
	check("a socket passed in a datagram", recv_fds(dv[1], got, &byte, 0) == 1 && byte == 'd' &&
	      send(got[0], "s", 1, 0) == 1 && read(inner[0], buf, 1) == 1 && buf[0] == 's');
	close(got[0]);
	close(inner[0]);
	close(dv[0]);
	close(dv[1]);
}

/* ---------------------------------------------------------- time */

static volatile sig_atomic_t alarms;

static void on_alarm(int sig)
{
	alarms++;
}

static volatile sig_atomic_t timer_sig, timer_value, timer_overrun;

static void on_timer(int sig, siginfo_t *si, void *uc)
{
	timer_sig = si->si_code == SI_TIMER ? sig : -1;
	timer_value = si->si_value.sival_int;
	timer_overrun = si->si_overrun;
}

static atomic_int notified;
static void on_notify(union sigval v)
{
	atomic_fetch_add(&notified, v.sival_int);
}

static void posix_timers(void)
{
	struct sigaction sa = { .sa_sigaction = on_timer, .sa_flags = SA_SIGINFO };
	struct sigevent ev = { .sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGUSR2,
			       .sigev_value.sival_int = 42 };
	struct itimerspec its = { .it_value.tv_nsec = 20000000 }, cur;
	timer_t t;

	sigaction(SIGUSR2, &sa, NULL);
	check("timer_create", timer_create(CLOCK_MONOTONIC, &ev, &t) == 0);
	check("timer_settime", timer_settime(t, 0, &its, NULL) == 0);
	check("timer_gettime: armed", timer_gettime(t, &cur) == 0 &&
	      cur.it_value.tv_sec == 0 && cur.it_value.tv_nsec > 0);
	while (!timer_sig)
		pause();
	check("timer: the signal, with its value", timer_sig == SIGUSR2 && timer_value == 42);
	check("timer_gettime: disarmed", timer_gettime(t, &cur) == 0 &&
	      cur.it_value.tv_sec == 0 && cur.it_value.tv_nsec == 0);

	/* Expiring while its signal is blocked: overruns. */
	sigset_t set, old;
	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	sigprocmask(SIG_BLOCK, &set, &old);
	its = (struct itimerspec){ .it_value.tv_nsec = 10000000, .it_interval.tv_nsec = 10000000 };
	timer_sig = 0;
	timer_settime(t, 0, &its, NULL);
	usleep(100000);
	sigprocmask(SIG_SETMASK, &old, NULL);
	check("timer: overruns", timer_sig == SIGUSR2 && timer_overrun >= 3 &&
	      timer_getoverrun(t) == timer_overrun);
	check("timer_delete", timer_delete(t) == 0);

	/* An absolute time on the real-time clock. */
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	its = (struct itimerspec){ .it_value = { now.tv_sec, now.tv_nsec + 30000000 } };
	if (its.it_value.tv_nsec >= 1000000000) {
		its.it_value.tv_sec++;
		its.it_value.tv_nsec -= 1000000000;
	}
	timer_sig = 0;
	timer_create(CLOCK_REALTIME, &ev, &t);
	timer_settime(t, TIMER_ABSTIME, &its, NULL);
	while (!timer_sig)
		pause();
	struct timespec then;
	clock_gettime(CLOCK_REALTIME, &then);
	long ms = (then.tv_sec - now.tv_sec) * 1000 + (then.tv_nsec - now.tv_nsec) / 1000000;
	check("timer: TIMER_ABSTIME on CLOCK_REALTIME", ms >= 25 && ms < 1000);
	timer_delete(t);

	/*
	 * The clock set past a time of day a timer waits for: it expires
	 * then (we are root, whom the time server lets).  Then back, by a
	 * step relative to now (adjtimex).
	 */
	clock_gettime(CLOCK_REALTIME, &now);
	its = (struct itimerspec){ .it_value = { now.tv_sec + 60, now.tv_nsec } };
	timer_sig = 0;
	timer_create(CLOCK_REALTIME, &ev, &t);
	timer_settime(t, TIMER_ABSTIME, &its, NULL);
	struct timespec later = { now.tv_sec + 120, now.tv_nsec };
	check("clock_settime", clock_settime(CLOCK_REALTIME, &later) == 0);
	for (int i = 0; i < 100 && !timer_sig; i++)
		usleep(10000);
	check("timer: the clock set past its time", timer_sig == SIGUSR2);
	timer_delete(t);
	struct timex tx = { .modes = ADJ_SETOFFSET | ADJ_NANO, .time = { -120, 0 } };
	check("clock_adjtime: ADJ_SETOFFSET", clock_adjtime(CLOCK_REALTIME, &tx) >= 0);
	clock_gettime(CLOCK_REALTIME, &then);
	check("... the clock back", then.tv_sec >= now.tv_sec && then.tv_sec < now.tv_sec + 5);

	/* adjtime: slewing, and what is left of it; then none. */
	struct timeval slew = { 0, 200000 }, left = { 1, 0 };
	check("adjtime", adjtime(&slew, NULL) == 0 && adjtime(NULL, &left) == 0 &&
	      left.tv_sec == 0 && left.tv_usec > 150000 && left.tv_usec <= 200000);
	slew = (struct timeval){ 0 };
	check("adjtime: no more", adjtime(&slew, &left) == 0 && left.tv_usec > 0 &&
	      adjtime(NULL, &left) == 0 && left.tv_sec == 0 && left.tv_usec == 0);

	/* SIGEV_THREAD: a function run in a thread of its own. */
	ev = (struct sigevent){ .sigev_notify = SIGEV_THREAD, .sigev_notify_function = on_notify,
				.sigev_value.sival_int = 1 };
	its = (struct itimerspec){ .it_value.tv_nsec = 10000000, .it_interval.tv_nsec = 10000000 };
	check("timer_create: SIGEV_THREAD", timer_create(CLOCK_MONOTONIC, &ev, &t) == 0);
	timer_settime(t, 0, &its, NULL);
	for (int i = 0; i < 100 && atomic_load(&notified) < 3; i++)
		usleep(10000);
	check("timer: SIGEV_THREAD runs its function", atomic_load(&notified) >= 3);
	check("timer_delete: SIGEV_THREAD", timer_delete(t) == 0);
	struct sigaction dfl = { .sa_handler = SIG_DFL };
	sigaction(SIGUSR2, &dfl, NULL);
}

static void timers(void)
{
	struct sigaction sa = { .sa_handler = on_alarm };
	sigaction(SIGALRM, &sa, NULL);

	alarm(1);
	check("alarm: what is left", alarm(1) == 1);
	pause();
	check("alarm: SIGALRM, then pause returns", alarms == 1);

	struct itimerval it = { { 0, 50000 }, { 0, 50000 } }, cur;
	setitimer(ITIMER_REAL, &it, NULL);
	while (alarms < 4)
		pause();
	check("setitimer: repeats", getitimer(ITIMER_REAL, &cur) == 0 &&
	      cur.it_interval.tv_usec == 50000 && cur.it_value.tv_usec <= 50000);
	it = (struct itimerval){ 0 };
	setitimer(ITIMER_REAL, &it, NULL);
	int seen = alarms;
	usleep(150000);
	check("setitimer: off", alarms == seen);
	posix_timers();
}

static void timing(void)
{
	struct timespec a, b;
	clock_gettime(CLOCK_MONOTONIC, &a);
	usleep(20000);
	clock_gettime(CLOCK_MONOTONIC, &b);
	long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
	check("usleep, clock_gettime", ms >= 20 && ms < 1000);
	check("time", time(NULL) > 1700000000);
}

/* What a failed open leaves (nothing), and authd's rewriting of /etc/shadow. */
static void files_written(void)
{
	const char *path = "/tmp/musltest.created";
	struct stat st;

	int fd = open(path, O_CREAT | O_DIRECTORY | O_RDWR, 0644);
	check("open: O_CREAT with O_DIRECTORY fails", fd < 0);
	check("and leaves no file behind", stat(path, &st) < 0 && errno == ENOENT);

	/*
	 * Long lines, longer than any buffer: another user's is kept whole,
	 * and the changed user's is replaced whole, leaving no piece of it.
	 */
	static char saved[8192], line[1024], own[1024], now[8192];
	FILE *f = fopen("/etc/shadow", "r");
	size_t n = f ? fread(saved, 1, sizeof(saved) - 1, f) : 0;
	if (f)
		fclose(f);
	memset(line, 'x', 700);
	memcpy(line, "longline:", 9);
	strcpy(line + 700, ":::::::\n");
	memset(own, 'y', 700);
	memcpy(own, "user:", 5);
	strcpy(own + 700, ":::::::\n");
	if ((f = fopen("/etc/shadow", "a"))) {
		fputs(line, f);
		fputs(own, f);          /* (a second line for user: both are changed) */
		fclose(f);
	}
	check("passwd: root changes a password", auth_passwd("user", NULL, "user") == 0);
	f = fopen("/etc/shadow", "r");
	size_t m = f ? fread(now, 1, sizeof(now) - 1, f) : 0;
	if (f)
		fclose(f);
	now[m] = '\0';
	check("and a long line in /etc/shadow stays whole", strstr(now, line) != NULL);
	check("and the user's own long line is replaced whole", !strstr(now, "yyyy"));
	if (n && (f = fopen("/etc/shadow", "w"))) {
		fwrite(saved, 1, n, f);         /* (as it was) */
		fclose(f);
	}

	char buf[8];
	check("a reply into no room at all: EINVAL", auth_sudo_list(buf, 0) < 0 && errno == EINVAL);
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "lock"))
		return lock_child(argv[2]);
	if (argc == 2 && !strcmp(argv[1], "echo"))
		return echo_child();
	if (argc == 2 && !strcmp(argv[1], "futex"))
		return futex_child();
	setvbuf(stdout, NULL, _IOLBF, 0);
	startup(argc, argv);
	library();
	protection();
	files();
	files_written();
	threads();
	scheduling();
	guard();
	names();
	cancellation();
	processes();
	timing();
	timers();
	locks(argv[0]);
	shared_memory(argv[0]);
	network();
	local_sockets(argv[0]);
	printf("musltest: %d failed\n", failures);
	return failures != 0;
}
