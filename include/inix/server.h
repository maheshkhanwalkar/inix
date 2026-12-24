/* Helpers for servers and their clients (Inix specific). */
#ifndef _INIX_SERVER_H_
#define _INIX_SERVER_H_

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <inix/ipc.h>
#include <inix/spawn.h>

/*
 * The name service: the services in /srv, as our namespace has them.
 * ns_lookup returns a handle to the named service (waiting for it to
 * appear if 'wait'), or a negative errno.
 */
int ns_lookup(const char *name, bool wait);
int ns_register(const char *name, int handle);
/* Copy the i-th registered name into buf; -ENOENT past the end. */
int ns_list(int i, char *buf, size_t len);

/* Make a descriptor for an open file handle (e.g. one from a server). */
int handle_open(int handle, int flags);
/* The handle a descriptor is (a served file's, a memfd's object), -EBADF if none. */
int fd_handle(int fd);

/*
 * Start a server: spawn it and wait until it announces its endpoint
 * with server_announce().  Returns the process handle and stores a
 * handle to the server's endpoint in *ep; fails with -ECHILD if the
 * server dies first.
 */
int spawn_server(const void *image, size_t len, char *const argv[],
		 const struct spawn_opts *opts, int *ep);

/*
 * The server loop: receive each message on ep, with up to max bytes of
 * bulk data into buf, and hand it to fn, which fills in the reply (all
 * zero to start with) and returns the result for its w[0]:
 *
 *	static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
 *	{
 *		switch (IPC_LABEL(req->tag)) { ... }
 *	}
 *	...
 *	server_run(ep, buf, sizeof(buf), request);
 *
 * Notifications come the same way, with token 0 and label
 * IPC_LABEL_NOTIFY; nothing is sent back for them.
 *
 * - A handle sent with the request is closed afterwards, unless fn
 *   keeps it with server_take_handle().
 * - A handle sent with the reply (IPC_TAG_HANDLE, w[3]) moves to the
 *   caller: the kernel closes ours, whether the reply arrives or not.
 *   So does one in any ipc_reply.
 * - fn returns SERVER_DEFER to answer later, itself, with
 *   ipc_reply(req->token, ...).  A request put aside must have done
 *   nothing yet, and do it only when answered: its caller may give up
 *   meanwhile (a signal; it may then send it again), which ipc_cred
 *   and a failing reply tell.  Then drop it, and keep what it would
 *   have taken.  (Until fn returns, the kernel holds the caller's
 *   signals back, so that work begun is never done twice.)
 */
#define SERVER_DEFER LONG_MIN

typedef long server_fn(struct ipc_msg *req, void *buf, struct ipc_msg *reply);
void server_run(int ep, void *buf, size_t max, server_fn *fn) __attribute__((noreturn));

/*
 * The same with a timer: before each wait, tick(now) does what is due
 * and returns when it wants to be called next (sys_clock() time; 0: not
 * until a message comes).  It is called after every message too.
 */
typedef uint64_t server_tick_fn(uint64_t now);
void server_run_timer(int ep, void *buf, size_t max, server_fn *fn, server_tick_fn *tick)
	__attribute__((noreturn));
/* Keep the handle sent with req: returns it, or -EBADF if none came. */
int server_take_handle(struct ipc_msg *req);

/*
 * Readiness (FILE_POLL, for epoll).  A server keeps a struct watchers
 * for each thing a reader or writer can wait for, and:
 *
 * - answers FILE_POLL with server_poll(), giving the EPOLL* events that
 *   are ready now (EPOLLIN: a read would not wait, EPOLLOUT: a write);
 * - calls server_wake() whenever they may have changed: wherever it
 *   answers requests that waited, and when data or a peer arrives or
 *   goes.  Waking too often costs a little; too seldom hangs a poller;
 * - calls server_unwatch() when the thing goes away.
 */
struct watch;
struct watchers {
	struct watch *first;
};

long server_poll(struct watchers *ws, struct ipc_msg *req, unsigned ready);
void server_wake(struct watchers *ws, unsigned ready);
void server_unwatch(struct watchers *ws);


/* The same, for a server in an executable file. */
int spawnv_server(const char *path, char *const argv[], const struct spawn_opts *opts, int *ep);

/* Tell our parent we are ready to serve 'ep' (an endpoint we own). */
int server_announce(int ep);

/*
 * Mount the file system served by 'fs' at 'path' (see the VFS); 'what'
 * describes it for listings, e.g. "msdosfs blk/sd0p1".
 */
int vfs_mount(const char *path, int fs, const char *what);
/*
 * Show the file open on descriptor fd at 'path' (a terminal at
 * /dev/tty): opening the path gives a copy of it while it is open
 * somewhere.  Not a memfd or an epoll instance: a served file.
 */
int vfs_mount_file(const char *path, int fd, const char *what);
/* Show directory 'dir' again at 'path' (a bind mount). */
int vfs_bind(const char *path, const char *dir);
/*
 * Make 'path' a union of what it shows now and directory 'dir', put in
 * front of it (VFS_BIND_BEFORE: searched first, and where new names are
 * made) or behind (VFS_BIND_AFTER), as Plan 9's bind -b and -a.
 */
int vfs_union(const char *path, const char *dir, unsigned where);
/* Get the i-th mount: its path and description.  ENOENT past the end. */
int vfs_getmount(int i, char *path, size_t pathlen, char *what, size_t whatlen);
/* The same, of process pid's namespace (/proc/N/ns): its user's or root's. */
int vfs_getmount_of(int pid, int i, char *path, size_t pathlen, char *what, size_t whatlen);
int vfs_unmount(const char *path);

/*
 * Shares: a server with a table of n things (pipes, sockets, terminals)
 * lets each user have SHARE(n) of them at most (ENFILE past it), so that
 * no one can take them all; the machine's root may have every one.
 * They are counted by whom their makers are charged to (cred.charged,
 * <sys/ucred.h>): a jail's processes all together, with its maker's.
 */
#define SHARE(n) ((n) / 4)

/*
 * Namespaces (share/doc/namespaces.md).  Ours is inherited, and changes
 * to it (vfs_mount, vfs_bind, vfs_unmount: root's alone in the system's,
 * ours in any other) are seen by everyone in it.  ns_fork makes a new
 * one layered on ours (it sees ours, and its own changes shadow it);
 * ns_new one with only the paths given (a NULL-terminated list), each
 * where it is in ours ("/srv/pipe" keeps that service).  Both return a
 * handle, for ns_set (make it ours) or spawn_opts.ns, or -1 with errno;
 * so does ns_dup, a copy of ours.  ns_set closes our old handle.
 */
int ns_fork(void);
int ns_new(const char *const paths[]);
int ns_dup(void);
int ns_set(int handle);

#endif
