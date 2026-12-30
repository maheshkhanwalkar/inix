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
 * holds for pages not touched yet.  And discardable objects: copied in
 * and out, never mapped, and their pages taken back when memory runs
 * out, rather than a process failing.  And copies of objects
 * (vm_map_copy, as programs and libraries are mapped): read, they are
 * the object's pages, costing nothing; written, a page is copied, the
 * object left alone, in a forked child too.  And files mapped privately,
 * whose server gives their contents as an object to copy (a disk file's):
 * mapped twice for the cost of once, written privately, and a write to
 * the file seen by the next mapping but not by those before.  And
 * memfds as Wayland uses them: written like files, sealed, passed over
 * a socket and mapped there, shared and privately, and a mapping of one
 * made longer when it is (mremap).  And pages let go (madvise's
 * MADV_DONTNEED, as jemalloc purges): anonymous ones zero again, a
 * forked child's without its parent's, a memfd's kept by the memfd, a
 * private copy's the memfd's again.  Prints "memtest: N failed".
 */
#define _GNU_SOURCE             /* (memfd_create) */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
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
	check("an empty object is refused", sys_memobj_create(0, 0) == -EINVAL);
	check("too large an object is refused", sys_memobj_create(MEMOBJ_MAX + 1, 0) == -EINVAL);
	int h = sys_memobj_create(PAGE + 1, 0);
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
	int h = sys_memobj_create(2 * PAGE, 0);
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
	int h = sys_memobj_create(PAGE, 0);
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
	check("and grows", ftruncate(fd, 4 * PAGE) == 0 && ftruncate(fd, PAGE) < 0);
	char *q = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 2 * PAGE);
	check("its new part maps", q != MAP_FAILED);
	if (p != MAP_FAILED && q != MAP_FAILED) {
		strcpy(p, "pool");
		check("the object is the descriptor's handle", fd_handle(fd) > 0 &&
		      strcmp((char *)sys_vm_map_obj(fd_handle(fd), 0, PAGE, PROT_READ), "pool") == 0);
		check("unmapped", munmap(p, 2 * PAGE) == 0 && munmap(q, 2 * PAGE) == 0);
	}
	close(fd);
	char *anon = mmap(NULL, 3 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check("anonymous memory", anon != MAP_FAILED && anon[2 * PAGE] == 0 &&
				  munmap(anon, 3 * PAGE) == 0);

	/* mremap, as Wayland's pools grow: the memfd longer, then its mapping. */
	fd = memfd_create("pool", MFD_CLOEXEC);
	ftruncate(fd, PAGE);
	p = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	strcpy(p, "kept");
	ftruncate(fd, 3 * PAGE);
	check("a mapping does not grow in place",
	      mremap(p, PAGE, 3 * PAGE, 0) == MAP_FAILED && errno == ENOMEM);
	q = mremap(p, PAGE, 3 * PAGE, MREMAP_MAYMOVE);
	check("but moved", q != MAP_FAILED && strcmp(q, "kept") == 0);
	if (q != MAP_FAILED) {
		strcpy(q + 2 * PAGE, "grown");
		char got[8] = "";
		check("its new part is the memfd's", pread(fd, got, 6, 2 * PAGE) == 6 &&
						     strcmp(got, "grown") == 0);
		check("nor past its end", mremap(q, 3 * PAGE, 4 * PAGE, MREMAP_MAYMOVE) == MAP_FAILED &&
					  errno == EINVAL);
		check("and shorter, in place", mremap(q, 3 * PAGE, PAGE, 0) == q &&
					       munmap(q, PAGE) == 0);
	}
	close(fd);
	anon = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check("anonymous memory does not grow (it is copied)",
	      mremap(anon, PAGE, 2 * PAGE, MREMAP_MAYMOVE) == MAP_FAILED && errno == ENOMEM &&
	      munmap(anon, PAGE) == 0);
}

