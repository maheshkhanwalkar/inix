/*
 * Asking an NTP server for the time, as a simple client does (SNTP,
 * RFC 4330; the packet is NTP's, RFC 5905).
 *
 * One request carries our time of sending (t1) as its transmit time;
 * the answer must carry it back as its origin, which is how we know it
 * answers ours.  It brings the server's times of receiving (t2) and of
 * answering (t3), and we note when it came (t4).  Then
 *
 *	offset = ((t2 - t1) + (t3 - t4)) / 2    the server's time less ours
 *	delay  = (t4 - t1) - (t3 - t2)          the round trip
 *
 * which is exact when the way there takes as long as the way back.  So
 * we ask SAMPLES times, SPACING apart (as ntpdate does; NTP servers
 * refuse quicker askers), and keep the answer that came quickest: the
 * one least delayed on either way.
 */
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <inix/sys.h>
#include "timed.h"

#define NS              1000000000ll
#define NTP_PACKET      48
#define NTP_EPOCH       2208988800ll    /* 1970 less 1900, in seconds */
#define NTP_VERSION     4
#define MODE_CLIENT     3
#define MODE_SERVER     4
#define LEAP_UNSYNC     3               /* (the server has no time to give) */
#define WAIT_MS         2000            /* for an answer */
#define SAMPLES         3
#define SPACING_S       2

static uint32_t get32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = v >> 24;
	p[1] = v >> 16;
	p[2] = v >> 8;
	p[3] = v;
}

/* NTP's timestamps: seconds since 1900 and a fraction, in 32 bits each. */
static void put_time(uint8_t *p, int64_t ns)
{
	put32(p, (uint32_t)(ns / NS + NTP_EPOCH));
	put32(p + 4, (uint32_t)(((uint64_t)(ns % NS) << 32) / NS));
}

/*
 * The seconds wrap in 2036, starting NTP's era 1: a time with the top
 * bit clear is taken to be in it.  That covers 1968 to 2104.
 */
static int64_t get_time(const uint8_t *p)
{
	int64_t secs = (int64_t)get32(p) - NTP_EPOCH;
	if (!(p[0] & 0x80))
		secs += 1ll << 32;
	return secs * NS + (int64_t)(((uint64_t)get32(p + 4) * NS) >> 32);
}

/* Split "host[:port]", "[v6]:port" or a bare IPv6 address. */
static int split(const char *server, char *host, size_t hostlen, char *port, size_t portlen)
{
	const char *colon = strrchr(server, ':');
	size_t n;

	snprintf(port, portlen, "123");
	if (server[0] == '[') {
		const char *end = strchr(server, ']');
		if (!end)
			return -EINVAL;
		n = end - server - 1;
		if (end[1] == ':')
			snprintf(port, portlen, "%s", end + 2);
		else if (end[1])
			return -EINVAL;
		server++;
	} else if (colon && strchr(server, ':') == colon) {
		n = colon - server;
		snprintf(port, portlen, "%s", colon + 1);
	} else {
		n = strlen(server);
	}
	if (n == 0 || n >= hostlen)
		return -EINVAL;
	memcpy(host, server, n);
	host[n] = '\0';
	return 0;
}

/*
 * One request on the connected socket s: 0 and *r, -ETIMEDOUT, or
 * -EAGAIN if the server will not say (ask another).
 */
static int ask(int s, struct sntp_result *r)
{
	uint8_t pkt[NTP_PACKET], sent[8];

	memset(pkt, 0, sizeof(pkt));
	pkt[0] = NTP_VERSION << 3 | MODE_CLIENT;
	int64_t t1 = sys_realtime();
	put_time(pkt + 40, t1);
	memcpy(sent, pkt + 40, 8);
	if (send(s, pkt, sizeof(pkt), 0) < 0)
		return -errno;

	/* Answers that are not to this request (late ones) are let go by. */
	struct pollfd pfd = { .fd = s, .events = POLLIN };
	int64_t until = t1 / 1000000 + WAIT_MS;
	for (;;) {
		int64_t left = until - sys_realtime() / 1000000;
		if (left <= 0 || poll(&pfd, 1, (int)left) <= 0)
			return -ETIMEDOUT;
		ssize_t n = recv(s, pkt, sizeof(pkt), 0);
		int64_t t4 = sys_realtime();
		if (n < NTP_PACKET || (pkt[0] & 7) != MODE_SERVER || memcmp(pkt + 24, sent, 8) != 0)
			continue;
		/* Not synchronized, or a kiss-o'-death (stratum 0). */
		if (pkt[0] >> 6 == LEAP_UNSYNC || pkt[1] == 0 || pkt[1] > 15)
			return -EAGAIN;
		int64_t t2 = get_time(pkt + 32), t3 = get_time(pkt + 40);
		r->offset = ((t2 - t1) + (t3 - t4)) / 2;
		r->delay = (t4 - t1) - (t3 - t2);
		if (r->delay < 0)
			r->delay = 0;
		r->stratum = pkt[1];
		r->when = t4;
		return 0;
	}
}

/* The quickest of SAMPLES answers from one address: 0 and *best, or -errno. */
static int ask_address(const struct addrinfo *ai, struct sntp_result *best)
{
	struct sntp_result r;
	int s = socket(ai->ai_family, SOCK_DGRAM, 0), e = -ETIMEDOUT, got = 0;

	if (s < 0)
		return -errno;
	if (connect(s, ai->ai_addr, ai->ai_addrlen) < 0) {
		e = -errno;
		close(s);
		return e;
	}
	for (int i = 0; i < SAMPLES; i++) {
		if (i)
			sleep(SPACING_S);
		if ((e = ask(s, &r)) == -EAGAIN)
			break;
		if (e == 0 && (!got++ || r.delay < best->delay))
			*best = r;
	}
	close(s);
	return got && e != -EAGAIN ? 0 : e;
}

int sntp_query(const char *server, struct sntp_result *r)
{
	char host[TIME_SERVER_MAX], port[16];
	struct addrinfo hints = { .ai_socktype = SOCK_DGRAM }, *res;
	int e = split(server, host, sizeof(host), port, sizeof(port));

	if (e < 0)
		return e;
	if (getaddrinfo(host, port, &hints, &res) != 0)
		return -ENOENT;
	e = -ETIMEDOUT;
	for (struct addrinfo *ai = res; ai; ai = ai->ai_next)
		if ((e = ask_address(ai, r)) == 0)
			break;
	freeaddrinfo(res);
	return e;
}
