/*
 * sigtest: interrupted and restarted calls, stopping and continuing,
 * and what handlers are told and may change, for make test.  One line per check, "ok" or "FAIL", then
 * "sigtest: N failed".
 */
#define _GNU_SOURCE             /* (REG_RIP) */
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>
#include <inix/auth.h>
#include <inix/ipc.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/thread.h>

#define KSIGSET 8               /* the kernel's signal set: 64 signals (Linux's) */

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

static volatile int caught;
static void on_usr1(int sig)
{
	(void)sig;
	caught++;
}

/*
 * Another thread (which blocks SIGUSR1, so the reader takes it): signal
 * us after 100 ms, then write a byte 100 ms later.
 */
static int wfd;
static volatile int done;
static void signal_then_write(void *arg)
{
	sigset_t usr1;
	sigemptyset(&usr1);
	sigaddset(&usr1, SIGUSR1);
	sigprocmask(SIG_BLOCK, &usr1, NULL);
	ms_sleep(100);
	kill(getpid(), SIGUSR1);
	ms_sleep(100);
	write(wfd, arg, 1);
	done = 1;
}

static void interrupted_read(bool restart, const char *byte)
{
	int p[2];
	char c = 0;
	pipe(p);
	wfd = p[1];
	struct sigaction sa = { .sa_handler = on_usr1, .sa_flags = restart ? SA_RESTART : 0 };
	sigaction(SIGUSR1, &sa, NULL);
	caught = done = 0;
	thread_create(signal_then_write, (void *)byte, 0);

	ssize_t n = read(p[0], &c, 1);
	if (restart) {
		check("SA_RESTART: the read is made again", n == 1 && c == *byte && caught == 1);
	} else {
		check("no SA_RESTART: the read fails (EINTR)", n < 0 && errno == EINTR && caught == 1);
		n = read(p[0], &c, 1);
		check("no SA_RESTART: the data written later is all there", n == 1 && c == *byte);
	}
	while (!done)
		sys_yield();
	/* Nothing was taken twice, or left behind. */
	write(p[1], "z", 1);
	check("the pipe has nothing else in it", read(p[0], &c, 1) == 1 && c == 'z');
	close(p[0]);
	close(p[1]);
}

/* Another thread: signal us after 'ms' (as above), or write to wfd. */
static volatile int signal_ms;
static void signal_later(void *arg)
{
	sigset_t usr1;
	sigemptyset(&usr1);
	sigaddset(&usr1, SIGUSR1);
	sigprocmask(SIG_BLOCK, &usr1, NULL);
	ms_sleep(signal_ms);
	if (arg)
		write(wfd, arg, 1);
	else
		kill(getpid(), SIGUSR1);
	done = 1;
}

static void after(int ms, const char *byte)
{
	signal_ms = ms;
	done = 0;
	thread_create(signal_later, (void *)byte, 0);
}

static void wait_done(void)
{
	while (!done)
		sys_yield();
}

/* Another thread: write to pipe a, then to pipe b. */
static int wfd_a, wfd_b;
static void write_a_then_b(void *arg)
{
	(void)arg;
	ms_sleep(100);
	write(wfd_a, "a", 1);
	ms_sleep(100);
	write(wfd_b, "b", 1);
	done = 1;
}

/*
 * A read given up on (EINTR) stays with the pipe server for a while.
 * Its answer must not go to the next call we make there, here a read
 * of another pipe, which would get pipe a's data.
 */
static void stale_reply(void)
{
	int a[2], b[2];
	char c = 0;
	pipe(a);
	pipe(b);
	sigaction(SIGUSR1, &(struct sigaction){ .sa_handler = on_usr1 }, NULL);
	caught = 0;
	after(100, NULL);
	ssize_t n = read(a[0], &c, 1);
	wait_done();
	check("an interrupted read fails", n < 0 && errno == EINTR && caught == 1);

	wfd_a = a[1];
	wfd_b = b[1];
	done = 0;
	thread_create(write_a_then_b, NULL, 0);
	n = read(b[0], &c, 1);
	check("the next read gets its own pipe's data", n == 1 && c == 'b');
	wait_done();
	n = read(a[0], &c, 1);
	check("and the other pipe's is still there", n == 1 && c == 'a');
	for (int i = 0; i < 2; i++) {
		close(a[i]);
		close(b[i]);
	}
}

/*
 * A signal while the server works on a call (authd, which waits a second
 * before saying a password is wrong) waits for its answer: made again,
 * the call would be done twice, and take two seconds.
 */
