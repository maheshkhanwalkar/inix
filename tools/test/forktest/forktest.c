/*
 * forktest: fork and vfork as programs use them (lib/libc/syscall/
 * vfork.c): the child sets up its descriptors, directory, signals and
 * environment and execs, or exits; the parent's are as they were.  And
 * exec without fork.  Prints "ok" or "FAIL" for each check.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	failures += !ok;
}

/* What a command prints, run as a forked child with its output in a pipe. */
static char *output(char *const argv[], int *status)
{
	static char buf[256];
	int p[2];
	if (pipe(p) < 0)
		return NULL;
	pid_t pid = fork();
	if (pid == 0) {
		close(p[0]);
		dup2(p[1], 1);
		close(p[1]);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(p[1]);
	ssize_t n, got = 0;
	while ((n = read(p[0], buf + got, sizeof(buf) - 1 - got)) > 0)
		got += n;
	close(p[0]);
	buf[got] = '\0';
	if (got && buf[got - 1] == '\n')
		buf[got - 1] = '\0';
	waitpid(pid, status, 0);
	return buf;
}

static void exec_and_pipes(void)
{
	int st = -1;
	struct stat before, after;
	fstat(1, &before);
	char *out = output((char *[]){ "echo", "hello", NULL }, &st);
	check("fork, a pipe for stdout, execvp", out && !strcmp(out, "hello"));
	check("its exit status", WIFEXITED(st) && WEXITSTATUS(st) == 0);
	check("our stdout as it was", fstat(1, &after) == 0 && after.st_ino == before.st_ino &&
	      after.st_dev == before.st_dev);

	out = output((char *[]){ "sh", "-c", "exit 5", NULL }, &st);
	check("a status of 5", WIFEXITED(st) && WEXITSTATUS(st) == 5);
}

/* exec fails: the child says why on a close-on-exec pipe, and exits. */
static void exec_fails(void)
{
	int p[2], err = 0, st = -1;
	if (pipe2(p, O_CLOEXEC) < 0)
		return;
	pid_t pid = fork();
	if (pid == 0) {
		execlp("no-such-command", "no-such-command", (char *)NULL);
		int e = errno;
		write(p[1], &e, sizeof(e));
		_exit(127);
	}
	close(p[1]);
	ssize_t n = read(p[0], &err, sizeof(err));
	close(p[0]);
	check("exec failing: errno on the pipe", n == sizeof(err) && err == ENOENT);
	check("then _exit(127): waitpid sees it", waitpid(pid, &st, 0) == pid &&
	      WIFEXITED(st) && WEXITSTATUS(st) == 127);

	/* A pipe whose child execs: its end closes, so nothing is read. */
	if (pipe2(p, O_CLOEXEC) < 0)
		return;
	pid = fork();
	if (pid == 0) {
		execlp("true", "true", (char *)NULL);
		_exit(127);
	}
	close(p[1]);
	check("exec succeeding: the pipe reads its end", read(p[0], &err, sizeof(err)) == 0);
	close(p[0]);
	waitpid(pid, &st, 0);
}

static void exits(void)
{
	int st = -1;
	pid_t pid = vfork();
	if (pid == 0)
		_exit(3);
	check("vfork, _exit(3)", pid > 0 && waitpid(pid, &st, 0) == pid &&
	      WIFEXITED(st) && WEXITSTATUS(st) == 3);
	check("then no child is left", waitpid(-1, &st, WNOHANG) < 0 && errno == ECHILD);

	pid = fork();
	if (pid == 0)
		_exit(4);
	check("waitpid(-1) sees one that exited", waitpid(-1, &st, 0) == pid &&
	      WEXITSTATUS(st) == 4);
}

static int handled;
static void handler(int sig)
{
	handled++;
}

static int at_exit_ran;
static void at_exit(void)
{
	at_exit_ran++;
}

/* What the child changes is put back for the parent. */
static void parent_kept(void)
{
	char cwd[256], was[256];
	int st;

	getcwd(was, sizeof(was));
	char *out = NULL;
	int p[2];
	pipe(p);
	pid_t pid = fork();
	if (pid == 0) {
		chdir("/tmp");
		dup2(p[1], 1);
		execlp("sh", "sh", "-c", "pwd", (char *)NULL);
		_exit(127);
	}
	close(p[1]);
	char buf[64] = "";
	read(p[0], buf, sizeof(buf) - 1);
	close(p[0]);
	waitpid(pid, &st, 0);
	out = strtok(buf, "\n");
	check("the child's chdir is its own", out && !strcmp(out, "/tmp"));
	check("and not ours", getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, was));

	signal(SIGUSR1, handler);
	pid = fork();
	if (pid == 0) {
		signal(SIGUSR1, SIG_DFL);
		close(0);
		umask(077);
		setenv("FORKTEST", "child", 1);
		execlp("true", "true", (char *)NULL);
		_exit(127);
	}
	waitpid(pid, &st, 0);
	raise(SIGUSR1);
	check("our handler kept", handled == 1);
	struct stat s;
	check("our stdin kept", fstat(0, &s) == 0);
	mode_t m = umask(022);
	check("our umask kept", m == 022);
	check("our environment kept", getenv("FORKTEST") == NULL);

	setenv("FORKTEST", "parent", 1);
	char *argv[] = { "sh", "-c", "echo $FORKTEST", NULL };
	pid = fork();
	if (pid == 0) {
		setenv("FORKTEST", "child", 1);
		execvp(argv[0], argv);
		_exit(127);
	}
	waitpid(pid, &st, 0);
	check("the child's setenv, not ours", !strcmp(getenv("FORKTEST"), "parent"));
	out = output((char *[]){ "sh", "-c", "echo $FORKTEST", NULL }, &st);
	check("and ours passed on", out && !strcmp(out, "parent"));

	atexit(at_exit);
	pid = fork();
	if (pid == 0)
		exit(0);
	waitpid(pid, &st, 0);
	check("exit in the child: not our atexit", at_exit_ran == 0);

	signal(SIGCHLD, handler);
	handled = 0;
	pid = fork();
	if (pid == 0)
		_exit(0);
	waitpid(pid, &st, 0);
	check("SIGCHLD for a child that exited", handled == 1);
	signal(SIGCHLD, SIG_DFL);
}

