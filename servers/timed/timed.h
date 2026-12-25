/* The time server (timed.c), and asking NTP servers (sntp.c). */
#ifndef _TIMED_H_
#define _TIMED_H_

#include <stdint.h>
#include <inix/timed.h>

struct sntp_result {
	int64_t offset;                 /* the server's time less ours, ns */
	int64_t delay;                  /* the round trip, ns */
	int64_t when;                   /* our time of day when it answered */
	unsigned stratum;
};

/* Ask server ("host[:port]") the time: 0 and *r, or -errno (ENOENT: no such host). */
int sntp_query(const char *server, struct sntp_result *r);

#endif