static void interrupted_server(void)
{
	sigaction(SIGUSR1, &(struct sigaction){ .sa_handler = on_usr1, .sa_flags = SA_RESTART },
		  NULL);
	caught = 0;
	after(200, NULL);
	uint64_t t = sys_clock();
	int r = auth_become("root", "not the password");
	uint64_t ms = ms_since(t);
	wait_done();
	check("a call being served is answered, not made again",
	      r < 0 && errno == EACCES && caught == 1 && ms >= 900 && ms < 1600);
}

static void stop_and_continue(void)
{
	char *argv[] = { "sleep", "1", NULL };
	int pid;
	struct spawn_opts opts = { .pid = &pid };
	uint64_t t = sys_clock();
	int h = spawnv("/bin/sleep", argv, &opts);
	if (h < 0) {
		check("spawn sleep", false);
		return;
	}
	check("running: WNOHANG", sys_wait(h, WNOHANG | WUNTRACED) == -EAGAIN);
	ms_sleep(200);
	kill(pid, SIGSTOP);
	long r = sys_wait(h, WUNTRACED);
	check("stopped: wait reports it", r >= 0 && WIFSTOPPED(r) && WSTOPSIG(r) == SIGSTOP);
	check("reported once", sys_wait(h, WNOHANG | WUNTRACED) == -EAGAIN);
	ms_sleep(300);
	kill(pid, SIGCONT);
	check("continued: wait reports it", sys_wait(h, WCONTINUED) == 0xffff);
	r = sys_wait(h, WUNTRACED);
	uint64_t ms = ms_since(t);
	check("continued: its sleep was not cut short", r == 0 && ms >= 950);
	check("continued: nor started again", ms < 1500);
	sys_handle_close(h);

	/* SIGTSTP, as ^Z sends, stops too; SIGKILL ends a stopped process. */
	h = spawnv("/bin/sleep", argv, &opts);
	kill(pid, SIGTSTP);
	r = sys_wait(h, WUNTRACED);
	check("SIGTSTP stops", r >= 0 && WIFSTOPPED(r) && WSTOPSIG(r) == SIGTSTP);
	kill(pid, SIGKILL);
	r = sys_wait(h, 0);
	check("SIGKILL ends a stopped process", WIFSIGNALED(r) && WTERMSIG(r) == SIGKILL);
	sys_handle_close(h);

	check("SIGSTOP cannot be caught",
	      sigaction(SIGSTOP, &(struct sigaction){ .sa_handler = on_usr1 }, NULL) < 0);
}

/* waitpid: children by pid, any, or none left. */
static void waits(void)
{
	char *quick[] = { "true", NULL }, *slow[] = { "sleep", "1", NULL };
	int a, b, status = -1;
	int ha = spawnv("/bin/true", quick, &(struct spawn_opts){ .pid = &a });
	int hb = spawnv("/bin/sleep", slow, &(struct spawn_opts){ .pid = &b });

	check("waitpid: WNOHANG, the sleeper still runs", sys_waitpid(b, WNOHANG, &status) == 0);
	check("waitpid: any child: the quick one", sys_waitpid(-1, 0, &status) == a &&
	      WIFEXITED(status) && WEXITSTATUS(status) == 0);
	kill(b, SIGSTOP);
	check("waitpid: WUNTRACED, the sleeper stopped",
	      sys_waitpid(-1, WUNTRACED, &status) == b && WIFSTOPPED(status));
	kill(b, SIGTERM);
	kill(b, SIGCONT);
	check("waitpid: that one, killed", sys_waitpid(b, 0, &status) == b &&
	      WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
	check("waitpid: none left (ECHILD)", sys_waitpid(-1, WNOHANG, &status) == -ECHILD);
	sys_handle_close(ha);
	sys_handle_close(hb);
}

/* ----------------------------------------- what a handler is told */

static siginfo_t got;

/* No signal in the set (the kernel's 64, all a context holds). */
static bool empty(const sigset_t *set)
{
	for (int s = 1; s <= 64; s++)
		if (sigismember(set, s) == 1)
			return false;
	return true;
}
/* The interrupted pc in a signal's context, and a faulting store's length. */
#if defined(__aarch64__)
#define CTX_PC(uc)  ((uc)->uc_mcontext.pc)
#define FAULT_LEN   4
#else
#define CTX_PC(uc)  ((uc)->uc_mcontext.gregs[REG_RIP])
#define FAULT_LEN   3
#endif

static volatile int got_sig;
static uintptr_t got_stack;   /* where the handler's frame was */
/* What its context said (copied: the frame is gone once it returns). */
static bool got_ctx, got_mask_empty;
static uint64_t got_rip;
static int got_ss_flags;

static void on_info(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	int here;
	got = *si;
	got_ctx = uc != NULL;
	if (uc) {
		got_rip = CTX_PC(uc);
		got_mask_empty = empty(&uc->uc_sigmask);
		got_ss_flags = uc->uc_stack.ss_flags;
	}
	got_stack = (uintptr_t)&here;
	got_sig = sig;
}

/* Block SIGUSR2 once we are back, by changing the mask to go back to. */
static void block_usr2(int sig, siginfo_t *si, void *ctx)
{
	(void)sig;
	(void)si;
	ucontext_t *uc = ctx;
	sigaddset(&uc->uc_sigmask, SIGUSR2);
}

/* A fault's handler: note it, and skip the instruction. */
static void skip_fault(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	got = *si;
	got_sig = sig;
	CTX_PC(uc) += FAULT_LEN;
}

static volatile long thread_tid;
static volatile int thread_got;
static void tkill_target(void *arg)
{
	(void)arg;
	thread_tid = -1;
	sigset_t none;
	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, NULL);
	thread_tid = sys_set_tid_address((uint32_t *)&thread_got);   /* (just for the tid) */
	thread_got = 0;
	while (!thread_got)
		sys_yield();
}

