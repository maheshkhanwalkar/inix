/*
 * thrtest: what threads are made and synchronize with, for make test:
 * clone, futexes (their bitsets too), and the word a thread clears when it exits.  One
 * line per check, "ok" or
 * "FAIL", then "thrtest: N failed".
 */
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <inix/sys.h>
#include <inix/ipc.h>
#include <inix/spawn.h>
#include <inix/thread.h>
#include <inix/sys/clone.h>

#define STR(x)  STR_(x)
#define STR_(x) #x

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	failures += !ok;
}

static uint64_t ms_since(uint64_t start)
{
	return (sys_clock() - start) / 1000000;
}

static void ms_sleep(int ms)
{
	sys_sleep(ms * 1000000ull);
}

static long futex_wait(volatile uint32_t *addr, uint32_t val, const struct timespec *timeout)
{
	return sys_futex(addr, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, val, (long)timeout, NULL, 0);
}

static long futex_wake(volatile uint32_t *addr, int n)
{
	return sys_futex(addr, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, n, 0, NULL, 0);
}

/* Wait until *addr is 0, a futex at a time. */
static void wait_zero(volatile uint32_t *addr)
{
	uint32_t v;
	while ((v = *addr))
		futex_wait(addr, v, NULL);
}

static void waits(void)
{
	volatile uint32_t word = 1;
	struct timespec ts = { 0, 50 * 1000000 };

	check("wait: the word has changed (EAGAIN)", futex_wait(&word, 2, NULL) == -EAGAIN);
	uint64_t start = sys_clock();
	long r = futex_wait(&word, 1, &ts);
	check("wait: the timeout (ETIMEDOUT), not before its time",
	      r == -ETIMEDOUT && ms_since(start) >= 50);
	ts.tv_nsec = 1000000000;
	check("wait: a bad timeout (EINVAL)", futex_wait(&word, 1, &ts) == -EINVAL);
	check("wait: a misaligned word (EINVAL)",
	      futex_wait((uint32_t *)((char *)&word + 1), 0, NULL) == -EINVAL);
	check("wait: a bad address (EFAULT)", futex_wait((uint32_t *)8, 0, NULL) == -EFAULT);
	check("wake: nobody to wake", futex_wake(&word, INT_MAX) == 0);
}

/* Sleepers: each waits on *arg while it is 0, counts itself out, ends. */
static volatile uint32_t sleeping, results;
static void sleeper(void *arg)
{
	volatile uint32_t *word = arg;
	__atomic_add_fetch(&sleeping, 1, __ATOMIC_SEQ_CST);
	long r = futex_wait(word, 0, NULL);
	__atomic_add_fetch(&results, r == 0, __ATOMIC_SEQ_CST);
	__atomic_sub_fetch(&sleeping, 1, __ATOMIC_SEQ_CST);
}

/* Start n sleepers on word and give them time to be asleep. */
static void start_sleepers(volatile uint32_t *word, int n)
{
	for (int i = 0; i < n; i++)
		thread_create(sleeper, (void *)word, 0);
	while (sleeping < (uint32_t)n)
		sys_yield();
	ms_sleep(20);
}

static void wakes(void)
{
	static volatile uint32_t a, b;

	results = 0;
	start_sleepers(&a, 1);
	check("wake: one sleeper woken", futex_wake(&a, 1) == 1);
	while (sleeping)
		sys_yield();
	check("wake: the sleeper's wait returns 0", results == 1);

	results = 0;
	start_sleepers(&a, 4);
	check("wake: two of four", futex_wake(&a, 2) == 2);
	ms_sleep(20);
	check("wake: the other two still sleep", sleeping == 2);
	check("wake: all the rest", futex_wake(&a, INT_MAX) == 2);
	while (sleeping)
		sys_yield();
	check("wake: each woken once", results == 4);

	start_sleepers(&a, 3);
	long r = sys_futex(&a, FUTEX_CMP_REQUEUE | FUTEX_PRIVATE_FLAG, 1, 2, &b, 1);
	check("cmp_requeue: the word has changed (EAGAIN)", r == -EAGAIN);
	r = sys_futex(&a, FUTEX_CMP_REQUEUE | FUTEX_PRIVATE_FLAG, 1, 2, &b, 0);
	check("cmp_requeue: one woken, two moved", r == 3);
	ms_sleep(20);
	check("requeue: none left on the first word", futex_wake(&a, INT_MAX) == 0);
	check("requeue: the two moved are woken on the second", futex_wake(&b, INT_MAX) == 2);
	while (sleeping)
		sys_yield();
}

