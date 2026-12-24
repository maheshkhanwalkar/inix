/*
 * sh: a small command interpreter.
 *
 *   cmd arg 'quoted arg' "with $VAR"    words, quotes, $VAR ${VAR} $? $!
 *   ls *.c src/?/[a-m]*                 wildcards (unquoted * ? [...])
 *   cmd < in > out >> log 2> err        redirection
 *   cmd > log 2>&1      cmd >&2          standard error to output, and back
 *   a | b | c                           pipelines
 *   a ; b      a && b      a || b       sequences and conditionals
 *   cmd &                               run without waiting ($! is its pid)
 *   # comment
 *
 * Builtins: cd, pwd, exit, export, unset, set, source (.), help,
 * history, and for job control jobs, fg and bg.  An interactive shell runs each
 * pipeline as a job, a process group of its own: ^Z stops the one in the
 * foreground, "fg %2" brings job 2 back, "bg" continues the last one in
 * the background.
 * Other commands are looked up in $PATH and spawned.  "sh file" runs a
 * script; "sh -c 'cmds'" runs a string; "sh -l" is a login shell, which
 * shows /etc/motd first.
 *
 * An interactive shell edits its lines with history, Tab completion and
 * suggestions from both (edit.c has the keys).
 */
#include <ctype.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fnmatch.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include "edit.h"

#define MAX_WORDS 1024
#define MAX_LINE  4096

/* Tokens: words and operators. */
enum tok {
	T_WORD, T_SEMI, T_AND, T_OR, T_BG, T_PIPE,
	T_LT, T_GT, T_GTGT, T_ERRGT,     /* < > >> 2> */
	T_ERR_TO_OUT, T_OUT_TO_ERR,      /* 2>&1 >&2 */
	T_END
};

struct lexer {
	const char *p;
	char word[MAX_LINE];
	/*
	 * The word as a wildcard pattern, with quoted * ? [ \ escaped by
	 * a backslash; 'glob' is set if it has an unquoted wildcard.
	 */
	char pattern[2 * MAX_LINE];
	bool glob;
};

/* Append a character of the word, and to the pattern (escaped if quoted). */
static void put(struct lexer *lx, size_t *n, size_t *pn, char c, bool quoted)
{
	lx->word[(*n)++] = c;
	if (quoted && strchr("*?[\\", c))
		lx->pattern[(*pn)++] = '\\';
	lx->pattern[(*pn)++] = c;
}

static int last_status;
static int last_background;     /* $!: the first process of the last job run with & */
static bool interactive;

/* Append the value of a variable reference at *pp (just past the '$'). */
static size_t expand_var(const char **pp, char *out, size_t room)
{
	const char *p = *pp;
	char name[64];
	size_t n = 0;
	char status[16];
	const char *val = NULL;

	if (*p == '?' || *p == '!' || *p == '$') {
		snprintf(status, sizeof(status), "%d", *p == '?' ? last_status :
						       *p == '!' ? last_background : (int)getpid());
		val = status;
		p++;
	} else {
		bool brace = *p == '{';
		if (brace)
			p++;
		while ((isalnum((unsigned char)*p) || *p == '_') && n < sizeof(name) - 1)
			name[n++] = *p++;
		name[n] = '\0';
		if (brace && *p == '}')
			p++;
		if (n == 0 && !brace) {
			*pp = p;
			if (room > 0)
				*out = '$';
			return room > 0;
		}
		val = getenv(name);
	}
	*pp = p;
	if (!val)
		return 0;
	size_t len = strlen(val);
	if (len > room)
		len = room;
	memcpy(out, val, len);
	return len;
}

static enum tok next(struct lexer *lx)
{
	const char *p = lx->p;

	while (*p == ' ' || *p == '\t')
		p++;
	if (*p == '#')
		while (*p && *p != '\n')
			p++;
	lx->p = p + 1;
	switch (*p) {
	case '\0':
		lx->p = p;
		return T_END;
	case '\n':
	case ';':
		return T_SEMI;
	case '&':
		if (p[1] == '&') {
			lx->p = p + 2;
			return T_AND;
		}
		return T_BG;
	case '|':
		if (p[1] == '|') {
			lx->p = p + 2;
			return T_OR;
		}
		return T_PIPE;
	case '<':
		return T_LT;
	case '>':
		if (p[1] == '>') {
			lx->p = p + 2;
			return T_GTGT;
		}
		if (p[1] == '&' && p[2] == '2') {
			lx->p = p + 3;
			return T_OUT_TO_ERR;
		}
		return T_GT;
	case '2':
		if (p[1] == '>' && p[2] == '&' && p[3] == '1') {
			lx->p = p + 4;
			return T_ERR_TO_OUT;
		}
		if (p[1] == '>') {
			lx->p = p + 2;
			return T_ERRGT;
		}
		break;
	}

