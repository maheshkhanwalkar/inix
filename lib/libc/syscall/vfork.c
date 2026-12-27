/*
 * vfork, for what it is used for: a child that sets itself up (its
 * descriptors, directory, signals) and execs, or exits if it cannot.
 * (fork is the kernel's: fork.c.)
 *
 * vfork.S calls vfork_enter, which keeps what the parent has that exec
 * would pass on, then saves where vfork was called from (as setjmp) and
 * returns 0: the "child" runs here, in this process, as a vfork child
 * runs in its parent's memory.  What it changes, it changes for real.
 * Its execve spawns a process with what it then has (spawn_exec); then
 * the parent's descriptors, directory, umask, signal mask and handlers
 * and environment are put back, and vfork returns again, the new
 * process's pid.  A child that exits instead leaves a "ghost" behind:
 * an exited child that waitpid reports, with no process of its own.
 *
 * What cannot be (fork is for that): a child that goes on beside its
 * parent (a server's worker) runs to its end before the parent goes on.
 * Its memory is its parent's, so what else it changes stays changed.
 * Other threads see its descriptors until it is done, and one thread
 * vforks at a time.  A child may vfork in turn (each its own context).
 * getpid in a child is still the parent's; setsid does nothing (there is
 * one session).
 *
 * And exec without vfork: the program runs as a new process, which we
 * wait for, and we end as it did (exec_spawned).
 */
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include "fd.h"
#include "ksigaction.h"
#include "lock.h"
#include "lx.h"
#include "pthread_impl.h"

extern char **__environ;

#define NSIG_KEPT 64

struct vfork_ctx {
	jmp_buf where;                  /* vfork's caller (vfork.S's setjmp) */
	struct vfork_ctx *outer;        /* the context this child was vforked in */
	struct ofile *fds[FD_MAX];      /* the parent's descriptors (with references) */
	bool cloexec[FD_MAX];
	char cwd[PATH_MAX];
	mode_t umask;
	uint64_t mask;                  /* signals blocked */
	uint64_t kept;                  /* handlers the child changed (bit sig - 1) */
	struct k_sigaction act[NSIG_KEPT];      /* their parent's */
	char **env;                     /* a copy of the environment, strings too */
	unsigned flags;                 /* spawn_exec's, from setpgid */
	int pgid;
};

static struct vfork_ctx *current;       /* the innermost child's */
static pthread_t owner;                 /* the thread the children are of */
static volatile int lock[1];            /* one thread's at a time */

/* Are we a vfork child (of this thread)? */
bool vfork_child(void)
{
	return current && __atomic_load_n(&owner, __ATOMIC_RELAXED) == __pthread_self();
}

/* ------------------------------------------------------- the environment */

static void env_free(char **env)
{
	for (char **e = env; *e; e++)
		free(*e);
	free(env);
}

static char **env_copy(void)
{
	size_t n = 0;
	while (__environ && __environ[n])
		n++;
	char **env = calloc(n + 1, sizeof(*env));
	for (size_t i = 0; env && i < n; i++) {
		if (!(env[i] = strdup(__environ[i]))) {
			env_free(env);
			return NULL;
		}
	}
	return env;
}

static bool env_same(char **env)
{
	size_t i = 0;
	for (; env[i] && __environ && __environ[i]; i++)
		if (strcmp(env[i], __environ[i]) != 0)
			return false;
	return !env[i] && !(__environ && __environ[i]);
}

/* ------------------------------------------------------- in and out */

/* vfork.S: the context's jmp_buf to save the caller in, or NULL (errno set). */
void *vfork_enter(void)
{
	struct vfork_ctx *c = calloc(1, sizeof(*c));
	if (!c || !(c->env = env_copy())) {
		free(c);
		errno = ENOMEM;
		return NULL;
	}
	pthread_t self = __pthread_self();
	if (!vfork_child()) {
		LOCK(lock);
		__atomic_store_n(&owner, self, __ATOMIC_RELAXED);
	}
	c->outer = current;
	fd_table_save(c->fds, c->cloexec);
	strcpy(c->cwd, __cwd);
	c->umask = lx_umask(0);
	lx_umask(c->umask);
	sys_sigprocmask(SIG_BLOCK, NULL, &c->mask, sizeof(c->mask));
	current = c;
	return c->where;
}

/*
 * The child is done: the parent's state back, and vfork returns pid.
 * One that exited sends SIGCHLD, as a process's exit would, once the
 * parent's handlers are back.
 */
