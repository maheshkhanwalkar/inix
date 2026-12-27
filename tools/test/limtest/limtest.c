/*
 * limtest: CPU time and resource limits, for make test (as root, the
 * machine's).  One line per check, "ok" or "FAIL", then "limtest: N
 * failed".  Checks that need a process of their own run children:
 *
 *   limtest spin MS        use MS ms of CPU time, then exit
 *   limtest xcpu [ignore]  spin with a CPU limit of 1 s (2 s hard), SIGXCPU
 *                          ignored or not: killed by it, or by SIGKILL
 *   limtest sleep          sleep half a second (to be looked at meanwhile)
 *   limtest nofile N       exit 0 if our soft RLIMIT_NOFILE is N
 *   limtest threads        (as a user) with RLIMIT_NPROC a few above the
 *                          user's threads, more threads fail with EAGAIN,
 *                          and so does spawning; exit 0 if so
 *   limtest jailed         in a domain with limits (JAIL_*): the checks
 *                          there, printed; exit status: how many failed
 *   limtest nested         in a domain nested in that one, with limits of
 *                          its own above the jail's: held to the jail's
 */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <inix/spawn.h>
#include <inix/sys.h>

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	failures += !ok;
}

static long cpu_ms(clockid_t clock)
{
	struct timespec ts;
	clock_gettime(clock, &ts);
	return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Use ms of CPU time (not sleeping: spinning). */
static void spin(long ms)
{
	long until = cpu_ms(CLOCK_PROCESS_CPUTIME_ID) + ms;
	while (cpu_ms(CLOCK_PROCESS_CPUTIME_ID) < until)
		;
}

/* Run limtest with args (as cred, if not NULL); its exit status (-1: killed, *sig the signal). */
static int run_as(const struct cred *cr, char *const argv[], int *sig)
{
	int proc = spawnv("/tests/limtest", argv, &(struct spawn_opts){ .cred = cr });
	if (proc < 0)
		return -1;
	long status = sys_wait(proc, 0);
	sys_handle_close(proc);
	if (sig)
		*sig = status & 0x7f;
	return status < 0 || (status & 0x7f) ? -1 : (int)(status >> 8 & 0xff);
}

static int run(char *const argv[], int *sig)
{
	return run_as(NULL, argv, sig);
}

/* ------------------------------------------------------------- CPU time */

static void cpu_time(void)
{
	long wall = cpu_ms(CLOCK_MONOTONIC), before = cpu_ms(CLOCK_PROCESS_CPUTIME_ID);
	spin(200);
	long used = cpu_ms(CLOCK_PROCESS_CPUTIME_ID) - before;
	check("spinning counts as CPU time", used >= 200 && used < 400);
	check("and takes about as long on the clock", cpu_ms(CLOCK_MONOTONIC) - wall >= 200);

	before = cpu_ms(CLOCK_PROCESS_CPUTIME_ID);
	sys_sleep(200000000ull);
	check("sleeping does not", cpu_ms(CLOCK_PROCESS_CPUTIME_ID) - before < 20);
	check("a thread's own clock runs too", cpu_ms(CLOCK_THREAD_CPUTIME_ID) >= 200);

	struct rusage ru;
	check("getrusage tells it", getrusage(RUSAGE_SELF, &ru) == 0 && ru.ru_utime.tv_sec * 1000 +
	      ru.ru_utime.tv_usec / 1000 >= 200);

	run((char *[]){ "limtest", "spin", "300", NULL }, NULL);
	check("a child's time is ours once it is gone", getrusage(RUSAGE_CHILDREN, &ru) == 0 &&
	      ru.ru_utime.tv_sec * 1000 + ru.ru_utime.tv_usec / 1000 >= 300);
	struct tms t;
	times(&t);
	check("times tells both", t.tms_utime >= 20 && t.tms_cutime >= 30);
}

/* -------------------------------------------------------------- rlimits */

static void set_limit(int res, rlim_t cur, rlim_t max)
{
	setrlimit(res, &(struct rlimit){ cur, max });
}

static int xcpu_child(bool ignore)
{
	if (ignore)
		signal(SIGXCPU, SIG_IGN);
	set_limit(RLIMIT_CPU, 1, 2);
	spin(5000);
	return 0;                       /* (not reached) */
}

static void *idle_thread(void *arg)
{
	(void)arg;
	for (;;)
		pause();
	return NULL;
}

/* As a user: the user's threads, held to RLIMIT_NPROC. */
static int threads_child(void)
{
	/* Ours and the user's others: those there are now, and a few more. */
	struct proc_info pi;
	unsigned now = 0;
	for (long pid = 0; (pid = sys_proc_info(pid, &pi)) > 0;)
		if (pi.uid == getuid())
			now += pi.nthreads;
	set_limit(RLIMIT_NPROC, now + 3, now + 3);
	pthread_t t;
	int made = 0, err = 0;
	while (made < 10 && !(err = pthread_create(&t, NULL, idle_thread, NULL)))
		made++;
	int proc = spawnv("/tests/limtest", (char *[]){ "limtest", "sleep", NULL }, NULL);
	return made == 3 && err == EAGAIN && proc == -EAGAIN ? 0 : 1;
}

static void rlimits(void)
{
	struct rlimit rl;
	int sig = 0;

	check("CPU time past the soft limit: SIGXCPU",
	      run((char *[]){ "limtest", "xcpu", NULL }, &sig) == -1 && sig == SIGXCPU);
	check("and past the hard one, SIGXCPU ignored: SIGKILL",
	      run((char *[]){ "limtest", "xcpu", "ignore", NULL }, &sig) == -1 && sig == SIGKILL);

	/* Address space: what is mapped already, and a little more. */
	struct proc_info pi;
	sys_proc_info(getpid() - 1, &pi);
	getrlimit(RLIMIT_AS, &rl);
	set_limit(RLIMIT_AS, pi.mem + (1 << 20), rl.rlim_max);
	void *small = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	void *big = mmap(NULL, 4 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check("memory within RLIMIT_AS is had", small != MAP_FAILED);
	check("more than it is not (ENOMEM)", big == MAP_FAILED && errno == ENOMEM);
	if (small != MAP_FAILED)
		munmap(small, 1 << 16);
	set_limit(RLIMIT_AS, rl.rlim_cur, rl.rlim_max);

	/* The stack a child starts with is RLIMIT_STACK. */
	getrlimit(RLIMIT_STACK, &rl);
	set_limit(RLIMIT_STACK, 32 << 20, rl.rlim_max);
	int pid, proc = spawnv("/tests/limtest", (char *[]){ "limtest", "sleep", NULL },
			       &(struct spawn_opts){ .pid = &pid });
	set_limit(RLIMIT_STACK, rl.rlim_cur, rl.rlim_max);
	check("a child's stack is as big as RLIMIT_STACK says", proc >= 0 &&
	      sys_proc_info(pid - 1, &pi) == pid && pi.mem >= 32 << 20);
	if (proc >= 0)
		proc_wait(proc);

	/* Descriptors, and what a child gets. */
	getrlimit(RLIMIT_NOFILE, &rl);
	set_limit(RLIMIT_NOFILE, 10, rl.rlim_max);
	int fd, last = -1;
	while ((fd = open("/dev/null", O_RDONLY)) >= 0)
		last = fd;
	check("descriptors stop at RLIMIT_NOFILE (EMFILE)", last == 9 && errno == EMFILE);
	for (fd = 3; fd <= last; fd++)
		close(fd);
	check("a child gets our limits", run((char *[]){ "limtest", "nofile", "10", NULL },
					     NULL) == 0);
	set_limit(RLIMIT_NOFILE, rl.rlim_cur, rl.rlim_max);

	struct cred user = { .uid = 1000, .gid = 1000 };
	check("a user's threads stop at RLIMIT_NPROC (EAGAIN), processes too",
	      run_as(&user, (char *[]){ "limtest", "threads", NULL }, NULL) == 0);
	check("the machine's root may raise a hard limit", setrlimit(RLIMIT_CPU, &(struct rlimit){
	      RLIM_INFINITY, RLIM_INFINITY }) == 0);
}

/* ------------------------------------------------------- domain limits */

#define JAIL_MEM        (24u << 20)
#define JAIL_PROCS      3
#define JAIL_THREADS    6

static int sleeper(unsigned flags, const struct domain_limits *lim)
{
	return spawnv("/tests/limtest", (char *[]){ "limtest", "sleep", NULL },
		      &(struct spawn_opts){ .flags = flags, .limits = lim });
}

static int jailed(void)
{
	struct domain_info di;
	check("[jail] it knows its limits", sys_domain_info(&di) == 0 && di.id != 0 &&
	      di.limit.mem == JAIL_MEM && di.limit.procs == JAIL_PROCS &&
	      di.limit.threads == JAIL_THREADS && di.used.procs == 1 && di.used.threads == 1);
	struct cred cr;
	sys_getcred(&cr);
	check("[jail] made by the machine's root, it is charged as itself",
	      cr.charged == (CHARGED_DOMAIN | di.id));

	/* Processes: ourselves and two more. */
	int a = sleeper(0, NULL), b = sleeper(0, NULL), c = sleeper(0, NULL);
	check("[jail] processes stop at its limit (EAGAIN)", a >= 0 && b >= 0 && c == -EAGAIN);
	/* Threads: ours, the two sleepers', and three more. */
	pthread_t t;
	int made = 0, err = 0;
	while (made < 10 && !(err = pthread_create(&t, NULL, idle_thread, NULL)))
		made++;
	check("[jail] threads stop at its limit (EAGAIN)", made == 3 && err == EAGAIN);
	if (a >= 0)
		proc_wait(a);
	if (b >= 0)
		proc_wait(b);
	struct domain_limits more = { .procs = 100 };
	int n = spawnv("/tests/limtest", (char *[]){ "limtest", "nested", NULL },
		       &(struct spawn_opts){ .flags = SPAWN_ISOLATE, .limits = &more });
	check("[jail] a nested domain is held to the jail's limits", n >= 0 && proc_wait(n) == 0);

	/* Memory: its own, and memory objects. */
	sys_domain_info(&di);
	size_t left = JAIL_MEM - di.used.mem;
	void *small = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	void *big = mmap(NULL, left, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check("[jail] memory within its limit is had", small != MAP_FAILED);
	check("[jail] past it, not (ENOMEM)", big == MAP_FAILED && errno == ENOMEM);
	check("[jail] memory objects count too", sys_memobj_create(left, 0) == -ENOMEM);
	long mo = sys_memobj_create(1 << 20, 0);
	sys_domain_info(&di);
	size_t with = di.used.mem;
	sys_handle_close(mo);
	sys_domain_info(&di);
	check("[jail] and are given back when gone", mo > 0 && with - di.used.mem == 1 << 20);
	munmap(small, 1 << 20);
	sys_domain_info(&di);
	check("[jail] memory unmapped is given back", with - di.used.mem == 2 << 20);
	return failures;
}

/* In a domain with limits above its jail's, of which we are the second process. */
static int nested(void)
{
	struct domain_info di;
	int a = sleeper(0, NULL), b = sleeper(0, NULL);
	if (a >= 0)
		proc_wait(a);
	return sys_domain_info(&di) == 0 && di.limit.procs == 100 && a >= 0 && b == -EAGAIN ? 0 : 1;
}

static void domain_limits(void)
{
	struct domain_limits lim = { JAIL_MEM, JAIL_PROCS, JAIL_THREADS };
	int proc = spawnv("/tests/limtest", (char *[]){ "limtest", "jailed", NULL },
			  &(struct spawn_opts){ .flags = SPAWN_ISOLATE, .limits = &lim });
	long status = proc >= 0 ? proc_wait(proc) : -1;
	check("the checks in the jail", status == 0);
	struct domain_info di;
	struct cred cr;
	sys_getcred(&cr);
	check("outside any, a user is charged as the user", cr.charged == cr.uid);
	check("ours (the system's) has none", sys_domain_info(&di) == 0 && di.id == 0 &&
	      !di.limit.mem && !di.limit.procs && !di.limit.threads);
}

int main(int argc, char **argv)
{
	if (argc > 2 && strcmp(argv[1], "spin") == 0) {
		spin(atol(argv[2]));
		return 0;
	}
	if (argc > 1 && strcmp(argv[1], "xcpu") == 0)
		return xcpu_child(argc > 2);
	if (argc > 1 && strcmp(argv[1], "sleep") == 0)
		return sys_sleep(500000000ull), 0;
	if (argc > 2 && strcmp(argv[1], "nofile") == 0) {
		struct rlimit rl;
		getrlimit(RLIMIT_NOFILE, &rl);
		return rl.rlim_cur == (rlim_t)atol(argv[2]) ? 0 : 1;
	}
	if (argc > 1 && strcmp(argv[1], "jailed") == 0)
		return jailed();
	if (argc > 1 && strcmp(argv[1], "nested") == 0)
		return nested();
	if (argc > 1 && strcmp(argv[1], "threads") == 0) {
		int r = threads_child();
		struct rlimit rl = { 5, 5 };
		/* A user may not raise a hard limit. */
		setrlimit(RLIMIT_CPU, &rl);
		rl.rlim_max = 6;
		return r || setrlimit(RLIMIT_CPU, &rl) == 0 || errno != EPERM;
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	cpu_time();
	rlimits();
	domain_limits();
	printf("limtest: %d failed\n", failures);
	return 0;
}
