/*
 * Sockets.  The Internet server (inet) implements them; to programs a
 * socket is a file descriptor, so read, write and close work on it too.
 * The Internet families exist: AF_INET (IPv4) and AF_INET6 (IPv6, and
 * IPv4 too unless IPV6_V6ONLY is set).
 */
#ifndef _SYS_SOCKET_H_
#define _SYS_SOCKET_H_

#include <stdint.h>
#include <sys/types.h>

typedef uint32_t socklen_t;
typedef uint16_t sa_family_t;

struct sockaddr {
	sa_family_t sa_family;
	char sa_data[14];
};

/* Room for any address. */
struct sockaddr_storage {
	sa_family_t ss_family;
	char __ss_pad[118];
	uint64_t __ss_align;
};

#define AF_UNSPEC       0
#define AF_INET         2
#define AF_INET6        10      /* (Linux's number) */
#define PF_UNSPEC       AF_UNSPEC
#define PF_INET         AF_INET
#define PF_INET6        AF_INET6

#define SOCK_STREAM     1
#define SOCK_DGRAM      2

/* Options (setsockopt). */
#define SOL_SOCKET      1
#define SO_REUSEADDR    2       /* (always allowed; accepted for portability) */
#define SO_TYPE         3
#define SO_ERROR        4       /* get and clear the pending error */
#define SO_BROADCAST    6       /* may send to broadcast addresses */
#define SO_SNDBUF       7
#define SO_RCVBUF       8
#define SO_KEEPALIVE    9
#define SO_RCVTIMEO     20      /* struct timeval: give up waiting to receive */
#define SO_SNDTIMEO     21      /* ... and to send */

/* Flags for send and receive. */
#define MSG_PEEK        0x2     /* receive without taking */
#define MSG_DONTWAIT    0x40    /* fail with EAGAIN rather than wait */
#define MSG_WAITALL     0x100   /* wait for the whole length */
#define MSG_NOSIGNAL    0x4000  /* no SIGPIPE when the other side is gone */

#define SHUT_RD         0
#define SHUT_WR         1
#define SHUT_RDWR       2

#define SOMAXCONN       64

#ifndef _KERNEL
int socket(int domain, int type, int protocol);
int bind(int fd, const struct sockaddr *addr, socklen_t len);
int connect(int fd, const struct sockaddr *addr, socklen_t len);
int listen(int fd, int backlog);
int accept(int fd, struct sockaddr *addr, socklen_t *len);
ssize_t send(int fd, const void *buf, size_t n, int flags);
ssize_t recv(int fd, void *buf, size_t n, int flags);
ssize_t sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to,
	       socklen_t tolen);
ssize_t recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from,
		 socklen_t *fromlen);
int shutdown(int fd, int how);
int getsockname(int fd, struct sockaddr *addr, socklen_t *len);
int getpeername(int fd, struct sockaddr *addr, socklen_t *len);
int setsockopt(int fd, int level, int name, const void *val, socklen_t len);
int getsockopt(int fd, int level, int name, void *val, socklen_t *len);
#endif

#endif
