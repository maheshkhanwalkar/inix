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
 * Addresses are kept in network byte order (in_addr_t), ports and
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

#define TICK_MS     10

extern uint64_t now_ms;                 /* milliseconds since boot, at the latest message */
extern int endpoint;                    /* ours */
extern uint32_t caller_uid;             /* who sent the request being handled */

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

#define ETHERTYPE_IP  0x0800
#define ETHERTYPE_ARP 0x0806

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
#define ICMP_ECHO      8
#define ICMP_TIMXCEED  11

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

struct netif {
	struct inet_if info;            /* name, flags, address, statistics */
	int driver;                     /* handle to the driver; -1 for the loopback */
	struct dhcp *dhcp;              /* the DHCP client's state, if it runs */
};

extern struct netif netifs[MAX_IFS];
extern int nnetifs;

void if_attach_all(int endpoint, uint64_t first_bit);   /* find net/... and the loopback */
void if_poll(int i);                    /* notification for interface i: fetch frames */
void if_output(struct netif *ifp, in_addr_t nexthop, struct pkt *p);  /* p: IP packet */
void if_drain_loopback(void);           /* deliver what was sent to ourselves */
bool if_loopback_pending(void);
void if_configure(struct netif *ifp, in_addr_t addr, in_addr_t mask);
void arp_tick(void);

/* ------------------------------------------------------------------ IP */

extern in_addr_t gateway;               /* default route; 0 for none */
extern in_addr_t nameservers[2];        /* from DHCP */

uint32_t cksum_add(uint32_t sum, const void *data, size_t len);
uint16_t cksum_fold(uint32_t sum);
uint32_t cksum_pseudo(in_addr_t src, in_addr_t dst, uint8_t proto, size_t len);

void ip_input(struct netif *ifp, uint8_t *data, size_t len);
/*
 * Send p (the transport header and payload) from src to dst.  'via' forces
 * an interface (DHCP, broadcasts); otherwise the route decides.  Takes p.
 * Returns 0 or a negative errno.
 */
int ip_output(struct pkt *p, in_addr_t src, in_addr_t dst, uint8_t proto, struct netif *via);
/* The interface (and next hop) for dst; NULL if unreachable. */
struct netif *ip_route(in_addr_t dst, in_addr_t *nexthop);
/* Our address to send to dst from (0 if unreachable). */
in_addr_t ip_source(in_addr_t dst);
bool ip_ours(in_addr_t a);              /* an address of one of our interfaces */
bool ip_broadcast(in_addr_t a);         /* limited or one of our subnets' broadcast */
void icmp_error(const uint8_t *ip_packet, size_t len, uint8_t type, uint8_t code);

/* ------------------------------------------------------------- sockets */

struct waiter;
struct tcb;

struct dgram {                          /* a received datagram */
	struct dgram *next;
	uint64_t from;                  /* address word (see <inix/inet.h>) */
	size_t len;
	uint8_t data[];
};

struct socket {
	int index;                      /* in the socket table */
	uint32_t gen;                   /* changes when the slot is reused */
	int type, proto;                /* SOCK_*, IPPROTO_* */
	int refs;                       /* open file references (FILE_DUP, FILE_CLOSE) */
	bool closed;                    /* no references left: TCP finishes on its own */
#define MAX_HOLDERS 4
	int32_t holders[MAX_HOLDERS];   /* processes that used it (see main.c) */
	uint32_t uid;

	in_addr_t laddr, faddr;         /* local and foreign address */
	uint16_t lport, fport;
	bool bound, connected;
	int error;                      /* pending error (SO_ERROR), negative */
	bool broadcast, nodelay;        /* options */
	uint64_t rcvtimeo, sndtimeo;    /* ms; 0: forever */
	bool rd_shut, wr_shut;

	/* Datagram sockets: what came in. */
	struct dgram *dq, **dq_tail;
	size_t dq_bytes;

	/* Requests waiting to be answered, oldest first. */
	struct waiter *readers, *writers, *acceptors, *connector;

	/* TCP. */
	struct tcb *tcb;
	struct socket *listener;        /* a connection not yet accepted: its listener */
	struct socket *accq, **accq_tail, *accq_next;  /* connections ready to accept */
	int backlog, pending;           /* listen: allowed and current connections not accepted */
};

#define MAX_SOCKETS 256
extern struct socket *sockets[MAX_SOCKETS];

struct socket *so_alloc(int type, int proto);   /* NULL if the table is full */
void so_free(struct socket *so);
uint64_t so_badge(const struct socket *so);
uint64_t so_addrword(in_addr_t addr, uint16_t port);
uint16_t so_ephemeral_port(int proto);

/* Answer what can be answered: readers, writers, acceptors, the connector. */
void so_wakeup(struct socket *so);
void so_tick(void);
void so_prune(void);                    /* drop requests of callers that died */

/* Requests on a socket (badge) and to the service; see main.c. */
long so_request(struct socket *so, const struct ipc_msg *req, const uint8_t *data,
		struct ipc_msg *reply, uint64_t token, bool *deferred);
long so_create(int type, int proto, uint32_t uid, int32_t pid, int endpoint, struct ipc_msg *reply);
long so_list(uint64_t index, struct ipc_msg *reply, struct inet_sockinfo *si);
void so_note_holder(struct socket *so, int32_t pid);
void so_collect(void);                  /* close sockets whose holders all died */

void udp_input(struct netif *ifp, const struct ip_hdr *ip, uint8_t *data, size_t len);
void icmp_echo_input(const struct ip_hdr *ip, const uint8_t *data, size_t len);
void so_icmp_error(uint8_t proto, in_addr_t dst, uint16_t sport, uint16_t dport, int err);
int udp_output(in_addr_t src, uint16_t sport, in_addr_t dst, uint16_t dport,
	       const void *data, size_t len, struct netif *via);

/* ----------------------------------------------------------------- TCP */

void tcp_input(const struct ip_hdr *ip, uint8_t *data, size_t len);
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
int tcp_state(const struct socket *so);
void tcp_icmp_error(struct socket *so, int err);
void tcp_free(struct socket *so);

/* ---------------------------------------------------------------- DHCP */

void dhcp_start(struct netif *ifp);
void dhcp_stop(struct netif *ifp);
void dhcp_input(struct netif *ifp, const uint8_t *data, size_t len);
void dhcp_tick(void);
uint64_t dhcp_lease_left(const struct netif *ifp);

#endif
