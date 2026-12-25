/*
 * The builtins: commands that change the shell itself (cd, set, read,
 * ...), or that scripts run so often that they are faster here (echo,
 * printf, test).  The special ones (POSIX's) keep assignments made on
 * their command line.
 */
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include "edit.h"
#include "sh.h"

/* ------------------------------------------------------------ signals */

static const struct {
	const char *name;
	int num;
} signals[] = {
	{ "HUP", SIGHUP }, { "INT", SIGINT }, { "QUIT", SIGQUIT }, { "ILL", SIGILL },
	{ "TRAP", SIGTRAP }, { "ABRT", SIGABRT }, { "BUS", SIGBUS }, { "FPE", SIGFPE },
	{ "KILL", SIGKILL }, { "USR1", SIGUSR1 }, { "SEGV", SIGSEGV }, { "USR2", SIGUSR2 },
	{ "PIPE", SIGPIPE }, { "ALRM", SIGALRM }, { "TERM", SIGTERM }, { "CHLD", SIGCHLD },
	{ "CONT", SIGCONT }, { "STOP", SIGSTOP }, { "TSTP", SIGTSTP }, { "TTIN", SIGTTIN },
	{ "TTOU", SIGTTOU }, { "URG", SIGURG }, { "XCPU", SIGXCPU }, { "XFSZ", SIGXFSZ },
	{ "VTALRM", SIGVTALRM }, { "PROF", SIGPROF }, { "WINCH", SIGWINCH }, { "SYS", SIGSYS },
};
#define NSIGNALS (sizeof(signals) / sizeof(signals[0]))

/* A signal by name ("INT", "SIGINT", "EXIT" for 0) or number; -1 if none. */
int sig_number(const char *name)
{
	if (isdigit((unsigned char)name[0])) {
		char *end;
		long n = strtol(name, &end, 10);
		return *end || n >= NSIG ? -1 : (int)n;
	}
	if (strncasecmp(name, "SIG", 3) == 0)
		name += 3;
	if (strcasecmp(name, "EXIT") == 0)
		return 0;
	for (size_t i = 0; i < NSIGNALS; i++)
		if (strcasecmp(name, signals[i].name) == 0)
			return signals[i].num;
	return -1;
}

const char *sig_name(int sig)
{
	if (sig == 0)
		return "EXIT";
	for (size_t i = 0; i < NSIGNALS; i++)
		if (signals[i].num == sig)
			return signals[i].name;
	return NULL;
}

/* ---------------------------------------------------------- utilities */

static int usage(const char *text)
{
	fprintf(stderr, "usage: %s\n", text);
	return 2;
}

static bool number(const char *s, long *n)
{
	char *end;
	if (!*s)
		return false;
	*n = strtol(s, &end, 10);
	return *end == '\0';
}

/* ------------------------------------------------------------ the shell */

static int b_true(int argc, char **argv)
{
	return 0;
}

static int b_false(int argc, char **argv)
{
	return 1;
}

static int b_cd(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : var_get("HOME");
	bool print = false;
	char old[PATH_MAX], cwd[PATH_MAX];

	if (argc > 1 && strcmp(argv[1], "-") == 0) {
		dir = var_get("OLDPWD");
		print = true;
		if (!dir) {
			fprintf(stderr, "sh: cd: OLDPWD not set\n");
			return 1;
		}
	}
	if (!dir)
		dir = "/";
	if (!getcwd(old, sizeof(old)))
		old[0] = '\0';
	if (chdir(dir) < 0) {
		fprintf(stderr, "sh: cd: %s: %s\n", dir, strerror(errno));
		return 1;
	}
	if (getcwd(cwd, sizeof(cwd))) {
		var_set("PWD", cwd);
		if (print)
			puts(cwd);
	}
	if (old[0])
		var_set("OLDPWD", old);
	return 0;
}

static int b_pwd(int argc, char **argv)
{
	char cwd[PATH_MAX];
	if (!getcwd(cwd, sizeof(cwd))) {
		perror("sh: pwd");
		return 1;
	}
	puts(cwd);
	return 0;
}