/* madvise(MADV_DONTNEED): the pages go, and what is read after is as on Linux. */
static void discarding(void)
{
	char *anon = mmap(NULL, 3 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (anon == MAP_FAILED) {
		check("discarding: mapped", false);
		return;
	}
	memset(anon, 'a', 3 * PAGE);
	check("a page let go", madvise(anon + PAGE, PAGE, MADV_DONTNEED) == 0);
	check("is zero again, and the rest kept", anon[PAGE] == 0 && anon[2 * PAGE - 1] == 0 &&
						  anon[PAGE - 1] == 'a' && anon[2 * PAGE] == 'a');
	anon[PAGE] = 'b';
	check("and written again", anon[PAGE] == 'b');
	check("MADV_FREE likewise", madvise(anon, PAGE, MADV_FREE) == 0 && anon[0] == 0);

	/* A forked child's page, shared copy on write: its own let go, not ours. */
	pid_t pid = fork();
	if (pid == 0)
		_exit(madvise(anon, 3 * PAGE, MADV_DONTNEED) == 0 && anon[2 * PAGE] == 0 ? 0 : 1);
	int status = -1;
	waitpid(pid, &status, 0);
	check("a child's pages let go, zero to it", WIFEXITED(status) && WEXITSTATUS(status) == 0);
	check("but not its parent's", anon[2 * PAGE] == 'a' && anon[PAGE] == 'b');
	check("not past the mapping", munmap(anon + 2 * PAGE, PAGE) == 0 &&
				      madvise(anon, 3 * PAGE, MADV_DONTNEED) == -1 && errno == ENOMEM);
	munmap(anon, 2 * PAGE);

	/* A memfd's pages are the memfd's: a shared mapping's stay; a private one's are its again. */
	int fd = memfd_create("purged", MFD_CLOEXEC);
	ftruncate(fd, PAGE);
	char *shared = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	char *private = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	if (shared != MAP_FAILED && private != MAP_FAILED) {
		strcpy(shared, "kept");
		strcpy(private, "mine");
		check("a memfd's shared pages are kept", madvise(shared, PAGE, MADV_DONTNEED) == 0 &&
							 strcmp(shared, "kept") == 0);
		check("a private copy's are the memfd's again",
		      madvise(private, PAGE, MADV_DONTNEED) == 0 && strcmp(private, "kept") == 0);
	} else {
		check("discarding: memfd mapped", false);
	}
	munmap(shared, PAGE);
	munmap(private, PAGE);
	close(fd);
}

/* Send fd over a local socket (SCM_RIGHTS), with a byte. */
static bool send_fd(int sock, int fd)
{
	char byte = 'f', buf[CMSG_SPACE(sizeof(int))] = { 0 };
	struct iovec iov = { &byte, 1 };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1,
			     .msg_control = buf, .msg_controllen = sizeof(buf) };
	struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &fd, sizeof(int));
	return sendmsg(sock, &mh, 0) == 1;
}

static int recv_fd(int sock)
{
	char byte, buf[CMSG_SPACE(sizeof(int))];
	struct iovec iov = { &byte, 1 };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1,
			     .msg_control = buf, .msg_controllen = sizeof(buf) };
	int fd = -1;
	if (recvmsg(sock, &mh, 0) == 1 && CMSG_FIRSTHDR(&mh))
		memcpy(&fd, CMSG_DATA(CMSG_FIRSTHDR(&mh)), sizeof(int));
	return fd;
}

/*
 * memfds as Wayland uses them: written like files, sealed, passed over
 * a socket and mapped there (shared: a client's buffers; private: a
 * keyboard map).
 */
