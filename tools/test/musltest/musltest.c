/*
 * musltest: the C library to come (musl over Inix's system interface,
 * lib/libc/syscall) at work: start-up, stdio, memory, files and
 * directories, threads and thread-local storage, signals, processes,
 * pipes and poll, time.  Prints "ok" or "FAIL" for each check.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <net/if.h>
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

/* A thread's stack has a guard page below it. */
static void guard(void)
{
	char *base = NULL;
	pthread_t t;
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

/* ---------------------------------------------- signals, processes */

static volatile sig_atomic_t got;

static void handler(int sig)
{
	got = sig;
}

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
}

/* ---------------------------------------------------------- locks */

#define LOCKFILE "/tmp/musltest.lock"

static int lock_fd(void)
{
	return open(LOCKFILE, O_RDWR | O_CREAT, 0644);
}

/*
 * The child's side (musltest lock how): "try", a write lock where the
 * parent holds one; "wait" for it; "hold" one and die holding it.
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

/* ---------------------------------------------------------- time */

static volatile sig_atomic_t alarms;

static void on_alarm(int sig)
{
	alarms++;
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

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "lock"))
		return lock_child(argv[2]);
	setvbuf(stdout, NULL, _IOLBF, 0);
	startup(argc, argv);
	library();
	protection();
	files();
	threads();
	guard();
	cancellation();
	processes();
	timing();
	timers();
	locks(argv[0]);
	network();
	printf("musltest: %d failed\n", failures);
	return failures != 0;
}
