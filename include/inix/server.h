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

/*
 * A service kept in *cache (0 at first), for libraries that call it
 * again and again: ns_service looks the name up the first time (waiting
 * for it if 'wait').  A call to it failing with EPIPE means its server
 * died; init starts the system's servers again (init(8)).  Then
 * ns_service_lost(cache, h, name) forgets h and waits, up to five
 * seconds, for the name to come back: true if it did, and the call, if
 * it is safe to make twice, may be made again.
 */
int ns_service(int *cache, const char *name, bool wait);
bool ns_service_lost(int *cache, int h, const char *name);

/* Make a descriptor for an open file handle (e.g. one from a server). */
int handle_open(int handle, int flags);
/* The handle a descriptor is (a served file's, a memfd's object), -EBADF if none. */
int fd_handle(int fd);

/*
 * Claim a block device to write a file system on (BLK_CLAIM): returns
 * a handle to it that is ours alone to write, or -EBUSY if it, or a
 * device overlapping it, is claimed (mounted, or being made or
 * repaired).  blk_claim_fd makes the descriptor of an open device that
 * claim, in place.
 */
int blk_claim(int handle);
int blk_claim_fd(int fd);

/*
 * Have the disk open as fd read its partition table again (BLK_RESCAN),
 * as after changing it: 0, -EBUSY while anything on it is claimed, or
 * -ENOTTY if fd is not a whole disk's.
 */
int blk_rescan_fd(int fd);

/*
 * The file system on a block device ("blk/sd0p1", or "/srv/blk/sd0p1"),
 * from its superblock: its type, as mount and fsck name it (ext2fs,
 * msdosfs), its label and its id (UUID: ext2's 8-4-4-4-12, FAT's
 * XXXX-XXXX), and whether errors are noted on it (left by a check, or
 * found by its server: it is to be mounted read-only until checked).
 * 0, -ENOENT if the device is not there, or -EINVAL if no file system
 * is recognised on it.
 */
struct blk_fs {
	char type[16];
	char label[64];
	char uuid[40];
	bool errors;
};
int blk_probe(const char *dev, struct blk_fs *fs);

/*
 * The block device ("blk/...") a name for one gives: "blk/sd0p1" or
 * "/srv/blk/sd0p1" itself, LABEL=label or UUID=id (any case), by
 * probing each device.  0, or -ENOENT.  (A disk's names, blk/boot and
 * blk/sd0 say, are the same device: the first that matches does.)
 */
int blk_find(const char *spec, char *dev, size_t len);

/*
 * Start a server: spawn it and wait until it announces its endpoint
 * with server_announce().  Returns the process handle and stores a
 * handle to the server's endpoint in *ep; fails with -ECHILD if the
 * server dies first.  If it takes longer than 10 seconds, it says so on
 * standard error (every 10 seconds) while it waits.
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

/*
 * Objects: a server's table of things its clients hold handles to
 * (pipes, sockets, terminals), slot by slot.  A thing may have more
 * than one end (a pipe's read and write ends: 'ends'), each its own
 * handles.  A handle's badge is 2 + slot * ends + end, with the slot's
 * generation in the upper half: the generation changes as the slot is
 * reused, so a handle to a thing that is gone never reaches the next
 * one there.
 *
 * The badges are watched (<sys/ipc.h>): an end is open while anyone
 * holds a handle to it, wherever, and when the last is closed, or its
 * holder dies, the server is told (IPC_NOTIFY_RELEASED), and
 * objs_released hands it each end that went.  Clients have nothing to
 * say about it, so none can close a thing for others, nor keep one open
 * by dying.
 */
struct obj_slot {
	uint32_t gen;
	bool used;
};
struct objs {
	int endpoint;                   /* the server's own */
	unsigned nslots, ends;
	struct obj_slot *slots;
};

int objs_init(struct objs *t, int endpoint, unsigned nslots, unsigned ends);
/* A free slot, now in use (a new generation), or -ENFILE. */
int objs_alloc(struct objs *t);
void objs_free(struct objs *t, int slot);
static inline bool objs_used(const struct objs *t, int slot) { return t->slots[slot].used; }
/* A new handle to an end of the thing in slot (watched), or -errno. */
int objs_handle(struct objs *t, int slot, unsigned end);
/* The slot a badge reaches (its end in *end), or -1: not a thing that is there. */
int objs_find(const struct objs *t, uint64_t badge, unsigned *end);
/* After IPC_NOTIFY_RELEASED: fn(slot, end) for each end of a thing there that went. */
void objs_released(struct objs *t, void (*fn)(int slot, unsigned end));

/*
 * Answer a request put aside (SERVER_DEFER): result in w[0], and data.
 * Returns 0 once the caller has it, or the error of ipc_reply.  The
 * answer to the request server_run is handing to fn may be held, and
 * sent when fn returns, which is faster (see server.c): it counts as
 * given, since that caller cannot stop waiting before then.
 */
long server_reply(uint64_t token, long result, const void *data, size_t len);
/* Is the caller of a request put aside still waiting for the answer? */
bool server_waiting(uint64_t token);
/* Put w at the end of the list *q, linked by 'next' (a queue of requests). */
#define SERVER_ENQUEUE(q, w) do {                                      \
	__typeof__(w) *_qp = (q);                                       \
	(w)->next = NULL;                                               \
	while (*_qp)                                                    \
		_qp = &(*_qp)->next;                                    \
	*_qp = (w);                                                     \
} while (0)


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
/* Make the file system mounted read-only at 'path' writable, in place (mount -u). */
int vfs_remount(const char *path);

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
