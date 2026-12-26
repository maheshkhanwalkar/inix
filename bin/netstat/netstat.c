/* netstat: list the sockets (-v: and where each TCP connection stands). */
#include <errno.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <inix/inet.h>

static const char *const states[] = {
	"CLOSED", "LISTEN", "SYN_SENT", "SYN_RCVD", "ESTABLISHED", "CLOSE_WAIT",
	"FIN_WAIT_1", "CLOSING", "LAST_ACK", "FIN_WAIT_2", "TIME_WAIT",
};

/* "10.0.2.15:80", "[fec0::1]:80", "*:*" */
static const char *endpoint(const struct in6_addr *a, in_port_t port, char *buf, size_t len)
{
	char p[8] = "*", h[INET6_ADDRSTRLEN] = "*";
	if (port)
		snprintf(p, sizeof(p), "%u", ntohs(port));
	if (IN6_IS_ADDR_V4MAPPED(a)) {
		inet_ntop(AF_INET, &a->s6_addr32[3], h, sizeof(h));
	} else if (!IN6_IS_ADDR_UNSPECIFIED(a)) {
		inet_ntop(AF_INET6, a, h, sizeof(h));
		snprintf(buf, len, "[%s]:%s", h, p);
		return buf;
	}
	snprintf(buf, len, "%s:%s", h, p);
	return buf;
}

int main(int argc, char **argv)
{
	struct inet_sockinfo si;
	int cursor = 0, c;
	bool verbose = false;

	while ((c = getopt(argc, argv, "v")) != -1) {
		if (c != 'v') {
			fprintf(stderr, "usage: netstat [-v]\n");
			return 2;
		}
		verbose = true;
	}

	printf("%-5s %6s %6s %-21s %-21s %-11s %s\n", "Proto", "Recv-Q", "Send-Q", "Local Address",
	       "Foreign Address", "State", "User");
	while (inet_socklist(&cursor, &si) == 0) {
		char l[64], f[64], proto[8];
		snprintf(proto, sizeof(proto), "%s%s",
			 si.protocol == IPPROTO_TCP ? "tcp" : si.protocol == IPPROTO_UDP ? "udp" : "icmp",
			 si.family == AF_INET6 ? "6" : "");
		struct passwd *pw = getpwuid(si.uid);
		char user[16];
		if (pw)
			snprintf(user, sizeof(user), "%s", pw->pw_name);
		else
			snprintf(user, sizeof(user), "%u", si.uid);
		printf("%-5s %6u %6u %-21s %-21s %-11s %s\n", proto, si.recvq, si.sendq,
		       endpoint(&si.laddr, si.lport, l, sizeof(l)),
		       endpoint(&si.faddr, si.fport, f, sizeof(f)),
		       si.type == SOCK_STREAM && si.state >= 0 && si.state <= 10 ? states[si.state] : "",
		       user);
		if (verbose && si.type == SOCK_STREAM && si.state >= 2)
			printf("      windows: theirs %u, ours %u; in flight %u of %u (congestion);\n"
			       "      %u bytes early; %u retransmissions, timeout %u ms; "
			       "heard from %u.%03u s ago\n",
			       si.snd_wnd, si.rcv_wnd, si.unacked, si.cwnd, si.early, si.rexmits,
			       si.rto, si.heard / 1000, si.heard % 1000);
	}
	if (errno != ENOENT) {
		perror("netstat");
		return 1;
	}
	return 0;
}
