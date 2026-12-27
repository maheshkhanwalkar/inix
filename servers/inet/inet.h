/*
 * inet: the Internet server's internals.
 *
 *   main.c     the server loop: requests, notifications, timers
 *   if.c       interfaces: Ethernet, ARP and the loopback
 *   ip.c       IPv4, routing and ICMP
 *   socket.c   sockets, waiting requests, UDP and ping
 *   tcp.c      TCP
 *   dhcp.c     the DHCP client
 *
 * It is single threaded but for a ticker thread that wakes it every
 * TICK_MS.  Received frames are parsed where they lie; packets to send
 * are built in struct pkt, headers pushed in front of the payload.
 *
 * Above the IP layer every address is an IPv6 one (struct in6_addr),
 * IPv4 addresses mapped (::ffff:a.b.c.d), so sockets, TCP and UDP work
 * the same for either.  Addresses are in network byte order, ports and
 * sequence numbers in host order.
 */
#ifndef _INET_H_
#define _INET_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <netinet/in.h>
#include <inix/inet.h>
#include <inix/ipc.h>
#include <inix/server.h>

#define TICK_MS     10

/* ----------------------------------------------------------- addresses */

static inline bool addr_eq(const struct in6_addr *a, const struct in6_addr *b)
{
	return IN6_ARE_ADDR_EQUAL(a, b);
}

static inline bool addr_is4(const struct in6_addr *a)
{
	return IN6_IS_ADDR_V4MAPPED(a);
}

static inline bool addr_unspec(const struct in6_addr *a)
{
	return IN6_IS_ADDR_UNSPECIFIED(a);
}

/* The IPv4 address of a mapped one. */
static inline in_addr_t addr_4(const struct in6_addr *a)
{
	return a->s6_addr32[3];
}

static inline struct in6_addr addr_from4(in_addr_t a)
{
	struct in6_addr r = { 0 };
	r.s6_addr32[2] = htonl(0xffff);
	r.s6_addr32[3] = a;
	return r;
}

extern uint64_t now_ms;                 /* milliseconds since boot, at the latest message */
extern int endpoint;                    /* ours */
extern uint32_t caller_uid;             /* who sent the request being handled */
extern bool caller_root;                /* (and whether that is root of our domain) */

/* ------------------------------------------------------------- packets */

/*
 * A packet to send is built back to front: it starts empty at the end of
 * buf, and the payload and then each header are pushed in front.
 */
#define PKT_SIZE     2048
#define PKT_HEADROOM 128                /* what the headers in front may need */

struct pkt {
	struct pkt *next;
	uint8_t *data;                  /* where the outermost header starts */
	size_t len;
	uint8_t buf[PKT_SIZE];
};

struct pkt *pkt_alloc(void);            /* empty; NULL if out of memory */
void pkt_free(struct pkt *p);

/* Put n bytes in front (a header) and return them. */
static inline void *pkt_push(struct pkt *p, size_t n)
{
	p->data -= n;
	p->len += n;
	return p->data;
}

/* Wire formats (all fields big-endian). */
struct ether_hdr {
	uint8_t dst[6], src[6];
	uint16_t type;
} __attribute__((packed));

#define ETHERTYPE_IP   0x0800
#define ETHERTYPE_ARP  0x0806
#define ETHERTYPE_IPV6 0x86dd

#define ARP_REQUEST 1
#define ARP_REPLY   2

struct ip_hdr {
	uint8_t vhl;                    /* version 4, header length in words */
	uint8_t tos;
	uint16_t len, id, off;
	uint8_t ttl, proto;
	uint16_t sum;
	in_addr_t src, dst;
} __attribute__((packed));

#define IP_DF      0x4000               /* don't fragment */
#define IP_MF      0x2000               /* more fragments */
#define IP_OFFMASK 0x1fff

struct ip6_hdr {
	uint32_t vtcfl;                 /* version 6, traffic class, flow label */
	uint16_t plen;                  /* payload length */
	uint8_t next, hlim;             /* next header, hop limit */
	struct in6_addr src, dst;
} __attribute__((packed));

struct icmp_hdr {
	uint8_t type, code;
	uint16_t sum;
	uint16_t id, seq;               /* echo; for errors, unused */
} __attribute__((packed));

