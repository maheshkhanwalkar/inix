/*
 * ps: list processes, with their process group and user, from each
 * /proc/N/status (procfs(4)).
 */
#include <dirent.h>
#include <err.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct status {
	char name[32], state[32];
	long pid, ppid, pgid, uid, threads;
	unsigned long long memory, resident, cpu_ms;
};

/* Read /proc/<pid>/status; false if the process went meanwhile. */
static bool status(const char *pid, struct status *s)
{
	char path[300], line[128], key[16], val[32];
	snprintf(path, sizeof(path), "/proc/%s/status", pid);
	FILE *f = fopen(path, "r");
	if (!f)
		return false;
	memset(s, 0, sizeof(*s));
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%15s %31[^\n]", key, val) != 2)
			continue;
		if (!strcmp(key, "name"))
			snprintf(s->name, sizeof(s->name), "%s", val);
		else if (!strcmp(key, "state"))
			snprintf(s->state, sizeof(s->state), "%s", val);
		else if (!strcmp(key, "pid"))
			s->pid = atol(val);
		else if (!strcmp(key, "ppid"))
			s->ppid = atol(val);
		else if (!strcmp(key, "pgid"))
			s->pgid = atol(val);
		else if (!strcmp(key, "uid"))
			s->uid = atol(val);
		else if (!strcmp(key, "threads"))
			s->threads = atol(val);
		else if (!strcmp(key, "memory"))
			s->memory = strtoull(val, NULL, 10);
		else if (!strcmp(key, "resident"))
			s->resident = strtoull(val, NULL, 10);
		else if (!strcmp(key, "cputime"))
			s->cpu_ms = strtoull(val, NULL, 10);
	}
	fclose(f);
	return s->pid > 0;
}

int main(void)
{
	DIR *d = opendir("/proc");
	struct dirent *e;
	struct status s;

	if (!d)
		err(1, "/proc");
	printf("%5s %5s %5s %-8s %4s %8s %8s %8s  %s\n", "PID", "PPID", "PGID", "USER", "THR",
	       "VSZ(K)", "RSS(K)", "TIME", "NAME");
	/* (procfs lists the processes by pid.) */
	while ((e = readdir(d))) {
		if (e->d_name[0] < '0' || e->d_name[0] > '9' || !status(e->d_name, &s))
			continue;
		struct passwd *pw = getpwuid(s.uid);
		char user[16];
		if (pw)
			snprintf(user, sizeof(user), "%s", pw->pw_name);
		else
			snprintf(user, sizeof(user), "%ld", s.uid);
		bool usual = !strcmp(s.state, "running");
		unsigned long long sec = s.cpu_ms / 1000;
		char time[32];
		snprintf(time, sizeof(time), "%llu:%02llu.%02llu", sec / 60, sec % 60,
			 s.cpu_ms % 1000 / 10);
		printf("%5ld %5ld %5ld %-8s %4ld %8llu %8llu %8s  %s%s%s%s\n", s.pid, s.ppid,
		       s.pgid, user, s.threads, s.memory >> 10, s.resident >> 10, time, s.name,
		       usual ? "" : " <",
		       usual ? "" : s.state, usual ? "" : ">");
	}
	closedir(d);
	return 0;
}
