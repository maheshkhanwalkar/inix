/*
 * Running the tree.
 *
 * Compound commands, functions and builtins run in this process.  An
 * external command is spawned, with descriptors 0-2 set up as it is to
 * have them (children get only those three: ours are all close-on-exec
 * but for them).  What must run apart from us, beside other commands,
 * is a subshell: a new sh given our state (spawn_sub):
 *
 *   ( list ), $(...), `...`         always
 *   a builtin, function or compound command in a pipeline: all but
 *   the last; the last too if the shell has job control (interactive);
 *   otherwise the last runs here, so "cmd | while read x" can set x
 *   any of those run with &
 */
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include "sh.h"

#define MAX_PIPELINE 32
#define SH_PATH "/bin/sh"

int last_status;
int last_background;
bool interactive;
enum control ctl;
int ctl_count;
int loop_depth, func_depth;
volatile int interrupted;

static int no_errexit;          /* inside a condition: set -e does not apply */
static bool exempt;             /* the status came from a condition (a && b, ! a) */
static int subst_status;        /* the last command substitution's */
static bool subst_ran;

/* -------------------------------------------------------- redirections */

struct saved_fds {
	int n;
	int fd[16];
	int copy[16];           /* -1: it was closed */
};

static void save_fd(struct saved_fds *sv, int fd)
{
	for (int i = 0; i < sv->n; i++)
		if (sv->fd[i] == fd)
			return;
	if (sv->n == 16)
		return;
	sv->fd[sv->n] = fd;
	sv->copy[sv->n] = fcntl(fd, F_DUPFD_CLOEXEC, 10);
	sv->n++;
}

static void restore_fds(struct saved_fds *sv)
{
	fflush(stdout);
	fflush(stderr);
	for (int i = sv->n - 1; i >= 0; i--) {
		if (sv->copy[i] >= 0) {
			dup2(sv->copy[i], sv->fd[i]);
			close(sv->copy[i]);
		} else {
			close(sv->fd[i]);
		}
	}
	sv->n = 0;
}

/* Make fd a copy of src (closing src), saving fd first in sv if there is one. */
static void move_fd(struct saved_fds *sv, int src, int fd)
{
	if (sv)
		save_fd(sv, fd);
	if (src != fd) {
		dup2(src, fd);
		close(src);
	}
}

