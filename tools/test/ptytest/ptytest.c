/*
 * ptytest: pseudo-terminals (the pty server) and process descriptors
 * (proc_fd).
 */
#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	failures += !ok;
}

/* Is fd readable within ms? */
static bool readable(int fd, int ms)
{
	int ep = epoll_create1(0);
	struct epoll_event ev = { .events = EPOLLIN, .data.fd = fd };
	epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
	int n = epoll_wait(ep, &ev, 1, ms);
	close(ep);
	return n == 1;
}

/* Read what the master has, until it has been quiet for a while. */
static size_t drain(int master, char *buf, size_t max)
{
	size_t n = 0;
	while (n < max - 1 && readable(master, 300)) {
		ssize_t r = read(master, buf + n, max - 1 - n);
		if (r <= 0)
			break;
		n += r;
	}
	buf[n] = '\0';
	return n;
}

/* Start argv on the slave, leading a process group of its own, in the foreground. */
static int run_on(int slave, char *const argv[])
{
	struct spawn_fd fds[3];
	for (int i = 0; i < 3; i++)
		fds[i] = (struct spawn_fd){ .fd = i, .handle = fd_handle(slave), .flags = O_RDWR };
	int pid = 0;
	int proc = spawnv(argv[0], argv, &(struct spawn_opts){ .flags = SPAWN_SETPGID,
							      .pid = &pid, .fds = fds, .nfds = 3 });
	if (proc >= 0)
		tcsetpgrp(slave, pid);
	return proc;
}

/* -orphan: a job on a pty, its pid on standard output; then die, closing nothing. */
static int orphan(void)
{
	int master, slave, pid = 0;
	if (openpty(&master, &slave, NULL, NULL, NULL) < 0)
		return 1;
	struct spawn_fd fds[3];
	for (int i = 0; i < 3; i++)
		fds[i] = (struct spawn_fd){ .fd = i, .handle = fd_handle(slave), .flags = O_RDWR };
	int proc = spawnv("/bin/sleep", (char *[]){ "sleep", "20", NULL },
			  &(struct spawn_opts){ .flags = SPAWN_SETPGID, .pid = &pid, .fds = fds,
						.nfds = 3 });
	if (proc < 0)
		return 1;
	tcsetpgrp(slave, pid);
	write(1, &pid, sizeof(pid));
	sys_kill(sys_getpid(), SIGKILL);
	return 1;
}

