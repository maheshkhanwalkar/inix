/*
 * sectest: what an unprivileged program must not be able to do, for
 * make test (run as a user other than root).  One line per check, "ok"
 * or "FAIL", then "sectest: N failed".
 *
 *   sectest            run the checks
 *   sectest sysret     (a child) make a system call in the last bytes of
 *                      user space, which must kill it and nothing else
 *   sectest pipe       (a child, in a jail of ours) exit 0 if no pipe is
 *                      to be had (ENFILE): we have our share
 *   sectest die        (a child) make pipes and sockets, and die
 *                      holding them (SIGKILL)
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <inix/auth.h>
#include <inix/input.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/thread.h>

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	failures += !ok;
}

/* ----------------------------------------------------------- the kernel */

#define LAST_PAGE 0x00007ffffffff000ul

/*
 * A system call instruction at the very end of user space returns to the
 * first address past it, which sysret (on Intel) faults on in the
 * kernel.  The kernel must kill us instead (on arm64 the return itself
 * is fine, and the fetch there faults in user mode).
 */
static void sysret_child(void)
{
	uint8_t *page = (uint8_t *)sys_vm_alloc((void *)LAST_PAGE, 4096,
						PROT_READ | PROT_WRITE | PROT_EXEC);
	if ((uintptr_t)page != LAST_PAGE) {
		printf("sectest: cannot map the last page\n");
		_exit(2);
	}
#if defined(__aarch64__)
	static const uint8_t svc[] = { 0x01, 0x00, 0x00, 0xd4 };       /* svc #0 */
	memcpy(page + 4092, svc, 4);
	__asm__ volatile("dc cvau, %0; dsb ish; ic ivau, %0; dsb ish; isb"
			 :: "r"(page + 4092) : "memory");
	register long x8 __asm__("x8") = SYS_getpid;
	__asm__ volatile("br %1" :: "r"(x8), "r"(page + 4092) : "memory");
#else
	page[4094] = 0x0f;      /* syscall */
	page[4095] = 0x05;
	__asm__ volatile("jmp *%1" :: "a"((long)SYS_getpid), "r"(page + 4094) : "memory");
#endif
	_exit(3);               /* (not reached) */
}

static void kernel_checks(char *self)
{
	long r = sys_thread_create((void (*)(void *))0x8000000000000000ul, (void *)0x1000, NULL);
	check("a thread cannot start at a non-user address", r == -EINVAL);

	char *args[] = { self, "sysret", NULL };
	int proc = spawnv(self, args, NULL);
	int status = proc >= 0 ? proc_wait(proc) : 0;
	check("returning past the end of user space kills the process",
	      proc >= 0 && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);

	/* The kernel's message buffer is for those init gave a log handle. */
	bool wrote = false;
	for (int h = 0; h < 256; h++)
		wrote |= sys_klog_write(h, LOG_ERR, "sectest\n", 8) >= 0;
	check("no handle of ours writes the kernel's message buffer", !wrote);
	check("nor do we set what it shows on the console", sys_klog_level(LOG_DEBUG) == -EPERM);
	int ep = sys_endpoint_create();
	check("nor are we told of what is written to it",
	      ep >= 0 && sys_klog_watch(ep, 1) == -EPERM);
	sys_handle_close(ep);
}

/* ----------------------------------------------------------- the console */

static long con_call(int h, uint64_t label, const char *text)
{
	struct ipc_msg m = { .tag = label, .w = { strlen(text) } };
	memcpy(&m.w[1], text, strlen(text) < 24 ? strlen(text) : 24);
	return ipc_rpc(h, &m);
}

static void console_checks(void)
{
	int con = ns_lookup("console", false);
	check("the console is in the name service", con > 0);
	check("its service handle opens no terminals for us", con_call(con, CON_OPEN, "") == -EPERM);
	check("nor takes input from where we say", con_call(con, CON_SEAT, "") == -EPERM);
	struct ipc_msg w = { .tag = FILE_WRITE, .sbuf = "x", .slen = 1 };
	check("nor writes on terminal 0", ipc_rpc(con, &w) == -EPERM);

	struct spawn_fd fd;
	if (spawn_fd(0, &fd) == 0 && fd.handle)
		check("nor our own terminal", con_call(fd.handle, CON_SEAT, "") < 0);

	/* The seat: no typing into others' sessions, nor watching them. */
	int seat = ns_lookup("seat", false);
	check("the seat is in the name service", seat > 0);
	check("it makes us no driver's handle", con_call(seat, SEAT_DRIVER, "") == -EPERM);
	check("nor a session's", con_call(seat, SEAT_SESSION, "") == -EPERM);
	struct ipc_msg km = { .tag = SEAT_KEYMAP, .sbuf = "name x\n", .slen = 7 };
	check("nor changes the keymap", ipc_rpc(seat, &km) == -EPERM);
	struct input_event ev = { 0, EV_KEY, KEY_ENTER, 1 };
	struct ipc_msg em = { .tag = SEAT_EVENTS, .sbuf = &ev, .slen = sizeof(ev) };
	check("nor takes events from us", ipc_rpc(seat, &em) == -EPERM);

	/* init: only root ends the system. */
	check("init does not halt for us", reboot(RB_HALT_SYSTEM) < 0 && errno == EPERM);
}

