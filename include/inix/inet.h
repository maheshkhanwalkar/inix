/*
 * The Internet server's interfaces, configuration and sockets as its
 * protocol describes them (INET_* in <inix/proto.h>; Inix specific).
 * Addresses are in network byte order.
 */
#ifndef _INIX_INET_H_
#define _INIX_INET_H_

#include <stdint.h>
#include <net/if.h>
#include <netinet/in.h>

/*
 * Interface flags: <net/if.h>'s IFF_UP (configured to be used),
 * IFF_LOOPBACK and IFF_RUNNING (the link is up), and Inix's own:
 */
#define IFF_DHCP        0x1000000       /* the address comes from DHCP */

/* An IPv6 address of an interface. */
struct inet_if6 {
	struct in6_addr addr;       /* :: for an empty slot */
	uint8_t plen;               /* prefix length */
	uint8_t flags;              /* IN6_IFF_* */
	uint8_t pad[2];
	uint32_t valid;             /* seconds it stays; IN6_FOREVER: always */
};

#define IN6_IFF_AUTOCONF 0x1    /* made from a router's prefix (SLAAC) */
#define IN6_IFF_ONLINK   0x2    /* the prefix is on the link: no router needed */
#define IN6_IFF_MANUAL   0x4    /* set by hand (ifconfig) */
#define IN6_FOREVER      0xffffffff

#define INET_IF_ADDRS6  4

struct inet_if {
	char name[8];
	uint32_t flags;             /* IFF_* */
	uint32_t mtu;
	uint8_t mac[6];
	uint8_t pad[2];
	in_addr_t addr, mask;
	uint64_t rx_packets, rx_bytes;
	uint64_t tx_packets, tx_bytes;
	uint64_t dropped;           /* frames not sent: ring full, no route, ... */
	uint64_t lease;             /* seconds left of the DHCP lease (0: none) */
	/*
	 * IPv6: the link-local address, those made from router
	 * advertisements and those set by hand.  INET_IFSET replaces the
	 * ones set by hand with those flagged so here.
	 */
	struct inet_if6 addr6[INET_IF_ADDRS6];
};

struct inet_conf {
	in_addr_t gateway;          /* the default route, 0 for none */
	in_addr_t dns[2];           /* name servers DHCP gave us, 0 for none */
	/*
	 * IPv6: the default router (link-local) and its interface (index).
	 * INET_SETCONF sets it by hand with gateway6_left IN6_FOREVER,
	 * removes it with ::, and otherwise leaves it.
	 */
	struct in6_addr gateway6;
	uint32_t gateway6_if;
	uint32_t gateway6_left;     /* seconds the router's advertisement holds;
				       IN6_FOREVER: set by hand */
	struct in6_addr dns6[2];    /* name servers router advertisements gave us */
};

/* TCP states, as netstat shows them. */
#define TCPS_CLOSED       0
#define TCPS_LISTEN       1
#define TCPS_SYN_SENT     2
#define TCPS_SYN_RECEIVED 3
#define TCPS_ESTABLISHED  4
#define TCPS_CLOSE_WAIT   5
#define TCPS_FIN_WAIT_1   6
#define TCPS_CLOSING      7
#define TCPS_LAST_ACK     8
#define TCPS_FIN_WAIT_2   9
#define TCPS_TIME_WAIT    10

/*
 * An address as the protocol carries it, in three words: an IPv6
 * address (IPv4 ones mapped, ::ffff:a.b.c.d), the port, the family
 * (AF_INET or AF_INET6; AF_UNSPEC for none) and, for a link-local
 * address, the interface (as sin6_scope_id).  The server answers with
 * the family of the socket.
 */
struct inet_addr {
	struct in6_addr addr;
	in_port_t port;
	uint16_t family;
	uint32_t scope;
};
_Static_assert(sizeof(struct inet_addr) == 24, "an address is three words");

struct inet_sockinfo {
	int32_t type;               /* SOCK_STREAM or SOCK_DGRAM */
	int32_t protocol;           /* IPPROTO_* */
	int32_t state;              /* TCPS_* (TCP only) */
	uint32_t uid;               /* who made it */
	int32_t family;             /* AF_INET or AF_INET6 */
	in_port_t lport, fport;
	struct in6_addr laddr, faddr;   /* (IPv4 ones mapped) */
	uint32_t recvq, sendq;      /* bytes waiting to be read, and to be sent or acknowledged */
	/* TCP: where the connection stands (netstat -v). */
	uint32_t snd_wnd;           /* the peer's window: what it may take */
	uint32_t rcv_wnd;           /* ours, as last advertised: what it may send */
	uint32_t cwnd;              /* the congestion window */
	uint32_t rto;               /* the retransmission timeout, ms */
	uint32_t rexmits;           /* retransmissions so far */
	uint32_t unacked;           /* bytes sent, not acknowledged yet */
	uint32_t early;             /* bytes come early, waiting for a gap to fill */
	uint32_t heard;             /* ms since the peer's last segment */
};

/* Asking the server (libc).  Each returns 0 or -1 with errno set. */
int inet_iflist(int i, struct inet_if *ifp);    /* ENOENT past the last */
int inet_ifset(const struct inet_if *ifp);
int inet_getconf(struct inet_conf *conf);
int inet_setconf(const struct inet_conf *conf);
int inet_socklist(int *cursor, struct inet_sockinfo *si);  /* from *cursor 0; ENOENT at end */

#endif