static int b_exit(int argc, char **argv)
{
	static bool warned;
	if (interactive && jobs_stopped() && !warned) {
		warned = true;          /* (exit again to leave them) */
		fprintf(stderr, "sh: there are stopped jobs\n");
		return 1;
	}
	long n = last_status;
	if (argc > 1 && !number(argv[1], &n)) {
		fprintf(stderr, "sh: exit: %s: not a number\n", argv[1]);
		n = 2;
	}
	sh_exit((int)(n & 0xff));
}

/* export and readonly: name[=value]...; -p or nothing lists them. */
static int b_export(int argc, char **argv)
{
	bool ro = strcmp(argv[0], "readonly") == 0;
	int i = 1, status = 0;
	if (i < argc && strcmp(argv[i], "-p") == 0)
		i++;
	if (i == argc) {
		var_list(!ro, ro);
		return 0;
	}
	for (; i < argc; i++) {
		char *eq = strchr(argv[i], '=');
		char *name = eq ? strndup(argv[i], eq - argv[i]) : strdup(argv[i]);
		if (!is_name(name, strlen(name))) {
			fprintf(stderr, "sh: %s: %s: not a name\n", argv[0], name);
			status = 1;
		} else if (!eq || var_set(name, eq + 1)) {
			if (ro)
				var_readonly(name);
			else
				var_export(name, true);
		} else {
			status = 1;
		}
		free(name);
	}
	return status;
}

static int b_unset(int argc, char **argv)
{
	bool funcs = false;
	int i = 1, status = 0;
	for (; i < argc && argv[i][0] == '-'; i++) {
		if (strcmp(argv[i], "-f") == 0)
			funcs = true;
		else if (strcmp(argv[i], "-v") == 0)
			funcs = false;
		else if (strcmp(argv[i], "--") == 0) {
			i++;
			break;
		} else {
			return usage("unset [-fv] name...");
		}
	}
	for (; i < argc; i++) {
		if (funcs)
			func_unset(argv[i]);
		else if (!var_unset(argv[i]))
			status = 1;
	}
	return status;
}

static const struct {
	const char *name;
	char letter;
} long_options[] = {
	{ "errexit", 'e' }, { "nounset", 'u' }, { "xtrace", 'x' }, { "noglob", 'f' },
	{ "noexec", 'n' }, { "verbose", 'v' },
};

/* set [-euxfnv] [-o option] [--] [arg...]: options, and $1... */
static int b_set(int argc, char **argv)
{
	int i = 1;
	if (argc == 1) {
		var_list(false, false);
		return 0;
	}
	for (; i < argc; i++) {
		const char *a = argv[i];
		if (strcmp(a, "--") == 0 || strcmp(a, "-") == 0) {
			i++;
			pos_set(argc - i, argv + i);
			return 0;
		}
		if ((a[0] != '-' && a[0] != '+') || !a[1])
			break;
		bool on = a[0] == '-';
		for (const char *o = a + 1; *o; o++) {
			if (*o == 'o') {
				if (i + 1 == argc) {
					for (size_t k = 0; k < sizeof(long_options) / sizeof(long_options[0]); k++)
						printf("%-10s %s\n", long_options[k].name,
						       strchr(option_letters(), long_options[k].letter) ? "on" : "off");
					return 0;
				}
				const char *name = argv[++i];
				size_t k;
				for (k = 0; k < sizeof(long_options) / sizeof(long_options[0]); k++)
					if (strcmp(name, long_options[k].name) == 0)
						break;
				if (k == sizeof(long_options) / sizeof(long_options[0])) {
					fprintf(stderr, "sh: set: %s: no such option\n", name);
					return 1;
				}
				set_option(long_options[k].letter, on);
				break;
			}
			if (*o == 'i' || *o == 'm')
				continue;       /* (what the shell is, not changed here) */
			if (!set_option(*o, on)) {
				fprintf(stderr, "sh: set: -%c: no such option\n", *o);
				return 1;
			}
		}
	}
	if (i < argc)
		pos_set(argc - i, argv + i);
	return 0;
}

