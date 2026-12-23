/*
 * sigtest: interrupted and restarted calls, and stopping and
 * continuing, for make test.  One line per check, "ok" or "FAIL", then
 * "sigtest: N failed".
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <inix/auth.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/thread.h>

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
	sigset_t usr1 = 1ull << SIGUSR1;
	sigprocmask(SIG_BLOCK, &usr1, NULL);
	ms_sleep(100);
	kill(getpid(), SIGUSR1);
	ms_sleep(100);
	write(wfd, arg, 1);
	done = 1;
	sys_thread_exit();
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
	sigset_t usr1 = 1ull << SIGUSR1;
	sigprocmask(SIG_BLOCK, &usr1, NULL);
	ms_sleep(signal_ms);
	if (arg)
		write(wfd, arg, 1);
	else
		kill(getpid(), SIGUSR1);
	done = 1;
	sys_thread_exit();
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
	sys_thread_exit();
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

int main(void)
{
	interrupted_read(true, "r");
	interrupted_read(false, "e");
	stale_reply();
	interrupted_server();
	stop_and_continue();
	printf("sigtest: %d failed\n", failures);
	return failures != 0;
}
