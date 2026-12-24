/*
 * domtest: process domains (<sys/proc.h>, SPAWN_ISOLATE), for make test
 * (as root, the machine's: under sudo, in the system's namespace, which
 * is the hardest place to confine a root).  One line per check, "ok" or
 * "FAIL", then "domtest: N failed".  The checks inside a domain are made
 * by a child spawned into one, as root, which prints its own lines and
 * exits with the number that failed:
 *
 *   domtest inside        what root in a domain sees and may do
 *   domtest nested        in a domain nested in that one: only itself
 *   domtest sleep         waits half a second (to be seen meanwhile)
 */
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/reboot.h>
#include <inix/auth.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/sys/spawn.h>

#define BAD_HOW 12345           /* (not an RB_*: never restarts anything) */

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	failures += !ok;
}

/* Start domtest with arg; the process handle, its pid in *pid. */
static int start(const char *arg, unsigned flags, int *pid)
{
	return spawnv("/tests/domtest", (char *[]){ "domtest", (char *)arg, NULL },
		      &(struct spawn_opts){ .flags = flags, .pid = pid });
}

/* Its exit status, or -1 if it did not exit. */
static int finish(int proc)
{
	long status = sys_wait(proc, 0);
	sys_handle_close(proc);
	return status < 0 || (status & 0x7f) ? -1 : (int)(status >> 8 & 0xff);
}

/* The processes we see, by proc_info; the last pid in *last. */
static int count_procs(long *last)
{
	struct proc_info pi;
	int n = 0;
	for (long pid = 0; (pid = sys_proc_info(pid, &pi)) > 0; n++)
		*last = pid;
	return n;
}

/* The same, by /proc. */
static int count_proc_dir(void)
{
	DIR *d = opendir("/proc");
	struct dirent *e;
	int n = 0;
	if (!d)
		return -1;
	while ((e = readdir(d)))
		n += e->d_name[0] >= '0' && e->d_name[0] <= '9';
	closedir(d);
	return n;
}

static struct cred my_cred(void)
{
	struct cred cr;
	sys_getcred(&cr);
	return cr;
}

/* ------------------------------------------------------------ in a domain */

static int inside(void)
{
	long last = 0;
	struct cred cr = my_cred();
	char buf[256];

	check("in a domain of our own, as root", cr.domain != 0 && cr.uid == 0);
	check("we see only ourselves", count_procs(&last) == 1 && last == getpid());
	check("so does /proc", count_proc_dir() == 1);
	check("our parent is not to be seen", getppid() == 0);
	errno = 0;
	check("signalling init: no such process", kill(1, 0) < 0 && errno == ESRCH);
	errno = 0;
	check("signalling everyone reaches nobody", kill(-1, 0) < 0 && errno == ESRCH);

	/* Root here is not the machine's. */
	check("restarting the machine: refused", sys_reboot(BAD_HOW) == -EPERM);
	check("binding in the system's namespace: refused", vfs_bind("/tmp", "/bin") < 0 &&
	      errno == EPERM);
	check("registering a service: refused",
	      ns_register("domtest", sys_handle_dup(sys_endpoint_create(), BADGE_SERVICE)) == -EPERM);
	struct ipc_msg sm = { .tag = SWITCH_PORT };
	int sw = ns_lookup("switch", false);
	check("a port on the switch: refused", sw > 0 && ipc_rpc(sw, &sm) == -EPERM);
	check("sudo: refused", auth_sudo_list(buf, sizeof(buf)) < 0 && errno == EPERM);

	/* Our own children, in a domain nested in ours too, we see. */
	int pid, proc = start("nested", SPAWN_ISOLATE, &pid);
	check("a nested domain's process is ours to see", proc >= 0 && count_procs(&last) == 2 &&
	      kill(pid, 0) == 0);
	check("it sees only itself", proc >= 0 && finish(proc) == 0);

	/* We may be any user, staying in the domain. */
	struct cred user = { .uid = 1000, .gid = 1000 };
	check("becoming a user keeps the domain",
	      sys_setcred(&user) == 0 && my_cred().uid == 1000 && my_cred().domain == cr.domain);
	return failures;
}

static int nested(void)
{
	long last = 0;
	return count_procs(&last) == 1 && last == getpid() && my_cred().domain != 0 ? 0 : 1;
}

/* ----------------------------------------------------------------- outside */

int main(int argc, char **argv)
{
	if (argc > 1) {
		if (strcmp(argv[1], "inside") == 0)
			return inside();
		if (strcmp(argv[1], "nested") == 0)
			return nested();
		if (strcmp(argv[1], "sleep") == 0)
			return sys_sleep(500000000ull), 0;
		return 2;
	}
	setvbuf(stdout, NULL, _IONBF, 0);       /* (our lines and the child's, in order) */

	check("the machine's root may ask to restart it (EINVAL for a bad request)",
	      sys_reboot(BAD_HOW) == -EINVAL && my_cred().domain == 0);

	int pid, proc = start("sleep", SPAWN_ISOLATE, &pid);
	struct proc_info pi;
	check("we see a process in a domain nested in ours",
	      proc >= 0 && sys_proc_info(pid - 1, &pi) == pid && pi.domain != 0 &&
	      pi.ppid == getpid() && kill(pid, 0) == 0);
	if (proc >= 0)
		finish(proc);

	proc = start("inside", SPAWN_ISOLATE, NULL);
	int r = proc < 0 ? -1 : finish(proc);
	check("the checks in the domain", r == 0);
	printf("domtest: %d failed\n", failures + (r > 0 ? r : 0));
	return 0;
}
