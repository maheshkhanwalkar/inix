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
 * Builtins: cd, pwd, exit, export, unset, set, source (.), help.
 * Other commands are looked up in $PATH and spawned.  "sh file" runs a
 * script; "sh -c 'cmds'" runs a string; "sh -l" is a login shell, which
 * shows /etc/motd first.
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <inix/spawn.h>
#include <inix/sys.h>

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

static void error(const char *fmt, const char *arg)
{
	fprintf(stderr, "sh: ");
	fprintf(stderr, fmt, arg);
	fprintf(stderr, "\n");
}

/* Append the value of a variable reference at *pp (just past the '$'). */
static size_t expand_var(const char **pp, char *out, size_t room)
{
	const char *p = *pp;
	char name[64];
	size_t n = 0;
	char status[16];
	const char *val = NULL;

	if (*p == '?' || *p == '!') {
		snprintf(status, sizeof(status), "%d", *p == '?' ? last_status : last_background);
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

/* Does name match pattern (* ? [set] [!set] [a-z], \\c for c)? */
static bool wild_match(const char *p, const char *s)
{
	for (; *p; p++, s++) {
		switch (*p) {
		case '*':
			while (p[1] == '*')
				p++;
			for (const char *t = s;; t++) {
				if (wild_match(p + 1, t))
					return true;
				if (!*t)
					return false;
			}
		case '?':
			if (!*s)
				return false;
			break;
		case '[': {
			const char *q = p + 1;
			bool neg = *q == '!' || *q == '^', in = false;
			if (neg)
				q++;
			for (bool first = true; *q && (first || *q != ']'); q++, first = false) {
				if (q[1] == '-' && q[2] && q[2] != ']') {
					in |= *s >= q[0] && *s <= q[2];
					q += 2;
				} else {
					in |= *s == *q;
				}
			}
			if (*q != ']') {        /* no closing bracket: a plain '[' */
				if (*s != '[')
					return false;
				break;
			}
			if (!*s || in == neg)
				return false;
			p = q;
			break;
		}
		case '\\':
			if (p[1])
				p++;
			/* fall through */
		default:
			if (*p != *s)
				return false;
		}
	}
	return *s == '\0';
}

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
		if (!wild_match(comp, e->d_name))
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

static int builtin(int argc, char **argv, bool *handled)
{
	*handled = true;
	if (strcmp(argv[0], "cd") == 0) {
		const char *dir = argc > 1 ? argv[1] : getenv("HOME");
		if (chdir(dir ? dir : "/") < 0) {
			fprintf(stderr, "cd: %s: %s\n", dir, strerror(errno));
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
			error("%s: file name required", argv[0]);
			return 1;
		}
		return run_file(argv[1]);
	}
	if (strcmp(argv[0], "help") == 0) {
		puts("Builtins: cd pwd exit export unset set source help\n"
		     "Syntax: cmd args < in > out >> append 2> err ; && || &\n"
		     "Commands are in /bin and /sbin; try ls /bin.");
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
	/* Children inherit our descriptors 0-2, so set those up and restore later. */
	if (in >= 0) {
		saved[0] = dup(0);
		dup2(in, 0);
	}
	if (out >= 0) {
		saved[1] = dup(1);
		dup2(out, 1);
	}
	for (int i = 0; i < c->nredir; i++) {
		int fd = c->redir[i].path ? open(c->redir[i].path, c->redir[i].flags, 0644)
					  : dup(c->redir[i].from);
		if (fd < 0) {
			fprintf(stderr, "sh: %s: %s\n",
				c->redir[i].path ? c->redir[i].path : "redirection", strerror(errno));
			*status = 1;
			goto restore;
		}
		int t = c->redir[i].fd;
		if (saved[t] < 0)
			saved[t] = dup(t);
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
			fprintf(stderr, "sh: %s: %s\n", c->argv[0],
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

/*
 * Run a pipeline; returns the status of its last command.  An
 * interactive shell makes the pipeline a process group and, unless it
 * runs in the background, the terminal's foreground group while it
 * runs, so that ^C reaches it and not the shell or background jobs.
 */
static int run_pipeline(struct command *cmds, int n, bool bg)
{
	int procs[MAX_PIPELINE];
	int status = 0, prev = -1, pgid = 0;

	for (int i = 0; i < n; i++) {
		int p[2] = { -1, -1 };
		if (i + 1 < n && pipe(p) < 0) {
			fprintf(stderr, "sh: pipe: %s\n", strerror(errno));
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
	if (interactive && pgid) {
		if (bg)
			printf("[%d]\n", pgid);        /* what to kill it by */
		else
			tcsetpgrp(0, pgid);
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
	if (interactive && pgid && !bg)
		tcsetpgrp(0, getpgrp());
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
				error("%s", "missing file name after redirection");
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
				error("%s", "syntax error near '|'");
				goto fail;
			}
			c = &cmds[++ncmd];
			break;
		default:
			/* The end of a pipeline. */
			if (c->argc > 0)
				ncmd++;
			else if (ncmd > 0) {
				error("%s", "syntax error: missing command after '|'");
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

static void run_stream(FILE *in)
{
	char line[MAX_LINE];

	for (;;) {
		if (interactive) {
			static char user[32];
			char cwd[PATH_MAX];
			if (!*user) {   /* the prompt shows who we are */
				struct passwd *pw = getpwuid(getuid());
				if (pw)
					strlcpy(user, pw->pw_name, sizeof(user));
				else
					snprintf(user, sizeof(user), "%u", getuid());
			}
			printf("\033[1;32m%s@inix\033[0m:\033[1;34m%s\033[0m%c ", user,
			       getcwd(cwd, sizeof(cwd)), getuid() == 0 ? '#' : '$');
			fflush(stdout);
		}
		if (!fgets(line, sizeof(line), in)) {
			if (interactive && ferror(in) && errno == EINTR) {
				clearerr(in);   /* ^C at the prompt: a new one */
				continue;
			}
			if (interactive)
				putchar('\n');
			return;
		}
		run_line(line);
	}
}

static void on_interrupt(int sig)
{
	(void)sig;
}

static int run_file(const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) {
		fprintf(stderr, "sh: %s: %s\n", path, strerror(errno));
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
		 * end an interactive shell.  Children start with defaults.
		 */
		struct sigaction sa = { .sa_handler = on_interrupt };
		sigaction(SIGINT, &sa, NULL);
		signal(SIGQUIT, SIG_IGN);
		signal(SIGTERM, SIG_IGN);
		tcsetpgrp(0, getpgrp());
	}
	run_stream(stdin);
	return last_status;
}
