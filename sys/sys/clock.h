/*
 * The time of day (the kernel/user ABI): SYS_realtime reads it,
 * SYS_clock_adjust reads and changes it.
 *
 * The kernel keeps the time of day, but changes it only as it is told:
 * that is for the time server (timed(8)), which alone may (SPAWN_CLOCK)
 * and which decides for everyone else (date(1), NTP).  The clock steps
 * (CLOCK_STEP), at once, or slews (CLOCK_SLEW), running CLOCK_SLEW_PPM
 * fast or slow until the change is made up, so that it never goes
 * backwards under anyone.  As BSD's do, the kernel writes it back to
 * the hardware clock when stepped, now and then while synchronized
 * (CLOCK_SYNCED), and at reboot if it was ever set.
 */
#ifndef _SYS_CLOCK_H_
#define _SYS_CLOCK_H_

#include <stdint.h>

/* SYS_clock_adjust's operations (0: none, just the state). */
#define CLOCK_STEP      1       /* add ns to the time of day at once */
#define CLOCK_SLEW      2       /* add ns gradually, instead of the slew under way */
#define CLOCK_SYNCED    3       /* ns != 0: the time is right (from a reference),
				   0: no longer known to be */
#define CLOCK_READ_RTC  4       /* change nothing, but read the hardware clock too
				   (the machine's root only: it is slow to read) */

#define CLOCK_SLEW_PPM  500     /* (half a millisecond a second, as adjtime(2)'s) */
#define CLOCK_SLEW_MAX  (3600 * 1000000000ll)   /* at most an hour (80 days' slew) */

/* SYS_clock_adjust's report: the clock after the operation. */
struct clock_state {
	int64_t realtime;       /* the time of day, ns since 1970 (UTC) */
	int64_t slew_left;      /* ns still to add by slewing */
	int64_t slew_was;       /* ... that were left before the operation */
	int64_t rtc;            /* CLOCK_READ_RTC: the hardware clock, seconds since
				   1970 (0: none, or not read) */
	uint32_t flags;         /* CLOCK_F_* */
	uint32_t pad;
};

#define CLOCK_F_SET     0x1     /* changed since boot */
#define CLOCK_F_SYNCED  0x2     /* told it is right (CLOCK_SYNCED) */
#define CLOCK_F_RTC     0x4     /* there is a hardware clock to keep */

#endif