static int b_shift(int argc, char **argv)
{
	long n = 1;
	if (argc > 1 && (!number(argv[1], &n) || n < 0)) {
		fprintf(stderr, "sh: shift: %s: not a count\n", argv[1]);
		return 1;
	}
	if (n > pos.n) {
		fprintf(stderr, "sh: shift: only %d parameters\n", pos.n);
		return 1;
	}
	char **rest = pos.v + n;
	int left = pos.n - n;
	char **copy = malloc((left + 1) * sizeof(char *));
	memcpy(copy, rest, left * sizeof(char *));
	struct posargs old = pos;
	pos.n = 0;
	pos.v = NULL;
	pos_set(left, copy);
	free(copy);
	for (int k = 0; k < old.n; k++)
		free(old.v[k]);
	free(old.v);
	return 0;
}

static int b_source(int argc, char **argv)
{
	char buf[PATH_MAX];
	if (argc < 2) {
		fprintf(stderr, "sh: %s: a file name is needed\n", argv[0]);
		return 2;
	}
	const char *path = argv[1];
	if (!strchr(path, '/')) {
		/* $PATH first, as POSIX says, then here. */
		const char *p = var_get("PATH");
		const char *found = NULL;
		while (p && *p && !found) {
			size_t len = strcspn(p, ":");
			struct stat st;
			snprintf(buf, sizeof(buf), "%.*s/%s", (int)len, p, path);
			if (stat(buf, &st) == 0 && S_ISREG(st.st_mode))
				found = buf;
			p += len + (p[len] == ':');
		}
		if (found)
			path = found;
	}
	struct posargs saved;
	if (argc > 2)
		saved = pos_push(argc - 2, argv + 2);
	int status = run_file(path, true);
	if (argc > 2)
		pos_pop(saved);
	return status;
}

static int b_eval(int argc, char **argv)
{
	size_t len = 1;
	for (int i = 1; i < argc; i++)
		len += strlen(argv[i]) + 1;
	char *s = malloc(len), *o = s;
	*o = '\0';
	for (int i = 1; i < argc; i++) {
		if (i > 1)
			*o++ = ' ';
		o = stpcpy(o, argv[i]);
	}
	int status = run_string(s, "eval");
	free(s);
	return status;
}

static int b_exec(int argc, char **argv)
{
	return 0;               /* (exec.c does it) */
}

static int b_return(int argc, char **argv)
{
	long n = last_status;
	if (argc > 1 && !number(argv[1], &n)) {
		fprintf(stderr, "sh: return: %s: not a number\n", argv[1]);
		n = 2;
	}
	ctl = C_RETURN;
	return last_status = (int)(n & 0xff);
}

static int b_break(int argc, char **argv)
{
	long n = 1;
	if (argc > 1 && (!number(argv[1], &n) || n < 1)) {
		fprintf(stderr, "sh: %s: %s: not a count\n", argv[0], argv[1]);
		return 1;
	}
	if (loop_depth == 0)
		return 0;       /* (outside a loop: nothing to leave) */
	ctl = argv[0][0] == 'b' ? C_BREAK : C_CONTINUE;
	ctl_count = n > loop_depth ? loop_depth : (int)n;
	return 0;
}

static int b_local(int argc, char **argv)
{
	if (func_depth == 0) {
		fprintf(stderr, "sh: local: only in a function\n");
		return 1;
	}
	int status = 0;
	for (int i = 1; i < argc; i++) {
		char *eq = strchr(argv[i], '=');
		char *name = eq ? strndup(argv[i], eq - argv[i]) : strdup(argv[i]);
		if (!is_name(name, strlen(name))) {
			fprintf(stderr, "sh: local: %s: not a name\n", name);
			status = 1;
		} else {
			var_local(name);
			if (eq && !var_set(name, eq + 1))
				status = 1;
		}
		free(name);
	}
	return status;
}

/* ------------------------------------------------------------- read */