static struct sigaction info_action(void (*fn)(int, siginfo_t *, void *), int flags)
{
	struct sigaction sa = { .sa_flags = SA_SIGINFO | flags };
	sa.sa_sigaction = fn;
	return sa;
}

static void handlers(void)
{
	struct sigaction sa = info_action(on_info, 0);
	sigset_t set, old;

	sigaction(SIGUSR1, &sa, NULL);
	got_sig = 0;
	kill(getpid(), SIGUSR1);
	check("SA_SIGINFO: the signal, from kill (SI_USER), by us",
	      got_sig == SIGUSR1 && got.si_signo == SIGUSR1 && got.si_code == SI_USER &&
	      got.si_pid == getpid());
	check("SA_SIGINFO: a context, with the mask to go back to",
	      got_ctx && got_rip != 0 && got_mask_empty);

	/* A real-time signal. */
	sigaction(SIGRTMIN + 8, &sa, NULL);
	got_sig = 0;
	kill(getpid(), SIGRTMIN + 8);
	check("a real-time signal (40) is caught", got_sig == SIGRTMIN + 8);

	/* The handler changes the mask it goes back to. */
	struct sigaction b = info_action(block_usr2, 0);
	sigaction(SIGUSR1, &b, NULL);
	kill(getpid(), SIGUSR1);
	sigprocmask(SIG_SETMASK, NULL, &old);
	check("sigreturn: the handler's change to the mask holds", sigismember(&old, SIGUSR2) == 1);
	sigemptyset(&set);
	sigprocmask(SIG_SETMASK, &set, NULL);

	/* tkill: to one thread, which does not block it. */
	sigaction(SIGUSR1, &sa, NULL);
	sigaddset(&set, SIGUSR1);
	sigprocmask(SIG_BLOCK, &set, NULL);
	got_sig = 0;
	thread_tid = 0;
	thread_create(tkill_target, NULL, 0);
	while (thread_tid <= 0)
		sys_yield();
	check("tkill: to that thread", sys_tkill(thread_tid, SIGUSR1) == 0);
	while (!got_sig)
		sys_yield();
	check("tkill: SI_TKILL", got.si_code == SI_TKILL && got.si_pid == getpid());
	thread_got = 1;
	sigpending(&set);
	check("tkill: nothing left pending for us", sigismember(&set, SIGUSR1) == 0);
	check("tkill: no such thread (ESRCH)", sys_tkill(0x3fff0000 | 4095, SIGUSR1) == -ESRCH);

	/* sigpending, then sigsuspend takes it with the mask it was given. */
	got_sig = 0;
	kill(getpid(), SIGUSR1);
	sigpending(&set);
	check("sigpending: a blocked signal sent", sigismember(&set, SIGUSR1) == 1 && !got_sig);
	sigset_t none;
	sigemptyset(&none);
	errno = 0;
	int r = sigsuspend(&none);
	sigprocmask(SIG_SETMASK, NULL, &old);
	check("sigsuspend: the handler runs, then EINTR",
	      r < 0 && errno == EINTR && got_sig == SIGUSR1);
	check("sigsuspend: our mask is back", sigismember(&old, SIGUSR1) == 1);

	/* sigtimedwait: takes a pending one, times out, takes a SIGCHLD that would be ignored. */
	kill(getpid(), SIGUSR1);
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	siginfo_t si;
	got_sig = 0;
	check("sigtimedwait: a pending signal, no handler run",
	      sys_sigtimedwait(&set, &si, NULL, KSIGSET) == SIGUSR1 && si.si_code == SI_USER &&
	      !got_sig);
	struct timespec ts = { 0, 50000000 };
	uint64_t t = sys_clock();
	check("sigtimedwait: none comes (EAGAIN), after the timeout",
	      sys_sigtimedwait(&set, &si, &ts, KSIGSET) == -EAGAIN && ms_since(t) >= 50);
	sigaddset(&set, SIGCHLD);
	sigprocmask(SIG_BLOCK, &set, NULL);
	kill(getpid(), SIGCHLD);
	check("sigtimedwait: a blocked SIGCHLD stays pending, to be taken",
	      sys_sigtimedwait(&set, &si, &ts, KSIGSET) == SIGCHLD);
	sigemptyset(&set);
	sigprocmask(SIG_SETMASK, &set, NULL);

	/* sigaltstack: SA_ONSTACK runs the handler there. */
	static char alt[16384];
	stack_t ss = { .ss_sp = alt, .ss_size = sizeof(alt) }, os;
	check("sigaltstack: set", sys_sigaltstack(&ss, NULL) == 0);
	sa = info_action(on_info, SA_ONSTACK);
	sigaction(SIGUSR2, &sa, NULL);
	kill(getpid(), SIGUSR2);
	check("sigaltstack: the handler ran on it",
	      got_stack >= (uintptr_t)alt && got_stack < (uintptr_t)alt + sizeof(alt) &&
	      (got_ss_flags & SS_ONSTACK) == 0);
	ss.ss_flags = SS_DISABLE;
	sys_sigaltstack(&ss, &os);
	check("sigaltstack: what it was", os.ss_sp == alt && os.ss_size == sizeof(alt));
	kill(getpid(), SIGUSR2);
	check("sigaltstack: disabled, the handler runs on our stack",
	      !(got_stack >= (uintptr_t)alt && got_stack < (uintptr_t)alt + sizeof(alt)));

	/* A fault: SIGSEGV with the address; the handler steps over it. */
	sa = info_action(skip_fault, 0);
	sigaction(SIGSEGV, &sa, NULL);
	got_sig = 0;
#if defined(__aarch64__)
	__asm__ volatile("strb wzr, [%0]" : : "r"(0x10ul) : "memory");
#else
	__asm__ volatile("movb $0, (%%rax)" : : "a"(0x10) : "memory");    /* 3 bytes */
#endif
	check("a fault: SIGSEGV at the address (SEGV_MAPERR), and back",
	      got_sig == SIGSEGV && got.si_code == SEGV_MAPERR && got.si_addr == (void *)0x10);
}

