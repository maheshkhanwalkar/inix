/*
 * sh: the command interpreter.
 *
 *   sh [-euxfnv] [-l]                  read commands from the terminal
 *   sh [-euxfnv] -c commands [name [arg...]]
 *   sh [-euxfnv] file [arg...]         run a script
 *   sh -s [arg...]                     read commands from standard input
 *
 * The language is POSIX's shell language, less aliases: pipelines,
 * lists, if, while, until, for, case, functions, subshells, here-
 * documents, parameter expansion with its operators, command
 * substitution and arithmetic (sh.h lists the parts).  An interactive
 * shell edits its lines (edit.c), has job control, and shows /etc/motd
 * when it is a login shell (-l), which reads /etc/profile and
 * $HOME/.profile too.
 *
 * Input is read a line at a time; each complete command is run as soon
 * as it is read, so a command can be continued over lines (the prompt
 * is then "> ").
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pwd.h>
#include <limits.h>
#include "edit.h"
#include "sh.h"

static int source_depth;

/* -------------------------------------------------------------- traps */

static char *traps[NSIG];               /* [0]: EXIT */
static volatile sig_atomic_t caught[NSIG];
volatile int pending_signals;

static void on_trap(int sig)
{
	caught[sig] = 1;
	pending_signals = 1;
}

static void on_interrupt(int sig)
{
	(void)sig;              /* (the line being read stops) */
}

/*
 * The terminal hung up (its window closed, its user logged out): the
 * jobs are hung up too, as the foreground one was by the terminal, and
 * the shell goes the way SIGHUP would take it.
 */
static void on_hangup(int sig)
{
	jobs_signal_all(SIGHUP);
	signal(sig, SIG_DFL);
	kill(getpid(), sig);
}

/* What a signal does with no trap: an interactive shell's own, or the default. */
static void default_action(int sig)
{
	struct sigaction sa = { .sa_handler = SIG_DFL };
	if (interactive) {
		switch (sig) {
		case SIGINT:
			sa.sa_handler = on_interrupt;
			break;
		case SIGHUP:
			sa.sa_handler = on_hangup;
			break;
		case SIGQUIT:
		case SIGTERM:
		case SIGTSTP:
		case SIGTTIN:
		case SIGTTOU:
			sa.sa_handler = SIG_IGN;
			break;
		}
	}
	sigaction(sig, &sa, NULL);
}

/*
 * The signals trap '' ignores, which the commands we start ignore too
 * (as exec would leave them); not those we ignore only for ourselves.
 */
unsigned long long ignored_signals(void)
{
	unsigned long long set = 0;
	for (int sig = 1; sig < NSIG && sig <= 64; sig++)
		if (traps[sig] && !*traps[sig])
			set |= 1ull << (sig - 1);
	return set;
}

/* Run the traps of the signals that came since the last time. */
void run_traps(void)
{
	if (!pending_signals)
		return;
	pending_signals = 0;
	for (int sig = 1; sig < NSIG; sig++) {
		if (!caught[sig])
			continue;
		caught[sig] = 0;
		if (!traps[sig] || !*traps[sig])
			continue;
		int status = last_status;
		enum control c = ctl;
		ctl = C_NONE;
		char *action = strdup(traps[sig]);      /* (it may change itself) */
		run_string(action, "trap");
		free(action);
		last_status = status;
		if (ctl == C_NONE)
			ctl = c;
	}
}

/*
 * trap [action condition...]: run action (a command) when a signal
 * comes, or at EXIT; "" ignores it, - (or a number first) puts back
 * what it did.  Alone, it lists the traps.
 */
int trap_builtin(int argc, char **argv)
{
	int i = 1;
	if (argc == 1 || (argc == 2 && strcmp(argv[1], "-p") == 0)) {
		for (int sig = 0; sig < NSIG; sig++) {
			if (!traps[sig] || !sig_name(sig))
				continue;
			char *q = sh_quote(traps[sig]);
			printf("trap -- %s %s\n", q, sig_name(sig));
			free(q);
		}
		return 0;
	}
	if (strcmp(argv[i], "--") == 0)
		i++;
	if (i == argc)
		return 2;
	const char *action = argv[i];
	bool reset = strcmp(action, "-") == 0;
	if (*action && strspn(action, "0123456789") == strlen(action))
		reset = true;           /* (all operands are conditions) */
	else
		i++;
	int status = 0;
	for (; i < argc; i++) {
		int sig = sig_number(argv[i]);
		if (sig < 0 || sig == SIGKILL || sig == SIGSTOP) {
			fprintf(stderr, "sh: trap: %s: not a signal that can be caught\n", argv[i]);
			status = 1;
			continue;
		}
		free(traps[sig]);
		traps[sig] = reset ? NULL : strdup(action);
		if (sig == 0)
			continue;
		if (reset) {
			default_action(sig);
		} else if (!*action) {
			signal(sig, SIG_IGN);
		} else {
			struct sigaction sa = { .sa_handler = on_trap };
			sigaction(sig, &sa, NULL);
		}
	}
	return status;
}

