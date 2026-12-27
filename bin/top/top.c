/*
 * top: the processes using the CPU, again and again.
 *
 *   top [-b] [-d seconds] [-n count]
 *
 * Every few seconds (-d, 2 by default) it reads each /proc/N/status,
 * and lists the processes by the CPU time they had since the last look,
 * as a share of one CPU, under a line of totals: uptime, processes,
 * memory.  q quits.  -b writes plain screens one after another, for a
 * pipe or a file; -n stops after count screens.
 */
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <inix/sys.h>

struct proc {
	long pid, uid, threads, prio;
	unsigned long long resident, cpu_ms, delta;
	char name[32], state[16];
};

static struct proc *prev, *cur;
static size_t nprev, ncur;
static struct termios cooked;
static bool raw;

static void restore(void)
{
	if (raw)
		tcsetattr(STDIN_FILENO, TCSANOW, &cooked);
	if (raw)
		printf("\n");
}

static void on_signal(int sig)
{
	(void)sig;
	restore();
	_exit(0);
}

static bool read_status(const char *pid, struct proc *p)
{
	char path[300], line[128], key[16], val[64];
	snprintf(path, sizeof(path), "/proc/%s/status", pid);
	FILE *f = fopen(path, "r");
	if (!f)
		return false;
	memset(p, 0, sizeof(*p));
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%15s %63[^\n]", key, val) != 2)
			continue;
		if (!strcmp(key, "name"))
			snprintf(p->name, sizeof(p->name), "%.31s", val);
		else if (!strcmp(key, "state"))
			snprintf(p->state, sizeof(p->state), "%.15s", val);
		else if (!strcmp(key, "pid"))
			p->pid = atol(val);
		else if (!strcmp(key, "uid"))
			p->uid = atol(val);
		else if (!strcmp(key, "threads"))
			p->threads = atol(val);
		else if (!strcmp(key, "priority"))
			p->prio = atol(val);
		else if (!strcmp(key, "resident"))
			p->resident = strtoull(val, NULL, 10);
		else if (!strcmp(key, "cputime"))
			p->cpu_ms = strtoull(val, NULL, 10);
	}
	fclose(f);
	return p->pid > 0;
}

/* Read them all; each one's CPU time since the last look. */
static void sample(void)
{
	free(prev);
	prev = cur;
	nprev = ncur;
	cur = NULL;
	ncur = 0;
	size_t cap = 0;
	DIR *d = opendir("/proc");
	struct dirent *e;
	while (d && (e = readdir(d))) {
		if (e->d_name[0] < '0' || e->d_name[0] > '9')
			continue;
		if (ncur == cap)
			cur = realloc(cur, (cap = cap ? 2 * cap : 64) * sizeof(*cur));
		if (!read_status(e->d_name, &cur[ncur]))
			continue;
		struct proc *p = &cur[ncur++];
		p->delta = p->cpu_ms;
		for (size_t i = 0; i < nprev; i++)
			if (prev[i].pid == p->pid) {
				p->delta = p->cpu_ms >= prev[i].cpu_ms ? p->cpu_ms - prev[i].cpu_ms : 0;
				break;
			}
	}
	if (d)
		closedir(d);
}

static int by_cpu(const void *a, const void *b)
{
	const struct proc *x = a, *y = b;
	if (x->delta != y->delta)
		return x->delta < y->delta ? 1 : -1;
	if (x->cpu_ms != y->cpu_ms)
		return x->cpu_ms < y->cpu_ms ? 1 : -1;
	return x->pid < y->pid ? -1 : 1;
}