/* Read a line from standard input, without taking more than that line. */
static char *read_line(bool raw, bool **quoted_out, bool *eof)
{
	size_t cap = 128, n = 0;
	char *line = malloc(cap);
	bool *quoted = malloc(cap);
	struct stat st;
	/* (A file can be read ahead and sought back; a pipe or terminal cannot.) */
	bool seekable = fstat(0, &st) == 0 && S_ISREG(st.st_mode);
	char buf[256];
	size_t have = 0, at = 0;

	*eof = false;
	for (;;) {
		if (at == have) {
			ssize_t r = read(0, buf, seekable ? sizeof(buf) : 1);
			if (r < 0 && errno == EINTR) {
				run_traps();
				if (interrupted)
					break;
				continue;
			}
			if (r <= 0) {
				*eof = true;
				break;
			}
			have = r;
			at = 0;
		}
		char c = buf[at++];
		bool q = false;
		if (c == '\n')
			break;
		if (c == '\\' && !raw) {
			if (at == have) {
				ssize_t r = read(0, buf, 1);
				if (r <= 0) {
					*eof = true;
					break;
				}
				have = 1;
				at = 0;
			}
			c = buf[at++];
			if (c == '\n')
				continue;       /* a line continued */
			q = true;
		}
		if (n + 2 > cap) {
			cap *= 2;
			line = realloc(line, cap);
			quoted = realloc(quoted, cap);
		}
		quoted[n] = q;
		line[n++] = c;
	}
	if (seekable && at < have)
		lseek(0, -(off_t)(have - at), SEEK_CUR);
	line[n] = '\0';
	*quoted_out = quoted;
	return line;
}

/* read [-r] [-p prompt] [name...]: a line, split into the names (REPLY). */
static int b_read(int argc, char **argv)
{
	bool raw = false;
	const char *prompt = NULL;
	int i = 1;

	for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
		if (strcmp(argv[i], "--") == 0) {
			i++;
			break;
		} else if (strcmp(argv[i], "-r") == 0) {
			raw = true;
		} else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
			prompt = argv[++i];
		} else {
			return usage("read [-r] [-p prompt] [name...]");
		}
	}
	char *reply[] = { "REPLY" };
	char **names = i < argc ? argv + i : reply;
	int nnames = i < argc ? argc - i : 1;
	if (prompt && isatty(0)) {
		fputs(prompt, stderr);
		fflush(stderr);
	}

	bool *quoted, eof;
	char *line = read_line(raw, &quoted, &eof);
	const char *sep = var_get("IFS");
	if (!sep)
		sep = " \t\n";
#define IS_IFS(k)   (!quoted[k] && line[k] && strchr(sep, line[k]))
#define IS_WS(k)    (IS_IFS(k) && strchr(" \t\n", line[k]))
	size_t k = 0, len = strlen(line);
	int status = 0;
	for (int v = 0; v < nnames; v++) {
		while (k < len && IS_WS(k))
			k++;
		size_t start = k, end;
		if (v == nnames - 1) {
			end = len;
			while (end > start && IS_WS(end - 1))
				end--;
		} else {
			while (k < len && !IS_IFS(k))
				k++;
			end = k;
			while (k < len && IS_WS(k))
				k++;
			if (k < len && IS_IFS(k) && !IS_WS(k)) {
				k++;
				while (k < len && IS_WS(k))
					k++;
			}
		}
		char *val = strndup(line + start, end - start);
		if (!var_set(names[v], val))
			status = 2;
		free(val);
		k = v == nnames - 1 ? len : k;
	}
#undef IS_IFS
#undef IS_WS
	free(line);
	free(quoted);
	return status ? status : eof ? 1 : 0;
}

/* --------------------------------------------------------------- echo */

/* echo [-neE] [arg...]: -n no newline, -e backslash escapes (-E none). */
static int b_echo(int argc, char **argv)
{
	bool nl = true, esc = false;
	int i = 1;
	for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
		const char *o = argv[i] + 1;
		if (strspn(o, "neE") != strlen(o))
			break;
		for (; *o; o++) {
			if (*o == 'n')
				nl = false;
			else
				esc = *o == 'e';
		}
	}
	for (; i < argc; i++) {
		const char *s = argv[i];
		if (!esc) {
			fputs(s, stdout);
		} else {
			for (; *s; s++) {
				if (*s != '\\' || !s[1]) {
					putchar(*s);
					continue;
				}
				switch (*++s) {
				case 'n': putchar('\n'); break;
				case 't': putchar('\t'); break;
				case 'r': putchar('\r'); break;
				case 'a': putchar('\a'); break;
				case 'b': putchar('\b'); break;
				case 'f': putchar('\f'); break;
				case 'v': putchar('\v'); break;
				case 'e': putchar('\033'); break;
				case '\\': putchar('\\'); break;
				case 'c': fflush(stdout); return 0;
				case '0': {
					int v = 0;
					for (int d = 0; d < 3 && s[1] >= '0' && s[1] <= '7'; d++)
						v = v * 8 + (*++s - '0');
					putchar(v);
					break;
				}
				default: putchar('\\'); putchar(*s); break;
				}
			}
		}
		if (i + 1 < argc)
			putchar(' ');
	}
	if (nl)
		putchar('\n');
	if (fflush(stdout) == EOF || ferror(stdout)) {
		clearerr(stdout);
		return 1;
	}
	return 0;
}

