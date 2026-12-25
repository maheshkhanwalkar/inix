/*
 * pgrep, pkill: find, or signal, processes by name.
 *
 *   pgrep [-lnovx] [-d delim] [-P ppid] [-u user] [pattern]
 *   pkill [-signal] [-nvx] [-P ppid] [-u user] [pattern]
 *
 * The pattern is an extended regular expression, matched against each
 * process's name (as ps shows it); -x: the whole name.  -u, -P: only a
 * user's processes, or a parent's children.  -n, -o: only the newest
 * (highest pid), or the oldest.  -v: those that do not match.  pgrep
 * prints the pids (-l: with the names); pkill sends SIGTERM, or the
 * signal given by name or number.  Neither picks itself.  Exits 0 if
 * any process matched, 1 if none.
 */
#include <ctype.h>
#include <dirent.h>
#include <err.h>
#include <libgen.h>
#include <pwd.h>
#include <regex.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

static const struct { const char *name; int sig; } signals[] = {
	{ "HUP", SIGHUP }, { "INT", SIGINT }, { "QUIT", SIGQUIT }, { "KILL", SIGKILL },
	{ "USR1", SIGUSR1 }, { "USR2", SIGUSR2 }, { "PIPE", SIGPIPE }, { "ALRM", SIGALRM },
	{ "TERM", SIGTERM }, { "CHLD", SIGCHLD }, { "CONT", SIGCONT }, { "STOP", SIGSTOP },
	{ "TSTP", SIGTSTP }, { "TTIN", SIGTTIN }, { "TTOU", SIGTTOU }, { "WINCH", SIGWINCH },
};

static int parse_signal(const char *s)
{
	if (isdigit((unsigned char)*s))
		return atoi(s);
	if (!strncasecmp(s, "SIG", 3))
		s += 3;
	for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); i++)
		if (!strcasecmp(s, signals[i].name))
			return signals[i].sig;
	return -1;
}

struct proc {
	long pid, ppid, uid;
	char name[32];
};

static bool read_status(const char *pid, struct proc *p)
{
	char path[300], line[128], key[16], val[64];
	snprintf(path, sizeof(path), "/proc/%s/status", pid);
	FILE *f = fopen(path, "r");
	if (!f)
		return false;
	memset(p, 0, sizeof(*p));
	p->uid = -1;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%15s %63[^\n]", key, val) != 2)
			continue;
		if (!strcmp(key, "name"))
			snprintf(p->name, sizeof(p->name), "%.31s", val);
		else if (!strcmp(key, "pid"))
			p->pid = atol(val);
		else if (!strcmp(key, "ppid"))
			p->ppid = atol(val);
		else if (!strcmp(key, "uid"))
			p->uid = atol(val);
	}
	fclose(f);
	return p->pid > 0;
}

int main(int argc, char **argv)
{
	bool kill_mode = !strcmp(basename(argv[0]), "pkill");
	bool list = false, newest = false, oldest = false, invert = false, exact = false;
	const char *delim = "\n";
	long ppid = -1, uid = -1;
	int sig = SIGTERM;

	/* pkill -9, pkill -HUP: the signal first. */
	if (kill_mode && argc > 1 && argv[1][0] == '-' && argv[1][1] &&
	    (isdigit((unsigned char)argv[1][1]) || isupper((unsigned char)argv[1][1]))) {
		if ((sig = parse_signal(argv[1] + 1)) < 0)
			errx(2, "%s: not a signal", argv[1] + 1);
		argv[1] = argv[0];
		argv++;
		argc--;
	}
	int c;
	while ((c = getopt(argc, argv, kill_mode ? "nvxP:u:" : "lnovxd:P:u:")) != -1) {
		switch (c) {
		case 'l': list = true; break;
		case 'n': newest = true; break;
		case 'o': oldest = true; break;
		case 'v': invert = true; break;
		case 'x': exact = true; break;
		case 'd': delim = optarg; break;
		case 'P': ppid = atol(optarg); break;
		case 'u': {
			struct passwd *pw = getpwnam(optarg);
			char *end;
			uid = pw ? (long)pw->pw_uid : strtol(optarg, &end, 10);
			if (!pw && (*end || !*optarg))
				errx(2, "%s: no such user", optarg);
			break;
		}
		default:
			fprintf(stderr, kill_mode ?
				"usage: pkill [-signal] [-nvx] [-P ppid] [-u user] [pattern]\n" :
				"usage: pgrep [-lnovx] [-d delim] [-P ppid] [-u user] [pattern]\n");
			return 2;
		}
	}
	if (argc - optind > 1 || (argc == optind && ppid < 0 && uid < 0))
		errx(2, "a pattern, -P or -u is needed");
	regex_t re;
	if (optind < argc) {
		char *pattern = argv[optind];
		if (exact) {
			size_t n = strlen(pattern) + 5;
			char *anchored = malloc(n);
			snprintf(anchored, n, "^(%s)$", pattern);
			pattern = anchored;
		}
		int e = regcomp(&re, pattern, REG_EXTENDED | REG_NOSUB);
		if (e) {
			char msg[128];
			regerror(e, &re, msg, sizeof(msg));
			errx(2, "%s", msg);
		}
	}

	DIR *d = opendir("/proc");
	if (!d)
		err(3, "/proc");
	struct dirent *e;
	struct proc *found = NULL;
	size_t nfound = 0;
	long me = getpid();
	while ((e = readdir(d))) {
		struct proc p;
		if (!isdigit((unsigned char)e->d_name[0]) || !read_status(e->d_name, &p))
			continue;
		if (p.pid == me)
			continue;
		bool match = (optind == argc || regexec(&re, p.name, 0, NULL, 0) == 0) &&
			     (ppid < 0 || p.ppid == ppid) && (uid < 0 || p.uid == uid);
		if (match == invert)
			continue;
		found = realloc(found, (nfound + 1) * sizeof(*found));
		found[nfound++] = p;
	}
	closedir(d);
	if ((newest || oldest) && nfound > 1) {
		size_t best = 0;
		for (size_t i = 1; i < nfound; i++)
			if (newest ? found[i].pid > found[best].pid : found[i].pid < found[best].pid)
				best = i;
		found[0] = found[best];
		nfound = 1;
	}
	int status = nfound ? 0 : 1;
	for (size_t i = 0; i < nfound; i++) {
		if (kill_mode) {
			if (kill(found[i].pid, sig) < 0) {
				warn("%ld (%s)", found[i].pid, found[i].name);
				status = 3;
			}
			continue;
		}
		printf("%s%ld", i ? delim : "", found[i].pid);
		if (list)
			printf(" %s", found[i].name);
	}
	if (!kill_mode && nfound)
		putchar('\n');
	return status;
}
