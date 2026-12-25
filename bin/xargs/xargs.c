/*
 * xargs: run a command with arguments read from standard input.
 *
 *   xargs [-0rt] [-n count] [-I replace] [command [arg ...]]
 *
 * Words are separated by blanks and newlines, with ' " and \ quoting
 * (or with -0 by NUL bytes, quoted not at all).  The command (echo if
 * none) runs with as many as fit in a startup (or -n count of them),
 * as often as it takes.  -I: once for each line, with replace in its
 * arguments replaced by it.  -r: not at all if there are no words.
 * -t: each command line is printed to standard error first.
 *
 * Exits 0, 123 if a command failed, 124 if one exited 255, 125 if one
 * was killed, 126 or 127 if it could not run.
 */
#include <errno.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#define MAX_ARGS   4096
#define MAX_BYTES  (48 * 1024)          /* of the startup's 64 KiB */

extern char **environ;

static bool nul, trace, no_empty;
static long per_command;
static const char *replace;
static char **base;                     /* the command and its own arguments */
static int nbase;
static size_t base_bytes;
static int status;

/* The next word of the input, or NULL at its end. */
static char *next_word(void)
{
	static char *buf;
	static size_t cap;
	size_t n = 0;
	int c, quote = 0;
	bool any = false;

	if (!nul)
		while ((c = getchar()) == ' ' || c == '\t' || c == '\n')
			;
	else
		c = getchar();
	for (;; c = getchar()) {
		if (c == EOF) {
			if (quote) {
				fprintf(stderr, "xargs: unmatched %c\n", quote);
				exit(1);
			}
			if (!any && n == 0)
				return NULL;
			break;
		}
		if (nul) {
			if (c == '\0')
				break;
		} else if (quote) {
			if (c == quote) {
				quote = 0;
				continue;
			}
		} else if (c == '\'' || c == '"') {
			quote = c;
			any = true;
			continue;
		} else if (c == '\\') {
			c = getchar();
			if (c == EOF)
				break;
		} else if (c == ' ' || c == '\t' || c == '\n') {
			break;
		}
		if (n + 2 > cap) {
			cap = cap ? 2 * cap : 256;
			buf = realloc(buf, cap);
		}
		buf[n++] = c;
		any = true;
	}
	if (!buf)
		buf = malloc(1);
	buf[n] = '\0';
	return strdup(buf);
}

static void run(char **argv)
{
	if (trace) {
		for (int i = 0; argv[i]; i++)
			fprintf(stderr, "%s%s", i ? " " : "", argv[i]);
		fputc('\n', stderr);
	}
	fflush(stdout);
	pid_t pid;
	int err = posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ);
	if (err) {
		fprintf(stderr, "xargs: %s: %s\n", argv[0], strerror(err));
		exit(err == ENOENT ? 127 : 126);
	}
	int st;
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	if (WIFEXITED(st)) {
		int code = WEXITSTATUS(st);
		if (code == 255) {
			fprintf(stderr, "xargs: %s exited with 255\n", argv[0]);
			exit(124);
		}
		if (code == 126 || code == 127)
			exit(code);
		if (code)
			status = 123;
	} else {
		fprintf(stderr, "xargs: %s was killed\n", argv[0]);
		exit(125);
	}
}

/* -I: a copy of s with each replace in it made line. */
static char *substitute(const char *s, const char *line)
{
	size_t rl = strlen(replace), ll = strlen(line), n = 0;
	for (const char *p = s; (p = strstr(p, replace)); p += rl)
		n++;
	char *out = malloc(strlen(s) + n * ll + 1), *o = out;
	const char *p;
	while ((p = strstr(s, replace))) {
		memcpy(o, s, p - s);
		o += p - s;
		memcpy(o, line, ll);
		o += ll;
		s = p + rl;
	}
	strcpy(o, s);
	return out;
}

static void each_line(void)
{
	char *line = NULL;
	size_t cap = 0;
	ssize_t n;
	while ((n = getline(&line, &cap, stdin)) > 0) {
		if (line[n - 1] == '\n')
			line[--n] = '\0';
		char *start = line;
		while (*start == ' ' || *start == '\t')
			start++;
		if (!*start)
			continue;
		char *argv[MAX_ARGS + 1];
		for (int i = 0; i < nbase; i++)
			argv[i] = substitute(base[i], start);
		argv[nbase] = NULL;
		run(argv);
		for (int i = 0; i < nbase; i++)
			free(argv[i]);
	}
	free(line);
}

int main(int argc, char **argv)
{
	int c;

	while ((c = getopt(argc, argv, "+0rtn:I:")) != -1) {
		switch (c) {
		case '0': nul = true; break;
		case 'r': no_empty = true; break;
		case 't': trace = true; break;
		case 'n': per_command = atol(optarg); break;
		case 'I': replace = optarg; break;
		default:
			fprintf(stderr, "usage: xargs [-0rt] [-n count] [-I replace] [command [arg ...]]\n");
			return 1;
		}
	}
	static char *echo[] = { "echo", NULL };
	base = optind < argc ? argv + optind : echo;
	nbase = optind < argc ? argc - optind : 1;
	if (nbase > MAX_ARGS / 2) {
		fprintf(stderr, "xargs: too many arguments\n");
		return 1;
	}
	for (int i = 0; i < nbase; i++)
		base_bytes += strlen(base[i]) + 1 + sizeof(char *);
	if (replace) {
		each_line();
		return status;
	}

	char *args[MAX_ARGS + 1];
	char *word = next_word();
	bool ran = false;
	while (word || (!ran && !no_empty)) {
		int n = 0;
		size_t bytes = base_bytes;
		for (int i = 0; i < nbase; i++)
			args[n++] = base[i];
		while (word) {
			size_t len = strlen(word) + 1 + sizeof(char *);
			if (n > nbase && (bytes + len > MAX_BYTES || n == MAX_ARGS ||
					  (per_command && n - nbase == per_command)))
				break;
			args[n++] = word;
			bytes += len;
			word = next_word();
		}
		args[n] = NULL;
		run(args);
		ran = true;
		for (int i = nbase; i < n; i++)
			free(args[i]);
	}
	return status;
}
