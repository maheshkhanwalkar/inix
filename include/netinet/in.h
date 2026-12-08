/* Internet addresses (IPv4). */
#ifndef _NETINET_IN_H_
#define _NETINET_IN_H_

#include <stdint.h>
#include <sys/socket.h>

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

#define INADDR_ANY       ((in_addr_t)0x00000000)
#define INADDR_BROADCAST ((in_addr_t)0xffffffff)
#define INADDR_NONE      ((in_addr_t)0xffffffff)
#define INADDR_LOOPBACK  ((in_addr_t)0x7f000001)   /* (host byte order, as in BSD) */

#define INET_ADDRSTRLEN 16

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

#endif
