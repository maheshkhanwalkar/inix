/*
 * init's messages to the system log: servers and drivers that died, and
 * what was done about them (init.c's supervise(), the only caller).
 *
 * Sent as syslog(3) sends them, a datagram to syslogd's socket
 * /dev/log, but not with syslog(3), which drops a message it cannot
 * send.  syslogd starts after us, from /etc/rc, and is away for a moment
 * when the local socket server dies and it makes its socket again: just
 * when we have that death to log.  So a message that cannot be sent
 * waits, with up to MAX_PENDING others (past that the oldest go, and
 * how many is logged), until the next is sent or log_flush() is called.
 * syslogd stamps each with the time it comes, so one that waited says
 * when it was written.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <syslog.h>
#include "init.h"

#define LOG_SOCKET      "/dev/log"
#define MAX_PENDING     32
#define MAX_LINE        256

static char pending[MAX_PENDING][MAX_LINE];     /* a ring of messages */
static int first, npending, lost;
static int sock = -1;                           /* connected to syslogd's */

/* Send one message; false if syslogd cannot have it now. */
static bool send_line(const char *line)
{
	if (sock < 0) {
		struct sockaddr_un sun = { .sun_family = AF_UNIX, .sun_path = LOG_SOCKET };
		sock = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		if (sock >= 0 && connect(sock, (struct sockaddr *)&sun, sizeof(sun)) < 0) {
			close(sock);
			sock = -1;
		}
		if (sock < 0)
			return false;
	}
	/* (No SIGPIPE: the local server may have died; then a new socket, next time.) */
	if (send(sock, line, strlen(line), MSG_NOSIGNAL) < 0) {
		close(sock);
		sock = -1;
		return false;
	}
	return true;
}

bool log_flush(void)
{
	if (lost) {
		char line[MAX_LINE];
		snprintf(line, sizeof(line), "<%d>init: %d messages lost, syslogd not having them",
			 LOG_DAEMON | LOG_WARNING, lost);
		if (!send_line(line))
			return false;
		lost = 0;
	}
	for (; npending; npending--, first = (first + 1) % MAX_PENDING)
		if (!send_line(pending[first]))
			return false;
	return true;
}

bool log_pending(void)
{
	return npending || lost;
}

void log_msg(int level, const char *fmt, ...)
{
	char text[MAX_LINE];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(text, sizeof(text), fmt, ap);
	va_end(ap);

	if (npending == MAX_PENDING) {
		first = (first + 1) % MAX_PENDING;      /* (the oldest goes) */
		npending--;
		lost++;
	}
	char *line = pending[(first + npending++) % MAX_PENDING];
	int n = snprintf(line, MAX_LINE, "<%d>init: %s", LOG_DAEMON | level, text);
	if (!log_flush() && n < MAX_LINE) {
		/* It waits: say when it was written. */
		char stamp[16];
		time_t now = time(NULL);
		struct tm tm;
		strftime(stamp, sizeof(stamp), "%H:%M:%S", localtime_r(&now, &tm));
		snprintf(line + n, MAX_LINE - n, " (at %s)", stamp);
	}
}
