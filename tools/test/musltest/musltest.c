/*
 * musltest: the C library to come (musl over Inix's system interface,
 * lib/libc/syscall) at work: start-up, stdio, memory, files and
 * directories, threads and thread-local storage, signals, processes,
 * pipes and poll, time.  Prints "ok" or "FAIL" for each check.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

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

/* ---------------------------------------------------------- time */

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
	setvbuf(stdout, NULL, _IOLBF, 0);
	startup(argc, argv);
	library();
	files();
	threads();
	processes();
	timing();
	printf("musltest: %d failed\n", failures);
	return failures != 0;
}