	/* A word, with quotes and expansion. */
	size_t n = 0, pn = 0, max = sizeof(lx->word) - 1;
	char quote = 0;
	char val[MAX_LINE];
	lx->glob = false;
	while (*p && n < max) {
		char c = *p;
		if (quote) {
			if (c == quote) {
				quote = 0;
				p++;
			} else if (c == '$' && quote == '"') {
				p++;
				size_t len = expand_var(&p, val, max - n);
				for (size_t i = 0; i < len; i++)
					put(lx, &n, &pn, val[i], true);
			} else if (c == '\\' && quote == '"' && (p[1] == '"' || p[1] == '\\' || p[1] == '$')) {
				put(lx, &n, &pn, p[1], true);
				p += 2;
			} else {
				put(lx, &n, &pn, c, true);
				p++;
			}
			continue;
		}
		if (strchr(" \t\n;&|<>#", c))
			break;
		if (c == '\'' || c == '"') {
			quote = c;
			p++;
		} else if (c == '\\' && p[1]) {
			put(lx, &n, &pn, p[1], true);
			p += 2;
		} else if (c == '$') {
			/* Variable values are not searched for wildcards. */
			p++;
			size_t len = expand_var(&p, val, max - n);
			for (size_t i = 0; i < len; i++)
				put(lx, &n, &pn, val[i], true);
		} else {
			if (strchr("*?[", c))
				lx->glob = true;
			put(lx, &n, &pn, c, false);
			p++;
		}
	}
	lx->word[n] = '\0';
	lx->pattern[pn] = '\0';
	lx->p = p;
	return T_WORD;
}

/* ------------------------------------------------------------ wildcards */

static bool has_wild(const char *p, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (p[i] == '\\' && i + 1 < len)
			i++;
		else if (strchr("*?[", p[i]))
			return true;
	}
	return false;
}

struct matches {
	char **v;
	int n, cap;
};

static void add_match(struct matches *m, const char *path)
{
	if (m->n == m->cap) {
		m->cap = m->cap ? 2 * m->cap : 16;
		m->v = realloc(m->v, m->cap * sizeof(*m->v));
	}
	m->v[m->n++] = strdup(path);
}

/*
 * Match the rest of a pattern under 'base' (what is matched so far, ""
 * or ending in '/'), one path component at a time.
 */
static void glob_walk(const char *base, const char *rest, struct matches *m)
{
	size_t clen = strcspn(rest, "/");
	const char *next = rest + clen;
	while (*next == '/')
		next++;
	char comp[NAME_MAX + 1], path[PATH_MAX];

	if (clen > NAME_MAX)
		return;
	memcpy(comp, rest, clen);
	comp[clen] = '\0';

	if (!has_wild(comp, clen)) {
		/* A plain component: take it as it is (without escapes). */
		char plain[NAME_MAX + 1];
		size_t k = 0;
		for (size_t i = 0; i < clen; i++) {
			if (comp[i] == '\\' && i + 1 < clen)
				i++;
			plain[k++] = comp[i];
		}
		plain[k] = '\0';
		snprintf(path, sizeof(path), "%s%s%s", base, plain, *next ? "/" : "");
		struct stat st;
		if (*next)
			glob_walk(path, next, m);
		else if (stat(path, &st) == 0)
			add_match(m, path);
		return;
	}

	DIR *d = opendir(*base ? base : ".");
	if (!d)
		return;
	struct dirent *e;
	while ((e = readdir(d))) {
		/* Dot files only match a pattern that starts with a dot. */
		if (e->d_name[0] == '.' && comp[0] != '.')
			continue;
		if (fnmatch(comp, e->d_name, 0) != 0)
			continue;
		if (*next) {
			if (e->d_type == DT_DIR) {
				snprintf(path, sizeof(path), "%s%s/", base, e->d_name);
				glob_walk(path, next, m);
			}
		} else {
			snprintf(path, sizeof(path), "%s%s", base, e->d_name);
			add_match(m, path);
		}
	}
	closedir(d);
}