static bool write_all(int fd, const char *s, size_t len)
{
	while (len > 0) {
		ssize_t n = write(fd, s, len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return false;
		s += n;
		len -= n;
	}
	return true;
}

/*
 * A here-document's text, to read from a descriptor: a pipe, if it fits
 * (the pipe holds 64 KiB, and nobody reads it yet), else a file in $TMPDIR
 * (or /tmp), gone once closed.
 */
static int here_fd(const char *text)
{
	size_t len = strlen(text);
	if (len < 60 * 1024) {
		int p[2];
		if (pipe2(p, O_CLOEXEC) < 0)
			return -1;
		bool ok = write_all(p[1], text, len);
		close(p[1]);
		if (!ok) {
			close(p[0]);
			return -1;
		}
		return p[0];
	}
	const char *dir = var_get("TMPDIR");
	char path[256];
	snprintf(path, sizeof(path), "%s/sh-here.XXXXXX", dir ? dir : "/tmp");
	int fd = mkstemp(path);
	if (fd < 0)
		return -1;
	unlink(path);
	fcntl(fd, F_SETFD, FD_CLOEXEC);
	if (!write_all(fd, text, len)) {
		close(fd);
		return -1;
	}
	lseek(fd, 0, SEEK_SET);
	return fd;
}

/*
 * Carry out a command's redirections, saving what they replace in sv
 * (NULL: for good, as exec does).  False, with a message, if one fails;
 * those done stay done for the caller to undo.
 */
static bool do_redirs(struct redir *r, struct saved_fds *sv)
{
	fflush(stdout);
	fflush(stderr);
	for (; r; r = r->next) {
		int src;
		char *w = NULL;
		if (r->fd > 9) {
			fprintf(stderr, "sh: %d: descriptors above 9 are not for redirection\n", r->fd);
			return false;
		}
		if (r->type == R_HEREDOC) {
			char *text = r->here_expand ? expand_here(r->here ? r->here : "")
						    : strdup(r->here ? r->here : "");
			src = here_fd(text);
			free(text);
			if (src < 0) {
				perror("sh: here-document");
				return false;
			}
			move_fd(sv, src, r->fd);
			continue;
		}
		expand_failed = false;
		w = expand_str(r->word, false);
		if (expand_failed) {
			free(w);
			return false;
		}
		if (r->type == R_DUPIN || r->type == R_DUPOUT) {
			if (strcmp(w, "-") == 0) {
				if (sv)
					save_fd(sv, r->fd);
				close(r->fd);
				free(w);
				continue;
			}
			char *end;
			long from = strtol(w, &end, 10);
			if (!*w || *end || from < 0 || from > 9 ||
			    (src = fcntl(from, F_DUPFD_CLOEXEC, 10)) < 0) {
				fprintf(stderr, "sh: %s: bad descriptor\n", w);
				free(w);
				return false;
			}
		} else {
			int flags = r->type == R_IN ? O_RDONLY :
				    r->type == R_INOUT ? O_RDWR | O_CREAT :
				    O_WRONLY | O_CREAT | (r->type == R_APPEND ? O_APPEND : O_TRUNC);
			src = open(w, flags | O_CLOEXEC, 0666);
			if (src < 0) {
				fprintf(stderr, "sh: %s: %s\n", w, strerror(errno));
				free(w);
				return false;
			}
		}
		free(w);
		move_fd(sv, src, r->fd);
	}
	return true;
}

int redirect_permanently(struct redir *r)
{
	return do_redirs(r, NULL) ? 0 : 1;
}

/* Standard input and output from in and out (-1: as they are). */
static void set_io(struct saved_fds *sv, int in, int out)
{
	if (in >= 0) {
		save_fd(sv, 0);
		dup2(in, 0);
	}
	if (out >= 0) {
		fflush(stdout);
		save_fd(sv, 1);
		dup2(out, 1);
	}
}

/* ------------------------------------------------------------ commands */

/* The file to run for a command name: itself if it has a /, else from $PATH. */
const char *find_command(const char *name, char *buf, size_t size)
{
	if (strchr(name, '/'))
		return name;
	const char *path = var_get("PATH");
	if (!path)
		path = "/bin:/sbin";
	while (*path) {
		size_t len = strcspn(path, ":");
		struct stat st;
		snprintf(buf, size, "%.*s%s%s", (int)len, path, len ? "/" : "", name);
		if (stat(buf, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111))
			return buf;
		path += len + (path[len] == ':');
	}
	return NULL;
}

static void trace(struct strv *assigns, struct strv *argv)
{
	fputs("+", stderr);
	for (int i = 0; i < assigns->n; i++)
		fprintf(stderr, " %s", assigns->v[i]);
	for (int i = 0; i < argv->n; i++)
		fprintf(stderr, " %s", argv->v[i]);
	fputc('\n', stderr);
}

/* Expand a simple command: its fields and its assignments ("name=value"). */
static bool expand_simple(struct node *n, struct strv *argv, struct strv *assigns)
{
	expand_failed = false;
	subst_ran = false;
	for (int i = 0; i < n->nassign; i++) {
		const char *w = n->words[i];
		const char *eq = strchr(w, '=');
		char *value = expand_str(eq + 1, true);
		char *a = malloc((eq - w) + strlen(value) + 2);
		sprintf(a, "%.*s=%s", (int)(eq - w), w, value);
		free(value);
		strv_add(assigns, a);
	}
	expand_fields(n->words + n->nassign, n->nwords - n->nassign, argv);
	if (opt_xtrace && !expand_failed)
		trace(assigns, argv);
	return !expand_failed;
}

/* Is this the name of something that runs here (a function or builtin)? */
static bool runs_here(const char *name)
{
	bool special;
	return func_get(name) || builtin_get(name, &special);
}

struct temp_var {
	char *name, *old;
	bool existed;
};

/* Assignments for one command: set now, put back after (temp_restore). */
static struct temp_var *temp_assign(struct strv *assigns, bool keep)
{
	struct temp_var *t = keep ? NULL : calloc(assigns->n + 1, sizeof(*t));
	for (int i = 0; i < assigns->n; i++) {
		char *eq = strchr(assigns->v[i], '=');
		char *name = strndup(assigns->v[i], eq - assigns->v[i]);
		if (t) {
			const char *old = var_get(name);
			t[i].name = strdup(name);
			t[i].existed = old != NULL;
			t[i].old = old ? strdup(old) : NULL;
		}
		var_set(name, eq + 1);
		free(name);
	}
	return t;
}

static void temp_restore(struct temp_var *t)
{
	if (!t)
		return;
	for (int i = 0; t[i].name; i++) {
		if (t[i].existed)
			var_set(t[i].name, t[i].old);
		else
			var_unset(t[i].name);
		free(t[i].name);
		free(t[i].old);
	}
	free(t);
}

/*
 * Spawn an external command, 0 and 1 already set up.  *pgid: the job's
 * process group, 0 for a new one (gets the child's pid either way).
 */
static int spawn_external(struct strv *argv, struct strv *assigns, int *pgid, int *status)
{
	char buf[1024];
	const char *path = find_command(argv->v[0], buf, sizeof(buf));
	if (!path) {
		fprintf(stderr, "sh: %s: command not found\n", argv->v[0]);
		*status = 127;
		return -1;
	}
	char **env = var_env(assigns->v, assigns->n);
	int pid = 0;
	struct spawn_opts opts = { .flags = interactive ? SPAWN_SETPGID : 0,
				   .pgid = pgid ? *pgid : 0, .pid = &pid,
				   .sigign = ignored_signals() };
	fflush(stdout);
	fflush(stderr);
	int proc = spawnve(path, argv->v, env, &opts);
	if (proc == -ENOEXEC) {
		/* Not a program, nor a #! script: a script for us, as POSIX has it. */
		char **sargv = malloc((argv->n + 2) * sizeof(char *));
		sargv[0] = "sh";
		sargv[1] = (char *)path;
		for (int i = 1; i <= argv->n; i++)
			sargv[i + 1] = argv->v[i];
		proc = spawnve(SH_PATH, sargv, env, &opts);
		free(sargv);
	}
	if (assigns->n)
		free(env);
	if (proc < 0) {
		fprintf(stderr, "sh: %s: %s\n", argv->v[0], strerror(-proc));
		*status = proc == -ENOENT ? 127 : 126;
		return -1;
	}
	if (pgid && !*pgid)
		*pgid = pid;
	*status = 0;
	return proc;
}

/*
 * exec: with a command, the command replaces us (keeping our process,
 * descriptors and ignored signals); if it cannot, we leave, as POSIX
 * has a non-interactive shell do.  Without, the redirections stay
 * (run_simple).
 */
static int exec_command(int argc, char **argv)
{
	char buf[1024];
	const char *path = find_command(argv[1], buf, sizeof(buf));
	if (!path) {
		fprintf(stderr, "sh: exec: %s: not found\n", argv[1]);
		sh_exit(127);
	}
	char **env = var_env(NULL, 0);
	fflush(stdout);
	fflush(stderr);
	/* What an interactive shell ignores for itself is not the command's. */
	static const int own[] = { SIGQUIT, SIGTERM, SIGTSTP, SIGTTIN, SIGTTOU };
	for (size_t i = 0; interactive && i < sizeof(own) / sizeof(own[0]); i++)
		if (!(ignored_signals() & 1ull << (own[i] - 1)))
			signal(own[i], SIG_DFL);
	execve(path, argv + 1, env);
	if (errno == ENOEXEC) {
		/* Not a program, nor a #! script: a script for us, as POSIX has it. */
		char **sargv = malloc((argc + 1) * sizeof(char *));
		sargv[0] = "sh";
		sargv[1] = (char *)path;
		for (int i = 2; i <= argc; i++)
			sargv[i] = argv[i];
		execve(SH_PATH, sargv, env);
	}
	fprintf(stderr, "sh: exec: %s: %s\n", argv[1], strerror(errno));
	sh_exit(errno == ENOENT ? 127 : 126);
}

/*
 * Run an expanded simple command, standard input and output from in and
 * out (-1: ours).  An external command is spawned, its process in *proc
 * for the caller to wait for (else -1).
 */
static int run_simple(struct node *n, struct strv *argv, struct strv *assigns, int in, int out,
		      int *pgid, int *proc)
{
	struct saved_fds sv = { 0 };
	int status = 0;
	*proc = -1;

	if (argv->n == 0) {
		/* Only assignments and redirections. */
		for (int i = 0; i < assigns->n; i++) {
			char *eq = strchr(assigns->v[i], '=');
			*eq = '\0';
			if (!var_set(assigns->v[i], eq + 1))
				status = 1;
			*eq = '=';
		}
		set_io(&sv, in, out);
		if (!do_redirs(n->redirs, &sv))
			status = 1;
		restore_fds(&sv);
		return status ? status : subst_ran ? subst_status : 0;
	}

	int argc = argv->n;
	char **args = argv->v;
	bool no_functions = false;
	while (argc > 1 && strcmp(args[0], "command") == 0 && args[1][0] != '-') {
		args++;
		argc--;
		no_functions = true;
	}
	if (strcmp(args[0], "exec") == 0 && argc == 1)
		return do_redirs(n->redirs, NULL) ? 0 : 1;

	struct node *fn = no_functions ? NULL : func_get(args[0]);
	bool special = false;
	builtin_fn *bf = fn ? NULL : builtin_get(args[0], &special);

	set_io(&sv, in, out);
	if (!do_redirs(n->redirs, &sv)) {
		restore_fds(&sv);
		return 1;
	}
	if (fn) {
		struct temp_var *t = temp_assign(assigns, false);
		status = func_call(fn, argc, args);
		temp_restore(t);
	} else if (bf) {
		struct temp_var *t = temp_assign(assigns, special);
		if (strcmp(args[0], "exec") == 0)
			exec_command(argc, args);
		status = bf(argc, args);
		fflush(stdout);
		temp_restore(t);
	} else {
		struct strv a = { .v = args, .n = argc };
		*proc = spawn_external(&a, assigns, pgid, &status);
	}
	restore_fds(&sv);
	return status;
}

/* ------------------------------------------------------------ subshells */

/*
 * Start text in a subshell: a new sh with our state, 0 and 1 from in and
 * out (-1: ours).  pgid as for spawn_external, or NULL: in our group.
 */
int spawn_sub(const char *text, int in, int out, int *pgid)
{
	char spid[16], sstatus[16], sbg[16];
	snprintf(spid, sizeof(spid), "%d", sh_pid);
	snprintf(sstatus, sizeof(sstatus), "%d", last_status);
	snprintf(sbg, sizeof(sbg), "%d", last_background);
	char *state = state_script();
	char **argv = malloc((pos.n + 9) * sizeof(char *));
	int k = 0;
	argv[k++] = "sh";
	argv[k++] = "--sub";
	argv[k++] = spid;
	argv[k++] = sstatus;
	argv[k++] = sbg;
	argv[k++] = state;
	argv[k++] = (char *)text;
	argv[k++] = arg0;
	for (int i = 0; i < pos.n; i++)
		argv[k++] = pos.v[i];
	argv[k] = NULL;

	struct saved_fds sv = { 0 };
	set_io(&sv, in, out);
	fflush(stderr);
	int pid = 0;
	struct spawn_opts opts = { .flags = interactive && pgid ? SPAWN_SETPGID : 0,
				   .pgid = pgid ? *pgid : 0, .pid = &pid,
				   .sigign = ignored_signals() };
	int proc = spawnv(SH_PATH, argv, &opts);
	restore_fds(&sv);
	free(state);
	free(argv);
	if (proc < 0) {
		fprintf(stderr, "sh: cannot start a subshell: %s\n", strerror(-proc));
		return -1;
	}
	if (pgid && !*pgid)
		*pgid = pid;
	return proc;
}

/* $(text): its output, without the newlines at the end. */
char *command_subst(const char *text, size_t len)
{
	int p[2];
	size_t cap = 256, n = 0;
	char *out = malloc(cap);

	out[0] = '\0';
	if (pipe2(p, O_CLOEXEC) < 0) {
		perror("sh: pipe");
		subst_status = 1;
		return out;
	}
	char *t = strndup(text, len);
	int proc = spawn_sub(t, -1, p[1], NULL);
	free(t);
	close(p[1]);
	for (;;) {
		if (n + 256 > cap) {
			cap *= 2;
			out = realloc(out, cap);
		}
		ssize_t r = read(p[0], out + n, cap - n - 1);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			break;
		n += r;
	}
	close(p[0]);
	while (n > 0 && out[n - 1] == '\n')
		n--;
	out[n] = '\0';
	subst_status = proc >= 0 ? job_status(proc_wait(proc)) : 1;
	subst_ran = true;
	return out;
}

/* ------------------------------------------------------------ pipelines */

/*
 * Run a pipeline (or one command, n = 1) in the foreground or in the
 * background (bg); returns the last command's status.
 */
static int exec_pipeline(struct node **kids, int n, bool bg, const char *text)
{
	int procs[MAX_PIPELINE], nprocs = 0;
	int prev = -1, pgid = 0, status = 0;
	bool last_is_proc = false;
	bool lastpipe = !interactive && !bg;

	if (n > MAX_PIPELINE) {
		fprintf(stderr, "sh: a pipeline of more than %d commands\n", MAX_PIPELINE);
		return 2;
	}
	if (bg && !interactive)
		prev = open("/dev/null", O_RDONLY | O_CLOEXEC);
	for (int i = 0; i < n; i++) {
		struct node *k = kids[i];
		bool last = i == n - 1;
		bool here_ok = (last && lastpipe) || (n == 1 && !bg);
		int p[2] = { -1, -1 };
		int proc = -1;

		if (!last && pipe2(p, O_CLOEXEC) < 0) {
			perror("sh: pipe");
			status = 1;
			break;
		}
		if (k->type == N_SIMPLE) {
			struct strv argv = { 0 }, assigns = { 0 };
			if (!expand_simple(k, &argv, &assigns)) {
				status = 1;
				if (!interactive)
					sh_exit(1);
			} else if (argv.n && !runs_here(argv.v[0])) {
				status = run_simple(k, &argv, &assigns, prev, p[1], &pgid, &proc);
			} else if (here_ok) {
				status = run_simple(k, &argv, &assigns, prev, p[1], &pgid, &proc);
			} else {
				proc = spawn_sub(k->text, prev, p[1], &pgid);
				status = proc < 0;
			}
			strv_free(&argv);
			strv_free(&assigns);
		} else if (here_ok) {
			struct saved_fds sv = { 0 };
			set_io(&sv, prev, p[1]);
			status = exec_node(k);
			restore_fds(&sv);
		} else {
			proc = spawn_sub(k->text, prev, p[1], &pgid);
			status = proc < 0;
		}
		if (prev >= 0)
			close(prev);
		if (p[1] >= 0)
			close(p[1]);
		prev = p[0];
		if (proc >= 0)
			procs[nprocs++] = proc;
		last_is_proc = proc >= 0;
	}
	if (prev >= 0)
		close(prev);
	if (nprocs == 0)
		return status;
	if (bg) {
		last_background = pgid;
		job_new(text, procs, nprocs, pgid, true);
		return 0;
	}
	if (interactive) {
		int r = job_wait_fg(job_new(text, procs, nprocs, pgid, false));
		return last_is_proc ? r : status;
	}
	for (int i = 0; i < nprocs; i++) {
		int st = proc_wait(procs[i]);
		if (i == nprocs - 1 && last_is_proc)
			status = job_status(st);
	}
	return status;
}

/* A command run with &. */
static int run_background(struct node *n)
{
	if (n->type == N_SIMPLE)
		return exec_pipeline(&n, 1, true, n->text);
	if (n->type == N_PIPELINE && !n->negate)
		return exec_pipeline(n->kids, n->nkids, true, n->text);
	int pgid = 0;
	int in = interactive ? -1 : open("/dev/null", O_RDONLY | O_CLOEXEC);
	int proc = spawn_sub(n->text, in, -1, &pgid);
	if (in >= 0)
		close(in);
	if (proc >= 0) {
		last_background = pgid;
		job_new(n->text, &proc, 1, pgid, true);
	}
	return 0;
}

/* ------------------------------------------------------------- the tree */

/* After a loop's condition or body: leave the loop? */
static bool loop_done(void)
{
	if (ctl == C_BREAK) {
		if (--ctl_count == 0)
			ctl = C_NONE;
		return true;
	}
	if (ctl == C_CONTINUE) {
		if (--ctl_count == 0) {
			ctl = C_NONE;
			return false;
		}
		return true;
	}
	return ctl == C_RETURN || interrupted;
}

static int condition(struct node *n)
{
	no_errexit++;
	int status = exec_node(n);
	no_errexit--;
	return status;
}

static int exec_loop(struct node *n)
{
	int status = 0;
	loop_depth++;
	for (;;) {
		int c = condition(n->a);
		if (ctl != C_NONE || interrupted) {
			if (loop_done())
				break;
			continue;
		}
		if ((c == 0) != (n->type == N_WHILE))
			break;
		status = exec_node(n->b);
		if (loop_done())
			break;
	}
	loop_depth--;
	return status;
}

static int exec_for(struct node *n)
{
	struct strv words = { 0 };
	int status = 0;

	if (n->has_in) {
		expand_failed = false;
		if (!expand_fields(n->words, n->nwords, &words)) {
			strv_free(&words);
			return 1;
		}
	} else {
		for (int i = 0; i < pos.n; i++)
			strv_add(&words, strdup(pos.v[i]));
	}
	loop_depth++;
	for (int i = 0; i < words.n; i++) {
		if (!var_set(n->name, words.v[i])) {
			status = 1;
			break;
		}
		status = exec_node(n->a);
		if (loop_done())
			break;
	}
	loop_depth--;
	strv_free(&words);
	return status;
}

static int exec_case(struct node *n)
{
	expand_failed = false;
	char *subject = expand_str(n->subject, false);
	int status = 0;
	for (struct case_item *it = n->items; it; it = it->next) {
		for (int i = 0; i < it->npats; i++) {
			char *pat = expand_pattern(it->pats[i]);
			bool match = fnmatch(pat, subject, 0) == 0;
			free(pat);
			if (match) {
				status = exec_node(it->body);
				free(subject);
				return status;
			}
		}
	}
	free(subject);
	return status;
}

static int exec_subshell(struct node *n)
{
	int pgid = 0;
	int proc = spawn_sub(n->a->text, -1, -1, &pgid);
	if (proc < 0)
		return 1;
	if (interactive)
		return job_wait_fg(job_new(n->text, &proc, 1, pgid, false));
	return job_status(proc_wait(proc));
}

/* set -e: a command failed outside a condition. */
static void check_errexit(int status)
{
	if (opt_errexit && status != 0 && !no_errexit && !exempt && ctl == C_NONE)
		sh_exit(status);
}

static int exec_list(struct node *n)
{
	int status = 0;
	for (int i = 0; i < n->nkids; i++) {
		if (ctl != C_NONE || interrupted)
			break;
		exempt = false;
		if (n->bg[i]) {
			status = run_background(n->kids[i]);
		} else {
			status = exec_node(n->kids[i]);
			check_errexit(status);
		}
		last_status = status;
		run_traps();
	}
	return status;
}

int exec_node(struct node *n)
{
	struct saved_fds sv = { 0 };
	int status = 0;

	if (!n)
		return 0;
	if (opt_noexec)
		return 0;
	if (n->redirs && n->type != N_SIMPLE && n->type != N_SUBSHELL && n->type != N_FUNC) {
		if (!do_redirs(n->redirs, &sv)) {
			restore_fds(&sv);
			return 1;
		}
	}
	switch (n->type) {
	case N_LIST:
		status = exec_list(n);
		break;
	case N_AND:
	case N_OR:
		status = condition(n->a);
		if (ctl != C_NONE || interrupted)
			break;
		if ((status == 0) == (n->type == N_AND)) {
			last_status = status;
			status = exec_node(n->b);
		} else {
			exempt = true;
		}
		break;
	case N_PIPELINE:
		if (n->negate)
			no_errexit++;
		status = exec_pipeline(n->kids, n->nkids, false, n->text);
		if (n->negate) {
			no_errexit--;
			status = !status;
			exempt = true;
		}
		break;
	case N_SIMPLE:
		status = exec_pipeline(&n, 1, false, n->text);
		break;
	case N_SUBSHELL:
		if (n->redirs) {
			if (!do_redirs(n->redirs, &sv)) {
				status = 1;
				break;
			}
		}
		status = exec_subshell(n);
		break;
	case N_GROUP:
		status = exec_node(n->a);
		break;
	case N_IF: {
		int c = condition(n->a);
		if (ctl != C_NONE || interrupted)
			break;
		if (c == 0)
			status = exec_node(n->b);
		else if (n->c)
			status = exec_node(n->c);
		break;
	}
	case N_WHILE:
	case N_UNTIL:
		status = exec_loop(n);
		break;
	case N_FOR:
		status = exec_for(n);
		break;
	case N_CASE:
		status = exec_case(n);
		break;
	case N_FUNC:
		func_set(n->name, n);
		break;
	}
	restore_fds(&sv);
	last_status = status;
	return status;
}

/* Run a complete command, as read. */
void run_command(struct node *n)
{
	exempt = false;
	last_status = exec_node(n);
	check_errexit(last_status);
}

/* Run a string: eval, sh -c, traps, a subshell's state. */
int run_string(const char *src, const char *what)
{
	size_t at = 0;
	for (;;) {
		struct node *n;
		enum parse_result r = parse_next(src, &at, &n, true);
		if (r == P_EMPTY)
			break;
		if (r == P_INCOMPLETE) {
			fprintf(stderr, "sh: %s: the text ends inside a command\n", what);
			return last_status = 2;
		}
		if (r == P_ERROR)
			return last_status = 2;
		run_command(n);
		free_node(n);
		if (ctl != C_NONE || interrupted)
			break;
	}
	return last_status;
}