/* A daemon's double fork: the child forks, and exits; the grandchild execs. */
static void twice(void)
{
	int st = -1, p[2];
	pipe(p);
	pid_t pid = fork();
	if (pid == 0) {
		if (fork() == 0) {
			dup2(p[1], 1);
			execlp("echo", "echo", "grandchild", (char *)NULL);
			_exit(127);
		}
		_exit(0);
	}
	close(p[1]);
	char buf[64] = "";
	read(p[0], buf, sizeof(buf) - 1);
	close(p[0]);
	check("a fork in a child: the grandchild runs", !strncmp(buf, "grandchild", 10));
	check("the child exits 0", waitpid(pid, &st, 0) == pid && WEXITSTATUS(st) == 0);
}

static void groups(void)
{
	int st;
	pid_t pid = fork();
	if (pid == 0) {
		setpgid(0, 0);
		execlp("sleep", "sleep", "1", (char *)NULL);
		_exit(127);
	}
	check("setpgid(0, 0) in the child: its own group", getpgid(pid) == pid);
	check("ours is not", getpgid(0) != pid);
	waitpid(pid, &st, 0);
}

/* exec without fork: the program in our place, our status its. */
static void exec_alone(const char *self)
{
	int st = -1;
	char *out = output((char *[]){ (char *)self, "exec", NULL }, &st);
	check("exec alone: the program's output", out && !strcmp(out, "in our place"));
	check("and its status", WIFEXITED(st) && WEXITSTATUS(st) == 6);
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "exec")) {
		execlp("sh", "sh", "-c", "echo in our place; exit 6", (char *)NULL);
		return 1;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	exec_and_pipes();
	exec_fails();
	exits();
	parent_kept();
	twice();
	groups();
	exec_alone(argv[0]);
	printf("forktest: %d failed\n", failures);
	return failures != 0;
}
