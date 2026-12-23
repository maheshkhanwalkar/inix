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
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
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

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "sysret") == 0)
		sysret_child();
	if (getuid() == 0) {
		printf("sectest: run me as a user other than root\n");
		return 2;
	}
	kernel_checks(argv[0]);
	printf("sectest: %d failed\n", failures);
	return failures != 0;
}