static _Noreturn void vfork_return(int pid, bool exited)
{
	struct vfork_ctx *c = current;
	fd_table_restore(c->fds, c->cloexec);
	strcpy(__cwd, c->cwd);
	lx_umask(c->umask);
	for (int sig = 1; sig <= NSIG_KEPT; sig++)
		if (c->kept & (1ull << (sig - 1)))
			sys_sigaction(sig, &c->act[sig - 1], NULL, sizeof(c->mask));
	sys_sigprocmask(SIG_SETMASK, &c->mask, NULL, sizeof(c->mask));
	if (env_same(c->env))
		env_free(c->env);
	else
		__environ = c->env;     /* (what the child's setenv left is lost) */
	current = c->outer;
	jmp_buf where;
	memcpy(where, c->where, sizeof(where));
	free(c);
	if (!current) {
		__atomic_store_n(&owner, 0, __ATOMIC_RELAXED);
		UNLOCK(lock);
	}
	if (exited)
		sys_kill(sys_getpid(), SIGCHLD);
	longjmp(where, pid);
}

/* rt_sigaction, in a child: the parent's handler is kept first. */
void vfork_keep_sig(int sig)
{
	struct vfork_ctx *c = current;
	uint64_t bit = 1ull << (sig - 1);
	if (sig < 1 || sig > NSIG_KEPT || (c->kept & bit))
		return;
	if (sys_sigaction(sig, NULL, &c->act[sig - 1], sizeof(c->mask)) == 0)
		c->kept |= bit;
}

/* setpgid(0, pgid), in a child: for its process, when it is spawned. */
long vfork_setpgid(int pid, int pgid)
{
	if (pid != 0 || pgid < 0)
		return pid < 0 || pgid < 0 ? -EINVAL : -ESRCH;
	current->flags |= SPAWN_SETPGID;
	current->pgid = pgid;
	return 0;
}

/* ------------------------------------------------------- ghosts */

/* The children that exited without execing: what waitpid reports of them. */
struct ghost {
	int pid;
	int status;
	struct ghost *next;
};

static struct ghost *ghosts;
static volatile int ghosts_lock[1];
static int next_ghost = 0x40000000;     /* (above any process's id: those are < 100000) */

/* _exit, in a child. */
_Noreturn void vfork_exit(int status)
{
	struct ghost *g = malloc(sizeof(*g));
	int pid = __atomic_fetch_add(&next_ghost, 1, __ATOMIC_RELAXED);
	if (g) {
		*g = (struct ghost){ pid, (status & 0xff) << 8, NULL };
		LOCK(ghosts_lock);
		g->next = ghosts;
		ghosts = g;
		UNLOCK(ghosts_lock);
	}
	vfork_return(pid, true);
}

/* fork's child (fork.c): its parent's ghosts are not its children. */
void ghosts_forget(void)
{
	ghosts_lock[0] = 0;
	for (struct ghost *g = ghosts, *next; g; g = next) {
		next = g->next;
		free(g);
	}
	ghosts = NULL;
}

/*
 * waitpid's: a ghost for pid (or any, for -1, 0 and groups), taken; its
 * pid, or 0 if none.
 */
int ghost_reap(int pid, int *status)
{
	int r = 0;
	LOCK(ghosts_lock);
	for (struct ghost **p = &ghosts; *p; p = &(*p)->next) {
		if (pid <= 0 || (*p)->pid == pid) {
			struct ghost *g = *p;
			*p = g->next;
			r = g->pid;
			*status = g->status;
			free(g);
			break;
		}
	}
	UNLOCK(ghosts_lock);
	return r;
}

/* ------------------------------------------------------- execve */

/*
 * exec, without vfork: the program as a new process, given all we have
 * that exec passes on; we keep nothing open, and wait for it, and end as
 * it did.  Its terminal's signals reach it (it is in our group): we let
 * them be.  Those sent to us go on to it.
 */
static int spawned;

static void pass_on(int sig)
{
	sys_kill(spawned, sig);
}

static _Noreturn void exec_spawned(int pid)
{
	static const int passed[] = { SIGHUP, SIGTERM, SIGUSR1, SIGUSR2 };
	int st;

	spawned = pid;
	fd_close_all();
	signal(SIGINT, SIG_IGN);
	signal(SIGQUIT, SIG_IGN);
	for (size_t i = 0; i < sizeof(passed) / sizeof(passed[0]); i++)
		signal(passed[i], pass_on);
	while (lx_wait4(pid, &st, 0, NULL) < 0)
		;                       /* (EINTR: a signal passed on) */
	if (WIFSIGNALED(st)) {
		signal(WTERMSIG(st), SIG_DFL);
		sys_kill(sys_getpid(), WTERMSIG(st));
	}
	lx_exit_group(WIFEXITED(st) ? WEXITSTATUS(st) : 127);
}

long lx_execve(const char *path, char *const argv[], char *const envp[])
{
	int pid = 0;
	bool child = vfork_child();
	long r = spawn_exec(path, argv, envp, child ? current->flags : 0,
			    child ? current->pgid : 0, &pid);
	if (r < 0)
		return r;
	if (child)
		vfork_return(pid, false);
	exec_spawned(pid);
}
