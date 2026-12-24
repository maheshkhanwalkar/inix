/*
 * ping: send ICMP echo requests and report the replies.
 *   ping [-4 | -6] [-c count] [-i seconds] [-s size] host
 * The host's first address is pinged, IPv4 or IPv6 (ICMPv6) as it is;
 * -4 and -6 choose.  ^C stops it and shows the statistics.
 */
#include <err.h>
#include <errno.h>
#include <netdb.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <inix/sys.h>

struct echo {
	uint8_t type, code;
	uint16_t sum, id, seq;
	uint64_t sent;                  /* sys_clock() when sent */
};

static volatile sig_atomic_t stop;

static void on_interrupt(int sig)
{
	(void)sig;
	stop = 1;
}

/* Microseconds as "1.234" milliseconds. */
static void print_ms(uint64_t us)
{
	printf("%lu.%03lu", (unsigned long)(us / 1000), (unsigned long)(us % 1000));
}

static int usage(void)
{
	fprintf(stderr, "usage: ping [-4 | -6] [-c count] [-i seconds] [-s size] host\n");
	return 2;
}

/* An address as text. */
static const char *name(const struct sockaddr *sa, socklen_t len)
{
	static char buf[NI_MAXHOST];
	if (getnameinfo(sa, len, buf, sizeof(buf), NULL, 0, NI_NUMERICHOST) != 0)
		strcpy(buf, "?");
	return buf;
}

int main(int argc, char **argv)
{
	long count = -1, interval = 1, size = 56;
	int c, family = AF_UNSPEC;

	while ((c = getopt(argc, argv, "46c:i:s:")) != -1) {
		switch (c) {
		case '4': family = AF_INET; break;
		case '6': family = AF_INET6; break;
		case 'c': count = atol(optarg); break;
		case 'i': interval = atol(optarg); break;
		case 's': size = atol(optarg); break;
		default: return usage();
		}
	}
	if (optind != argc - 1 || interval < 1 || size < (long)(sizeof(struct echo) - 8) ||
	    size > 1400)
		return usage();
	const char *host = argv[optind];

	struct addrinfo hints = { .ai_family = family, .ai_socktype = SOCK_DGRAM }, *res;
	int gai = getaddrinfo(host, NULL, &hints, &res);
	if (gai) {
		warnx("%s: %s", host, gai_strerror(gai));
		return 2;
	}
	struct sockaddr_storage to;
	socklen_t tolen = res->ai_addrlen;
	memcpy(&to, res->ai_addr, tolen);
	freeaddrinfo(res);
	bool v6 = to.ss_family == AF_INET6;
	uint8_t echo = v6 ? 128 : 8, reply = v6 ? 129 : 0;     /* ICMPv6's or ICMP's */

	int fd = socket(to.ss_family, SOCK_DGRAM, v6 ? IPPROTO_ICMPV6 : IPPROTO_ICMP);
	if (fd < 0) {
		perror("ping: socket");
		return 2;
	}
	struct sigaction sa = { .sa_handler = on_interrupt };  /* (interrupting, not SA_RESTART) */
	sigaction(SIGINT, &sa, NULL);
	printf("PING %s (%s): %ld data bytes\n", host, name((struct sockaddr *)&to, tolen), size);

	static uint8_t out[1500], in[1500];
	long sent = 0, received = 0;
	uint64_t min = ~0ull, max = 0, total = 0;
	for (uint16_t seq = 1; !stop && (count < 0 || sent < count); seq++) {
		struct echo *e = (struct echo *)out;
		memset(out, 0, 8 + size);
		for (long i = sizeof(*e); i < 8 + size; i++)
			out[i] = i;
		*e = (struct echo){ .type = echo, .seq = htons(seq), .sent = sys_clock() };
		if (sendto(fd, out, 8 + size, 0, (struct sockaddr *)&to, tolen) < 0) {
			perror("ping: sendto");
		} else {
			sent++;
		}
		/* Replies until the next one is due. */
		uint64_t due = e->sent + interval * 1000000000ull;
		while (!stop) {
			uint64_t now = sys_clock();
			if (now >= due || (count >= 0 && sent >= count && received >= sent))
				break;
			struct timeval tv = { (due - now) / 1000000000, (due - now) % 1000000000 / 1000 };
			setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
			struct sockaddr_storage from;
			socklen_t fromlen = sizeof(from);
			ssize_t n = recvfrom(fd, in, sizeof(in), 0, (struct sockaddr *)&from, &fromlen);
			if (n < 0) {
				if (errno != EAGAIN && errno != EINTR)
					perror("ping: recvfrom");
				continue;
			}
			struct echo *r = (struct echo *)in;
			if ((size_t)n < sizeof(*r) || r->type != reply)
				continue;
			uint64_t us = (sys_clock() - r->sent) / 1000;
			received++;
			total += us;
			min = us < min ? us : min;
			max = us > max ? us : max;
			printf("%zd bytes from %s: icmp_seq=%u time=", n,
			       name((struct sockaddr *)&from, fromlen), ntohs(r->seq));
			print_ms(us);
			printf(" ms\n");
		}
	}

	printf("\n--- %s ping statistics ---\n", host);
	printf("%ld packets transmitted, %ld received, %ld%% packet loss\n", sent, received,
	       sent ? (sent - received) * 100 / sent : 0);
	if (received) {
		printf("round-trip min/avg/max = ");
		print_ms(min);
		printf("/");
		print_ms(total / received);
		printf("/");
		print_ms(max);
		printf(" ms\n");
	}
	return received ? 0 : 1;
}