/* A timespec of a clock's time ns from now. */
static struct timespec at(bool realtime, uint64_t ns)
{
	uint64_t t = (realtime ? (uint64_t)sys_realtime() : sys_clock()) + ns;
	return (struct timespec){ t / 1000000000, t % 1000000000 };
}

/* A sleeper for wakes with bit 1 only (FUTEX_WAIT_BITSET). */
static void bit_sleeper(void *arg)
{
	volatile uint32_t *word = arg;
	__atomic_add_fetch(&sleeping, 1, __ATOMIC_SEQ_CST);
	long r = sys_futex(word, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG, 0, 0, NULL, 1);
	__atomic_add_fetch(&results, r == 0, __ATOMIC_SEQ_CST);
	__atomic_sub_fetch(&sleeping, 1, __ATOMIC_SEQ_CST);
}

/* FUTEX_WAIT_BITSET (timeouts that are times) and FUTEX_WAKE_BITSET, as Mesa's locks use. */
static void bitsets(void)
{
	static volatile uint32_t word = 1, a;
	const int op = FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG;

	struct timespec ts = at(false, 50 * 1000000);
	uint64_t start = sys_clock();
	long r = sys_futex(&word, op, 1, (long)&ts, NULL, FUTEX_BITSET_MATCH_ANY);
	check("wait_bitset: until a time (ETIMEDOUT), not before it",
	      r == -ETIMEDOUT && ms_since(start) >= 50);
	ts = at(true, 30 * 1000000);
	start = sys_clock();
	r = sys_futex(&word, op | FUTEX_CLOCK_REALTIME, 1, (long)&ts, NULL, FUTEX_BITSET_MATCH_ANY);
	check("wait_bitset: until a time of day (FUTEX_CLOCK_REALTIME)",
	      r == -ETIMEDOUT && ms_since(start) >= 30);
	ts = (struct timespec){ 0, 1 };
	start = sys_clock();
	check("wait_bitset: a time gone by, at once",
	      sys_futex(&word, op, 1, (long)&ts, NULL, FUTEX_BITSET_MATCH_ANY) == -ETIMEDOUT &&
	      ms_since(start) < 20);
	check("wait_bitset: no bits (EINVAL)", sys_futex(&word, op, 1, 0, NULL, 0) == -EINVAL);

	results = 0;
	thread_create(bit_sleeper, (void *)&a, 0);
	while (sleeping < 1)
		sys_yield();
	ms_sleep(20);
	check("wake_bitset: not with other bits",
	      sys_futex(&a, FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG, 1, 0, NULL, 2) == 0);
	check("wake_bitset: with its bit",
	      sys_futex(&a, FUTEX_WAKE_BITSET | FUTEX_PRIVATE_FLAG, 1, 0, NULL, 3) == 1);
	while (sleeping)
		sys_yield();
	check("wait_bitset: woken, it returns 0", results == 1);
}

/* A mutex on a futex (Drepper's: 0 free, 1 locked, 2 locked, contended). */
static volatile uint32_t lock, counter;

