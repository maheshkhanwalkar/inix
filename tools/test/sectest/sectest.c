/*
 * sectest: what an unprivileged program must not be able to do, for
 * make test (run as a user other than root).  One line per check, "ok"
 * or "FAIL", then "sectest: N failed".
 *
 *   sectest            run the checks
 *   sectest sysret     (a child) make a system call in the last bytes of
 *                      user space, which must kill it and nothing else
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	failures += !ok;
}

/* ----------------------------------------------------------- the kernel */

#define LAST_PAGE 0x00007ffffffff000ul

/*
 * A syscall instruction at the very end of user space returns to the
 * first non-canonical address, which sysret (on Intel) faults on in the
 * kernel.  The kernel must kill us instead.
 */
static void sysret_child(void)
{
	uint8_t *page = (uint8_t *)sys_vm_alloc((void *)LAST_PAGE, 4096,
						PROT_READ | PROT_WRITE | PROT_EXEC);
	if ((uintptr_t)page != LAST_PAGE) {
		printf("sectest: cannot map the last page\n");
		_exit(2);
	}
	page[4094] = 0x0f;      /* syscall */
	page[4095] = 0x05;
	__asm__ volatile("jmp *%1" :: "a"((long)SYS_getpid), "r"(page + 4094) : "memory");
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
	check("its service handle types nothing for us",
	      con_call(con, CON_INPUT, "id > /tmp/sectest\r") == -EPERM);
	check("nor opens terminals", con_call(con, CON_OPEN, "") == -EPERM);
	check("nor switches them", con_call(con, CON_SWITCH, "") == -EPERM);
	check("nor makes keyboard handles", con_call(con, CON_KEYBOARD, "") == -EPERM);
	struct ipc_msg w = { .tag = FILE_WRITE, .sbuf = "x", .slen = 1 };
	check("nor writes on terminal 0", ipc_rpc(con, &w) == -EPERM);

	struct spawn_fd fd;
	if (spawn_fd(0, &fd) == 0 && fd.handle)
		check("our own terminal types nothing either",
		      con_call(fd.handle, CON_INPUT, "id > /tmp/sectest\r") < 0);
}

/* ------------------------------------------------------- stale handles */

static long call(int h, uint64_t label)
{
	struct ipc_msg m = { .tag = label };
	return ipc_rpc(h, &m);
}

/*
 * A file we said we closed, but kept the handle to: the next file to
 * be opened (the same slot, as likely as not) must not be reachable.
 */
static void file_checks(void)
{
	struct spawn_fd sf;
	int fd = open("/etc/motd", O_RDONLY);
	if (fd < 0 || dup2(fd, 0) < 0 || spawn_fd(0, &sf) < 0 || !sf.handle) {
		check("open a file", false);
		return;
	}
	call(sf.handle, FILE_CLOSE);
	int other = open("/etc/passwd", O_RDONLY);
	char buf[64];
	struct ipc_msg m = { .tag = FILE_READ, .w = { 0, sizeof(buf) }, .rbuf = buf,
			     .rmax = sizeof(buf) };
	check("a file closed is not the next one opened", other >= 0 && ipc_rpc(sf.handle, &m) < 0);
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

	/* Gone, though we keep the handles; then another pipe. */
	call(rh, FILE_CLOSE);
	call(wh, FILE_CLOSE);
	m = (struct ipc_msg){ .tag = PIPE_CREATE };
	ipc_rpc(ps, &m);
	check("a pipe gone is not the next one made",
	      call(rh, FILE_STAT) == -EBADF && call(wh, FILE_STAT) == -EBADF);
}

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "sysret") == 0)
		sysret_child();
	if (getuid() == 0) {
		printf("sectest: run me as a user other than root\n");
		return 2;
	}
	kernel_checks(argv[0]);
	console_checks();
	file_checks();
	pipe_checks();
	printf("sectest: %d failed\n", failures);
	return failures != 0;
}
