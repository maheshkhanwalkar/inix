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
	stop_and_continue();
	printf("sigtest: %d failed\n", failures);
	return failures != 0;
}
