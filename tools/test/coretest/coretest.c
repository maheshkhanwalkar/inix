/*
 * coretest: core dumps (<sys/core.h>, coredumpd), for make test: what
 * the core of a process that faulted says, read back from the file.
 * One line per check, "ok" or "FAIL", then "coretest: N failed".
 * Needs coredumpd running, writing to /var/crash.
 */
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>

#if defined(__x86_64__)
#define MACHINE         EM_X86_64
#define PC              16              /* rip in NT_PRSTATUS's registers */
#elif defined(__aarch64__)
#define MACHINE         EM_AARCH64
#define PC              32
#endif
#define PRSTATUS_REGS   112             /* where they start in it */
#define FAULT_ADDR      0x10
#define MARKER          0x5ca1ab1e0ddba11ull
#define BIG             (64u << 20)     /* untouched: holes in the core */

static int failures;
static volatile uint64_t marker;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	failures += !ok;
}

static void *sleeper(void *arg)
{
	(void)arg;
	for (;;)
		pause();
	return NULL;
}

/* The fault, in a function of its own, to find it in the core. */
__attribute__((noinline)) static void crash(void)
{
	volatile int *volatile p = (volatile int *)FAULT_ADDR;  /* (hidden from the compiler) */
	*p = 1;
}
__attribute__((noinline)) static void crash_end(void)
{
}

static void on_segv(int sig)
{
	(void)sig;
	_exit(42);
}

/* A child, with a core limit of 'limit' bytes, that faults; its status. */
static int run(rlim_t limit, bool handled, pid_t *pid)
{
	*pid = fork();
	if (*pid == 0) {
		struct rlimit rl = { limit, RLIM_INFINITY };
		pthread_t t;
		setrlimit(RLIMIT_CORE, &rl);
		marker = MARKER;
		char *big = mmap(NULL, BIG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		(void)big;
		if (handled)
			signal(SIGSEGV, on_segv);
		pthread_create(&t, NULL, sleeper, NULL);
		usleep(10000);
		crash();
		_exit(1);
	}
	int status = 0;
	waitpid(*pid, &status, 0);
	return status;
}

static char *core_path(pid_t pid)
{
	static char path[64];
	snprintf(path, sizeof(path), "/var/crash/coretest.%d.core", (int)pid);
	return path;
}

/* Read the whole core; NULL if not there. */
static char *read_core(pid_t pid, size_t *len, struct stat *st)
{
	int fd = open(core_path(pid), O_RDONLY);
	if (fd < 0 || fstat(fd, st) < 0)
		return NULL;
	char *buf = malloc(st->st_size);
	if (buf && read(fd, buf, st->st_size) != st->st_size) {
		free(buf);
		buf = NULL;
	}
	close(fd);
	*len = st->st_size;
	return buf;
}

static void dumped(void)
{
	pid_t pid;
	int status = run(RLIM_INFINITY, false, &pid);
	check("it died of SIGSEGV, its core dumped",
	      WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV && WCOREDUMP(status));

	size_t len;
	struct stat st;
	char *c = read_core(pid, &len, &st);
	check("its core is in /var/crash, mode 0600", c && (st.st_mode & 0777) == 0600);
	if (!c)
		return;
	Elf64_Ehdr *eh = (Elf64_Ehdr *)c;
	check("an ELF core for this machine", len > sizeof(*eh) && !memcmp(eh->e_ident, ELFMAG, SELFMAG) &&
	      eh->e_type == ET_CORE && eh->e_machine == MACHINE);
	Elf64_Phdr *ph = (Elf64_Phdr *)(c + eh->e_phoff);

	/* The notes: one NT_PRSTATUS a thread, the faulting one first; NT_SIGINFO. */
	int threads = 0;
	uint64_t pc = 0, addr = 0;
	int signo = 0;
	for (int i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type != PT_NOTE)
			continue;
		for (size_t o = ph[i].p_offset; o + 12 <= ph[i].p_offset + ph[i].p_filesz; ) {
			uint32_t *n = (uint32_t *)(c + o);
			char *desc = c + o + 12 + ((n[0] + 3) & ~3u);
			if (n[2] == NT_PRSTATUS && threads++ == 0)
				memcpy(&pc, desc + PRSTATUS_REGS + PC * 8, 8);
			if (n[2] == 0x53494749) {               /* NT_SIGINFO */
				memcpy(&signo, desc, 4);
				memcpy(&addr, desc + 16, 8);
			}
			o += 12 + ((n[0] + 3) & ~3u) + ((n[1] + 3) & ~3u);
		}
	}
	check("two threads", threads == 2);
	check("the first one's pc is where it faulted",
	      pc >= (uintptr_t)crash && pc < (uintptr_t)crash_end);
	check("SIGSEGV at the address it wrote to", signo == SIGSEGV && addr == FAULT_ADDR);

	/* Its memory: the marker where it was; untouched memory as holes. */
	bool found = false;
	for (int i = 0; i < eh->e_phnum; i++) {
		uint64_t a = (uintptr_t)&marker;
		if (ph[i].p_type == PT_LOAD && a >= ph[i].p_vaddr && a + 8 <= ph[i].p_vaddr + ph[i].p_filesz &&
		    ph[i].p_offset + (a - ph[i].p_vaddr) + 8 <= len) {
			uint64_t v;
			memcpy(&v, c + ph[i].p_offset + (a - ph[i].p_vaddr), 8);
			found = v == MARKER;
		}
	}
	check("its memory: what it wrote", found);
	check("memory never touched takes no room", len > BIG && (uint64_t)st.st_blocks * 512 < BIG / 4);
	free(c);
	unlink(core_path(pid));
}

static void limits(void)
{
	pid_t pid;
	struct stat st;
	int status = run(0, false, &pid);
	check("no core limit: no core", WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV &&
	      !WCOREDUMP(status) && stat(core_path(pid), &st) < 0);
	status = run(64 * 1024, false, &pid);
	check("a core limit: the core cut short at it",
	      WCOREDUMP(status) && stat(core_path(pid), &st) == 0 && st.st_size == 64 * 1024);
	unlink(core_path(pid));
	status = run(RLIM_INFINITY, true, &pid);
	check("a fault handled: no core", WIFEXITED(status) && WEXITSTATUS(status) == 42 &&
	      stat(core_path(pid), &st) < 0);
}

int main(void)
{
	dumped();
	limits();
	printf("coretest: %d failed\n", failures);
	return failures != 0;
}
