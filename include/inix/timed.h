/* The time server's answers (timed(8), TIME_* in <inix/proto.h>). */
#ifndef _INIX_TIMED_H_
#define _INIX_TIMED_H_

#include <stdint.h>

#define TIME_SERVER_MAX 256

struct time_status {
	int64_t realtime;               /* the time of day, ns since 1970 */
	int64_t slew_left;              /* ns still to slew */
	uint32_t flags;                 /* the clock's CLOCK_F_* (<inix/sys/clock.h>) */
	uint32_t stratum;               /* the NTP server's (0: none answered) */
	uint32_t action;                /* what was done: CLOCK_STEP, CLOCK_SLEW or 0 */
	uint32_t pad;
	int64_t offset;                 /* the server's time less ours, ns */
	int64_t delay;                  /* the round trip, ns */
	int64_t when;                   /* the time of day it was asked, 0: never */
	char server[TIME_SERVER_MAX];   /* host[:port] */
};

#endif
