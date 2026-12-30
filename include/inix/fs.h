/*
 * libfs: the common part of file system servers.
 *
 * A file system implements struct fs_ops on its own node type; libfs
 * runs the server loop, keeps the table of open files (each open file is
 * a badged handle to our endpoint) and speaks the VFS and file protocols
 * (<inix/proto.h>).  Paths given to the operations are relative to the
 * file system root, without leading slashes; "" is the root itself.
 *
 * libfs checks permissions (owner, group and other bits, and the sticky
 * bit of directories) against the stat of each node before calling the
 * operations, so file systems only report and store owners and modes.
 * New nodes belong to the caller and to the group of their directory,
 * as on BSD.
 *
 * A symbolic link is a node of type S_IFLNK: read gives its target.
 * libfs finds the links on each path and leaves following them to the
 * VFS, so operations are only given paths without links on the way.
 *
 * Optional operations may be NULL, which makes them fail with EROFS
 * (modifications), EPERM (chmod, chown, utimes) or ENOSYS.
 *
 * Threads.  A file system that sets 'concurrent' is served by several
 * threads: requests that only look (lookup, put, stat, read, readdir)
 * then run at the same time as each other, though never beside one that
 * modifies, which runs alone, as does every other operation.  Those five
 * must then keep whatever they change (a table of nodes in use and their
 * counts, say) under locks of their own; the block cache has its own.
 * Without 'concurrent', requests are served one at a time.
 *
 * Devices.  A driver may serve its devices as a small file system of
 * its own (graphics drivers' /dev/dri), with the three device
 * operations: open gives each open of a node (not a directory) state of
 * its own, after libfs has checked the permissions; request is given
 * every request on the open file first (with a handle, if one came),
 * and answers those it knows: FILE_IOCTL, FILE_MAP, FILE_POLL, its own
 * FILE_READ; it returns FS_UNHANDLED for the rest, which libfs answers as
 * for any file.  It may answer later (SERVER_DEFER, <inix/server.h>).
 * release is called when the last handle to the open file goes.  A
 * driver's own threads (one waiting for the device's interrupts, say)
 * call fs_notify to have notify called, with the requests, as one: so
 * the device's state is changed alone, as by a request.  A request may
 * make another open file, for the caller (fs_device_file: a DRM
 * buffer's dma-buf), and know one of its files when a request hands
 * it back (fs_device_state).
 */
#ifndef _INIX_FS_H_
#define _INIX_FS_H_

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>

struct fs_node;                         /* defined by each file system */
struct cred;
struct ipc_msg;

/* Building FILE_READDIR replies. */
struct fs_dirbuf {
	char *buf;
	size_t len, max;
};

/* Add an entry; false if it does not fit (stop and resume at this cookie). */
bool fs_dirbuf_add(struct fs_dirbuf *b, uint64_t ino, unsigned type,
		   const char *name, size_t namelen);

struct fs_ops {
	/* Find a node.  Returns 0 or -errno; the node stays valid until put. */
	int (*lookup)(const char *path, struct fs_node **node);
	void (*put)(struct fs_node *node);     /* optional: release a lookup */

	int (*stat)(struct fs_node *node, struct stat *st);
	ssize_t (*read)(struct fs_node *node, off_t off, void *buf, size_t len);
	/* Fill b with entries from *cookie on, and advance *cookie. */
	int (*readdir)(struct fs_node *node, uint64_t *cookie, struct fs_dirbuf *b);

	/* Optional: modification. */
	ssize_t (*write)(struct fs_node *node, off_t off, const void *buf, size_t len);
	int (*truncate)(struct fs_node *node, off_t len);
	int (*create)(const char *path, mode_t mode, uid_t uid, gid_t gid, struct fs_node **node);
	int (*mkdir)(const char *path, mode_t mode, uid_t uid, gid_t gid);
	int (*unlink)(const char *path);
	int (*rmdir)(const char *path);
	int (*rename)(const char *from, const char *to);
	int (*symlink)(const char *path, const char *target, uid_t uid, gid_t gid);
	int (*link)(const char *from, const char *to);         /* never a directory */
	int (*chmod)(struct fs_node *node, mode_t mode);       /* mode & 07777 */
	int (*chown)(struct fs_node *node, uid_t uid, gid_t gid);
	/* The access and modification times (seconds; libfs fills in "now" and "unchanged"). */
	int (*utimes)(struct fs_node *node, time_t atime, time_t mtime);
	/*
	 * Write back what is modified: a commit, after which the disk holds
	 * the file system as the requests answered so far left it.  libfs
	 * calls it between requests, never during one: within COMMIT_SECONDS
	 * of a change, when sync_due says so, on fsync and sync (followed by
	 * bsync), and before unmounting.  Until then a change is in memory
	 * only, as on other systems.
	 */
	int (*sync)(void);
	/*
	 * Optional, with 'concurrent': the part of a commit that changes
	 * what the looking requests see (tables in memory, blocks in the
	 * cache), called first, alone.  Then the commit libfs makes on its
	 * own, a few seconds after a change, calls sync beside looking
	 * requests (never beside a modifying one), so that its writes to the
	 * disk, and their waits for it, do not hold reads up.  sync must
	 * then change nothing they look at.
	 */
	int (*sync_prepare)(void);
	/* Optional: is a commit due now, after a modifying request? (a journal filling up) */
	bool (*sync_due)(void);
	/*
	 * Optional: sizes and counts (libfs sets ST_RDONLY without write,
	 * and the rest is 0 without statfs).
	 */
	int (*statfs)(struct statvfs *st);
	/* Optional: called on unmount (with no files open), before the final sync. */
	int (*unmount)(void);
	/*
	 * Optional: a file system mounted read-only (its writing operations
	 * NULL) made writable in place, with files open (mount -u): it claims
	 * its device, and fills in its writing operations, sync included.
	 * Alone.  Without it, remounting is EROFS.
	 */
	int (*remount)(void);

	/* Optional: devices (above). */
	int (*open)(struct fs_node *node, int flags, const struct cred *cr, void **file);
	long (*request)(void *file, struct ipc_msg *req, void *buf, struct ipc_msg *reply);
	void (*release)(void *file);
	void (*notify)(void);           /* fs_notify was called */

	bool concurrent;                /* looking requests may run together (above) */
};

/*
 * Who asked for the path operation being done (the lookups for it
 * included), as the VFS says: for a file system whose contents depend on
 * the asker, as /proc's on the process domain.  NULL at other times.
 */
const struct cred *fs_caller(void);

/* A device's request operation leaves the request to libfs (above). */
#define FS_UNHANDLED (LONG_MIN + 1)

#define COMMIT_SECONDS 5               /* the longest a change waits for its commit */

/*
 * In a device's request: a new open file of node (flags: O_ACCMODE),
 * whose state is 'state', released by release when it is closed: a
 * handle to it, for the reply to move to the caller (IPC_TAG_HANDLE),
 * or -errno (and the state is still the caller's).
 */
int fs_device_file(struct fs_node *node, int flags, void *state);

/* The state of the open device file of ours that handle h reaches (one a request carried), or NULL. */
void *fs_device_state(int h);

/* Have notify called (above), from any thread; before fs_serve has started, nothing. */
void fs_notify(void);

/*
 * Something changed outside a request that changes things (a reader
 * found damage, say, and noted it): have it committed (ops->sync) as
 * after one.  From any thread.
 */
void fs_changed(void);

/* Announce ourselves to our parent and serve forever. */
void fs_serve(const struct fs_ops *ops) __attribute__((noreturn));

#endif