/*
 * The same with a server that, in the middle of the call, waits on
 * another endpoint of its own, as a driver waits for its device: that
 * is not the end of the call.  We serve; a child of ours ("call")
 * calls, and is signalled 200 ms in.  Let go then, it would make the
 * call again, and the answer to the first would find no one.
 */
static int call_child(void)
{
	int ep = startup_handle("server");
	sigaction(SIGUSR1, &(struct sigaction){ .sa_handler = on_usr1, .sa_flags = SA_RESTART },
		  NULL);
	caught = 0;
	after(200, NULL);
	struct ipc_msg m = { .tag = 1 };
	long r = ipc_rpc(ep, &m);
	wait_done();
	return r == 42 && caught == 1 ? 0 : 1;
}

static void waiting_server(void)
{
	int ep = sys_endpoint_create(), other = sys_endpoint_create();
	struct spawn_handle give = { "server", ep };
	int proc = spawnv("/tests/sigtest", (char *[]){ "sigtest", "call", NULL },
			  &(struct spawn_opts){ .handles = &give, .nhandles = 1 });
	struct ipc_msg m = { 0 };
	bool took = proc > 0 && ipc_recv_until(ep, sys_clock() + 5000000000ull, &m) == 0;
	uint64_t token = m.token;
	ipc_recv_until(other, sys_clock() + 600000000ull, &m);  /* (nothing comes) */
	m = (struct ipc_msg){ .w = { 42 } };
	bool answered = took && ipc_reply(token, &m) == 0;
	m = (struct ipc_msg){ 0 };
	bool again = ipc_recv_until(ep, sys_clock() + 300000000ull, &m) == 0;
	if (again) {
		uint64_t t = m.token;   /* (answered too, so that the child ends) */
		m = (struct ipc_msg){ .w = { 42 } };
		ipc_reply(t, &m);
	}
	long status = proc > 0 ? sys_wait(proc, 0) : -1;
	check("a server waiting elsewhere mid-call: its caller waits for the answer",
	      took && answered && !again && status == 0);
	if (proc > 0)
		sys_handle_close(proc);
	sys_handle_close(ep);
	sys_handle_close(other);
}

int main(int argc, char **argv)
{
	if (argc > 1)
		return call_child();
	interrupted_read(true, "r");
	interrupted_read(false, "e");
	stale_reply();
	interrupted_server();
	waiting_server();
	stop_and_continue();
	waits();
	handlers();
	printf("sigtest: %d failed\n", failures);
	return failures != 0;
}