static int cmp_str(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Add a word to argv, expanding wildcards; no match leaves the word as it is. */
static void add_word(struct lexer *lx, int *argc, char **argv)
{
	struct matches m = { 0 };

	if (lx->glob) {
		const char *pat = lx->pattern;
		glob_walk(*pat == '/' ? "/" : "", pat + strspn(pat, "/"), &m);
		qsort(m.v, m.n, sizeof(*m.v), cmp_str);
	}
	if (m.n == 0 && *argc < MAX_WORDS)
		argv[(*argc)++] = strdup(lx->word);
	for (int i = 0; i < m.n; i++) {
		if (*argc < MAX_WORDS)
			argv[(*argc)++] = m.v[i];
		else
			free(m.v[i]);
	}
	free(m.v);
}

/* ------------------------------------------------------------- builtins */

static int run_file(const char *path);
static int job_builtin(int argc, char **argv, bool *handled);
static bool stopped_jobs(void);
static void hangup_jobs(void);

const char *const sh_builtins[] = {
	"cd", "pwd", "exit", "export", "unset", "set", "source", "help", "history",
	"jobs", "fg", "bg", "ulimit", NULL,
};

/* ulimit's resources: its flag, the resource, the unit (bytes, or 1), and what it is. */
static const struct {
	char flag;
	int res;
	unsigned long unit;
	const char *what;
} limits[] = {
	{ 't', RLIMIT_CPU, 1, "CPU time (s)" },
	{ 'f', RLIMIT_FSIZE, 1024, "file size (KiB)" },
	{ 'd', RLIMIT_DATA, 1024, "data (KiB)" },
	{ 's', RLIMIT_STACK, 1024, "stack (KiB)" },
	{ 'c', RLIMIT_CORE, 1024, "core files (KiB)" },
	{ 'n', RLIMIT_NOFILE, 1, "open files" },
	{ 'u', RLIMIT_NPROC, 1, "threads of the user" },
	{ 'v', RLIMIT_AS, 1024, "memory (KiB)" },
};

static void show_limit(int i, bool hard, bool named)
{
	struct rlimit rl;
	getrlimit(limits[i].res, &rl);
	rlim_t v = hard ? rl.rlim_max : rl.rlim_cur;
	if (named)
		printf("-%c %-22s ", limits[i].flag, limits[i].what);
	if (v == RLIM_INFINITY)
		puts("unlimited");
	else
		printf("%llu\n", (unsigned long long)(v / limits[i].unit));
}

/*
 * ulimit [-H | -S] [-a | -tfdscnuv] [value | unlimited]: show (the soft
 * limit, unless -H) or set (both, unless -H or -S) one of our resource
 * limits, which our children get: -f if none is named.
 */
static int ulimit_builtin(int argc, char **argv)
{
	bool hard = false, soft = false, all = false;
	int which = 1, i = 1;                   /* (-f) */

	for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
		for (const char *o = argv[i] + 1; *o; o++) {
			size_t j;
			if (*o == 'H' || *o == 'S' || *o == 'a') {
				hard |= *o == 'H';
				soft |= *o == 'S';
				all |= *o == 'a';
				continue;
			}
			for (j = 0; j < sizeof(limits) / sizeof(limits[0]) && limits[j].flag != *o; j++)
				;
			if (j == sizeof(limits) / sizeof(limits[0])) {
				warnx("ulimit: -%c: no such limit", *o);
				return 2;
			}
			which = j;
		}
	}
	if (all) {
		for (size_t j = 0; j < sizeof(limits) / sizeof(limits[0]); j++)
			show_limit(j, hard, true);
		return 0;
	}
	if (i == argc) {
		show_limit(which, hard, false);
		return 0;
	}
	struct rlimit rl;
	rlim_t v;
	char *end;
	if (strcmp(argv[i], "unlimited") == 0) {
		v = RLIM_INFINITY;
	} else {
		unsigned long long n = strtoull(argv[i], &end, 10);
		if (!*argv[i] || *end) {
			warnx("ulimit: %s: not a number", argv[i]);
			return 2;
		}
		v = n * limits[which].unit;
	}
	getrlimit(limits[which].res, &rl);
	if (hard || !soft)
		rl.rlim_max = v;
	if (soft || !hard)
		rl.rlim_cur = v;
	if (setrlimit(limits[which].res, &rl) < 0) {
		warn("ulimit");
		return 1;
	}
	return 0;
}

