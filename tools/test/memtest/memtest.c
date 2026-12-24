/*
 * memtest: memory objects (<sys/memobj.h>), shared memory.
 *
 * Mapping and its checks; two views of one object in one process; an
 * object shared with a child, which reads what we wrote and writes back;
 * read-only handles, which no one can map writable and which a write
 * through kills; mappings that outlive their handle, and handles their
 * mappings; and no memory lost after many objects come and go.  And
 * demand-zero memory: a large mapping costs nothing until touched, a
 * page touched (by us, or by the kernel for us) is zeroed, protection
 * holds for pages not touched yet.  Prints "memtest: N failed".
 */
#define _GNU_SOURCE             /* (memfd_create) */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>

#define PAGE 4096

static int failures;

static void check(const char *what, bool ok)
{
	if (!ok) {
		printf("FAIL %s\n", what);
		failures++;
	}
}

static uint64_t mem_free(void)
{
	struct sys_sysinfo si;
	sys_sysinfo(&si);
	return si.mem_free;
}

/* ------------------------------------------------------------ the child */

/* Given "mem" (read-write) and "ro": read what the parent wrote, answer. */
static int child_share(void)
{
	int rw = startup_handle("mem"), ro = startup_handle("ro");
	long size = sys_memobj_size(ro);
	char *in = (char *)sys_vm_map_obj(ro, 0, size, PROT_READ);
	char *out = (char *)sys_vm_map_obj(rw, PAGE, PAGE, PROT_READ | PROT_WRITE);
	if (size != 2 * PAGE || (long)in < 0 || (long)out < 0)
		return 1;
	if (strcmp(in, "from the parent") != 0)
		return 2;
	if (sys_vm_map_obj(ro, 0, PAGE, PROT_READ | PROT_WRITE) != -EPERM)
		return 3;
	/* A read-only handle stays read-only, whatever badge is asked for. */
	int again = sys_handle_dup(ro, 0);
	if (again < 0 || sys_vm_map_obj(again, 0, PAGE, PROT_READ | PROT_WRITE) != -EPERM)
		return 4;
	strcpy(out, "from the child");
	return 0;
}

/* Write through a read-only mapping: the kernel kills us. */
static int child_write_ro(void)
{
	int ro = startup_handle("ro");
	volatile char *p = (char *)sys_vm_map_obj(ro, 0, PAGE, PROT_READ);
	if ((long)p < 0)
		return 1;
	p[0] = 'x';
	return 2;
}

/* Write to a read-only page not touched yet: SIGSEGV, no permission (not "nothing there"). */
static volatile char *ro_page;

static void on_segv(int sig, siginfo_t *si, void *uc)
{
	(void)sig, (void)uc;
	_exit(si->si_code == SEGV_ACCERR && si->si_addr == ro_page ? 0 : 3);
}