static void memfds(void)
{
	int fd = memfd_create("wl_shm", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	char buf[16];
	struct stat st;

	check("memfd: written like a file", write(fd, "hello", 5) == 5 &&
	      fstat(fd, &st) == 0 && st.st_size == PAGE);
	check("memfd: and read", lseek(fd, 0, SEEK_SET) == 0 && read(fd, buf, sizeof(buf)) == 16 &&
	      memcmp(buf, "hello\0", 6) == 0);
	check("memfd: pwrite, pread", pwrite(fd, "xyz", 3, PAGE + 10) == 3 &&
	      fstat(fd, &st) == 0 && st.st_size == 2 * PAGE &&
	      pread(fd, buf, 3, PAGE + 10) == 3 && memcmp(buf, "xyz", 3) == 0);
	check("memfd: read at the end", lseek(fd, 0, SEEK_END) == 2 * PAGE &&
	      read(fd, buf, 1) == 0);
	check("memfd: posix_fallocate grows it",
	      posix_fallocate(fd, 0, 3 * PAGE) == 0 && fstat(fd, &st) == 0 &&
	      st.st_size == 3 * PAGE);
	check("memfd: and keeps it", posix_fallocate(fd, 0, PAGE) == 0 &&
	      fstat(fd, &st) == 0 && st.st_size == 3 * PAGE);

	check("memfd: never shrinks, sealed so",
	      (fcntl(fd, F_GET_SEALS) & (F_SEAL_SHRINK | F_SEAL_GROW)) == F_SEAL_SHRINK);
	check("memfd: F_SEAL_WRITE is not had",
	      fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) < 0 && errno == EINVAL);
	check("memfd: sealed against growing", fcntl(fd, F_ADD_SEALS, F_SEAL_GROW) == 0 &&
	      ftruncate(fd, 4 * PAGE) < 0 && errno == EPERM &&
	      pwrite(fd, "x", 1, 3 * PAGE) < 0 && errno == EPERM);
	check("memfd: but written within", pwrite(fd, "x", 1, 3 * PAGE - 1) == 1);
	check("memfd: the seals sealed", fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL) == 0 &&
	      fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) < 0 && errno == EPERM);
	int plain = memfd_create("plain", 0);
	check("memfd: without MFD_ALLOW_SEALING, no seals", (fcntl(plain, F_GET_SEALS) & F_SEAL_SEAL) &&
	      fcntl(plain, F_ADD_SEALS, F_SEAL_GROW) < 0 && errno == EPERM);
	close(plain);

	/* Private mappings: copies, written without changing the memfd. */
	char *priv = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	check("memfd: a private mapping", priv != MAP_FAILED && memcmp(priv, "hello", 5) == 0);
	if (priv != MAP_FAILED) {
		priv[0] = 'J';
		check("memfd: copy on write", pread(fd, buf, 1, 0) == 1 && buf[0] == 'h');
		munmap(priv, PAGE);
	}

	/* Passed to a child over a socket: what each writes the other sees. */
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
		check("memfd: a socket pair", false);
		close(fd);
		return;
	}
	char *p = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	pid_t pid = fork();
	if (pid == 0) {
		close(sv[0]);
		int got = recv_fd(sv[1]);
		char *q = mmap(NULL, 3 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, got, 0);
		char *k = mmap(NULL, PAGE, PROT_READ, MAP_PRIVATE, got, 0);   /* (a keymap's way) */
		int ok = got >= 0 && q != MAP_FAILED && k != MAP_FAILED &&
			 strcmp(q, "from the parent") == 0 && strcmp(k, "from the parent") == 0 &&
			 q[3 * PAGE - 1] == 'x' && (fcntl(got, F_GET_SEALS) & F_SEAL_SHRINK);
		if (ok)
			strcpy(q + 100, "from the child");
		write(sv[1], ok ? "y" : "n", 1);
		_exit(0);
	}
	close(sv[1]);
	strcpy(p, "from the parent");
	char answer = 0;
	check("memfd: sent over a socket", send_fd(sv[0], fd));
	check("memfd: the child mapped it, shared and private",
	      read(sv[0], &answer, 1) == 1 && answer == 'y');
	check("memfd: and we see what it wrote", strcmp(p + 100, "from the child") == 0);
	waitpid(pid, NULL, 0);
	close(sv[0]);
	munmap(p, PAGE);
	close(fd);

	int ro = open("/tmp", O_RDONLY);        /* (not a memfd) */
	check("seals are a memfd's", fcntl(ro, F_GET_SEALS) < 0 && errno == EINVAL);
	close(ro);
}