static int builtin(int argc, char **argv, bool *handled)
{
	int r = job_builtin(argc, argv, handled);
	if (*handled)
		return r;
	*handled = true;
	if (strcmp(argv[0], "cd") == 0) {
		const char *dir = argc > 1 ? argv[1] : getenv("HOME");
		if (chdir(dir ? dir : "/") < 0) {
			warn("cd: %s", dir);
			return 1;
		}
		char cwd[PATH_MAX];
		setenv("PWD", getcwd(cwd, sizeof(cwd)), 1);
		return 0;
	}
	if (strcmp(argv[0], "pwd") == 0) {
		char cwd[PATH_MAX];
		puts(getcwd(cwd, sizeof(cwd)));
		return 0;
	}
	if (strcmp(argv[0], "exit") == 0) {
		static bool warned;
		if (stopped_jobs() && !warned) {
			warned = true;          /* (exit again to leave them) */
			warnx("there are stopped jobs");
			return 1;
		}
		hangup_jobs();
		exit(argc > 1 ? atoi(argv[1]) : last_status);
	}
	if (strcmp(argv[0], "export") == 0) {
		for (int i = 1; i < argc; i++) {
			char *eq = strchr(argv[i], '=');
			if (eq) {
				*eq = '\0';
				setenv(argv[i], eq + 1, 1);
			}
		}
		return 0;
	}
	if (strcmp(argv[0], "unset") == 0) {
		for (int i = 1; i < argc; i++)
			unsetenv(argv[i]);
		return 0;
	}
	if (strcmp(argv[0], "set") == 0) {
		extern char **environ;
		for (char **e = environ; e && *e; e++)
			puts(*e);
		return 0;
	}
	if (strcmp(argv[0], "source") == 0 || strcmp(argv[0], ".") == 0) {
		if (argc < 2) {
			warnx("%s: file name required", argv[0]);
			return 1;
		}
		return run_file(argv[1]);
	}
	if (strcmp(argv[0], "history") == 0)
		return edit_history(argc, argv);
	if (strcmp(argv[0], "ulimit") == 0)
		return ulimit_builtin(argc, argv);
	if (strcmp(argv[0], "help") == 0) {
		puts("Builtins: cd pwd exit export unset set source help history jobs fg bg ulimit\n"
		     "Syntax: cmd args < in > out >> append 2> err ; && || &\n"
		     "Editing: Tab completes, Up/Down and ^R search the history, Right takes\n"
		     "the grey suggestion, ^A ^E ^W ^U ^K ^Y as in other shells.\n"
		     "Commands are in /bin and /sbin; man sh, man ls, ... say more, and\n"
		     "man -k word finds the pages about something.");
		return 0;
	}
	*handled = false;
	return 0;
}

/* ------------------------------------------------------------ commands */

struct redirect {
	int fd;
	char *path;                     /* NULL: a copy of descriptor 'from' */
	int flags;
	int from;
};

struct command {
	int argc;
	char *argv[MAX_WORDS + 1];
	int nredir;
	struct redirect redir[8];
};

#define MAX_PIPELINE 16

static void free_command(struct command *c)
{
	for (int i = 0; i < c->argc; i++)
		free(c->argv[i]);
	for (int i = 0; i < c->nredir; i++)
		free(c->redir[i].path);
	c->argc = c->nredir = 0;
}

/*
 * Start one command with standard input and output taken from in and
 * out (unless -1), then its redirections.  Builtins run right here.
 * Returns a process handle, or -1 with *status set.
 */
