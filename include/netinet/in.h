/* Internet addresses: IPv4 and IPv6. */
#ifndef _NETINET_IN_H_
#define _NETINET_IN_H_

#include <stdint.h>
#include <sys/socket.h>

/* Byte order: the network's is big-endian. */
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
static inline uint16_t htons(uint16_t x) { return __builtin_bswap16(x); }
static inline uint32_t htonl(uint32_t x) { return __builtin_bswap32(x); }
#else
static inline uint16_t htons(uint16_t x) { return x; }
static inline uint32_t htonl(uint32_t x) { return x; }
#endif
static inline uint16_t ntohs(uint16_t x) { return htons(x); }
static inline uint32_t ntohl(uint32_t x) { return htonl(x); }

typedef uint32_t in_addr_t;     /* in network byte order */
typedef uint16_t in_port_t;

struct in_addr {
	in_addr_t s_addr;
};

struct sockaddr_in {
	sa_family_t sin_family;     /* AF_INET */
	in_port_t sin_port;         /* network byte order */
	struct in_addr sin_addr;
	uint8_t sin_zero[8];
};

#define IPPROTO_IP      0
#define IPPROTO_ICMP    1       /* SOCK_DGRAM: ping sockets (echo requests and replies) */
#define IPPROTO_TCP     6
#define IPPROTO_UDP     17
#define IPPROTO_IPV6    41      /* (the level of IPv6 socket options) */
#define IPPROTO_ICMPV6  58      /* SOCK_DGRAM: IPv6 ping sockets */

#define INADDR_ANY       ((in_addr_t)0x00000000)
#define INADDR_BROADCAST ((in_addr_t)0xffffffff)
#define INADDR_NONE      ((in_addr_t)0xffffffff)
#define INADDR_LOOPBACK  ((in_addr_t)0x7f000001)   /* (host byte order, as in BSD) */

#define INET_ADDRSTRLEN 16

/* IPv6. */
struct in6_addr {
	union {
		uint8_t __u6_addr8[16];
		uint16_t __u6_addr16[8];
		uint32_t __u6_addr32[4];
	} __u6_addr;
};
#define s6_addr   __u6_addr.__u6_addr8
#define s6_addr16 __u6_addr.__u6_addr16
#define s6_addr32 __u6_addr.__u6_addr32

struct sockaddr_in6 {
	sa_family_t sin6_family;    /* AF_INET6 */
	in_port_t sin6_port;        /* network byte order */
	uint32_t sin6_flowinfo;     /* (not used) */
	struct in6_addr sin6_addr;
	uint32_t sin6_scope_id;     /* the interface, for link-local addresses (if_nametoindex) */
};

#define IN6ADDR_ANY_INIT      {{{ 0 }}}
#define IN6ADDR_LOOPBACK_INIT {{{ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 }}}
extern const struct in6_addr in6addr_any, in6addr_loopback;

#define INET6_ADDRSTRLEN 46

/* Options at level IPPROTO_IPV6. */
#define IPV6_V6ONLY     26      /* an AF_INET6 socket that does not do IPv4 too */

#define IN6_IS_ADDR_UNSPECIFIED(a) \
	((a)->s6_addr32[0] == 0 && (a)->s6_addr32[1] == 0 && (a)->s6_addr32[2] == 0 && \
	 (a)->s6_addr32[3] == 0)
#define IN6_IS_ADDR_LOOPBACK(a) \
	((a)->s6_addr32[0] == 0 && (a)->s6_addr32[1] == 0 && (a)->s6_addr32[2] == 0 && \
	 (a)->s6_addr32[3] == htonl(1))
#define IN6_IS_ADDR_MULTICAST(a)   ((a)->s6_addr[0] == 0xff)
#define IN6_IS_ADDR_LINKLOCAL(a)   ((a)->s6_addr[0] == 0xfe && ((a)->s6_addr[1] & 0xc0) == 0x80)
#define IN6_IS_ADDR_SITELOCAL(a)   ((a)->s6_addr[0] == 0xfe && ((a)->s6_addr[1] & 0xc0) == 0xc0)
#define IN6_IS_ADDR_MC_LINKLOCAL(a) (IN6_IS_ADDR_MULTICAST(a) && ((a)->s6_addr[1] & 0xf) == 2)
/* An IPv4 address as IPv6 sockets see it: ::ffff:a.b.c.d. */
#define IN6_IS_ADDR_V4MAPPED(a) \
	((a)->s6_addr32[0] == 0 && (a)->s6_addr32[1] == 0 && (a)->s6_addr32[2] == htonl(0xffff))
#define IN6_ARE_ADDR_EQUAL(a, b) \
	((a)->s6_addr32[0] == (b)->s6_addr32[0] && (a)->s6_addr32[1] == (b)->s6_addr32[1] && \
	 (a)->s6_addr32[2] == (b)->s6_addr32[2] && (a)->s6_addr32[3] == (b)->s6_addr32[3])

#endif
