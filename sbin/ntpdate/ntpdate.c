/*
 * ntpdate: set the clock by an NTP server now, or show how it is kept.
 *
 *	ntpdate [-bq] server ...
 *	ntpdate
 *
 * The time server (timed(8)) does the asking and the setting: we name
 * the servers, tried in turn until one answers, and show what it did.
 * With no server, the clock's state and timed's last answer.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/timed.h>

#define NS 1000000000ll

static void usage(void)
{
	fprintf(stderr, "usage: ntpdate [-bq] [server ...]\n");
	exit(2);
}

/* ns as seconds, with a sign: "+0.001234". */
static const char *secs(int64_t ns, char *buf, size_t len)
{
	uint64_t a = ns < 0 ? -(uint64_t)ns : (uint64_t)ns;
	snprintf(buf, len, "%c%llu.%06llu", ns < 0 ? '-' : '+', (unsigned long long)(a / NS),
		 (unsigned long long)(a % NS / 1000));
	return buf;
}

static const char *date(int64_t secs, char *buf, size_t len)
{
	time_t t = secs;
	struct tm tm;
	localtime_r(&t, &tm);
	strftime(buf, len, "%a %b %e %H:%M:%S %Z %Y", &tm);
	return buf;
}

static void show_answer(const struct time_status *st)
{
	char o[32], d[32];
	printf("server %s, stratum %u, offset %s s, delay %s s\n", st->server, st->stratum,
	       secs(st->offset, o, sizeof(o)), secs(st->delay, d, sizeof(d)) + 1);
}

static int status(int timed)
{
	struct time_status st;
	struct clock_state cs;
	struct ipc_msg m = { .tag = TIME_STATUS, .rbuf = &st, .rmax = sizeof(st) };
	char buf[64], o[32];
	long r = ipc_rpc(timed, &m);

	if (r < 0 || m.rlen < sizeof(st)) {
		fprintf(stderr, "ntpdate: the time server: %s\n", strerror(r < 0 ? -r : EPROTO));
		return 1;
	}
	/* (Only root may have the hardware clock read.) */
	if (sys_clock_adjust(CLOCK_READ_RTC, 0, &cs) < 0)
		sys_clock_adjust(0, 0, &cs);
	printf("clock: %s, %s\n", date(cs.realtime / NS, buf, sizeof(buf)),
	       cs.flags & CLOCK_F_SYNCED ? "synchronized" : "not synchronized");
	if (cs.slew_left)
		printf("slewing: %s s to go\n", secs(cs.slew_left, o, sizeof(o)));
	if ((cs.flags & CLOCK_F_RTC) && cs.rtc)
		printf("hardware clock: %s\n", date(cs.rtc, buf, sizeof(buf)));
	if (st.when) {
		printf("last answer, %llu s ago: ",
		       (unsigned long long)((cs.realtime - st.when) / NS));
		show_answer(&st);
	}
	return 0;
}

int main(int argc, char **argv)
{
	unsigned flags = 0;
	int c;

	while ((c = getopt(argc, argv, "bq")) != -1) {
		switch (c) {
		case 'b':
			flags |= TIME_FORCE_STEP;
			break;
		case 'q':
			flags |= TIME_QUERY;
			break;
		default:
			usage();
		}
	}
	argv += optind;
	argc -= optind;

	int timed = ns_lookup("time", false);
	if (timed < 0) {
		fprintf(stderr, "ntpdate: no time server: %s\n", strerror(-timed));
		return 1;
	}
	if (!argc) {
		if (flags)
			usage();
		return status(timed);
	}

	long r = -EINVAL;
	for (int i = 0; i < argc; i++) {
		struct time_status st;
		struct ipc_msg m = { .tag = TIME_SYNC, .w = { flags }, .sbuf = argv[i],
				     .slen = strlen(argv[i]), .rbuf = &st, .rmax = sizeof(st) };
		char o[32];

		r = ipc_rpc(timed, &m);
		bool answered = m.rlen == sizeof(st) && st.stratum;
		if (r < 0 && !answered) {
			if (r == -ENOENT)
				fprintf(stderr, "ntpdate: %s: no such host\n", argv[i]);
			else if (r == -ETIMEDOUT || r == -EAGAIN)
				fprintf(stderr, "ntpdate: %s: no answer\n", argv[i]);
			else
				fprintf(stderr, "ntpdate: %s: %s\n", argv[i], strerror(-r));
			continue;
		}
		if (!answered)
			continue;               /* (no answer, and no error: not timed's) */
		show_answer(&st);
		if (r < 0)
			fprintf(stderr, "ntpdate: cannot set the clock: %s\n", strerror(-r));
		else if (st.action == CLOCK_STEP)
			printf("stepped the clock by %s s\n", secs(st.offset, o, sizeof(o)));
		else if (st.action == CLOCK_SLEW)
			printf("slewing the clock by %s s\n", secs(st.offset, o, sizeof(o)));
		break;
	}
	return r < 0;
}