static int start_command(struct command *c, int in, int out, int *pgid, int *status)
{
	int saved[3] = { -1, -1, -1 };
	int proc = -1;
	bool handled;

	*status = 0;
	/*
	 * Children inherit our descriptors 0-2, so set those up and restore
	 * later.  Everything else of ours is close-on-exec (the pipes too,
	 * see run_pipeline), so that a child gets only those three: one
	 * holding a pipe's other end would keep it from ever ending.
	 */
	if (in >= 0) {
		saved[0] = fcntl(0, F_DUPFD_CLOEXEC, 0);
		dup2(in, 0);
	}
	if (out >= 0) {
		saved[1] = fcntl(1, F_DUPFD_CLOEXEC, 0);
		dup2(out, 1);
	}
	for (int i = 0; i < c->nredir; i++) {
		int fd = c->redir[i].path
			 ? open(c->redir[i].path, c->redir[i].flags | O_CLOEXEC, 0644)
			 : fcntl(c->redir[i].from, F_DUPFD_CLOEXEC, 0);
		if (fd < 0) {
			warn("%s", c->redir[i].path ? c->redir[i].path : "redirection");
			*status = 1;
			goto restore;
		}
		int t = c->redir[i].fd;
		if (saved[t] < 0)
			saved[t] = fcntl(t, F_DUPFD_CLOEXEC, 0);
		dup2(fd, t);
		close(fd);
	}

	c->argv[c->argc] = NULL;
	*status = builtin(c->argc, c->argv, &handled);
	if (!handled) {
		fflush(stdout);
		/*
		 * Interactive: each job is a process group of its own (see
		 * run_pipeline), led by its first process, whose pid *pgid
		 * gets in any case (for $!).
		 */
		int pid;
		struct spawn_opts opts = { .flags = interactive ? SPAWN_SETPGID : 0,
					   .pgid = *pgid, .pid = &pid };
		proc = spawnvp(c->argv[0], c->argv, &opts);
		if (proc >= 0 && !*pgid)
			*pgid = pid;
		if (proc < 0) {
			warnx("%s: %s", c->argv[0],
			      proc == -ENOENT ? "command not found" : strerror(-proc));
			*status = 127;
			proc = -1;
		}
	}
	fflush(stdout);
restore:
	for (int t = 0; t < 3; t++) {
		if (saved[t] >= 0) {
			dup2(saved[t], t);
			close(saved[t]);
		}
	}
	return proc;
}

/*
 * The shell's view of a wait status: the exit code, or 128 plus the
 * signal that killed the process, which an interactive shell reports
 * unless it is an interrupt (the console showed ^C) or a broken pipe.
 */
static int job_status(int status)
{
	if (!WIFSIGNALED(status))
		return WEXITSTATUS(status);
	int sig = WTERMSIG(status);
	if (interactive && sig != SIGINT && sig != SIGPIPE)
		fprintf(stderr, "%s\n", strsignal(sig));
	return 128 + sig;
}

/* ----------------------------------------------------------------- jobs */

/*
 * Jobs, for an interactive shell: each pipeline is a process group of
 * its own, which is the terminal's foreground group while the shell
 * waits for it, so that ^C and ^Z reach it and not the shell.  The table
 * keeps the jobs running in the background or stopped, numbered from 1.
 */
#define MAX_JOBS 16

struct job {
	int pgid;                       /* 0: a free slot */
	int nprocs;
	int procs[MAX_PIPELINE];        /* process handles; -1 once it is done */
	int status;                     /* the last process's, once it is done */
	bool stopped;
	char text[80];                  /* the command, for messages */
};

static struct job jobs[MAX_JOBS];
static int current = -1;                /* the job fg and bg take by default */

static int new_job(struct command *cmds, int n, int *procs, int pgid)
{
	for (int i = 0; i < MAX_JOBS; i++) {
		struct job *j = &jobs[i];
		if (j->pgid)
			continue;
		*j = (struct job){ .pgid = pgid, .nprocs = n };
		memcpy(j->procs, procs, n * sizeof(*procs));
		for (int c = 0; c < n; c++)
			for (int w = 0; w < cmds[c].argc; w++)
				snprintf(j->text + strlen(j->text), sizeof(j->text) - strlen(j->text),
					 "%s%s", c && !w ? " | " : w ? " " : "", cmds[c].argv[w]);
		return i;
	}
	return -1;
}

static void free_job(int i)
{
	for (int p = 0; p < jobs[i].nprocs; p++)
		if (jobs[i].procs[p] >= 0)
			sys_handle_close(jobs[i].procs[p]);
	jobs[i].pgid = 0;
	if (current == i)
		current = -1;
}

