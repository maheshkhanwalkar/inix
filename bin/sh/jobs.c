/*
 * Jobs: the processes of a pipeline (or subshell) and waiting for them.
 *
 * An interactive shell runs each job as a process group of its own,
 * which is the terminal's foreground group while the shell waits for it,
 * so that ^C and ^Z reach it and not the shell; ^Z leaves it stopped in
 * the table, for fg and bg.  Jobs run with & stay in the table too (in
 * any shell), for jobs, wait and kill %n, until they are done and
 * reported (interactive) or waited for.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include "sh.h"

#define MAX_JOBS 64
#define MAX_PROCS 32

struct job {
	int pgid;                       /* 0: a free slot */
	int nprocs;
	int procs[MAX_PROCS];           /* process handles; -1 once done */
	int status;                     /* the last process's, once done */
	bool stopped, done, bg;
	bool own_group;                 /* its own process group (interactive) */
	char text[80];                  /* the command, for messages */
};

static struct job jobs[MAX_JOBS];
static int current = -1;                /* the job fg and bg take by default */

/* What a report of a process killed by a signal adds, if its core was dumped. */
static const char *core(int status)
{
	return WCOREDUMP(status) ? " (core dumped)" : "";
}

/*
 * The shell's view of a wait status: the exit code, or 128 plus the
 * signal that killed the process, which an interactive shell reports
 * unless it is an interrupt (the console showed ^C) or a broken pipe.
 */
int job_status(int status)
{
	if (!WIFSIGNALED(status))
		return WEXITSTATUS(status);
	int sig = WTERMSIG(status);
	if (interactive && sig != SIGINT && sig != SIGPIPE)
		fprintf(stderr, "%s%s\n", strsignal(sig), core(status));
	return 128 + sig;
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
		       (r >= 0 && WIFCONTINUED(r))) {
			if (r > 0)
				j->stopped = false;     /* (by someone's SIGCONT) */
			if (r == -EINTR)
				run_traps();
		}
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
	j->done = true;
	return 1;
}

/* A new job (bg: run with &, reported as "[n] pid" when interactive). */
int job_new(const char *text, int *procs, int nprocs, int pgid, bool bg)
{
	for (int pass = 0; pass < 2; pass++) {
		for (int i = 0; i < MAX_JOBS; i++) {
			struct job *j = &jobs[i];
			if (j->pgid && pass == 1 && j->done && !interactive)
				free_job(i);    /* (full: forget one done, not waited for) */
			if (j->pgid)
				continue;
			*j = (struct job){ .pgid = pgid ? pgid : -1, .nprocs = nprocs, .bg = bg,
					   .own_group = interactive };
			if (nprocs > MAX_PROCS)
				nprocs = j->nprocs = MAX_PROCS;
			memcpy(j->procs, procs, nprocs * sizeof(*procs));
			snprintf(j->text, sizeof(j->text), "%s", text ? text : "");
			char *nl = strchr(j->text, '\n');
			if (nl)
				*nl = '\0';
			if (bg) {
				current = i;
				if (interactive)
					printf("[%d] %d\n", i + 1, pgid);
			}
			return i;
		}
		if (pass == 0)
			jobs_report(true);
	}
	/* No room: let them go unwatched. */
	for (int p = 0; p < nprocs; p++)
		sys_handle_close(procs[p]);
	return -1;
}

/* Wait for job i in the foreground; returns its status (see job_status). */
int job_wait_fg(int i)
{
	if (i < 0)
		return 0;
	struct job *j = &jobs[i];
	j->bg = false;
	if (!interactive) {
		poll_job(i, 0);
		int status = job_status(j->status);
		free_job(i);
		return status;
	}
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
		interrupted = 1;        /* (a loop running it stops too) */
		return 128 + WSTOPSIG(j->status);
	}
	if (WIFSIGNALED(j->status) && WTERMSIG(j->status) == SIGINT)
		interrupted = 1;
	int status = job_status(j->status);
	free_job(i);
	return status;
}

/*
 * See which jobs have finished or stopped: an interactive shell says so
 * (before a prompt) and forgets those done; 'quiet', or any other
 * shell, keeps them for wait.
 */
void jobs_report(bool quiet)
{
	for (int i = 0; i < MAX_JOBS; i++) {
		struct job *j = &jobs[i];
		bool was_stopped = j->stopped;
		if (!j->pgid || j->done)
			continue;
		int r = poll_job(i, WNOHANG);
		if (!interactive || quiet)
			continue;
		if (r == 0 && !was_stopped) {
			printf("[%d]+  %s\t%s\n", i + 1, strsignal(WSTOPSIG(j->status)), j->text);
		} else if (r == 1) {
			if (WIFSIGNALED(j->status))
				printf("[%d]   %s%s\t%s\n", i + 1, strsignal(WTERMSIG(j->status)),
				       core(j->status), j->text);
			else if (WEXITSTATUS(j->status))
				printf("[%d]   Exit %d\t%s\n", i + 1, WEXITSTATUS(j->status), j->text);
			else
				printf("[%d]   Done\t%s\n", i + 1, j->text);
			free_job(i);
		}
	}
}