static int b_printf(int argc, char **argv)
{
	int r = printf_main(argc, argv);
	fflush(stdout);
	clearerr(stdout);
	return r;
}

static int b_test(int argc, char **argv)
{
	return test_main(argc, argv);
}

/* --------------------------------------------------------------- kill */

/* kill [-s sig | -sig] pid|%job...; kill -l [status] */
static int b_kill(int argc, char **argv)
{
	int sig = SIGTERM, i = 1, status = 0;

	if (argc > 1 && strcmp(argv[1], "-l") == 0) {
		if (argc > 2) {
			int n = atoi(argv[2]);
			const char *name = sig_name(n > 128 ? n - 128 : n);
			if (!name) {
				fprintf(stderr, "sh: kill: %s: no such signal\n", argv[2]);
				return 1;
			}
			puts(name);
			return 0;
		}
		for (size_t k = 0; k < NSIGNALS; k++)
			printf("%s%c", signals[k].name, k + 1 < NSIGNALS ? ' ' : '\n');
		return 0;
	}
	if (i < argc && strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
		sig = sig_number(argv[i + 1]);
		i += 2;
	} else if (i < argc && argv[i][0] == '-' && argv[i][1] && !isdigit((unsigned char)argv[i][1])) {
		sig = sig_number(argv[i] + 1);
		i++;
	} else if (i < argc && argv[i][0] == '-' && isdigit((unsigned char)argv[i][1]) && i + 1 < argc) {
		sig = sig_number(argv[i] + 1);
		i++;
	}
	if (i < argc && strcmp(argv[i], "--") == 0)
		i++;
	if (sig < 0) {
		fprintf(stderr, "sh: kill: no such signal\n");
		return 1;
	}
	if (i == argc)
		return usage("kill [-s signal | -signal] pid | %job ...");
	for (; i < argc; i++) {
		long pid;
		if (argv[i][0] == '%') {
			pid = job_pgid(argv[i]);
			if (!pid) {
				status = 1;
				continue;
			}
		} else if (!number(argv[i], &pid)) {
			fprintf(stderr, "sh: kill: %s: not a process\n", argv[i]);
			status = 1;
			continue;
		}
		if (kill((pid_t)pid, sig) < 0) {
			fprintf(stderr, "sh: kill: %s: %s\n", argv[i], strerror(errno));
			status = 1;
		}
	}
	return status;
}

/* -------------------------------------------------------------- umask */

static int b_umask(int argc, char **argv)
{
	bool symbolic = argc > 1 && strcmp(argv[1], "-S") == 0;
	int i = symbolic ? 2 : 1;
	if (i == argc) {
		mode_t m = umask(0);
		umask(m);
		if (!symbolic) {
			printf("%04o\n", (unsigned)m);
			return 0;
		}
		const char *who = "ugo";
		for (int k = 0; k < 3; k++) {
			unsigned bits = ~m >> (6 - 3 * k) & 7;
			printf("%c=%s%s%s%s", who[k], bits & 4 ? "r" : "", bits & 2 ? "w" : "",
			       bits & 1 ? "x" : "", k < 2 ? "," : "\n");
		}
		return 0;
	}
	char *end;
	long m = strtol(argv[i], &end, 8);
	if (*end || m < 0 || m > 0777) {
		fprintf(stderr, "sh: umask: %s: not an octal mode\n", argv[i]);
		return 1;
	}
	umask((mode_t)m);
	return 0;
}

/* ------------------------------------------------------- type, command */

static const char *const keywords[] = {
	"if", "then", "else", "elif", "fi", "while", "until", "do", "done", "for", "in",
	"case", "esac", "{", "}", "!", NULL,
};