/*
 * Wait for job i's processes (WNOHANG: only see what has happened).
 * Returns 1 once all are done, 0 if one stopped (it is marked so),
 * -1 if some still run.
 */
static int poll_job(int i, int options)
{
	struct job *j = &jobs[i];
	for (int p = 0; p < j->nprocs; p++) {
		if (j->procs[p] < 0)
			continue;
		long r;
		while ((r = sys_wait(j->procs[p], options | WUNTRACED | WCONTINUED)) == -EINTR ||
		       (r >= 0 && WIFCONTINUED(r)))
			if (r > 0)
				j->stopped = false;     /* (by someone's SIGCONT) */
		if (r == -EAGAIN)
			return -1;
		if (r >= 0 && WIFSTOPPED(r)) {
			j->stopped = true;
			j->status = r;
			current = i;
			return 0;
		}
		sys_handle_close(j->procs[p]);
		j->procs[p] = -1;
		if (p == j->nprocs - 1)
			j->status = r < 0 ? 0 : r;
	}
	return 1;
}

/* Wait for job i in the foreground; returns its status (see job_status). */
static int wait_job(int i)
{
	struct job *j = &jobs[i];
	tcsetpgrp(0, j->pgid);
	int done;
	/*
	 * A job that read the terminal before it was given it was stopped
	 * as a background one (SIGTTIN): it is not, so it goes on.
	 */
	while (!(done = poll_job(i, 0)) &&
	       (WSTOPSIG(j->status) == SIGTTIN || WSTOPSIG(j->status) == SIGTTOU)) {
		j->stopped = false;
		kill(-j->pgid, SIGCONT);
	}
	tcsetpgrp(0, getpgrp());
	if (!done) {
		printf("[%d]+  %s\t%s\n", i + 1, strsignal(WSTOPSIG(j->status)), j->text);
		return 128 + WSTOPSIG(j->status);
	}
	int status = job_status(j->status);
	free_job(i);
	return status;
}

/* Before a prompt: say which background jobs have finished or stopped. */
static void report_jobs(void)
{
	for (int i = 0; i < MAX_JOBS; i++) {
		struct job *j = &jobs[i];
		bool was_stopped = j->stopped;
		if (!j->pgid)
			continue;
		int r = poll_job(i, WNOHANG);
		if (r == 0 && !was_stopped) {
			printf("[%d]+  %s\t%s\n", i + 1, strsignal(WSTOPSIG(j->status)), j->text);
		} else if (r == 1) {
			if (WIFSIGNALED(j->status))
				printf("[%d]   %s\t%s\n", i + 1, strsignal(WTERMSIG(j->status)), j->text);
			else if (WEXITSTATUS(j->status))
				printf("[%d]   Exit %d\t%s\n", i + 1, WEXITSTATUS(j->status), j->text);
			else
				printf("[%d]   Done\t%s\n", i + 1, j->text);
			free_job(i);
		}
	}
}

static bool stopped_jobs(void)
{
	for (int i = 0; i < MAX_JOBS; i++)
		if (jobs[i].pgid && jobs[i].stopped)
			return true;
	return false;
}

/* Leaving: stopped jobs would stay stopped for ever, so end them. */
static void hangup_jobs(void)
{
	for (int i = 0; i < MAX_JOBS; i++) {
		if (jobs[i].pgid && jobs[i].stopped) {
			kill(-jobs[i].pgid, SIGHUP);
			kill(-jobs[i].pgid, SIGCONT);
		}
	}
}

/* "%n", "n" or nothing (the current job): a job's index, or -1. */
static int which_job(int argc, char **argv)
{
	int i = current;
	if (argc > 1)
		i = atoi(argv[1] + (argv[1][0] == '%')) - 1;
	else if (i < 0)
		for (int k = MAX_JOBS - 1; k >= 0 && i < 0; k--)
			if (jobs[k].pgid)
				i = k;          /* the newest */
	if (i < 0 || i >= MAX_JOBS || !jobs[i].pgid) {
		warnx("%s: no such job", argv[0]);
		return -1;
	}
	return i;
}