#define ICMP_ECHOREPLY 0
#define ICMP_UNREACH   3
#define  ICMP_UNREACH_NET  0
#define  ICMP_UNREACH_HOST 1
#define  ICMP_UNREACH_PROTO 2
#define  ICMP_UNREACH_PORT 3
#define  ICMP_UNREACH_NEEDFRAG 4        /* "don't fragment" but too big */
#define ICMP_ECHO      8
#define ICMP_TIMXCEED  11

#define ICMP6_DST_UNREACH          1
#define  ICMP6_DST_UNREACH_NOROUTE 0
#define  ICMP6_DST_UNREACH_ADMIN   1
#define  ICMP6_DST_UNREACH_ADDR    3
#define  ICMP6_DST_UNREACH_NOPORT  4
#define ICMP6_PACKET_TOO_BIG       2
#define ICMP6_TIME_EXCEEDED        3
#define ICMP6_PARAM_PROB           4
#define  ICMP6_PARAMPROB_NEXTHEADER 1
#define ICMP6_ECHO_REQUEST         128
#define ICMP6_ECHO_REPLY           129

struct udp_hdr {
	uint16_t sport, dport, len, sum;
} __attribute__((packed));

struct tcp_hdr {
	uint16_t sport, dport;
	uint32_t seq, ack;
	uint8_t off;                    /* header length in words, << 4 */
	uint8_t flags;
	uint16_t win, sum, urp;
} __attribute__((packed));

#define TH_FIN  0x01
#define TH_SYN  0x02
#define TH_RST  0x04
#define TH_PUSH 0x08
#define TH_ACK  0x10

/* ---------------------------------------------------------- interfaces */

#define MAX_IFS 8

/* An interface's index (as sin6_scope_id has it) is its place in netifs, from 1. */
struct netif {
	struct inet_if info;            /* name, flags, addresses, statistics */
	int driver;                     /* handle to the driver; -1 for the loopback */
	struct dhcp *dhcp;              /* the DHCP client's state, if it runs */
	/* IPv6 (ip6.c). */
	uint64_t addr6_expires[INET_IF_ADDRS6];  /* ms; 0: never */
	int rs_left;                    /* router solicitations still to send */
	uint64_t rs_next;               /* when the next is due */
};

extern struct netif netifs[MAX_IFS];
extern int nnetifs;

/* The loopback, and the interface 'only' (a handle: vn0) or else every net/... */
void if_attach_all(int endpoint, uint64_t first_bit, int only);
void if_poll(int i);                    /* notification for interface i: fetch frames */
void if_output(struct netif *ifp, const struct in6_addr *nexthop, struct pkt *p);  /* p: IP */
void if_drain_loopback(void);           /* deliver what was sent to ourselves */
bool if_loopback_pending(void);
void if_configure(struct netif *ifp, in_addr_t addr, in_addr_t mask);
void nd_tick(void);                     /* the neighbour cache: ask again, forget */
/* A neighbour's hardware address; a new entry only if 'create'. */
void nd_learn(struct netif *ifp, const struct in6_addr *addr, const uint8_t *mac, bool create);
void nd6_solicit(struct netif *ifp, const struct in6_addr *addr);      /* (ip6.c) */
void ether_output(struct netif *ifp, const uint8_t *dst, uint16_t type, struct pkt *p);

static inline uint32_t if_index(const struct netif *ifp)
{
	return ifp - netifs + 1;
}

/* The interface with an index; NULL for 0 or one that does not exist. */
static inline struct netif *if_byindex(uint32_t index)
{
	return index >= 1 && index <= (uint32_t)nnetifs ? &netifs[index - 1] : NULL;
}

/* ------------------------------------------------------------------ IP */

extern in_addr_t gateway;               /* default route; 0 for none */
extern in_addr_t nameservers[2];        /* from DHCP */

uint32_t cksum_add(uint32_t sum, const void *data, size_t len);
uint16_t cksum_fold(uint32_t sum);
/* The pseudo header of TCP, UDP and ICMPv6: IPv4's or IPv6's, as the addresses are. */
uint32_t cksum_pseudo(const struct in6_addr *src, const struct in6_addr *dst, uint8_t proto,
		      size_t len);

/* A packet that came in, as the protocols above IP see it. */
struct ip_rcv {
	struct netif *ifp;              /* where it came in */
	struct in6_addr src, dst;
	bool multicast;                 /* to a broadcast or multicast address */
	const uint8_t *packet;          /* the whole IP packet, to quote in an ICMP error */
	size_t len;
};