/* What a name runs as.  style: 0 type, 1 command -v, 2 command -V. */
static int describe(const char *name, int style)
{
	char buf[PATH_MAX];
	bool special;
	for (int k = 0; keywords[k]; k++) {
		if (strcmp(name, keywords[k]) == 0) {
			if (style == 1)
				puts(name);
			else
				printf("%s is a shell keyword\n", name);
			return 0;
		}
	}
	if (func_get(name)) {
		if (style == 1)
			puts(name);
		else
			printf("%s is a function\n", name);
		return 0;
	}
	if (builtin_get(name, &special)) {
		if (style == 1)
			puts(name);
		else
			printf("%s is a %sshell builtin\n", name, special ? "special " : "");
		return 0;
	}
	const char *path = find_command(name, buf, sizeof(buf));
	struct stat st;
	if (path && stat(path, &st) == 0) {
		if (style == 1)
			puts(path);
		else
			printf("%s is %s\n", name, path);
		return 0;
	}
	if (style != 1)
		fprintf(stderr, "sh: %s: not found\n", name);
	return 1;
}

static int b_type(int argc, char **argv)
{
	int status = 0;
	for (int i = 1; i < argc; i++)
		status |= describe(argv[i], 0);
	return status;
}

/* command -v|-V name (exec.c runs "command name args"). */
static int b_command(int argc, char **argv)
{
	int style = 0, i = 1;
	for (; i < argc && argv[i][0] == '-'; i++) {
		if (strcmp(argv[i], "-v") == 0)
			style = 1;
		else if (strcmp(argv[i], "-V") == 0)
			style = 2;
		else if (strcmp(argv[i], "-p") != 0)
			return usage("command [-v | -V] name...");
	}
	if (style == 0)
		return i < argc ? usage("command [-v | -V] name...") : 0;
	int status = 0;
	for (; i < argc; i++)
		status |= describe(argv[i], style);
	return status;
}

/* ------------------------------------------------------------ getopts */

/* getopts optstring name [arg...]: the next option of $@ (or the args). */
static int b_getopts(int argc, char **argv)
{
	static int sub, last_optind;            /* within a group like -abc */
	if (argc < 3)
		return usage("getopts optstring name [arg...]");
	const char *opts = argv[1], *name = argv[2];
	char **args = argc > 3 ? argv + 3 : pos.v;
	int nargs = argc > 3 ? argc - 3 : pos.n;
	const char *s = var_get("OPTIND");
	int optind = s ? atoi(s) : 1;
	bool silent = opts[0] == ':';
	char val[2] = { 0 }, ind[16];

	if (silent)
		opts++;
	if (optind != last_optind)
		sub = 0;
	if (optind < 1)
		optind = 1;
	if (sub == 0) {
		const char *a = optind <= nargs ? args[optind - 1] : NULL;
		if (!a || a[0] != '-' || a[1] == '\0')
			goto end;
		if (strcmp(a, "--") == 0) {
			optind++;
			goto end;
		}
		sub = 1;
	}
	const char *a = args[optind - 1];
	char c = a[sub++];
	bool last = a[sub] == '\0';
	const char *spec = c == ':' ? NULL : strchr(opts, c);
	val[0] = c;
	if (!spec) {
		if (silent) {
			var_set("OPTARG", val);
		} else {
			fprintf(stderr, "sh: -%c: unknown option\n", c);
			var_unset("OPTARG");
		}
		var_set(name, "?");
		if (last) {
			optind++;
			sub = 0;
		}
	} else if (spec[1] == ':') {
		if (!last) {
			var_set("OPTARG", a + sub);
			var_set(name, val);
		} else if (optind < nargs) {
			var_set("OPTARG", args[optind]);
			var_set(name, val);
			optind++;
		} else if (silent) {
			var_set("OPTARG", val);
			var_set(name, ":");
		} else {
			fprintf(stderr, "sh: -%c: needs a value\n", c);
			var_unset("OPTARG");
			var_set(name, "?");
		}
		optind++;
		sub = 0;
	} else {
		var_set(name, val);
		var_unset("OPTARG");
		if (last) {
			optind++;
			sub = 0;
		}
	}
	snprintf(ind, sizeof(ind), "%d", optind);
	var_set("OPTIND", ind);
	last_optind = optind;
	return 0;
end:
	var_set(name, "?");
	snprintf(ind, sizeof(ind), "%d", optind);
	var_set("OPTIND", ind);
	last_optind = optind;
	sub = 0;
	return 1;
}

