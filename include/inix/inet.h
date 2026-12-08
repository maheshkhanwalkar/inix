/*
 * The Internet server's interfaces, configuration and sockets as its
 * protocol describes them (INET_* in <inix/proto.h>; Inix specific).
 * Addresses are in network byte order.
 */
#ifndef _INIX_INET_H_
#define _INIX_INET_H_

#include <stdint.h>
#include <netinet/in.h>

/* Interface flags. */
#define IFF_UP          0x1     /* configured to be used */
#define IFF_LOOPBACK    0x2
#define IFF_RUNNING     0x4     /* the link is up */
#define IFF_DHCP        0x8     /* the address comes from DHCP */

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
};

struct inet_conf {
	in_addr_t gateway;          /* the default route, 0 for none */
	in_addr_t dns[2];           /* name servers DHCP gave us, 0 for none */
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

struct inet_sockinfo {
	int32_t type;               /* SOCK_STREAM or SOCK_DGRAM */
	int32_t protocol;           /* IPPROTO_* */
	int32_t state;              /* TCPS_* (TCP only) */
	uint32_t uid;               /* who made it */
	in_addr_t laddr, faddr;
	in_port_t lport, fport;
	uint32_t recvq, sendq;      /* bytes waiting to be read, and to be sent or acknowledged */
};

/* An address in a protocol word, and back. */
static inline uint64_t inet_word(const struct sockaddr_in *sin)
{
	return sin->sin_addr.s_addr | (uint64_t)sin->sin_port << 32;
}

static inline void inet_unword(uint64_t w, struct sockaddr_in *sin)
{
	*sin = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = (in_port_t)(w >> 32),
				     .sin_addr = { (in_addr_t)w } };
}

/* Asking the server (libc).  Each returns 0 or -1 with errno set. */
int inet_iflist(int i, struct inet_if *ifp);    /* ENOENT past the last */
int inet_ifset(const struct inet_if *ifp);
int inet_getconf(struct inet_conf *conf);
int inet_setconf(const struct inet_conf *conf);
int inet_socklist(int *cursor, struct inet_sockinfo *si);  /* from *cursor 0; ENOENT at end */

#endif