static void show(bool batch, double interval_ms)
{
	struct sys_sysinfo si;
	sys_sysinfo(&si);
	int rows = 24;
	struct winsize ws;
	if (!batch && ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 5)
		rows = ws.ws_row;
	qsort(cur, ncur, sizeof(*cur), by_cpu);

	unsigned long long up = si.uptime_ns / 1000000000ull;
	unsigned long long busy = 0;
	for (size_t i = 0; i < ncur; i++)
		busy += cur[i].delta;
	if (!batch)
		printf("\033[H\033[J");
	printf("up %llu:%02llu:%02llu, %zu processes, %u CPUs, %.0f%% busy\n", up / 3600,
	       up / 60 % 60, up % 60, ncur, si.ncpus,
	       interval_ms > 0 ? 100.0 * busy / interval_ms / (si.ncpus ? si.ncpus : 1) : 0.0);
	printf("memory: %lu KiB, %lu KiB free, %lu KiB cache\n\n", (unsigned long)(si.mem_total >> 10),
	       (unsigned long)(si.mem_free >> 10), (unsigned long)si.mem_cached_kib);
	printf("%5s %-8s %3s %4s %8s %6s %9s  %s\n", "PID", "USER", "PRI", "THR", "RSS(K)", "CPU%",
	       "TIME", "NAME");
	int lines = batch ? (int)ncur : rows - 5;
	for (size_t i = 0; i < ncur && (int)i < lines; i++) {
		struct proc *p = &cur[i];
		struct passwd *pw = getpwuid(p->uid);
		char user[16], when[32];
		if (pw)
			snprintf(user, sizeof(user), "%s", pw->pw_name);
		else
			snprintf(user, sizeof(user), "%ld", p->uid);
		unsigned long long s = p->cpu_ms / 1000;
		snprintf(when, sizeof(when), "%llu:%02llu.%02llu", s / 60, s % 60, p->cpu_ms % 1000 / 10);
		double pct = interval_ms > 0 ? 100.0 * p->delta / interval_ms : 0;
		printf("%5ld %-8.8s %3ld %4ld %8llu %6.1f %9s  %s%s%s%s\n", p->pid, user, p->prio,
		       p->threads, p->resident >> 10, pct, when, p->name,
		       strcmp(p->state, "running") ? " <" : "", strcmp(p->state, "running") ? p->state : "",
		       strcmp(p->state, "running") ? ">" : "");
	}
	if (batch)
		putchar('\n');
	fflush(stdout);
}

/* Wait ms, or until q; false to stop. */
static bool wait_key(int ms)
{
	if (!raw) {
		struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
		while (nanosleep(&t, &t) < 0 && errno == EINTR)
			;
		return true;
	}
	struct pollfd p = { .fd = STDIN_FILENO, .events = POLLIN };
	if (poll(&p, 1, ms) > 0) {
		char c;
		if (read(STDIN_FILENO, &c, 1) == 1 && (c == 'q' || c == 'Q' || c == 3))
			return false;
	}
	return true;
}

int main(int argc, char **argv)
{
	bool batch = false;
	double seconds = 2;
	long count = -1;
	int c;
	while ((c = getopt(argc, argv, "bd:n:")) != -1) {
		switch (c) {
		case 'b': batch = true; break;
		case 'd': seconds = atof(optarg); break;
		case 'n': count = atol(optarg); break;
		default:
			fprintf(stderr, "usage: top [-b] [-d seconds] [-n count]\n");
			return 2;
		}
	}
	if (seconds < 0.1)
		seconds = 0.1;
	if (!batch && !isatty(STDOUT_FILENO))
		batch = true;
	if (!batch && tcgetattr(STDIN_FILENO, &cooked) == 0) {
		struct termios t = cooked;
		t.c_lflag &= ~(ICANON | ECHO);
		t.c_cc[VMIN] = 1;
		t.c_cc[VTIME] = 0;
		tcsetattr(STDIN_FILENO, TCSANOW, &t);
		raw = true;
		signal(SIGINT, on_signal);
		signal(SIGTERM, on_signal);
	}
	int ms = seconds * 1000;
	/* A first look, briefly, so the first screen has CPU shares too. */
	sample();
	wait_key(200);
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	sample();
	double since = 200;
	for (long n = 0; count < 0 || n < count; n++) {
		show(batch, since);
		if (count >= 0 && n + 1 >= count)
			break;
		if (!wait_key(ms))
			break;
		clock_gettime(CLOCK_MONOTONIC, &t1);
		since = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
		t0 = t1;
		sample();
	}
	restore();
	return 0;
}