/* The network: the switch's ports are root's to make and to attach to. */
static void switch_checks(void)
{
	int sw = ns_lookup("switch", false), en = ns_lookup("net/en0", false);
	struct ipc_msg m = { .tag = SWITCH_PORT };
	check("the switch makes no port for us", sw > 0 && ipc_rpc(sw, &m) == -EPERM);
	int ep = sys_endpoint_create();
	m = (struct ipc_msg){ .tag = NET_ATTACH | IPC_TAG_HANDLE, .w = { 1, 0, 0, ep } };
	check("nor lets us take the system's interface", en > 0 && ipc_rpc(en, &m) == -EPERM);
	char frames[64] = { 0 };
	m = (struct ipc_msg){ .tag = NET_RECV, .rbuf = frames, .rmax = sizeof(frames) };
	check("whose frames are not for us to read", en > 0 && ipc_rpc(en, &m) == -EPERM);
	m = (struct ipc_msg){ .tag = NET_SEND, .sbuf = frames, .slen = sizeof(frames) };
	check("nor to send", en > 0 && ipc_rpc(en, &m) == -EPERM);
	int nic = ns_lookup("nic/en0", false);
	check("nor the controller's", nic > 0 && ipc_rpc(nic, &m) == -EPERM);
}

/* ------------------------------------------------------- stale handles */

static long call(int h, uint64_t label)
{
	struct ipc_msg m = { .tag = label };
	return ipc_rpc(h, &m);
}

/* Let a server hear of handles closed (the kernel tells it, in its own time). */
static void settle(void)
{
	sys_sleep(100000000ull);
}

/*
 * A holder of a file can't close it for others (servers count handles,
 * not what clients say), and a weak handle kept to a file closed must
 * not reach the next file opened (the same slot, as likely as not).
 */
static void file_checks(void)
{
	int fd = open("/etc/motd", O_RDONLY);
	int h = fd < 0 ? -1 : fd_handle(fd);
	if (h < 0) {
		check("open a file", false);
		return;
	}
	int weak = sys_handle_dup_weak(h);
	char buf[64];
	struct ipc_msg m = { .tag = FILE_READ, .w = { 0, sizeof(buf) }, .rbuf = buf,
			     .rmax = sizeof(buf) };
	for (int i = 0; i < 3; i++)
		call(h, FILE_CLOSE);
	settle();
	check("saying it is closed closes nothing", ipc_rpc(weak, &m) > 0);
	close(fd);
	settle();
	int other = open("/etc/passwd", O_RDONLY);
	m = (struct ipc_msg){ .tag = FILE_READ, .w = { 0, sizeof(buf) }, .rbuf = buf,
			      .rmax = sizeof(buf) };
	check("a file closed is not the next one opened", other >= 0 && weak > 0 &&
	      ipc_rpc(weak, &m) < 0);
	close(other);
	sys_handle_close(weak);
}

static void pipe_checks(void)
{
	int ps = ns_lookup("pipe", false);
	struct ipc_msg m = { .tag = PIPE_CREATE };
	if (ps < 0 || ipc_rpc(ps, &m) < 0 || !(m.tag & IPC_TAG_HANDLE)) {
		check("make a pipe", false);
		return;
	}
	int rh = m.w[3];
	m = (struct ipc_msg){ .tag = PIPE_WRITER, .w = { m.w[1] } };
	check("a pipe's write end is not for anyone who names it", ipc_rpc(ps, &m) < 0);
	m = (struct ipc_msg){ .tag = PIPE_WRITER };
	check("but for who has its read end", ipc_rpc(rh, &m) == 0 && (m.tag & IPC_TAG_HANDLE));
	int wh = m.w[3];
	m = (struct ipc_msg){ .tag = PIPE_WRITER };
	check("and only once", ipc_rpc(rh, &m) < 0);

	/* Gone, though we keep weak handles; then another pipe. */
	int wr = sys_handle_dup_weak(rh), ww = sys_handle_dup_weak(wh);
	sys_handle_close(rh);
	sys_handle_close(wh);
	settle();
	m = (struct ipc_msg){ .tag = PIPE_CREATE };
	ipc_rpc(ps, &m);
	check("a pipe gone is not the next one made",
	      call(wr, FILE_STAT) == -EBADF && call(ww, FILE_STAT) == -EBADF);
	if (m.tag & IPC_TAG_HANDLE)
		sys_handle_close(m.w[3]);
	sys_handle_close(wr);
	sys_handle_close(ww);
	sys_handle_close(ps);
}

/* A pipe's read end, or a negative errno. */
static long new_pipe(void)
{
	int ps = ns_lookup("pipe", false);
	struct ipc_msg m = { .tag = PIPE_CREATE };
	long r = ps < 0 ? ps : ipc_rpc(ps, &m);
	sys_handle_close(ps);
	return r < 0 ? r : (long)m.w[3];
}

/* The servers' tables are shared out: no user may take them all. */
#define PIPES (-1)

