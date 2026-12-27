/*
 * forktest: fork and vfork as programs use them: the child sets up its
 * descriptors, directory, signals and environment and execs, or exits;
 * the parent's are as they were.  A forked child that runs beside its
 * parent, with memory of its own (copy-on-write), memory shared, files
 * shared.  And exec without fork.  Prints "ok" or "FAIL" for each check.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <poll.h>
#include <sys/epoll.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/socket.h>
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
	setpgid(pid, pid);              /* (as shells do: whichever runs first) */
	check("setpgid(0, 0) in the child: its own group", getpgid(pid) == pid);
	check("ours is not", getpgid(0) != pid);
	waitpid(pid, &st, 0);
}

/* setsid: a session of the child's own, whose groups ours cannot join. */
static void sessions(void)
{
	int p[2], st;
	char c;
	if (pipe(p) < 0)
		return;
	pid_t pid = fork();
	if (pid == 0) {
		close(p[0]);
		bool ok = setsid() == getpid() && getsid(0) == getpid() &&
			  getpgid(0) == getpid();
		/* (A session's leader stays in its group.) */
		ok = ok && setpgid(0, getppid()) < 0 && errno == EPERM;
		write(p[1], ok ? "y" : "n", 1);
		pause();
		_exit(0);
	}
	close(p[1]);
	check("setsid in a child: its session and group, numbered as it is",
	      read(p[0], &c, 1) == 1 && c == 'y');
	close(p[0]);
	check("getsid of it", getsid(pid) == pid && getsid(0) != pid);
	check("its group is not ours to join", setpgid(0, pid) < 0 && errno == EPERM);
	check("nor are we to move it", setpgid(pid, getpgid(0)) < 0 && errno == EPERM);
	kill(pid, SIGKILL);
	waitpid(pid, &st, 0);

	/* Not while another is in a group numbered as we are. */
	pid = fork();
	if (pid == 0) {
		setpgid(0, 0);
		pid_t child = fork();
		if (child == 0) {
			pause();
			_exit(0);
		}
		int r = setsid();
		kill(child, SIGKILL);
		_exit(r < 0 && errno == EPERM ? 0 : 1);
	}
	check("setsid refused while our group has another",
	      waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

/* ------------------------------------------------- a real fork */

static int counter = 1;

/* The child's memory is its own: what either writes, the other does not see. */
static void own_memory(void)
{
	int p[2], st, seen = 0;
	size_t size = 4 << 20;
	unsigned char *big = malloc(size);
	if (!big || pipe(p) < 0)
		return;
	for (size_t i = 0; i < size; i++)
		big[i] = i * 7;
	pid_t pid = fork();
	if (pid == 0) {
		counter = 2;
		bool kept = true;
		for (size_t i = 0; i < size; i += 4096)
			kept &= big[i] == (unsigned char)(i * 7);
		memset(big, 0xaa, size / 2);    /* (half: the rest stays shared) */
		int got[2] = { counter, kept };
		write(p[1], got, sizeof(got));
		_exit(0);
	}
	close(p[1]);
	int got[2] = { 0, 0 };
	read(p[0], got, sizeof(got));
	close(p[0]);
	waitpid(pid, &st, 0);
	check("fork: the child sees our memory as it was", got[1] == 1);
	check("its writes are its own", got[0] == 2 && counter == 1);
	for (size_t i = 0; i < size; i++)
		seen += big[i] != (unsigned char)(i * 7);
	check("our memory, as we left it", seen == 0);

	/* What the kernel writes for the child (a read) goes to its copy. */
	char buf[16];
	strcpy(buf, "parent");
	pipe(p);
	pid = fork();
	if (pid == 0) {
		read(p[0], buf, 6);
		_exit(!strcmp(buf, "childs") ? 0 : 1);
	}
	write(p[1], "childs", 6);
	close(p[0]);
	close(p[1]);
	waitpid(pid, &st, 0);
	check("read into the child's memory: the child's", WIFEXITED(st) && WEXITSTATUS(st) == 0);
	check("not ours", !strcmp(buf, "parent"));
	free(big);
}

/* The child runs beside us: a conversation through two pipes. */
static void beside(void)
{
	int to[2], from[2], st, ok = 0;
	if (pipe(to) < 0 || pipe(from) < 0)
		return;
	pid_t pid = fork();
	if (pid == 0) {
		int n;
		while (read(to[0], &n, sizeof(n)) == sizeof(n) && n >= 0) {
			n++;
			write(from[1], &n, sizeof(n));
		}
		_exit(0);
	}
	close(to[0]);
	close(from[1]);
	for (int i = 0; i < 100; i++) {
		int n = i * 2, back = -1;
		write(to[1], &n, sizeof(n));
		ok += read(from[0], &back, sizeof(back)) == sizeof(back) && back == n + 1;
	}
	int stop = -1;
	write(to[1], &stop, sizeof(stop));
	close(to[1]);
	close(from[0]);
	check("fork: the child answers while we go on (100 round trips)", ok == 100);
	check("and exits when told", waitpid(pid, &st, 0) == pid && WIFEXITED(st));
}

/* Shared memory stays shared; ids, files and signals as Unix has them. */
static void shared(void)
{
	int st;
	int *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED) {
		check("mmap MAP_SHARED | MAP_ANONYMOUS", false);
		return;
	}
	*m = 1;
	pid_t me = getpid(), pid = fork();
	if (pid == 0) {
		m[0] = 2;
		m[1] = getpid();
		m[2] = getppid();
		_exit(0);
	}
	waitpid(pid, &st, 0);
	check("MAP_SHARED memory: the child's writes are ours", m[0] == 2);
	check("the child has a pid of its own, ours its parent's", m[1] == pid && pid != me &&
	      m[2] == me);
	munmap(m, 4096);

	/* An open file is the same in both: its position too. */
	char path[] = "/tmp/forktest.XXXXXX", buf[16] = "";
	int fd = mkstemp(path);
	write(fd, "ab", 2);
	pid = fork();
	if (pid == 0) {
		write(fd, "cd", 2);
		_exit(0);
	}
	waitpid(pid, &st, 0);
	write(fd, "ef", 2);
	pread(fd, buf, sizeof(buf) - 1, 0);
	check("one file, one position: \"abcdef\"", !strcmp(buf, "abcdef"));
	close(fd);
	unlink(path);

	/* mprotect in the child is its own. */
	char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	page[0] = 'p';
	pid = fork();
	if (pid == 0) {
		mprotect(page, 4096, PROT_READ);
		mprotect(page, 4096, PROT_READ | PROT_WRITE);
		page[0] = 'c';
		_exit(page[0] == 'c' ? 0 : 1);
	}
	waitpid(pid, &st, 0);
	check("mprotect and a write in the child", WIFEXITED(st) && WEXITSTATUS(st) == 0);
	page[0]++;
	check("our page still ours to write", page[0] == 'q');
	munmap(page, 4096);

	/* A signal for a child that waits. */
	pid = fork();
	if (pid == 0) {
		for (;;)
			pause();
	}
	usleep(100000);
	kill(pid, SIGTERM);
	check("kill reaches a child that waits", waitpid(pid, &st, 0) == pid &&
	      WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);
}

static volatile bool churning = true;
static void *churn(void *arg)
{
	(void)arg;
	while (churning)
		free(malloc(100));
	return NULL;
}

static void *child_thread(void *arg)
{
	return arg;
}

/* Forking while another thread mallocs: the child has its locks, and threads of its own. */
static void threads(void)
{
	pthread_t t;
	int st, good = 0;
	if (pthread_create(&t, NULL, churn, NULL))
		return;
	for (int i = 0; i < 20; i++) {
		pid_t pid = fork();
		if (pid == 0) {
			void *r = NULL;
			free(malloc(1000));
			FILE *f = fopen("/dev/null", "w");
			fprintf(f, "%d\n", i);
			fclose(f);
			pthread_t u;
			bool ok = !pthread_create(&u, NULL, child_thread, (void *)7) &&
				  !pthread_join(u, &r) && r == (void *)7;
			_exit(ok ? 0 : 1);
		}
		good += pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
			WEXITSTATUS(st) == 0;
	}
	churning = false;
	pthread_join(t, NULL);
	check("fork while a thread mallocs: the child mallocs, opens, makes threads", good == 20);
}

static void *sleeper(void *arg)
{
	(void)arg;
	for (;;)
		pause();
	return NULL;
}

/* exec in place: the same process, alone, running another program. */
static void exec_in_place(const char *self)
{
	int p[2], st;
	char buf[32] = "";
	pipe(p);
	pid_t pid = fork();
	if (pid == 0) {
		pthread_t t;
		pthread_create(&t, NULL, sleeper, NULL);        /* (exec ends it) */
		dup2(p[1], 1);
		execl(self, self, "pid", (char *)NULL);
		_exit(127);
	}
	close(p[1]);
	read(p[0], buf, sizeof(buf) - 1);
	close(p[0]);
	check("exec: the program has our pid", atoi(buf) == pid);
	check("and our parent", atoi(strchr(buf, ' ') ? strchr(buf, ' ') + 1 : "0") == getpid());
	check("other threads gone, its status ours", waitpid(pid, &st, 0) == pid &&
	      WIFEXITED(st) && WEXITSTATUS(st) == 9);

	/* A failed exec leaves us as we were, threads and all. */
	pthread_t t;
	static volatile int ran;
	pthread_create(&t, NULL, sleeper, NULL);
	char *argv[] = { "x", NULL };
	ran = execv("/no/such/program", argv) < 0 && errno == ENOENT;
	check("exec failing: we go on", ran == 1);
	pthread_cancel(t);
	pthread_join(t, NULL);
}

/*
 * An epoll set and poll across fork: each process's its own, each
 * hearing of its files (the child's own endpoints, the parent's watches
 * left alone).
 */
static void polled(void)
{
	int a[2], b[2], st;
	pipe(a);
	pipe(b);
	int ep = epoll_create1(0);
	struct epoll_event ev = { .events = EPOLLIN, .data.u32 = 1 }, got;
	epoll_ctl(ep, EPOLL_CTL_ADD, a[0], &ev);
	check("epoll before fork: nothing ready", epoll_wait(ep, &got, 1, 0) == 0);

	pid_t pid = fork();
	if (pid == 0) {
		/* Told to go on (b), then waits for a[0] with epoll, and with poll. */
		char c;
		struct pollfd pf = { .fd = b[0], .events = POLLIN };
		bool ok = poll(&pf, 1, 5000) == 1 && read(b[0], &c, 1) == 1;
		ok = ok && epoll_wait(ep, &got, 1, 5000) == 1 && got.data.u32 == 1;
		_exit(ok ? 0 : 1);
	}
	usleep(50000);
	write(b[1], "x", 1);
	usleep(50000);
	write(a[1], "y", 1);
	check("the child's epoll and poll hear of their files",
	      waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
	check("and ours still", epoll_wait(ep, &got, 1, 1000) == 1 && got.data.u32 == 1);
	char c;
	read(a[0], &c, 1);
	check("then nothing again", epoll_wait(ep, &got, 1, 0) == 0);
	close(ep);
	close(a[0]);
	close(a[1]);
	close(b[0]);
	close(b[1]);
}

/*
 * A TCP connection polled by the parent, then by a forked child, which
 * writes and reads it (as sshd's session process does, forked from the
 * monitor that polled the connection before it).
 */
static void tcp_polled(void)
{
	int one = 1, st;
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(2300),
				 .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	int l = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM, 0);
	setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(l, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(l, 1) < 0 ||
	    connect(c, (struct sockaddr *)&a, sizeof(a)) < 0) {
		check("a TCP connection to ourselves", false);
		return;
	}
	int s = accept(l, NULL, NULL);
	char buf[8] = "";
	struct pollfd pf = { .fd = s, .events = POLLIN };
	write(c, "x", 1);
	check("TCP: the parent polls its end", poll(&pf, 1, 5000) == 1 && read(s, buf, 1) == 1);

	pid_t pid = fork();
	if (pid == 0) {
		struct pollfd p = { .fd = s, .events = POLLIN | POLLOUT };
		bool ok = poll(&p, 1, 5000) == 1 && (p.revents & POLLOUT) &&
			  write(s, "hello", 5) == 5;
		p.events = POLLIN;
		ok = ok && poll(&p, 1, 5000) == 1 && read(s, buf, 1) == 1 && buf[0] == 'y';
		_exit(ok ? 0 : 1);
	}
	pf = (struct pollfd){ .fd = c, .events = POLLIN };
	check("then a forked child's write arrives",
	      poll(&pf, 1, 5000) == 1 && read(c, buf, sizeof(buf)) == 5 && !memcmp(buf, "hello", 5));
	write(c, "y", 1);
	check("and its poll hears of what comes",
	      waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
	close(s);
	close(c);
	close(l);
}

static volatile int shared_word;

/*
 * vfork: the child runs on our memory while we wait; its descriptors,
 * directory and umask are its own; it is a process, pid and all.
 */
static void vforked(void)
{
	int p[2], st;
	char buf[64] = "", was[256], cwd[256];
	struct stat before, after;

	getcwd(was, sizeof(was));
	fstat(1, &before);
	pipe(p);
	shared_word = 0;
	pid_t me = getpid();
	pid_t pid = vfork();
	if (pid == 0) {
		shared_word = getpid() != me && getppid() == me;   /* (ours: we wait) */
		chdir("/tmp");
		umask(077);
		close(p[0]);
		dup2(p[1], 1);
		close(p[1]);
		int fd = open("/dev/null", O_RDONLY);           /* (the child's own) */
		(void)fd;
		execlp("sh", "sh", "-c", "pwd", (char *)NULL);
		_exit(127);
	}
	check("vfork: the child, a process of its own, wrote our memory", shared_word == 1);
	close(p[1]);
	ssize_t n, got = 0;
	while ((n = read(p[0], buf + got, sizeof(buf) - 1 - got)) > 0)
		got += n;
	close(p[0]);
	check("its descriptors and directory, for its exec", !strncmp(buf, "/tmp\n", 5));
	check("its exit status", waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	      WEXITSTATUS(st) == 0);
	check("our directory kept", getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, was));
	mode_t m = umask(022);
	check("our umask kept", m == 022);
	check("our stdout kept", fstat(1, &after) == 0 && after.st_ino == before.st_ino &&
	      after.st_dev == before.st_dev);
	int fd = open("/dev/null", O_RDONLY);
	check("our descriptors: the child's open is not ours", fd >= 0 && fd < 10);
	close(fd);

	/* Many in a row: nothing left behind.  (volatile: vfork returns twice.) */
	volatile int good = 0;
	for (volatile int i = 0; i < 50; i++) {
		pid = vfork();
		if (pid == 0) {
			execlp("true", "true", (char *)NULL);
			_exit(127);
		}
		good += waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0;
	}
	check("50 vforks of true", good == 50);
	fd = open("/dev/null", O_RDONLY);
	check("and our descriptors as they were", fd >= 0 && fd < 10);
	close(fd);

	/* An exec that fails, then _exit. */
	pid = vfork();
	if (pid == 0) {
		execlp("no-such-command", "no-such-command", (char *)NULL);
		_exit(errno == ENOENT ? 8 : 9);
	}
	check("vfork, exec failing, _exit(8)", waitpid(pid, &st, 0) == pid && WIFEXITED(st) &&
	      WEXITSTATUS(st) == 8);

	/* While another thread uses our descriptors. */
	pthread_t t;
	churning = true;
	pthread_create(&t, NULL, churn, NULL);
	good = 0;
	for (volatile int i = 0; i < 20; i++) {
		pid = vfork();
		if (pid == 0) {
			close(0);
			close(1);
			execlp("true", "true", (char *)NULL);
			_exit(127);
		}
		good += waitpid(pid, &st, 0) == pid && WEXITSTATUS(st) == 0;
	}
	churning = false;
	pthread_join(t, NULL);
	check("vfork beside another thread; our stdin and stdout still there",
	      good == 20 && fstat(0, &after) == 0 && fstat(1, &after) == 0);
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
	if (argc == 2 && !strcmp(argv[1], "pid")) {
		printf("%d %d\n", getpid(), getppid());
		return 9;
	}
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
	sessions();
	own_memory();
	beside();
	shared();
	threads();
	exec_in_place(argv[0]);
	vforked();
	polled();
	tcp_polled();
	exec_alone(argv[0]);
	printf("forktest: %d failed\n", failures);
	return failures != 0;
}