/* Leave, after the EXIT trap. */
void sh_exit(int status)
{
	static bool exiting;
	if (!exiting && traps[0]) {
		exiting = true;
		last_status = status;
		ctl = C_NONE;
		run_string(traps[0], "trap");
	}
	if (interactive)
		jobs_hangup();
	fflush(stdout);
	exit(status);
}

/* -------------------------------------------------------------- input */

static void append(char **buf, size_t *len, size_t *cap, const char *s, size_t n)
{
	if (*len + n + 1 > *cap) {
		*cap = 2 * (*len + n + 1);
		*buf = realloc(*buf, *cap);
	}
	memcpy(*buf + *len, s, n);
	*len += n;
	(*buf)[*len] = '\0';
}

static const char *prompt(bool continued)
{
	static char buf[PATH_MAX + 128];
	static char user[32];
	const char *ps = var_get(continued ? "PS2" : "PS1");

	if (continued)
		return ps ? ps : "> ";
	if (ps) {
		expand_failed = false;
		char *p = expand_str(ps, false);
		snprintf(buf, sizeof(buf), "%s", p);
		free(p);
		return buf;
	}
	if (!*user) {   /* the prompt shows who we are */
		struct passwd *pw = getpwuid(getuid());
		if (pw)
			snprintf(user, sizeof(user), "%s", pw->pw_name);
		else
			snprintf(user, sizeof(user), "%u", getuid());
	}
	char cwd[PATH_MAX];
	snprintf(buf, sizeof(buf), "\033[1;32m%s@inix\033[0m:\033[1;34m%s\033[0m%c ",
		 user, getcwd(cwd, sizeof(cwd)) ? cwd : "?", getuid() == 0 ? '#' : '$');
	return buf;
}

/*
 * Read commands from f (from the terminal, with tty) and run each as
 * soon as it is complete.
 */
static void run_input(FILE *f, bool tty)
{
	char *buf = NULL, *line = NULL;
	size_t len = 0, cap = 0, at = 0, lcap = 0;
	bool eof = false;

	append(&buf, &len, &cap, "", 0);
	for (;;) {
		while (at < len) {
			struct node *n;
			size_t p = at;
			enum parse_result r = parse_next(buf, &p, &n, eof);
			if (r == P_INCOMPLETE && !eof)
				break;
			if (r == P_INCOMPLETE) {
				fprintf(stderr, "sh: the input ends inside a command\n");
				last_status = 2;
				at = len;
				break;
			}
			if (r == P_ERROR) {
				last_status = 2;
				if (!tty)
					sh_exit(2);
				at = len;
				break;
			}
			at = p;
			if (r == P_EMPTY)
				break;
			interrupted = 0;
			run_command(n);
			free_node(n);
			run_traps();
			if (ctl != C_NONE)
				goto out;       /* (return from a sourced file) */
		}
		if (eof)
			break;
		memmove(buf, buf + at, len - at + 1);
		len -= at;
		at = 0;
		if (tty) {
			jobs_report(false);
			run_traps();
			char *l = edit_line(prompt(len > 0));
			if (!l) {
				eof = true;
				if (len)
					fputc('\n', stderr);
				continue;
			}
			if (edit_interrupted) {
				len = 0;
				buf[0] = '\0';
				last_status = 130;
				continue;
			}
			edit_remember(l);
			append(&buf, &len, &cap, l, strlen(l));
			append(&buf, &len, &cap, "\n", 1);
		} else {
			ssize_t n = getline(&line, &lcap, f);
			if (n < 0) {
				eof = true;
				continue;
			}
			if (opt_verbose)
				fputs(line, stderr);
			append(&buf, &len, &cap, line, n);
		}
	}
out:
	free(buf);
	free(line);
}