/* Many objects made, mapped and dropped (in both orders): no memory lost. */
static void lifetime(void)
{
	const size_t size = 1 << 20;
	int warm = sys_memobj_create(size, 0);     /* the kernel's tables, grown once */
	sys_handle_close(warm);
	uint64_t before = mem_free();
	for (int i = 0; i < 200; i++) {
		int h = sys_memobj_create(size, 0);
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

/* -------------------------------------------------------------- copies */

static void copies(void)
{
	/* An object of four pages, each starting with its number. */
	int h = sys_memobj_create(4 * PAGE, 0), ro = sys_handle_dup(h, MEMOBJ_RDONLY);
	char *obj = (char *)sys_vm_map_obj(h, 0, 4 * PAGE, PROT_READ | PROT_WRITE);
	if (h < 0 || ro < 0 || (long)obj < 0) {
		check("an object to copy", false);
		return;
	}
	for (int i = 0; i < 4; i++)
		snprintf(obj + i * PAGE, PAGE, "page %d", i);

	check("copy: a bad offset", sys_vm_map_copy(h, 100, PAGE, PROT_READ, NULL) == -EINVAL &&
	      sys_vm_map_copy(h, 5 * PAGE, PAGE, PROT_READ, NULL) == -EINVAL);
	check("copy: a bad protection", sys_vm_map_copy(h, 0, PAGE, 8, NULL) == -EINVAL);
	int d = sys_memobj_create(PAGE, MEMOBJ_DISCARDABLE);
	check("copy: not of a discardable object",
	      sys_vm_map_copy(d, 0, PAGE, PROT_READ, NULL) == -EINVAL);
	sys_handle_close(d);

	/* Read: the object's pages (from page 1), zeroes past its end. */
	char *c = (char *)sys_vm_map_copy(ro, PAGE, 5 * PAGE, PROT_READ | PROT_WRITE, NULL);
	check("copy: of a read-only handle, writable", (long)c > 0);
	if ((long)c < 0)
		return;
	check("copy: reads the object", strcmp(c, "page 1") == 0 &&
	      strcmp(c + 2 * PAGE, "page 3") == 0);
	check("copy: zeroes past the object's end", c[3 * PAGE] == 0 && c[5 * PAGE - 1] == 0);
	obj[PAGE + 10] = 'u';
	check("copy: a page not written is the object's", c[10] == 'u');

	/* Written: a copy of the page, the object untouched. */
	strcpy(c, "mine");
	check("copy: a write copies the page", strcmp(c, "mine") == 0 &&
	      strcmp(obj + PAGE, "page 1") == 0);
	obj[PAGE + 20] = 'v';
	check("copy: and the object's later writes are not seen there", c[20] != 'v');
	c[3 * PAGE] = 'z';
	check("copy: past the end, written", c[3 * PAGE] == 'z');

	/* A forked child writes too: its copies, not ours or the object's. */
	fflush(stdout);
	pid_t pid = fork();
	if (pid == 0) {
		bool ok = strcmp(c, "mine") == 0 && strcmp(c + PAGE, "page 2") == 0;
		strcpy(c, "child");
		strcpy(c + PAGE, "child 2");
		_exit(ok ? 0 : 1);
	}
	int status = -1;
	waitpid(pid, &status, 0);
	check("copy: a forked child sees ours, and writes its own",
	      WIFEXITED(status) && WEXITSTATUS(status) == 0 && strcmp(c, "mine") == 0 &&
	      strcmp(c + PAGE, "page 2") == 0 && strcmp(obj + 2 * PAGE, "page 2") == 0);

	/* Read-only, made writable; a part unmapped. */
	char *r = (char *)sys_vm_map_copy(h, 0, 4 * PAGE, PROT_READ, NULL);
	check("copy: read-only", (long)r > 0 && strcmp(r + 3 * PAGE, "page 3") == 0);
	check("copy: made writable, written", mprotect(r, 2 * PAGE, PROT_READ | PROT_WRITE) == 0);
	strcpy(r + PAGE, "written");
	check("copy: and the object untouched", strcmp(obj + PAGE, "page 1") == 0);
	check("copy: a part unmapped, the rest stays", munmap(r + PAGE, PAGE) == 0 &&
	      strcmp(r, "page 0") == 0 && strcmp(r + 2 * PAGE, "page 2") == 0);
	munmap(r, 4 * PAGE);
	munmap(c, 5 * PAGE);

	/* A big object read through copies costs nothing more; all of it is freed. */
	munmap(obj, 4 * PAGE);
	sys_handle_close(ro);
	sys_handle_close(h);
	const size_t big = 16 << 20;
	uint64_t free0 = mem_free();
	h = sys_memobj_create(big, 0);
	uint64_t free1 = mem_free();
	char *a = (char *)sys_vm_map_copy(h, 0, big, PROT_READ, NULL);
	char *b = (char *)sys_vm_map_copy(h, 0, big, PROT_READ, NULL);
	long sum = 0;
	for (size_t off = 0; (long)a > 0 && (long)b > 0 && off < big; off += PAGE)
		sum += a[off] + b[off];
	check("copy: read, two copies cost no more memory",
	      (long)a > 0 && sum == 0 && free1 - mem_free() < (1 << 20));
	munmap(a, big);
	munmap(b, big);
	sys_handle_close(h);
	check("copy: and the object is freed after", mem_free() + (1 << 20) >= free0);
}

/* A file of n pages, page i holding "file i" (and v at its end). */
static bool write_pages(const char *path, int n, char v)
{
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	static char page[PAGE];
	bool ok = fd >= 0;
	for (int i = 0; ok && i < n; i++) {
		memset(page, 0, PAGE);
		snprintf(page, PAGE, "file %d", i);
		page[PAGE - 1] = v;
		ok = write(fd, page, PAGE) == PAGE;
	}
	if (fd >= 0)
		close(fd);
	return ok;
}

static char *map_file(const char *path, size_t len, int prot)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return MAP_FAILED;
	char *p = mmap(NULL, len, prot, MAP_PRIVATE, fd, 0);
	close(fd);
	return p;
}

static void file_copies(void)
{
	const char *path = "/tmp/memtest.map";
	const int n = 1024;                     /* (4 MiB) */
	if (!write_pages(path, n, 'a')) {
		check("a file to map", false);
		return;
	}
	uint64_t free0 = mem_free();
	char *a = map_file(path, n * PAGE, PROT_READ);
	char *b = map_file(path, (n + 2) * PAGE, PROT_READ | PROT_WRITE);
	if (a == MAP_FAILED || b == MAP_FAILED) {
		check("file: mapped", false);
		return;
	}
	long sum = 0;
	for (int i = 0; i < n; i++)
		sum += a[i * PAGE + PAGE - 1] + b[i * PAGE + PAGE - 1];
	check("file: mapped, read", sum == 2l * n * 'a' && strcmp(a + 7 * PAGE, "file 7") == 0);
	check("file: twice, for the cost of once (its object)",
	      free0 - mem_free() < (uint64_t)n * PAGE + (1 << 20));
	check("file: past its end, zeroes", b[n * PAGE] == 0 && b[(n + 2) * PAGE - 1] == 0);

	strcpy(b + 3 * PAGE, "private");
	char check3[8] = "";
	int fd = open(path, O_RDONLY);
	pread(fd, check3, 7, 3 * PAGE);
	close(fd);
	check("file: written privately, the file and the other mapping untouched",
	      strcmp(b + 3 * PAGE, "private") == 0 && strcmp(a + 3 * PAGE, "file 3") == 0 &&
	      strcmp(check3, "file 3") == 0);

	/* The file rewritten (the same size): the next mapping sees it, these do not. */
	write_pages(path, n, 'b');
	char *c = map_file(path, n * PAGE, PROT_READ);
	check("file: rewritten, a new mapping sees it", c != MAP_FAILED &&
	      c[5 * PAGE + PAGE - 1] == 'b');
	check("file: and the old mappings keep what they had",
	      a[5 * PAGE + PAGE - 1] == 'a' && b[5 * PAGE + PAGE - 1] == 'a');
	munmap(a, n * PAGE);
	munmap(b, (n + 2) * PAGE);
	if (c != MAP_FAILED)
		munmap(c, n * PAGE);

	/* Truncated: shorter, then mapped again. */
	truncate(path, PAGE + 10);
	c = map_file(path, 2 * PAGE, PROT_READ);
	check("file: truncated, mapped again", c != MAP_FAILED && strcmp(c, "file 0") == 0 &&
	      strcmp(c + PAGE, "file 1") == 0 && c[2 * PAGE - 1] == 0);
	if (c != MAP_FAILED)
		munmap(c, 2 * PAGE);
	unlink(path);
}

/* -------------------------------------------------------- discardable */

static uint64_t mem_cached(void)
{
	struct sys_sysinfo si;
	sys_sysinfo(&si);
	return (uint64_t)si.mem_cached_kib << 10;
}

static void discardable_calls(void)
{
	char buf[PAGE], out[PAGE];
	int h = sys_memobj_create(4 * PAGE, MEMOBJ_DISCARDABLE);

	check("a discardable object", h >= 0);
	check("starts with no pages", sys_memobj_read(h, 0, buf, 10) == -ENOENT);
	check("a page not there cannot be written in part",
	      sys_memobj_write(h, PAGE, "x", 1, 0) == -ENOENT);
	memset(buf, 'a', PAGE);
	check("a page written whole is there",
	      sys_memobj_write(h, PAGE, buf, PAGE, MEMOBJ_FILL) == 0 &&
	      sys_memobj_read(h, PAGE, out, PAGE) == 0 && memcmp(buf, out, PAGE) == 0);
	check("and may be written in part",
	      sys_memobj_write(h, PAGE + 10, "bc", 2, 0) == 0 &&
	      sys_memobj_read(h, PAGE + 9, out, 4) == 0 && memcmp(out, "abca", 4) == 0);
	check("a range with a page not there is not read",
	      sys_memobj_read(h, PAGE - 1, out, 2) == -ENOENT);
	check("a part filled: the rest of its page is zero",
	      sys_memobj_write(h, 2 * PAGE, "z", 1, MEMOBJ_FILL) == 0 &&
	      sys_memobj_read(h, 2 * PAGE, out, 2) == 0 && out[0] == 'z' && out[1] == 0);
	check("past the end is refused", sys_memobj_read(h, 4 * PAGE - 1, out, 2) == -EINVAL &&
	      sys_memobj_write(h, 4 * PAGE, buf, 1, MEMOBJ_FILL) == -EINVAL);
	check("it is never mapped", sys_vm_map_obj(h, 0, PAGE, PROT_READ) == -EINVAL);
	check("nor resized", sys_memobj_resize(h, 8 * PAGE) == -EINVAL);
	check("too large is refused",
	      sys_memobj_create(MEMOBJ_DISCARD_MAX + 1, MEMOBJ_DISCARDABLE) == -EINVAL &&
	      sys_memobj_create(PAGE, 0x100) == -EINVAL);
	int ro = sys_handle_dup(h, MEMOBJ_RDONLY);
	check("a read-only handle reads, and does not write",
	      sys_memobj_read(ro, PAGE, out, 1) == 0 &&
	      sys_memobj_write(ro, PAGE, buf, PAGE, MEMOBJ_FILL) == -EPERM);
	sys_handle_close(ro);
	sys_handle_close(h);

	/* An ordinary object is read and written so too. */
	h = sys_memobj_create(PAGE, 0);
	check("an ordinary object is copied in and out too",
	      sys_memobj_write(h, 5, "hi", 2, 0) == 0 && sys_memobj_read(h, 4, out, 4) == 0 &&
	      memcmp(out, "\0hi\0", 4) == 0);
	sys_handle_close(h);
}

/*
 * Half of free memory in a discardable object (at most the largest),
 * then as much anonymous memory touched as leaves room for only half
 * the object: only if the kernel takes back pages of it does that work
 * (else SIGBUS).  The pages left hold what was written.
 */
static void discardable_reclaim(void)
{
	uint64_t free0 = mem_free();
	size_t size = free0 / 2 / PAGE * PAGE, n = size / PAGE;
	if (size > MEMOBJ_DISCARD_MAX)
		size = MEMOBJ_DISCARD_MAX, n = size / PAGE;
	int h = sys_memobj_create(size, MEMOBJ_DISCARDABLE);
	char page[PAGE];
	bool ok = h >= 0;

	uint64_t cached0 = mem_cached();
	for (size_t i = 0; i < n && ok; i++) {
		memset(page, (char)i, PAGE);
		memcpy(page, &i, sizeof(i));
		ok = sys_memobj_write(h, i * PAGE, page, PAGE, MEMOBJ_FILL) == 0;
	}
	check("half of free memory filled, discardable", ok);
	check("and counted as cache", mem_cached() >= cached0 + size / 2);

	size_t anon = (free0 - size / 2) / PAGE * PAGE;
	char *p = mmap(NULL, anon, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	check("the rest of memory mapped", p != MAP_FAILED);
	if (p == MAP_FAILED)
		return;
	for (size_t off = 0; off < anon; off += PAGE)
		p[off] = 1;                     /* (SIGBUS if no page) */
	check("and touched: the kernel took back pages", 1);

	size_t gone = 0, bad = 0;
	for (size_t i = 0; i < n; i++) {
		size_t v;
		long r = sys_memobj_read(h, i * PAGE, page, PAGE);
		memcpy(&v, page, sizeof(v));
		if (r == -ENOENT)
			gone++;
		else if (r != 0 || v != i || page[PAGE - 1] != (char)i)
			bad++;
	}
	check("pages were taken back", gone >= n / 4);
	check("and the rest hold what was written", bad == 0);
	if (gone < n / 4 || bad)
		printf("%zu of %zu pages taken back, %zu wrong\n", gone, n, bad);
	munmap(p, anon);
	sys_handle_close(h);
	uint64_t free1 = mem_free();
	/* (Less the page tables the mapping needed: they stay until the process exits.) */
	check("and all is free again", free1 + (32 << 20) >= free0);
	if (free1 + (32 << 20) < free0)
		printf("%llu KiB missing\n", (unsigned long long)(free0 - free1) >> 10);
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
	discarding();
	memfds();
	lifetime();
	demand_zero(argv[0]);
	copies();
	file_copies();
	discardable_calls();
	discardable_reclaim();
	printf("memtest: %d failed\n", failures);
	return failures != 0;
}