static int child_write_untouched(void)
{
	struct sigaction sa = { .sa_sigaction = on_segv, .sa_flags = SA_SIGINFO };
	sigaction(SIGSEGV, &sa, NULL);
	ro_page = mmap(NULL, PAGE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (ro_page == MAP_FAILED)
		return 1;
	ro_page[0] = 'x';
	return 2;
}

/* Map the object and exit without unmapping or closing. */
static int child_exit_mapped(void)
{
	int rw = startup_handle("mem");
	char *p = (char *)sys_vm_map_obj(rw, 0, PAGE, PROT_READ | PROT_WRITE);
	if ((long)p < 0)
		return 1;
	p[100] = 'k';
	return 0;
}

/* ----------------------------------------------------------- the checks */

static void calls(void)
{
	check("an empty object is refused", sys_memobj_create(0) == -EINVAL);
	check("too large an object is refused", sys_memobj_create(MEMOBJ_MAX + 1) == -EINVAL);
	int h = sys_memobj_create(PAGE + 1);
	check("an object is made", h > 0);
	check("its size is rounded up to pages", sys_memobj_size(h) == 2 * PAGE);
	check("a misaligned offset is refused", sys_vm_map_obj(h, 100, PAGE, PROT_READ) == -EINVAL);
	check("a part past the end is refused",
	      sys_vm_map_obj(h, PAGE, 2 * PAGE, PROT_READ) == -EINVAL &&
	      sys_vm_map_obj(h, 3 * PAGE, PAGE, PROT_READ) == -EINVAL);
	check("nothing is refused", sys_vm_map_obj(h, 0, 0, PROT_READ) == -EINVAL);
	check("executable is refused",
	      sys_vm_map_obj(h, 0, PAGE, PROT_READ | PROT_EXEC) == -EINVAL);
	check("not a memory object", sys_memobj_size(0) == -EBADF &&
	      sys_vm_map_obj(9999, 0, PAGE, PROT_READ) == -EBADF);
	int ep = sys_endpoint_create();
	check("another kind of handle", sys_vm_map_obj(ep, 0, PAGE, PROT_READ) == -EBADF);
	sys_handle_close(ep);

	char *a = (char *)sys_vm_map_obj(h, 0, 2 * PAGE, PROT_READ | PROT_WRITE);
	char *b = (char *)sys_vm_map_obj(h, PAGE, PAGE, PROT_READ);
	check("mapped twice", (long)a > 0 && (long)b > 0 && a != b);
	if ((long)a > 0 && (long)b > 0) {
		bool zero = true;
		for (int i = 0; i < 2 * PAGE; i++)
			zero &= a[i] == 0;
		check("a new object is zeros", zero);
		strcpy(a + PAGE, "seen twice");
		check("a write through one view shows in the other", strcmp(b, "seen twice") == 0);
		check("unmapped", sys_vm_free(b, PAGE) == 0);
	}

	/* The handle closed first: the mapping keeps the memory. */
	check("closed while mapped", sys_handle_close(h) == 0);
	if ((long)a > 0) {
		strcpy(a, "still here");
		check("the mapping outlives the handle", strcmp(a, "still here") == 0);
		check("and goes", sys_vm_free(a, 2 * PAGE) == 0);
	}
}

static int spawn_child(char *self, const char *what, int rw, int ro)
{
	char *argv[] = { self, (char *)what, NULL };
	struct spawn_handle hs[2];
	int n = 0;
	if (rw > 0)
		hs[n++] = (struct spawn_handle){ "mem", rw };
	if (ro > 0)
		hs[n++] = (struct spawn_handle){ "ro", ro };
	struct spawn_opts opts = { .handles = hs, .nhandles = n };
	int p = spawnv(self, argv, &opts);
	return p < 0 ? -1 : proc_wait(p);
}

static void sharing(char *self)
{
	int h = sys_memobj_create(2 * PAGE);
	char *p = (char *)sys_vm_map_obj(h, 0, 2 * PAGE, PROT_READ | PROT_WRITE);
	if (h < 0 || (long)p < 0) {
		check("an object to share", false);
		return;
	}
	int ro = sys_handle_dup(h, MEMOBJ_RDONLY);
	check("a read-only handle", ro > 0);
	check("which maps only read-only",
	      sys_vm_map_obj(ro, 0, PAGE, PROT_READ | PROT_WRITE) == -EPERM);

	strcpy(p, "from the parent");
	int st = spawn_child(self, "share", h, ro);
	check("the child read what we wrote, and its read-only handle stayed so",
	      WIFEXITED(st) && WEXITSTATUS(st) == 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st))
		printf("child: status %#x\n", st);
	check("and we read what it wrote", strcmp(p + PAGE, "from the child") == 0);

	st = spawn_child(self, "write-ro", 0, ro);
	check("writing through a read-only mapping kills",
	      WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV);
	check("and writes nothing", p[0] == 'f');

	st = spawn_child(self, "exit-mapped", h, 0);
	check("a child exits with it mapped", WIFEXITED(st) && WEXITSTATUS(st) == 0);
	check("and what it wrote stays", p[100] == 'k');
	sys_vm_free(p, 2 * PAGE);
	sys_handle_close(ro);
	sys_handle_close(h);
}