void ip_input(struct netif *ifp, uint8_t *data, size_t len);   /* IPv4 or IPv6 */
/*
 * Send p (the transport header and payload) from src to dst.  'via' forces
 * an interface (DHCP, broadcasts, link-local addresses); otherwise the
 * route decides.  Takes p.  Returns 0 or a negative errno.
 */
int ip_output(struct pkt *p, const struct in6_addr *src, const struct in6_addr *dst,
	      uint8_t proto, struct netif *via);
/* Our address to send to dst from (through via, if not NULL); false if unreachable. */
bool ip_source(const struct in6_addr *dst, struct netif *via, struct in6_addr *src);
/* The MTU towards dst; the least every link has if unreachable. */
size_t ip_mtu(const struct in6_addr *dst, struct netif *via);
bool ip_ours(const struct in6_addr *a);         /* an address of one of our interfaces */
bool ip_multicast(const struct in6_addr *a);    /* IPv4 broadcast, or IPv6 multicast */
bool ip4_broadcast(in_addr_t a);        /* limited or one of our subnets' broadcast */
/* The interface to answer r through: its own, if the sender is link-local. */
static inline struct netif *rcv_via(const struct ip_rcv *r)
{
	return IN6_IS_ADDR_LINKLOCAL(&r->src) ? r->ifp : NULL;
}

/* Tell the sender of r that its port is closed. */
void ip_port_unreachable(const struct ip_rcv *r);

/* IPv4 (ip.c). */
void ip4_input(struct netif *ifp, uint8_t *data, size_t len);
int ip4_output(struct pkt *p, in_addr_t src, in_addr_t dst, uint8_t proto, struct netif *via);
struct netif *ip4_route(in_addr_t dst, in_addr_t *nexthop);    /* NULL if unreachable */
in_addr_t ip4_source(in_addr_t dst, struct netif *via);         /* 0 if unreachable */
bool ip4_ours(in_addr_t a);
void icmp_error(const uint8_t *ip_packet, size_t len, uint8_t type, uint8_t code);

/* IPv6 (ip6.c). */
extern struct in6_addr router6;         /* default router (link-local); :: for none */
extern struct netif *router6_if;
extern uint64_t router6_expires;        /* ms; 0: never (set by hand) */
extern struct in6_addr nameservers6[2]; /* from router advertisements */

void ip6_start(struct netif *ifp);      /* a link-local address; ask for routers */
void ip6_link_up(struct netif *ifp, bool new_mac);
void ip6_tick(void);
/* Replace the addresses set by hand with those in want (INET_IFSET). */
void ip6_set_manual(struct netif *ifp, const struct inet_if6 *want);
void ip6_input(struct netif *ifp, uint8_t *data, size_t len);
int ip6_output(struct pkt *p, const struct in6_addr *src, const struct in6_addr *dst,
	       uint8_t proto, struct netif *via);
bool ip6_source(const struct in6_addr *dst, struct netif *via, struct in6_addr *src);
size_t ip6_mtu(const struct in6_addr *dst, struct netif *via);
bool ip6_ours(const struct in6_addr *a);
void icmp6_error(const struct ip_rcv *r, uint8_t type, uint8_t code, uint32_t param);

/* ------------------------------------------------------------- sockets */

struct waiter;
struct tcb;

struct dgram {                          /* a received datagram */
	struct dgram *next;
	struct inet_addr from;
	size_t len;
	uint8_t data[];
};

struct socket {
	int index;                      /* in the socket table */
	uint32_t gen;                   /* changes when the slot is reused */
	int type, proto;                /* SOCK_*, IPPROTO_* */
	bool closed;                    /* no handles left: TCP finishes on its own */
	uint32_t uid;
	uint32_t charged;               /* for it (<inix/server.h>, shares) */
	bool exempt;                    /* ... root, held to none */

	int family;                     /* AF_INET or AF_INET6 */
	bool v6only;                    /* AF_INET6 without IPv4 (IPV6_V6ONLY) */
	struct in6_addr laddr, faddr;   /* local (:: for any) and foreign address */
	uint32_t scope;                 /* the interface, for link-local ones; 0: any */
	uint16_t lport, fport;
	bool bound, connected;
	int error;                      /* pending error (SO_ERROR), negative */
	bool broadcast, nodelay;        /* options */
	uint8_t tos;                    /* IP_TOS, IPV6_TCLASS: kept, not sent */
	uint64_t rcvtimeo, sndtimeo;    /* ms; 0: forever */
	bool rd_shut, wr_shut;