bool jobs_stopped(void)
{
	for (int i = 0; i < MAX_JOBS; i++)
		if (jobs[i].pgid && jobs[i].stopped)
			return true;
	return false;
}

/* Leaving: stopped jobs would stay stopped for ever, so end them. */
void jobs_hangup(void)
{
	for (int i = 0; i < MAX_JOBS; i++) {
		if (jobs[i].pgid > 0 && jobs[i].stopped) {
			kill(-jobs[i].pgid, SIGHUP);
			kill(-jobs[i].pgid, SIGCONT);
		}
	}
}

/* Send every job a signal (from a signal handler: kill is all it calls). */
void jobs_signal_all(int sig)
{
	for (int i = 0; i < MAX_JOBS; i++) {
		if (jobs[i].pgid > 0 && jobs[i].own_group) {
			kill(-jobs[i].pgid, sig);
			kill(-jobs[i].pgid, SIGCONT);
		}
	}
}

/* "%n", "%%", "%+", "%-"... or nothing (the current job): a job's index, or -1. */
static int which_job(const char *cmd, const char *spec)
{
	int i = current;
	if (spec && spec[0] == '%' && spec[1] && strchr("%+", spec[1]) == NULL) {
		i = atoi(spec + 1) - 1;
	} else if (spec && spec[0] != '%') {
		int pid = atoi(spec);
		for (i = 0; i < MAX_JOBS && jobs[i].pgid != pid; i++)
			;
	}
	if (i < 0)
		for (int k = MAX_JOBS - 1; k >= 0 && i < 0; k--)
			if (jobs[k].pgid)
				i = k;          /* the newest */
	if (i < 0 || i >= MAX_JOBS || !jobs[i].pgid) {
		fprintf(stderr, "sh: %s: %s: no such job\n", cmd, spec ? spec : "current");
		return -1;
	}
	return i;
}

/* wait [job...]: for those, or all; the status of the last. */
static int wait_builtin(int argc, char **argv)
{
	int status = 0;
	if (argc == 1) {
		for (int i = 0; i < MAX_JOBS; i++) {
			if (!jobs[i].pgid || jobs[i].stopped)
				continue;
			if (!jobs[i].done && poll_job(i, 0) == 0)
				continue;
			status = WIFSIGNALED(jobs[i].status) ? 128 + WTERMSIG(jobs[i].status)
							       : WEXITSTATUS(jobs[i].status);
			free_job(i);
			if (interrupted)
				break;
		}
		return status;
	}
	for (int a = 1; a < argc; a++) {
		int i = which_job("wait", argv[a]);
		if (i < 0) {
			status = 127;
			continue;
		}
		if (!jobs[i].done && poll_job(i, 0) == 0) {
			status = 128 + WSTOPSIG(jobs[i].status);
			continue;
		}
		status = WIFSIGNALED(jobs[i].status) ? 128 + WTERMSIG(jobs[i].status)
						       : WEXITSTATUS(jobs[i].status);
		free_job(i);
	}
	return status;
}

/* jobs, fg, bg and wait; *handled is false for anything else. */
int jobs_builtin(int argc, char **argv, bool *handled)
{
	*handled = true;
	if (strcmp(argv[0], "wait") == 0)
		return wait_builtin(argc, argv);
	if (strcmp(argv[0], "jobs") == 0) {
		bool pids = argc > 1 && strcmp(argv[1], "-p") == 0;
		jobs_report(pids);      /* (says which are done, and forgets them) */
		for (int i = 0; i < MAX_JOBS; i++) {
			struct job *j = &jobs[i];
			if (!j->pgid)
				continue;
			if (pids)
				printf("%d\n", j->pgid);
			else
				printf("[%d]%c  %s\t%s\n", i + 1, i == current ? '+' : ' ',
				       j->stopped ? strsignal(WSTOPSIG(j->status)) :
				       j->done ? "Done" : "Running", j->text);
		}
		return 0;
	}
	bool fg = strcmp(argv[0], "fg") == 0;
	if (fg || strcmp(argv[0], "bg") == 0) {
		if (!interactive) {
			fprintf(stderr, "sh: %s: no job control\n", argv[0]);
			return 1;
		}
		int i = which_job(argv[0], argc > 1 ? argv[1] : NULL);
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
		return fg ? job_wait_fg(i) : 0;
	}
	*handled = false;
	return 0;
}

/*
 * %n as kill takes it: the job's process group, as a negative pid (or,
 * without job control, its first process); 0 if there is none.
 */
int job_pgid(const char *spec)
{
	int i = which_job("kill", spec);
	if (i < 0 || jobs[i].pgid <= 0)
		return 0;
	return jobs[i].own_group ? -jobs[i].pgid : jobs[i].pgid;
}