/* ------------------------------------------------------------- ulimit */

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
#define NLIMITS (sizeof(limits) / sizeof(limits[0]))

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
static int b_ulimit(int argc, char **argv)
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
			for (j = 0; j < NLIMITS && limits[j].flag != *o; j++)
				;
			if (j == NLIMITS) {
				fprintf(stderr, "sh: ulimit: -%c: no such limit\n", *o);
				return 2;
			}
			which = j;
		}
	}
	if (all) {
		for (size_t j = 0; j < NLIMITS; j++)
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
			fprintf(stderr, "sh: ulimit: %s: not a number\n", argv[i]);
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
		fprintf(stderr, "sh: ulimit: %s\n", strerror(errno));
		return 1;
	}
	return 0;
}

/* --------------------------------------------------------- the rest */

static int b_jobs(int argc, char **argv)
{
	bool handled;
	return jobs_builtin(argc, argv, &handled);
}

static int b_history(int argc, char **argv)
{
	return edit_history(argc, argv);
}

static int b_help(int argc, char **argv)
{
	puts("Builtins:\n"
	     "  : . [ bg break cd command continue echo eval exec exit export false fg\n"
	     "  getopts help history jobs kill local printf pwd read readonly return set\n"
	     "  shift source test trap true type ulimit umask unset wait\n"
	     "Syntax:\n"
	     "  cmd args < in > out >> append 2> err 2>&1 <<EOF   a | b   a && b   a || b\n"
	     "  a ; b   a &   ( subshell )   { group; }   $(cmd)   $((1 + 2))   ${x:-default}\n"
	     "  if c; then a; elif c; then b; else d; fi    while c; do a; done    until ...\n"
	     "  for x in words; do a; done    case $x in p1|p2) a ;; *) b ;; esac\n"
	     "  name() { body; }   (a function: $1..., return)\n"
	     "Editing: Tab completes, Up/Down and ^R search the history, Right takes\n"
	     "the grey suggestion, ^A ^E ^W ^U ^K ^Y as in other shells.\n"
	     "man sh says more; man -k word finds the pages about something.");
	return 0;
}

static const struct {
	const char *name;
	builtin_fn *fn;
	bool special;
} builtins[] = {
	{ ":", b_true, true }, { ".", b_source, true }, { "[", b_test, false },
	{ "bg", b_jobs, false }, { "break", b_break, true }, { "cd", b_cd, false },
	{ "command", b_command, false }, { "continue", b_break, true }, { "echo", b_echo, false },
	{ "eval", b_eval, true }, { "exec", b_exec, true }, { "exit", b_exit, true },
	{ "export", b_export, true }, { "false", b_false, false }, { "fg", b_jobs, false },
	{ "getopts", b_getopts, false }, { "help", b_help, false }, { "history", b_history, false },
	{ "jobs", b_jobs, false }, { "kill", b_kill, false }, { "local", b_local, false },
	{ "printf", b_printf, false }, { "pwd", b_pwd, false }, { "read", b_read, false },
	{ "readonly", b_export, true }, { "return", b_return, true }, { "set", b_set, true },
	{ "shift", b_shift, true }, { "source", b_source, true }, { "test", b_test, false },
	{ "trap", trap_builtin, true }, { "true", b_true, false }, { "type", b_type, false },
	{ "ulimit", b_ulimit, false }, { "umask", b_umask, false }, { "unset", b_unset, true },
	{ "wait", b_jobs, false },
};

const char *const sh_builtins[] = {
	"bg", "break", "cd", "command", "continue", "echo", "eval", "exec", "exit", "export",
	"false", "fg", "getopts", "help", "history", "jobs", "kill", "local", "printf", "pwd",
	"read", "readonly", "return", "set", "shift", "source", "test", "trap", "true", "type",
	"ulimit", "umask", "unset", "wait", NULL,
};

builtin_fn *builtin_get(const char *name, bool *special)
{
	for (size_t i = 0; i < sizeof(builtins) / sizeof(builtins[0]); i++) {
		if (strcmp(builtins[i].name, name) == 0) {
			*special = builtins[i].special;
			return builtins[i].fn;
		}
	}
	return NULL;
}