/* Make a pipe (PIPES) or a socket of the family. */
static long make(int what)
{
	if (what == PIPES)
		return new_pipe();
	int fd = socket(what, what == AF_UNIX ? SOCK_STREAM : SOCK_DGRAM, 0);
	return fd >= 0 ? fd : -errno;
}

/* How many pipes or sockets of a family we may have open now (up to 512). */
static int how_many(int what)
{
	static long hs[512];
	int n = 0;
	long h;
	while (n < 512 && (h = make(what)) >= 0)
		hs[n++] = h;
	for (int i = n; i-- > 0; ) {
		if (what == PIPES)
			sys_handle_close(hs[i]);
		else
			close(hs[i]);
	}
	settle();
	return n;
}

static void share_checks(char *self)
{
	static int hs[512];
	int n = 0;
	long h;
	while (n < 256 && (h = new_pipe()) >= 0)
		hs[n++] = h;
	check("pipes: a user has a share of them (ENFILE past it)", h == -ENFILE && n <= 64);
	int proc = spawnv(self, (char *[]){ self, "pipe", NULL },
			  &(struct spawn_opts){ .flags = SPAWN_ISOLATE });
	check("a jail of ours is charged to us", proc >= 0 && (proc_wait(proc) & 0xffff) == 0);
	while (n > 0)
		sys_handle_close(hs[--n]);
	h = new_pipe();
	check("and pipes closed are ours again", h >= 0);
	sys_handle_close(h);

	while (n < 512 && (h = socket(AF_UNIX, SOCK_STREAM, 0)) >= 0)
		hs[n++] = h;
	check("local sockets: the same", h < 0 && errno == ENFILE && n <= 1024 / 4);
	while (n > 0)
		close(hs[--n]);

	/* What a process killed held is closed, though it said nothing. */
	int pipes = how_many(PIPES), locals = how_many(AF_UNIX), inets = how_many(AF_INET);
	proc = spawnv(self, (char *[]){ self, "die", NULL }, NULL);
	if (proc >= 0)
		proc_wait(proc);
	settle();
	check("a process killed leaves no pipes behind", proc >= 0 && how_many(PIPES) == pipes);
	check("nor local sockets", how_many(AF_UNIX) == locals);
	check("nor Internet ones", inets > 0 && how_many(AF_INET) == inets);
}

/* ------------------------------------------------------------ passwords */

static uint64_t ms_since(uint64_t start)
{
	return (sys_clock() - start) / 1000000;
}

static volatile int wrong_errno, right_errno, guesses = 2;
static volatile uint64_t wrong_ms;

static void guess_wrong(void *arg)
{
	uint64_t start = sys_clock();
	wrong_errno = auth_become("user", "wrong") < 0 ? errno : 0;
	wrong_ms = ms_since(start);
	__atomic_sub_fetch(&guesses, 1, __ATOMIC_SEQ_CST);
}

static void guess_right(void *arg)
{
	right_errno = auth_become("user", "user") < 0 ? errno : 0;
	__atomic_sub_fetch(&guesses, 1, __ATOMIC_SEQ_CST);
}

/*
 * A wrong password is answered after a second, and bars more guesses
 * meanwhile, but holds up nobody else.  (We are "user", password "user":
 * becoming ourselves changes nothing.)
 */
static void auth_checks(void)
{
	char list[256];

	thread_create(guess_wrong, NULL, 0);
	sys_sleep(100 * 1000000ull);
	thread_create(guess_right, NULL, 0);
	uint64_t start = sys_clock();
	ssize_t n = auth_sudo_list(list, sizeof(list));
	check("authd answers others while a wrong password waits", n >= 0 && ms_since(start) < 500);
	while (guesses)
		sys_sleep(10 * 1000000ull);
	check("a wrong password is refused after a second",
	      wrong_errno == EACCES && wrong_ms >= 900 && wrong_ms < 3000);
	check("a guess meanwhile is not checked, even a right one", right_errno == EACCES);
	check("after it, the right password is taken", auth_become("user", "user") == 0);

	/* Checking a password (PAM's): our own only, and as slow when wrong. */
	check("our password checked", auth_check("user", "user") == 0);
	check("not root's", auth_check("root", "root") < 0 && errno == EPERM);
	uint64_t t = sys_clock();
	check("a wrong one refused after a second",
	      auth_check("user", "wrong") < 0 && errno == EACCES && ms_since(t) >= 900);
}

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "sysret") == 0)
		sysret_child();
	if (argc > 1 && strcmp(argv[1], "die") == 0) {
		for (int i = 0; i < 20; i++) {
			make(PIPES);
			make(AF_UNIX);
			make(AF_INET);
		}
		raise(SIGKILL);
	}
	if (argc > 1 && strcmp(argv[1], "pipe") == 0)
		return new_pipe() == -ENFILE ? 0 : 1;
	if (getuid() == 0) {
		printf("sectest: run me as a user other than root\n");
		return 2;
	}
	kernel_checks(argv[0]);
	console_checks();
	switch_checks();
	file_checks();
	pipe_checks();
	share_checks(argv[0]);
	auth_checks();
	printf("sectest: %d failed\n", failures);
	return failures != 0;
}
