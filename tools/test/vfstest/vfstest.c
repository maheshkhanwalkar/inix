/*
 * vfstest: the VFS while a file system hangs, for make test (as root).
 * We mount a file system of our own at /hang that keeps the requests it
 * gets unanswered until we let them go, and check that the rest of the
 * name space goes on meanwhile.  One line per check, "ok" or "FAIL",
 * then "vfstest: N failed".
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/thread.h>

#define STUCK 6                 /* requests left hanging at once */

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

/* ------------------------------------------- a file system that hangs */

static int fs_ep;
static uint64_t held[STUCK + 2];
static volatile int nheld;

/* Keep every request unanswered, but for unmounting, which we allow. */
static void hang_fs(void *arg)
{
	static char buf[IPC_MAX_BULK];
	(void)arg;
	for (;;) {
		struct ipc_msg m = { .rbuf = buf, .rmax = sizeof(buf) };
		if (ipc_recv(fs_ep, &m) < 0)
			continue;
		if (IPC_LABEL(m.tag) == VFS_UNMOUNT)
			ipc_reply(m.token, &(struct ipc_msg){ .w = { 0 } });
		else if (nheld < (int)(sizeof(held) / sizeof(held[0])))
			held[__atomic_fetch_add(&nheld, 1, __ATOMIC_SEQ_CST)] = m.token;
	}
}

/* Answer what was held: EIO. */
static void let_go(void)
{
	for (int i = 0; i < nheld; i++)
		ipc_reply(held[i], &(struct ipc_msg){ .w = { -EIO } });
	nheld = 0;
}

/* Wait until n requests are held (a second at most). */
static bool held_by_now(int n)
{
	for (int i = 0; i < 100 && nheld < n; i++)
		ms_sleep(10);
	return nheld >= n;
}

/* ------------------------------------------------- clients of /hang */

static volatile int done, eio;

static void stuck_client(void *arg)
{
	struct stat st;
	(void)arg;
	if (stat("/hang/file", &st) < 0 && errno == EIO)
		__atomic_add_fetch(&eio, 1, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&done, 1, __ATOMIC_SEQ_CST);
}

static bool done_by_now(int n)
{
	for (int i = 0; i < 100 && done < n; i++)
		ms_sleep(10);
	return done >= n;
}

/* The rest of the name space, while /hang hangs: quickly. */
static bool others_go_on(void)
{
	struct stat st;
	char buf[16];
	uint64_t start = sys_clock();
	int fd = open("/etc/passwd", O_RDONLY);
	bool ok = fd >= 0 && read(fd, buf, sizeof(buf)) > 0 && stat("/", &st) == 0;
	if (fd >= 0)
		close(fd);
	return ok && ms_since(start) < 500;
}

int main(void)
{
	fs_ep = sys_endpoint_create();
	int h = sys_handle_dup(fs_ep, BADGE_SERVICE);
	thread_create(hang_fs, NULL, 0);
	check("mount a file system of our own", vfs_mount("/hang", h, "vfstest") == 0);

	/* One request hangs, then several. */
	thread_create(stuck_client, NULL, 0);
	check("a request to it hangs", held_by_now(1) && done == 0);
	check("the rest of the name space goes on meanwhile", others_go_on());
	for (int i = 1; i < STUCK; i++)
		thread_create(stuck_client, NULL, 0);
	check("so do several requests to it (6)", held_by_now(STUCK) && done == 0);
	check("and the rest still goes on", others_go_on());
	let_go();
	check("they are answered once it answers", done_by_now(STUCK) && eio == STUCK);

	/* Unmounted while a request to it is under way. */
	thread_create(stuck_client, NULL, 0);
	held_by_now(1);
	check("unmount it while a request waits", vfs_unmount("/hang") == 0);
	struct stat st;
	check("it is gone from the name space", stat("/hang/file", &st) < 0 && errno == ENOENT);
	let_go();
	check("the request under way is still answered", done_by_now(STUCK + 1) && eio == STUCK + 1);
	check("and the VFS is fine afterwards", others_go_on());

	printf("vfstest: %d failed\n", failures);
	return failures != 0;
}