static int job_builtin(int argc, char **argv, bool *handled)
{
	*handled = true;
	if (strcmp(argv[0], "jobs") == 0) {
		report_jobs();
		for (int i = 0; i < MAX_JOBS; i++)
			if (jobs[i].pgid)
				printf("[%d]%c  %s\t%s\n", i + 1, i == current ? '+' : ' ',
				       jobs[i].stopped ? strsignal(WSTOPSIG(jobs[i].status)) : "Running",
				       jobs[i].text);
		return 0;
	}
	bool fg = strcmp(argv[0], "fg") == 0;
	if (fg || strcmp(argv[0], "bg") == 0) {
		int i = interactive ? which_job(argc, argv) : -1;
		if (i < 0)
			return 1;
		struct job *j = &jobs[i];
		if (fg)
			printf("%s\n", j->text);
		else
			printf("[%d]  %s &\n", i + 1, j->text);
		j->stopped = false;
		current = i;
		if (fg)
			tcsetpgrp(0, j->pgid);  /* (before it runs, to read the terminal) */
		kill(-j->pgid, SIGCONT);
		return fg ? wait_job(i) : 0;
	}
	*handled = false;
	return 0;
}

/*
 * Run a pipeline; returns the status of its last command.  An
 * interactive shell makes it a job (see above).
 */
static int run_pipeline(struct command *cmds, int n, bool bg)
{
	int procs[MAX_PIPELINE];
	int status = 0, prev = -1, pgid = 0;

	for (int i = 0; i < n; i++) {
		int p[2] = { -1, -1 };
		if (i + 1 < n && pipe2(p, O_CLOEXEC) < 0) {
			warn("pipe");
			status = 1;
			n = i;
			break;
		}
		procs[i] = start_command(&cmds[i], prev, p[1], &pgid, &status);
		if (prev >= 0)
			close(prev);
		if (p[1] >= 0)
			close(p[1]);
		prev = p[0];
	}
	if (prev >= 0)
		close(prev);
	if (bg && pgid)
		last_background = pgid;

	int job = interactive && pgid ? new_job(cmds, n, procs, pgid) : -1;
	if (job >= 0) {
		if (!bg)
			return wait_job(job);
		printf("[%d] %d\n", job + 1, pgid);
		current = job;
		return 0;
	}
	for (int i = 0; i < n; i++) {
		if (procs[i] < 0)
			continue;
		if (bg)
			sys_handle_close(procs[i]);     /* nobody waits for it */
		else if (i == n - 1)
			status = job_status(proc_wait(procs[i]));
		else
			proc_wait(procs[i]);
	}
	return status;
}

/* Run a line: pipelines joined by ; && || &. */
static void run_line(const char *line)
{
	static struct command cmds[MAX_PIPELINE];
	struct lexer lx = { .p = line };
	int ncmd = 0;
	enum tok t;
	bool skipping = false;
	struct command *c = &cmds[0];

	do {
		t = next(&lx);
		switch (t) {
		case T_WORD:
			add_word(&lx, &c->argc, c->argv);
			break;
		case T_LT:
		case T_GT:
		case T_GTGT:
		case T_ERRGT:
			if (next(&lx) != T_WORD) {
				warnx("missing file name after redirection");
				goto fail;
			}
			if (c->nredir < 8) {
				struct redirect *r = &c->redir[c->nredir++];
				r->path = strdup(lx.word);
				r->fd = t == T_LT ? 0 : t == T_ERRGT ? 2 : 1;
				r->flags = t == T_LT ? O_RDONLY :
					O_WRONLY | O_CREAT | (t == T_GTGT ? O_APPEND : O_TRUNC);
			}
			break;
		case T_ERR_TO_OUT:
		case T_OUT_TO_ERR:
			if (c->nredir < 8) {
				bool to_out = t == T_ERR_TO_OUT;
				c->redir[c->nredir++] = (struct redirect){
					.fd = to_out ? 2 : 1, .from = to_out ? 1 : 2 };
			}
			break;
		case T_PIPE:
			if (c->argc == 0 || ncmd + 1 == MAX_PIPELINE) {
				warnx("syntax error near '|'");
				goto fail;
			}
			c = &cmds[++ncmd];
			break;
		default:
			/* The end of a pipeline. */
			if (c->argc > 0)
				ncmd++;
			else if (ncmd > 0) {
				warnx("syntax error: missing command after '|'");
				goto fail;
			}
			if (ncmd > 0 && !skipping)
				last_status = run_pipeline(cmds, ncmd, t == T_BG);
			for (int i = 0; i <= ncmd && i < MAX_PIPELINE; i++)
				free_command(&cmds[i]);
			ncmd = 0;
			c = &cmds[0];
			/*
			 * a && b: skip b if the last status is a failure; a || b:
			 * skip b on success.  Skipped commands leave the status
			 * alone, so "a && b || c" runs c when a fails.
			 */
			if (t == T_AND)
				skipping = last_status != 0;
			else if (t == T_OR)
				skipping = last_status == 0;
			else
				skipping = false;
			break;
		}
	} while (t != T_END);
	return;
fail:
	for (int i = 0; i <= ncmd && i < MAX_PIPELINE; i++)
		free_command(&cmds[i]);
	last_status = 2;
}