	/* Datagram sockets: what came in. */
	struct dgram *dq, **dq_tail;
	size_t dq_bytes;

	/* Requests waiting to be answered, oldest first. */
	struct waiter *readers, *writers, *acceptors, *connector;
	struct watchers watch;          /* pollers */

	/* TCP. */
	struct tcb *tcb;
	struct socket *listener;        /* a connection not yet accepted: its listener */
	struct socket *accq, **accq_tail, *accq_next;  /* connections ready to accept */
	int backlog, pending;           /* listen: allowed and current connections not accepted */
};

#define MAX_SOCKETS 256
extern struct socket *sockets[MAX_SOCKETS];

struct socket *so_alloc(int type, int proto, int family);   /* NULL if the table is full */
void so_free(struct socket *so);
uint64_t so_badge(const struct socket *so);
uint16_t so_ephemeral_port(int proto);
/* Does a socket of so's family take packets to (or send them to) a? */
bool so_family_ok(const struct socket *so, const struct in6_addr *a);
/* The interface a socket must send through (link-local peers); NULL: the route's. */
struct netif *so_via(const struct socket *so);

/* Answer what can be answered: readers, writers, acceptors, the connector. */
void so_wakeup(struct socket *so);
void so_tick(void);
void so_prune(void);                    /* drop requests of callers that died */

/* Requests on a socket (badge) and to the service; see main.c. */
long so_request(struct socket *so, struct ipc_msg *req, const uint8_t *data,
		struct ipc_msg *reply, uint64_t token, bool *deferred);
long so_create(int type, int proto, int family, const struct cred *cr, int endpoint,
	       struct ipc_msg *reply);
bool so_share_full(uint32_t charged, bool exempt);
long so_list(uint64_t index, struct ipc_msg *reply, struct inet_sockinfo *si);
struct socket *so_of_badge(uint64_t badge);
void so_released(void);                 /* close sockets whose last handle went */

void udp_input(const struct ip_rcv *r, uint8_t *data, size_t len);
/* An echo reply (ICMP or ICMPv6) for the ping sockets. */
void icmp_echo_input(const struct ip_rcv *r, const uint8_t *data, size_t len);
/*
 * A destination said what we sent could not be delivered: err, or with
 * err 0, that the path's MTU is mtu.
 */
void so_icmp_error(uint8_t proto, const struct in6_addr *dst, uint16_t sport, uint16_t dport,
		   int err, size_t mtu);
int udp_output(const struct in6_addr *src, uint16_t sport, const struct in6_addr *dst,
	       uint16_t dport, const void *data, size_t len, struct netif *via);

/* ----------------------------------------------------------------- TCP */

void tcp_input(const struct ip_rcv *r, uint8_t *data, size_t len);
void tcp_tick(void);
void tcp_flush(void);                   /* send the acknowledgements due */
int tcp_connect(struct socket *so);
int tcp_listen(struct socket *so);
void tcp_usrclosed(struct socket *so);  /* shutdown(SHUT_WR) */
void tcp_detach(struct socket *so);     /* the last reference is gone */
/* Take or look at received data; returns bytes, 0 at end, or -errno / -EAGAIN. */
long tcp_read(struct socket *so, uint8_t *buf, size_t len, bool peek, bool waitall);
long tcp_write(struct socket *so, const uint8_t *data, size_t len, bool force);
size_t tcp_readable(const struct socket *so);
size_t tcp_unsent(const struct socket *so);
void tcp_info(const struct socket *so, struct inet_sockinfo *si);
int tcp_state(const struct socket *so);
unsigned tcp_poll(const struct socket *so);     /* POLL* events (see so_ready) */
void tcp_icmp_error(struct socket *so, int err);
void tcp_mtu(struct socket *so, size_t mtu);   /* the path takes no more (ICMP said) */
void tcp_free(struct socket *so);

/* ---------------------------------------------------------------- DHCP */

void dhcp_start(struct netif *ifp);
void dhcp_stop(struct netif *ifp);
void dhcp_link_up(struct netif *ifp);
void dhcp_input(struct netif *ifp, const uint8_t *data, size_t len);
void dhcp_tick(void);
uint64_t dhcp_lease_left(const struct netif *ifp);

#endif