/* Growing an object; memfd_create and mmap. */
static void growing(void)
{
	int h = sys_memobj_create(PAGE);
	char *a = (char *)sys_vm_map_obj(h, 0, PAGE, PROT_READ | PROT_WRITE);
	strcpy(a, "before");
	check("an object grows", sys_memobj_resize(h, 3 * PAGE + 1) == 0 &&
				 sys_memobj_size(h) == 4 * PAGE);
	check("and never shrinks", sys_memobj_resize(h, PAGE) == 0 &&
				   sys_memobj_size(h) == 4 * PAGE);
	check("what was mapped stays", strcmp(a, "before") == 0);
	char *b = (char *)sys_vm_map_obj(h, 0, 4 * PAGE, PROT_READ);
	bool zero = true;
	for (int i = PAGE; i < 4 * PAGE; i++)
		zero &= b[i] == 0;
	check("the same pages, and new ones of zeros", (long)b > 0 &&
	      strcmp(b, "before") == 0 && zero);
	int ro = sys_handle_dup(h, MEMOBJ_RDONLY);
	check("a read-only handle does not grow it", sys_memobj_resize(ro, 8 * PAGE) == -EPERM);
	check("nor does too much", sys_memobj_resize(h, MEMOBJ_MAX + 1) == -EINVAL);
	sys_vm_free(a, PAGE);
	sys_vm_free(b, 4 * PAGE);
	sys_handle_close(ro);
	sys_handle_close(h);

	int fd = memfd_create("pool", MFD_CLOEXEC);
	struct stat st;
	check("a memfd", fd >= 0 && fstat(fd, &st) == 0 && st.st_size == 0);
	check("an empty one maps nothing",
	      mmap(NULL, PAGE, PROT_READ, MAP_SHARED, fd, 0) == MAP_FAILED);
	check("ftruncate sizes it", ftruncate(fd, 2 * PAGE) == 0 && fstat(fd, &st) == 0 &&
				    st.st_size == 2 * PAGE);
	char *p = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	check("it maps", p != MAP_FAILED);
	check("not copy on write",
	      mmap(NULL, PAGE, PROT_READ, MAP_PRIVATE, fd, 0) == MAP_FAILED && errno == EINVAL);
	check("and grows", ftruncate(fd, 4 * PAGE) == 0 && ftruncate(fd, PAGE) < 0);
	char *q = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 2 * PAGE);
	check("its new part maps", q != MAP_FAILED);
	if (p != MAP_FAILED && q != MAP_FAILED) {
		strcpy(p, "pool");
		check("the object is the descriptor's handle", fd_handle(fd) > 0 &&
		      strcmp((char *)sys_vm_map_obj(fd_handle(fd), 0, PAGE, PROT_READ), "pool") == 0);
		check("unmapped", munmap(p, 2 * PAGE) == 0 && munmap(q, 2 * PAGE) == 0);
	}
	check("a memfd is not written like a file", write(fd, "x", 1) < 0);
	close(fd);
	char *anon = mmap(NULL, 3 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check("anonymous memory", anon != MAP_FAILED && anon[2 * PAGE] == 0 &&
				  munmap(anon, 3 * PAGE) == 0);
}