/* Read and run lines at the prompt (edit.c reads them). */
static void run_interactive(void)
{
	static char user[32];
	char prompt[PATH_MAX + 64], cwd[PATH_MAX];

	edit_init();
	for (;;) {
		report_jobs();
		if (!*user) {   /* the prompt shows who we are */
			struct passwd *pw = getpwuid(getuid());
			if (pw)
				strlcpy(user, pw->pw_name, sizeof(user));
			else
				snprintf(user, sizeof(user), "%u", getuid());
		}
		snprintf(prompt, sizeof(prompt), "\033[1;32m%s@inix\033[0m:\033[1;34m%s\033[0m%c ",
			 user, getcwd(cwd, sizeof(cwd)), getuid() == 0 ? '#' : '$');
		char *line = edit_line(prompt);
		if (!line) {
			putchar('\n');
			return;
		}
		edit_remember(line);
		run_line(line);
	}
}

static void run_stream(FILE *in)
{
	char line[MAX_LINE];

	for (;;) {
		if (!fgets(line, sizeof(line), in))
			return;
		run_line(line);
	}
}

static void on_interrupt(int sig)
{
	(void)sig;
}

/*
 * The terminal hung up (its window closed, its user logged out): the
 * jobs are hung up too, as the foreground one was by the terminal, and
 * the shell goes the way SIGHUP would take it.  (kill is all it calls,
 * which a handler may.)
 */
static void on_hangup(int sig)
{
	for (int i = 0; i < MAX_JOBS; i++) {
		if (jobs[i].pgid) {
			kill(-jobs[i].pgid, SIGHUP);
			kill(-jobs[i].pgid, SIGCONT);
		}
	}
	signal(sig, SIG_DFL);
	kill(getpid(), sig);
}

static int run_file(const char *path)
{
	FILE *f = fopen(path, "re");            /* (not the commands') */
	if (!f) {
		warn("%s", path);
		return 127;
	}
	bool was = interactive;
	interactive = false;
	run_stream(f);
	interactive = was;
	fclose(f);
	return last_status;
}

int main(int argc, char **argv)
{
	if (argc > 2 && strcmp(argv[1], "-c") == 0) {
		run_line(argv[2]);
		return last_status;
	}
	if (argc > 1 && strcmp(argv[1], "-l") != 0)
		return run_file(argv[1]);

	if (argc > 1) {         /* -l: a login shell */
		FILE *motd = fopen("/etc/motd", "r");
		if (motd) {
			char buf[256];
			size_t n;
			while ((n = fread(buf, 1, sizeof(buf), motd)) > 0)
				fwrite(buf, 1, n, stdout);
			fclose(motd);
		}
	}
	interactive = isatty(0);
	if (interactive) {
		/*
		 * ^C interrupts the line being read (the handler does nothing,
		 * but the read stops); ^\ and kill's default signal do not
		 * end an interactive shell, and a hangup ends the jobs with
		 * it.  Children start with defaults.
		 */
		struct sigaction sa = { .sa_handler = on_interrupt };
		sigaction(SIGINT, &sa, NULL);
		signal(SIGHUP, on_hangup);
		signal(SIGQUIT, SIG_IGN);
		signal(SIGTERM, SIG_IGN);
		signal(SIGTSTP, SIG_IGN);       /* (^Z stops jobs, not the shell) */
		signal(SIGTTIN, SIG_IGN);
		signal(SIGTTOU, SIG_IGN);
		tcsetpgrp(0, getpgrp());
	}
	if (interactive)
		run_interactive();
	else
		run_stream(stdin);
	return last_status;
}
