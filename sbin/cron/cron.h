/* cron: the crontabs (tab.c) and the daemon (cron.c). */
#ifndef _CRON_H_
#define _CRON_H_

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#define SYSTEM_TAB      "/etc/crontab"
#define TABS            "/var/cron/tabs"
#define MAX_TAB         (32 * 1024)     /* a crontab's bytes, at most */
#define MAX_ENV         16

/* A job: when (bits of each field), and what (as whom, with what). */
struct job {
	struct job *next;
	uint64_t minute;                /* bits 0..59 */
	uint32_t hour;                  /* 0..23 */
	uint32_t mday;                  /* 1..31 */
	uint16_t month;                 /* 1..12 */
	uint8_t wday;                   /* 0..6, Sunday first */
	bool mday_any, wday_any;        /* the field was "*" */
	bool often;                     /* the minute or hour was "*" or "*\/n" */
	bool reboot;                    /* @reboot: when cron starts, only */
	char user[32];
	char *command;                  /* for sh -c */
	char *input;                    /* after its first %, its standard input */
	char *env[MAX_ENV + 1];         /* NAME=value lines before it */
};

/*
 * Parse a crontab: a system one has a user before each command.  The
 * jobs go on *list; returns 0, or the number of the first bad line
 * (and *list is left empty).
 */
int tab_parse(const char *text, const char *user, bool system, struct job **list);
void tab_free(struct job *list);

/* Is the job due at the time tm (a minute's start)? */
bool job_due(const struct job *j, const struct tm *tm);

#endif