/* Many objects made, mapped and dropped (in both orders): no memory lost. */
static void lifetime(void)
{
	const size_t size = 1 << 20;
	int warm = sys_memobj_create(size);     /* the kernel's tables, grown once */
	sys_handle_close(warm);
	uint64_t before = mem_free();
	for (int i = 0; i < 200; i++) {
		int h = sys_memobj_create(size);
		char *p = (char *)sys_vm_map_obj(h, 0, size, PROT_READ | PROT_WRITE);
		if (h < 0 || (long)p < 0) {
			check("200 objects of 1 MiB", false);
			return;
		}
		p[size - 1] = 1;
		if (i % 2) {
			sys_handle_close(h);
			sys_vm_free(p, size);
		} else {
			sys_vm_free(p, size);
			sys_handle_close(h);
		}
	}
	uint64_t after = mem_free();
	check("200 objects of 1 MiB come and go, and no memory is lost", after + 16 * PAGE >= before);
	if (after + 16 * PAGE < before)
		printf("lost %llu KiB\n", (unsigned long long)(before - after) / 1024);
}

/* ---------------------------------------------------------- demand zero */

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000ull + ts.tv_nsec / 1000000;
}

static uint64_t resident(void)
{
	struct proc_info pi;
	return sys_proc_info(getpid() - 1, &pi) == getpid() ? pi.resident : 0;
}

static void demand_zero(char *self)
{
	const size_t big = 1ul << 30;
	uint64_t free0 = mem_free(), rss0 = resident(), t0 = now_ms();
	char *p = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	uint64_t took = now_ms() - t0;
	if (p == MAP_FAILED) {
		check("map 1 GiB", false);
		return;
	}
	check("1 GiB is mapped at once", took < 100);
	check("and costs no memory until touched",
	      free0 - mem_free() < (1 << 20) && resident() - rss0 < (1 << 20));

	bool zero = true;
	for (int i = 0; i < 16; i++) {
		zero &= p[i * (big / 16)] == 0;
		p[i * (big / 16) + 1] = 'x';
	}
	check("a page touched is zeroed", zero);
	check("and in memory, a page each", resident() - rss0 >= 16 * PAGE &&
	      resident() - rss0 < (1 << 20));

	/* The kernel writing for us: a read into pages not touched yet. */
	int fds[2];
	char *in = p + 100 * PAGE - 3;  /* (across two pages) */
	pipe(fds);
	write(fds[1], "across", 6);
	check("the kernel fills pages not touched yet", read(fds[0], in, 6) == 6 &&
	      memcmp(in, "across", 6) == 0);
	close(fds[0]);
	close(fds[1]);
	volatile uint32_t *word = (uint32_t *)(p + 200 * PAGE);
	check("a shared futex on a page not touched yet",
	      sys_futex(word, FUTEX_WAKE, 1, 0, NULL, 0) == 0);

	/* Protection changed on pages not touched yet holds when they are. */
	check("mprotect on pages not touched yet",
	      mprotect(p + 300 * PAGE, 2 * PAGE, PROT_NONE) == 0 &&
	      mprotect(p + 300 * PAGE, 2 * PAGE, PROT_READ | PROT_WRITE) == 0);
	p[300 * PAGE] = 'y';
	int proc = spawnv(self, (char *[]){ self, "write-untouched", NULL }, NULL);
	check("a write to a read-only page not touched yet: SIGSEGV, SEGV_ACCERR",
	      proc >= 0 && (proc_wait(proc) & 0xffff) == 0);

	t0 = now_ms();
	munmap(p, big);
	took = now_ms() - t0;
	check("unmapped at once, too", took < 100);
	check("and its pages are free again", mem_free() + (1 << 20) >= free0 &&
	      resident() <= rss0 + PAGE);
}

int main(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "write-untouched") == 0)
		return child_write_untouched();
	if (argc == 2 && strcmp(argv[1], "share") == 0)
		return child_share();
	if (argc == 2 && strcmp(argv[1], "write-ro") == 0)
		return child_write_ro();
	if (argc == 2 && strcmp(argv[1], "exit-mapped") == 0)
		return child_exit_mapped();
	calls();
	sharing(argv[0]);
	growing();
	lifetime();
	demand_zero(argv[0]);
	printf("memtest: %d failed\n", failures);
	return failures != 0;
}