static void lock_it(void)
{
	uint32_t c = 0;
	if (__atomic_compare_exchange_n(&lock, &c, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
		return;
	if (c != 2)
		c = __atomic_exchange_n(&lock, 2, __ATOMIC_ACQUIRE);
	while (c != 0) {
		futex_wait(&lock, 2, NULL);
		c = __atomic_exchange_n(&lock, 2, __ATOMIC_ACQUIRE);
	}
}

static void unlock_it(void)
{
	if (__atomic_exchange_n(&lock, 0, __ATOMIC_RELEASE) == 2)
		futex_wake(&lock, 1);
}

#define ADDERS 4
#define ADDS   20000
static volatile uint32_t adders_left;
static void adder(void *arg)
{
	(void)arg;
	for (int i = 0; i < ADDS; i++) {
		lock_it();
		counter = counter + 1;  /* not atomic: the lock protects it */
		unlock_it();
	}
	__atomic_sub_fetch(&adders_left, 1, __ATOMIC_SEQ_CST);
	futex_wake(&adders_left, 1);
}

static void mutex(void)
{
	adders_left = ADDERS;
	for (int i = 0; i < ADDERS; i++)
		thread_create(adder, NULL, 0);
	wait_zero(&adders_left);
	check("a futex mutex: four threads add 20000 each", counter == ADDERS * ADDS);
}

/* A signal interrupts a wait. */
static void on_usr1(int sig)
{
	(void)sig;
}

static void signaller(void *arg)
{
	(void)arg;
	sigset_t usr1;
	sigemptyset(&usr1);
	sigaddset(&usr1, SIGUSR1);
	sigprocmask(SIG_BLOCK, &usr1, NULL);
	ms_sleep(50);
	kill(getpid(), SIGUSR1);
}

static void interrupted(void)
{
	volatile uint32_t word = 0;
	struct sigaction sa = { .sa_handler = on_usr1, .sa_flags = SA_RESTART };
	sigaction(SIGUSR1, &sa, NULL);
	thread_create(signaller, NULL, 0);
	check("wait: a signal interrupts it (EINTR)", futex_wait(&word, 0, NULL) == -EINTR);
}

/*
 * clone_run(fn, stack, flags, arg, ptid, tls, ctid): fn(arg) in a new
 * thread on stack (musl's __clone, with our numbers).  The thread
 * starts with our registers: on amd64 fn stays in r9 and arg goes on
 * its stack, on arm64 they stay in x10 and x11.
 */
long clone_run(int (*fn)(void *), void *stack, unsigned long flags, void *arg,
	       volatile uint32_t *ptid, void *tls, volatile uint32_t *ctid);
#if defined(__aarch64__)
__asm__(
	".text\n"
	"clone_run:\n"
	"	mov x10, x0\n"                 /* fn */
	"	mov x11, x3\n"                 /* arg */
	"	mov x0, x2\n"                  /* flags */
	"	and x1, x1, #-16\n"
	"	mov x2, x4\n"                  /* ptid */
	"	mov x3, x6\n"                  /* ctid */
	"	mov x4, x5\n"                  /* tls */
	"	mov x8, #" STR(SYS_clone) "\n"
	"	svc #0\n"
	"	cbz x0, 1f\n"
	"	ret\n"
	"1:	mov x29, xzr\n"
	"	mov x0, x11\n"
	"	blr x10\n"
	"	mov x8, #" STR(SYS_thread_exit) "\n"
	"	svc #0\n"
	"	brk #1\n");
#else
__asm__(
	".text\n"
	"clone_run:\n"
	"	mov %rdi, %r11\n"
	"	mov %rdx, %rdi\n"               /* flags */
	"	mov %r8, %rdx\n"                /* ptid */
	"	mov %r9, %r8\n"                 /* tls */
	"	mov 8(%rsp), %r10\n"            /* ctid */
	"	mov %r11, %r9\n"                /* fn */
	"	and $-16, %rsi\n"
	"	sub $8, %rsi\n"
	"	mov %rcx, (%rsi)\n"             /* arg */
	"	mov $" STR(SYS_clone) ", %eax\n"
	"	syscall\n"
	"	test %eax, %eax\n"
	"	jnz 1f\n"
	"	xor %ebp, %ebp\n"
	"	pop %rdi\n"
	"	call *%r9\n"
	"	mov $" STR(SYS_thread_exit) ", %eax\n"
	"	syscall\n"
	"	hlt\n"
	"1:	ret\n");
#endif

/* What the cloned thread sees: its thread pointer, and its tid already stored. */
static struct { void *self; } tls_block = { &tls_block };
static volatile uint32_t ptid, ctid = 1, seen_tid;
static void *volatile seen_tp;
static int cloned(void *arg)
{
	void *tp;
#if defined(__aarch64__)
	__asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
#else
	__asm__ volatile("mov %%fs:0, %0" : "=r"(tp));
#endif
	seen_tp = tp;
	seen_tid = ptid;
	return arg == &ptid ? 0 : 1;
}

static void clones(void)
{
	static char stack[16384] __attribute__((aligned(16)));
	unsigned long flags = CLONE_THREADS | CLONE_SYSVSEM | CLONE_SETTLS |
			      CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID | CLONE_DETACHED;

	check("clone: not a thread (EINVAL)",
	      clone_run(cloned, stack + sizeof(stack), CLONE_VM, NULL, NULL, NULL, NULL) == -EINVAL);
	long tid = clone_run(cloned, stack + sizeof(stack), flags, (void *)&ptid, &ptid,
			     &tls_block, &ctid);
	wait_zero(&ctid);
	check("clone: a thread, its tid stored for us", tid > 0 && ptid == (uint32_t)tid);
	check("clone: it saw its tid already there", seen_tid == (uint32_t)tid);
	check("clone: its thread pointer", seen_tp == &tls_block);
	check("clone: its exit cleared the word", ctid == 0);
}

/*
 * A thread that sets its clear-tid word and exits: a bare kernel thread
 * (the C library's threads keep that word for themselves).
 */
static volatile uint32_t tid_word = 1, its_tid;
static int exiter(void *arg)
{
	(void)arg;
	its_tid = sys_set_tid_address(&tid_word);
	ms_sleep(20);
	return 0;
}

static void clear_tid(void)
{
	static char stack[16384] __attribute__((aligned(16)));
	long tid = clone_run(exiter, stack + sizeof(stack), CLONE_THREADS | CLONE_SYSVSEM,
			     NULL, NULL, NULL, NULL);
	wait_zero(&tid_word);
	check("set_tid_address: our own tid", its_tid == (uint32_t)tid);
	check("tids fit in 30 bits", tid > 0 && tid < (1l << 30));
	check("exit: the word is cleared, and its waiter woken", tid_word == 0);
}

/*
 * The race with exit: while one thread exits, others make the calls
 * that add to a process (endpoints, handles, timers), on other CPUs.
 * The kernel asserts that nothing was added after the exit let go of
 * it all, so a lost race panics.
 */
static volatile uint32_t racing;
static void racer(void *arg)
{
	(void)arg;
	__atomic_add_fetch(&racing, 1, __ATOMIC_SEQ_CST);
	for (;;) {
		long ep = sys_endpoint_create(), t = sys_timer_create(CLOCK_MONOTONIC, NULL);
		if (ep > 0)
			sys_handle_close(ep);
		if (t >= 0)
			sys_timer_delete(t);
	}
}

static int race_child(void)
{
	for (int i = 0; i < 3; i++)
		thread_create(racer, NULL, 0);
	while (racing < 3)
		sys_yield();
	_exit(0);
}

static void exit_race(void)
{
	int exited = 0;
	for (int i = 0; i < 200; i++) {
		int proc = spawnv("/tests/thrtest", (char *[]){ "thrtest", "race", NULL }, NULL);
		if (proc < 0)
			break;
		exited += sys_wait(proc, 0) == 0;
		sys_handle_close(proc);
	}
	check("exit: threads calling meanwhile add nothing (200 times)", exited == 200);
}

/*
 * Watched badges: the endpoint's owner hears when the last handle with
 * one goes, closed or left behind by a process that exits.
 */
static bool released(int ep, uint64_t badge)
{
	uint64_t b;
	struct ipc_msg m = { 0 };
	bool told = ipc_recv_until(ep, 1, &m) == 0 && IPC_LABEL(m.tag) == IPC_LABEL_NOTIFY &&
		    (m.w[0] & IPC_NOTIFY_RELEASED);
	return told && sys_badge_released(ep, &b) == 0 && b == badge &&
	       sys_badge_released(ep, &b) == -EAGAIN;
}

static void watched_badges(void)
{
	uint64_t b;
	int ep = sys_endpoint_create();
	int h = sys_handle_dup_watched(ep, 77), copy = sys_handle_dup(h, 0);
	check("badges: a watched one is minted", h > 0 && copy > 0);
	sys_handle_close(h);
	check("badges: one handle left, nothing told", sys_badge_released(ep, &b) == -EAGAIN);
	sys_handle_close(copy);
	check("badges: the last closed, the owner is told", released(ep, 77));
	check("badges: badge 0 (the owner's) is not watched", sys_handle_dup_watched(ep, 0) == -EINVAL);

	h = sys_handle_dup_watched(ep, 78);
	struct spawn_handle give = { "watched", h };
	int proc = spawnv("/tests/thrtest", (char *[]){ "thrtest", "hold", NULL },
			  &(struct spawn_opts){ .handles = &give, .nhandles = 1 });
	sys_handle_close(h);
	check("badges: a child holds one", proc > 0 && sys_badge_released(ep, &b) == -EAGAIN);
	sys_wait(proc, 0);
	sys_handle_close(proc);
	check("badges: the child exits without closing it, the owner is told", released(ep, 78));
	sys_handle_close(ep);
}

int main(int argc, char **argv)
{
	if (argc > 1 && argv[1][0] == 'h')
		return startup_handle("watched") > 0 ? 0 : 1;      /* (hold it, and exit) */
	if (argc > 1)
		return race_child();
	clones();
	waits();
	wakes();
	bitsets();
	mutex();
	clear_tid();
	interrupted();
	exit_race();
	watched_badges();
	printf("thrtest: %d failed\n", failures);
	return failures != 0;
}