/* Run a file's commands here (., a script, a profile). */
int run_file(const char *path, bool must_exist)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		if (must_exist) {
			fprintf(stderr, "sh: %s: %s\n", path, strerror(errno));
			return errno == ENOENT ? 127 : 126;
		}
		return 0;
	}
	/* Out of the way of redirections, which may take 0 to 9. */
	int high = fcntl(fd, F_DUPFD_CLOEXEC, 10);
	if (high >= 0) {
		close(fd);
		fd = high;
	}
	FILE *f = fdopen(fd, "r");
	if (!f) {
		close(fd);
		return 126;
	}
	source_depth++;
	last_status = 0;
	run_input(f, false);
	source_depth--;
	fclose(f);
	if (ctl == C_RETURN)
		ctl = C_NONE;
	return last_status;
}

/* ---------------------------------------------------------------- main */

/*
 * A subshell (exec.c, spawn_sub): sh --sub pid status bg state text
 * name arg...  The state script makes our variables, functions and
 * options the parent's; then the text runs.
 */
static void subshell(int argc, char **argv)
{
	int status = atoi(argv[3]);
	sh_pid = atoi(argv[2]);
	last_background = atoi(argv[4]);
	arg0 = argv[7];
	pos_set(argc - 8, argv + 8);
	run_string(argv[5], "state");
	last_status = status;
	run_string(argv[6], "subshell");
	sh_exit(last_status);
}

static void login_files(void)
{
	FILE *motd = fopen("/etc/motd", "r");
	if (motd) {
		char buf[256];
		size_t n;
		while ((n = fread(buf, 1, sizeof(buf), motd)) > 0)
			fwrite(buf, 1, n, stdout);
		fclose(motd);
	}
	run_file("/etc/profile", false);
	const char *home = var_get("HOME");
	if (home) {
		char path[PATH_MAX];
		snprintf(path, sizeof(path), "%s/.profile", home);
		run_file(path, false);
	}
}

int main(int argc, char **argv)
{
	bool login = false, from_stdin = false, force_interactive = false, command = false;
	int i = 1;

	vars_init();
	if (argc >= 8 && strcmp(argv[1], "--sub") == 0)
		subshell(argc, argv);

	for (; i < argc && (argv[i][0] == '-' || argv[i][0] == '+') && argv[i][1]; i++) {
		if (strcmp(argv[i], "--") == 0) {
			i++;
			break;
		}
		bool on = argv[i][0] == '-';
		for (const char *o = argv[i] + 1; *o; o++) {
			if (*o == 'c')
				command = true;
			else if (*o == 'l')
				login = true;
			else if (*o == 's')
				from_stdin = true;
			else if (*o == 'i')
				force_interactive = true;
			else if (!set_option(*o, on)) {
				fprintf(stderr, "usage: sh [-euxfnv] [-l | -c commands | file] [arg...]\n");
				return 2;
			}
		}
	}

	if (command) {
		if (i == argc) {
			fprintf(stderr, "sh: -c: commands needed\n");
			return 2;
		}
		const char *text = argv[i++];
		if (i < argc)
			arg0 = argv[i++];
		pos_set(argc - i, argv + i);
		run_string(text, "-c");
		sh_exit(last_status);
	}
	if (!from_stdin && i < argc) {
		arg0 = argv[i];
		pos_set(argc - i - 1, argv + i + 1);
		sh_exit(run_file(argv[i], true));
	}
	pos_set(argc - i, argv + i);

	interactive = force_interactive || isatty(0);
	if (interactive) {
		/*
		 * ^C interrupts the line being read (the handler does nothing,
		 * but the read stops); ^\ and kill's default signal do not
		 * end an interactive shell, and a hangup ends the jobs with
		 * it.  Children start with defaults.
		 */
		int sigs[] = { SIGINT, SIGHUP, SIGQUIT, SIGTERM, SIGTSTP, SIGTTIN, SIGTTOU };
		for (size_t k = 0; k < sizeof(sigs) / sizeof(sigs[0]); k++)
			default_action(sigs[k]);
		tcsetpgrp(0, getpgrp());
	}
	if (login)
		login_files();
	if (interactive) {
		edit_init();
		run_input(stdin, true);
		putchar('\n');
	} else {
		run_input(stdin, false);
	}
	sh_exit(last_status);
}
