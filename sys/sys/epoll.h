/*
 * epoll: poll(2) for a set of files kept between waits.
 *
 * Where poll asks every file's server on every call, an epoll instance
 * leaves each file's server watching it, so a wait costs only as much as
 * the files that are, or just became, ready.  Level-triggered by default;
 * EPOLLET reports a file only when something new happens to it, and
 * EPOLLONESHOT once, until EPOLL_CTL_MOD turns it on again.
 */
#ifndef _SYS_EPOLL_H_
#define _SYS_EPOLL_H_

#include <stdint.h>

#define EPOLLIN      0x001
#define EPOLLPRI     0x002
#define EPOLLOUT     0x004
#define EPOLLERR     0x008
#define EPOLLHUP     0x010
#define EPOLLRDNORM  0x040
#define EPOLLWRNORM  0x100
#define EPOLLONESHOT (1u << 30)
#define EPOLLET      (1u << 31)

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3

#define EPOLL_CLOEXEC 0x80000

typedef union epoll_data {
	void *ptr;
	int fd;
	uint32_t u32;
	uint64_t u64;
} epoll_data_t;

struct epoll_event {
	uint32_t events;
	epoll_data_t data;
} __attribute__((packed));

int epoll_create(int size);
int epoll_create1(int flags);
int epoll_ctl(int epfd, int op, int fd, struct epoll_event *event);
/* timeout: in milliseconds, -1 for none.  Returns how many events it gave. */
int epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout);

#endif
