/*
 * benchtest: how long the basic operations take.
 *
 * System calls, IPC round trips to a server process (empty, and with
 * bulk data), thread switches through a futex, calls into the real
 * servers (devfs, the VFS and ext2fs, pipes), page faults, mappings,
 * spawning and forking, and file throughput.  Prints one line per measurement, the
 * time per operation (or MB/s).  Not one of the test cases (the numbers
 * are for people): run it by hand, ideally on an idle system.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <spawn.h>
#include <inix/ipc.h>
#include <inix/server.h>
#include <inix/sys.h>

extern char **environ;

static uint64_t now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static void report(const char *what, uint64_t ns, long n)
{
	printf("%-36s %9.0f ns\n", what, (double)ns / n);
}

#define TIME(what, n, ...) do {                                 \
	uint64_t t0_ = now();                                   \
	for (long i_ = 0; i_ < (n); i_++) { __VA_ARGS__; }      \
	report(what, now() - t0_, n);                           \
} while (0)

/* ----------------------------------------------------------- the server */

static char sbuf[IPC_MAX_BULK];

static long serve(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	if (req->w[1]) {                /* send this much back */
		reply->sbuf = sbuf;
		reply->slen = req->w[1];
	}
	return 0;
}

static int server_main(void)
{
	int ep = sys_endpoint_create();
	server_announce(ep);
	server_run(ep, sbuf, sizeof(sbuf), serve);
}

/* ------------------------------------------------------------- threads */

static sem_t ping, pong;

static void *ponger(void *arg)
{
	for (long i = 0; i < (long)arg; i++) {
		sem_wait(&ping);
		sem_post(&pong);
	}
	return NULL;
}

/* --------------------------------------------------------------- files */

static void rate(const char *what, const char *path, size_t mb, uint64_t ns)
{
	char line[64];
	snprintf(line, sizeof(line), "%s %s", what, path);
	printf("%-36s %9.0f MB/s\n", line, mb * 1e9 / ns);
}

/*
 * Write a file of mb MiB in 64 KiB writes, then fsync; write it again
 * over the blocks it has; read it twice.
 */
static void throughput(const char *path, size_t mb)
{
	static char buf[64 * 1024];
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		printf("%-36s (cannot create)\n", path);
		return;
	}
	for (int pass = 1; pass <= 2; pass++) {
		lseek(fd, 0, SEEK_SET);
		uint64_t t0 = now();
		for (size_t i = 0; i < mb * 16; i++)
			write(fd, buf, sizeof(buf));
		fsync(fd);
		rate(pass == 1 ? "write+fsync" : "rewrite+fsync", path, mb, now() - t0);
	}
	for (int pass = 1; pass <= 2; pass++) {
		lseek(fd, 0, SEEK_SET);
		uint64_t t0 = now();
		while (read(fd, buf, sizeof(buf)) > 0)
			;
		rate("read", path, mb, now() - t0);
	}
	close(fd);
	unlink(path);
}

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "serve") == 0)
		return server_main();

	TIME("syscall (getpid)", 1000000, sys_getpid());
	TIME("syscall (clock)", 1000000, sys_clock());
	TIME("yield, nothing else to run", 1000000, sys_yield());

	int ep;
	int proc = spawnv_server(argv[0], (char *[]){ argv[0], "serve", NULL }, NULL, &ep);
	if (proc < 0) {
		printf("cannot start the server: %d\n", proc);
		return 1;
	}
	static char rbuf[IPC_MAX_BULK];
	struct ipc_msg m;
	TIME("IPC round trip, empty", 200000,
	     m = (struct ipc_msg){ .tag = 1 }; ipc_call(ep, &m));
	TIME("IPC round trip, 4 KiB each way", 100000,
	     m = (struct ipc_msg){ .tag = 1, .w = { 0, 4096 }, .sbuf = rbuf, .slen = 4096,
				   .rbuf = rbuf, .rmax = 4096 }; ipc_call(ep, &m));
	TIME("IPC round trip, 64 KiB each way", 20000,
	     m = (struct ipc_msg){ .tag = 1, .w = { 0, sizeof(rbuf) }, .sbuf = rbuf,
				   .slen = sizeof(rbuf), .rbuf = rbuf, .rmax = sizeof(rbuf) };
	     ipc_call(ep, &m));
	sys_proc_kill(proc);

	sem_init(&ping, 0, 0);
	sem_init(&pong, 0, 0);
	pthread_t t;
	long n = 100000;
	pthread_create(&t, NULL, ponger, (void *)n);
	TIME("thread ping-pong (semaphores)", n, sem_post(&ping); sem_wait(&pong));
	pthread_join(t, NULL);

	char c;
	int z = open("/dev/zero", O_RDONLY);
	TIME("read 1 byte of /dev/zero (devfs)", 100000, read(z, &c, 1));
	close(z);
	int p[2];
	pipe(p);
	TIME("pipe write + read, 1 byte", 100000, write(p[1], "x", 1); read(p[0], &c, 1));
	close(p[0]);
	close(p[1]);
	struct stat st;
	TIME("stat /dev/null (VFS, devfs)", 20000, stat("/dev/null", &st));
	TIME("stat /bin/sh (VFS, ext2fs)", 20000, stat("/bin/sh", &st));
	TIME("stat /share/man/man1/ls.1 (4 deep)", 20000, stat("/share/man/man1/ls.1", &st));
	TIME("stat /bin/no-such-name", 20000, stat("/bin/no-such-name", &st));
	TIME("open + close /bin/sh", 20000, close(open("/bin/sh", O_RDONLY)));
	static int fds[500];
	TIME("open /bin/sh", 500, fds[i_] = open("/bin/sh", O_RDONLY));
	TIME("close", 500, close(fds[i_]));

	size_t size = 256 << 20;
	char *mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	TIME("page fault (demand zero), per page", (long)(size / 4096), mem[i_ * 4096] = 1);
	TIME("touch a mapped page, per page", (long)(size / 4096), mem[i_ * 4096] = 2);
	munmap(mem, size);
	TIME("mmap + munmap 4 KiB", 20000,
	     munmap(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), 4096));
	TIME("mmap 4 KiB, touch, munmap", 20000,
	     char *q = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	     q[0] = 1; munmap(q, 4096));

	TIME("spawn + wait /bin/true", 200,
	     pid_t pid; posix_spawn(&pid, "/bin/true", NULL, NULL, (char *[]){ "true", NULL }, environ);
	     waitpid(pid, NULL, 0));
	/* (A dynamically linked one: libc.so, then the program and its library.) */
	posix_spawn_file_actions_t quiet;
	posix_spawn_file_actions_init(&quiet);
	posix_spawn_file_actions_addopen(&quiet, 1, "/dev/null", O_WRONLY, 0);
	TIME("spawn + wait /tests/dyntest (dynamic)", 200,
	     pid_t pid; posix_spawn(&pid, "/tests/dyntest", &quiet, NULL,
				    (char *[]){ "dyntest", "child", NULL }, environ);
	     waitpid(pid, NULL, 0));
	posix_spawn_file_actions_destroy(&quiet);
	TIME("fork + _exit + wait", 200,
	     pid_t pid = fork(); if (pid == 0) _exit(0); waitpid(pid, NULL, 0));
	static volatile char page[4096];
	TIME("fork, write a page, _exit + wait", 200,
	     pid_t pid = fork(); if (pid == 0) { page[0] = 2; _exit(0); } waitpid(pid, NULL, 0));
	(void)page[0];

	throughput("/var/bench", 64);     /* ext2fs (the root) */
	throughput("/boot/bench", 16);    /* msdosfs */
	return 0;
}