int main(int argc, char **argv)
{
	static char buf[16384];
	int master, slave;
	if (argc == 2 && strcmp(argv[1], "-orphan") == 0)
		return orphan();
	setvbuf(stdout, NULL, _IOLBF, 0);

	check("opens a pty", openpty(&master, &slave, NULL, NULL, NULL) == 0);
	check("the slave is a terminal", isatty(slave));
	check("nothing to read yet", !readable(master, 50));

	write(slave, "out", 3);
	check("the slave's output is the master's to read",
	      readable(master, 100) && read(master, buf, sizeof(buf)) == 3 &&
	      memcmp(buf, "out", 3) == 0);

	write(master, "ab\bc\n", 5);
	ssize_t n = read(slave, buf, sizeof(buf));
	check("what the master types is read, edited, a line", n == 3 && memcmp(buf, "ac\n", 3) == 0);
	n = drain(master, buf, sizeof(buf));
	check("and echoed, the newline as \\r\\n", strcmp(buf, "ab\b \bc\r\n") == 0);

	write(slave, "a\nb\n", 4);
	n = drain(master, buf, sizeof(buf));
	check("the slave's newlines are \\r\\n (ONLCR)", strcmp(buf, "a\r\nb\r\n") == 0);

	struct termios cooked, raw;
	tcgetattr(slave, &cooked);
	raw = cooked;
	raw.c_lflag &= ~(ICANON | ECHO);
	tcsetattr(slave, TCSANOW, &raw);
	write(master, "x\033[A", 4);
	n = read(slave, buf, sizeof(buf));
	check("raw: bytes as they come, no echo",
	      n == 4 && memcmp(buf, "x\033[A", 4) == 0 && !readable(master, 50));
	tcsetattr(slave, TCSANOW, &cooked);

	struct termios t;
	raw = cooked;
	cfmakeraw(&raw);
	tcsetattr(slave, TCSANOW, &raw);
	write(slave, "a\nb", 3);
	n = drain(master, buf, sizeof(buf));
	check("cfmakeraw: newlines left alone",
	      strcmp(buf, "a\nb") == 0 && tcgetattr(slave, &t) == 0 && !(t.c_oflag & ONLCR));
	tcsetattr(slave, TCSANOW, &cooked);
	check("and \\r\\n again", tcgetattr(slave, &t) == 0 && (t.c_oflag & ONLCR));

	struct winsize ws = { 0 };
	ioctl(master, TIOCSWINSZ, &(struct winsize){ .ws_col = 100, .ws_row = 30 });
	check("the master says the size", ioctl(slave, TIOCGWINSZ, &ws) == 0 && ws.ws_col == 100 &&
					  ws.ws_row == 30);

	/* A shell on it, as a terminal emulator would run one. */
	int proc = run_on(slave, (char *[]){ "/bin/sh", NULL });
	int pfd = proc >= 0 ? proc_fd(proc) : -1;
	check("a shell on the slave", pfd >= 0 && !readable(pfd, 100));
	drain(master, buf, sizeof(buf));
	const char *cmd = "echo x\"y\"\n";
	write(master, cmd, strlen(cmd));
	drain(master, buf, sizeof(buf));
	check("runs what is typed", strstr(buf, "\r\nxy\r\n") != NULL);

	cmd = "sleep 20\n";
	write(master, cmd, strlen(cmd));
	drain(master, buf, sizeof(buf));
	write(master, "\003", 1);
	cmd = "echo after $?\n";
	write(master, cmd, strlen(cmd));
	drain(master, buf, sizeof(buf));
	check("^C ends the job in the foreground", strstr(buf, "after 130") != NULL);

	write(master, "exit 3\n", 7);
	int status = 0;
	check("the process descriptor: readable once it exits", readable(pfd, 2000));
	check("and gives the status", read(pfd, &status, sizeof(status)) == sizeof(status) &&
				      WIFEXITED(status) && WEXITSTATUS(status) == 3);
	close(pfd);

	/* Hanging up: the master closed, the foreground hears SIGHUP. */
	proc = run_on(slave, (char *[]){ "/bin/sleep", "20", NULL });
	pfd = proc_fd(proc);
	close(master);
	check("closing the master hangs up", readable(pfd, 2000) &&
					     read(pfd, &status, sizeof(status)) == sizeof(status) &&
					     WIFSIGNALED(status) && WTERMSIG(status) == SIGHUP);
	check("and the pty is gone", write(slave, "x", 1) < 0 && errno == EBADF);
	close(pfd);
	close(slave);

	/* A shell hung up hangs up its jobs, which are not in the foreground. */
	int job = 0;
	if (openpty(&master, &slave, NULL, NULL, NULL) == 0) {
		proc = run_on(slave, (char *[]){ "/bin/sh", NULL });
		drain(master, buf, sizeof(buf));
		cmd = "sleep 30 &\necho job $!\n";
		write(master, cmd, strlen(cmd));
		drain(master, buf, sizeof(buf));
		char *at = strstr(buf, "\njob ");
		job = at ? atoi(at + 5) : 0;
		close(master);
		close(slave);
		if (proc >= 0)
			proc_wait(proc);
	}
	for (int i = 0; job > 0 && i < 100 && sys_kill(job, 0) != -ESRCH; i++)
		sys_sleep(20000000);
	check("a hung-up shell's jobs are hung up too", job > 0 && sys_kill(job, 0) == -ESRCH);

	/* The master's opener dies without closing it: the pty hangs up all the same. */
	int p[2];
	job = 0;
	pipe(p);
	struct spawn_fd out = { .fd = 1, .handle = fd_handle(p[1]), .flags = O_WRONLY };
	proc = spawnv("/tests/ptytest", (char *[]){ "ptytest", "-orphan", NULL },
		      &(struct spawn_opts){ .fds = &out, .nfds = 1 });
	close(p[1]);
	bool got = proc >= 0 && read(p[0], &job, sizeof(job)) == sizeof(job) && job > 0;
	if (proc >= 0)
		proc_wait(proc);
	for (int i = 0; got && i < 50 && sys_kill(job, 0) != -ESRCH; i++)
		sys_sleep(20000000);
	check("and so does its opener's death", got && sys_kill(job, 0) == -ESRCH);
	close(p[0]);

	printf("ptytest: %d failed\n", failures);
	return failures != 0;
}
