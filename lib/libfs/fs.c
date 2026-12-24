/*
 * libfs: the server loop shared by file systems (see <inix/fs.h>).
 *
 * Badge BADGE_SERVICE (the handle the VFS holds) receives path requests;
 * every other badge is an open file: an index into the open file table,
 * and the generation of that slot, so that a handle to a file closed
 * can never reach the next file to use the slot.  Opening a file mints
 * a new badged handle to our endpoint and moves it to the caller.  The
 * badge is watched (<sys/ipc.h>): the file is open while anyone holds a
 * handle to it, and the kernel tells us when the last goes, closed or
 * with its holder killed.  (FILE_CLOSE only says that a process closes
 * a descriptor of it, which lets go of the process's locks on it.)  Permissions are checked here,
 * on path requests, with the credentials the VFS sends along; an open
 * file then allows what it was opened for, as in Unix.
 */
#include <errno.h>
#include <sys/epoll.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <inix/bcache.h>
#include <inix/fs.h>
#include <inix/iostat.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/sys/ucred.h>
#include "lock.h"

#define FIRST_BADGE 2           /* + index, + generation << 32 */

struct open_file {
	struct fs_node *node;       /* NULL: free slot */
	int flags;
	uint32_t gen;               /* of the slot: one more for each file */
};

static const struct fs_ops *ops;
static int endpoint;
static struct open_file *files;
static size_t nfiles;
static const struct cred *caller;       /* (path requests': fs_caller) */

bool fs_dirbuf_add(struct fs_dirbuf *b, uint64_t ino, unsigned type,
		   const char *name, size_t namelen)
{
	if (namelen > 255)
		namelen = 255;
	size_t reclen = (sizeof(struct io_dirent) + namelen + 7) & ~(size_t)7;
	if (b->len + reclen > b->max)
		return false;
	struct io_dirent *e = (struct io_dirent *)(b->buf + b->len);
	e->ino = ino;
	e->reclen = reclen;
	e->type = type;
	e->namelen = namelen;
	memcpy(e->name, name, namelen);
	b->len += reclen;
	return true;
}

static void put(struct fs_node *n)
{
	if (ops->put)
		ops->put(n);
}

static uint64_t file_badge(size_t i)
{
	return FIRST_BADGE + i + ((uint64_t)files[i].gen << 32);
}

/* Returns the slot of a new open file, or -errno. */
static long file_new(struct fs_node *n, int flags)
{
	size_t i;
	for (i = 0; i < nfiles; i++)
		if (!files[i].node)
			break;
	if (i == nfiles) {
		size_t nn = nfiles ? nfiles * 2 : 64;
		struct open_file *f = realloc(files, nn * sizeof(*f));
		if (!f)
			return -ENOMEM;
		memset(f + nfiles, 0, (nn - nfiles) * sizeof(*f));
		files = f;
		nfiles = nn;
	}
	files[i] = (struct open_file){ n, flags, files[i].gen + 1 };
	return i;
}

static size_t open_files(void)
{
	size_t n = 0;
	for (size_t i = 0; i < nfiles; i++)
		n += files[i].node != NULL;
	return n;
}

static struct open_file *file_get(uint64_t badge)
{
	uint64_t i = (uint32_t)badge - (uint64_t)FIRST_BADGE;
	if ((uint32_t)badge < FIRST_BADGE || i >= nfiles)
		return NULL;
	struct open_file *f = &files[i];
	return f->node && f->gen == badge >> 32 ? f : NULL;
}

/* --------------------------------------------------------- permissions */

#define MAY_READ  4
#define MAY_WRITE 2
#define MAY_EXEC  1

static bool in_group(const struct cred *cr, gid_t gid)
{
	if (cr->gid == gid)
		return true;
	for (uint32_t i = 0; i < cr->ngroups; i++)
		if (cr->groups[i] == gid)
			return true;
	return false;
}

/* May cr use a node with this stat in all the ways in 'want' (MAY_*)? */
static int may(const struct stat *st, const struct cred *cr, unsigned want)
{
	unsigned bits;

	if (cr->uid == 0)
		return 0;               /* root may (spawn checks execute bits) */
	if (cr->uid == st->st_uid)
		bits = st->st_mode >> 6;
	else if (in_group(cr, st->st_gid))
		bits = st->st_mode >> 3;
	else
		bits = st->st_mode;
	return (bits & want) == want ? 0 : -EACCES;
}

/* Look up and stat a node; on success it must be put. */
static int lookup_stat(const char *path, struct fs_node **n, struct stat *st)
{
	int err = ops->lookup(path, n);
	if (err == 0 && (err = ops->stat(*n, st)))
		put(*n);
	return err;
}

/* Stat the directory holding path ("" for the root). */
static int stat_parent(const char *path, struct stat *st)
{
	char dir[PATH_MAX];
	const char *slash = strrchr(path, '/');
	size_t len = slash ? (size_t)(slash - path) : 0;
	struct fs_node *n;

	if (len >= sizeof(dir))
		return -ENAMETOOLONG;
	memcpy(dir, path, len);
	dir[len] = '\0';
	int err = lookup_stat(dir, &n, st);
	if (err == 0)
		put(n);
	return err;
}

/* Read link n's target into a static buffer (not terminated); returns its length. */
static ssize_t read_link(struct fs_node *n, const struct stat *st, const char **target)
{
	static char buf[PATH_MAX];

	if (st->st_size <= 0 || st->st_size >= PATH_MAX)
		return -ENAMETOOLONG;
	*target = buf;
	return ops->read(n, 0, buf, st->st_size);
}

/*
 * Walk a path as a request goes: through each directory on the way (the
 * root, "a" and "a/b" for "a/b/c"), which cr must be allowed to search,
 * and to the node at the end if 'follow'.  A symbolic link met ends the
 * request here: the answer is FS_FOLLOW, for the VFS to go on with (see
 * <inix/proto.h>).  Each directory is looked up from the root again,
 * which is simple and cheap with the file systems' caches.
 */
static int walk(const char *path, bool follow, const struct cred *cr, struct ipc_msg *reply)
{
	char dir[PATH_MAX];
	struct fs_node *n;
	struct stat st;
	size_t len = 0;                 /* path[0, len) is where we are */

	for (;;) {
		bool end = path[len] == '\0';
		if (end && (!follow || len == 0))
			return 0;
		if (len >= sizeof(dir))
			return -ENAMETOOLONG;
		memcpy(dir, path, len);
		dir[len] = '\0';
		int err = lookup_stat(dir, &n, &st);
		if (err)
			return end && err == -ENOENT ? 0 : err;  /* (the request will say) */
		if (S_ISLNK(st.st_mode)) {
			const char *target;
			ssize_t r = read_link(n, &st, &target);
			put(n);
			if (r < 0)
				return r;
			reply->sbuf = target;
			reply->slen = r;
			reply->w[1] = 0;
			for (const char *p = path + len; *p; p++)
				reply->w[1] += *p == '/';       /* the components after it */
			return FS_FOLLOW;
		}
		put(n);
		if (end)
			return 0;
		if (!S_ISDIR(st.st_mode))
			return -ENOTDIR;
		if ((err = may(&st, cr, MAY_EXEC)))
			return err;
		const char *slash = strchr(path + len + (len > 0), '/');
		len = slash ? (size_t)(slash - path) : strlen(path);
	}
}

/*
 * May cr add or remove the entry 'path' in its directory?  That takes
 * write and search permission there (and on the way: see walk).
 * Returns the directory's stat.
 */
static int may_change_dir(const char *path, const struct cred *cr, struct stat *dir)
{
	int err = stat_parent(path, dir);
	if (err == 0)
		err = may(dir, cr, MAY_WRITE | MAY_EXEC);
	return err;
}

/*
 * May cr remove (or rename, or replace) the entry 'path' from directory
 * 'dir'?  In a sticky directory such as /tmp only the owner of the entry
 * or of the directory may.
 */
static int may_remove(const char *path, const struct stat *dir, const struct cred *cr)
{
	struct fs_node *n;
	struct stat st;

	if (cr->uid == 0 || !(dir->st_mode & S_ISVTX) || cr->uid == dir->st_uid)
		return 0;
	int err = lookup_stat(path, &n, &st);
	if (err)
		return err == -ENOENT ? 0 : err;        /* the operation will say */
	put(n);
	return st.st_uid == cr->uid ? 0 : -EPERM;
}

static int may_unlink(const char *path, const struct cred *cr)
{
	struct stat dir;
	int err = may_change_dir(path, cr, &dir);
	return err ? err : may_remove(path, &dir, cr);
}

/* ------------------------------------------------------- path requests */

static long do_open(const char *path, int flags, mode_t mode, const struct cred *cr,
		    struct ipc_msg *reply)
{
	struct fs_node *n;
	struct stat st, dir;
	int acc = flags & O_ACCMODE;
	bool created = false;
	int err = ops->lookup(path, &n);
	if (err == -ENOENT && (flags & O_CREAT)) {
		if (!ops->create)
			return -EROFS;
		if ((err = may_change_dir(path, cr, &dir)))
			return err;
		err = ops->create(path, mode, cr->uid, dir.st_gid, &n);
		created = true;
	} else if (err == 0 && (flags & O_CREAT) && (flags & O_EXCL)) {
		put(n);
		err = -EEXIST;
	}
	if (err)
		return err;
	if ((err = ops->stat(n, &st)))
		goto fail;
	if (S_ISLNK(st.st_mode)) {
		err = -ELOOP;                   /* (O_NOFOLLOW) */
		goto fail;
	}
	if ((flags & O_DIRECTORY) && !S_ISDIR(st.st_mode)) {
		err = -ENOTDIR;
		goto fail;
	}
	if (S_ISDIR(st.st_mode) && acc != O_RDONLY) {
		err = -EISDIR;
		goto fail;
	}
	/* A new file is opened as asked, whatever its mode says. */
	unsigned want = (acc != O_WRONLY ? MAY_READ : 0) |
			(acc != O_RDONLY || (flags & O_TRUNC) ? MAY_WRITE : 0);
	if (!created && (err = may(&st, cr, want)))
		goto fail;
	if (acc != O_RDONLY && !ops->write) {
		err = -EROFS;
		goto fail;
	}
	if ((flags & O_TRUNC) && acc != O_RDONLY &&
	    (err = ops->truncate ? ops->truncate(n, 0) : -EROFS))
		goto fail;

	long i = file_new(n, flags);
	if (i < 0) {
		err = i;
		goto fail;
	}
	int h = sys_handle_dup_watched(endpoint, file_badge(i));
	if (h < 0) {
		files[i].node = NULL;
		err = h;
		goto fail;
	}
	reply->tag = IPC_TAG_HANDLE;
	reply->w[3] = h;
	return 0;
fail:
	put(n);
	if (created && ops->unlink)
		ops->unlink(path);              /* a failed open leaves nothing behind */
	return err;
}

static long do_mkdir(const char *path, mode_t mode, const struct cred *cr)
{
	struct stat dir;
	int err;

	if (!ops->mkdir)
		return -EROFS;
	if ((err = may_change_dir(path, cr, &dir)))
		return err;
	return ops->mkdir(path, mode, cr->uid, dir.st_gid);
}

static long do_symlink(const char *path, const char *target, const struct cred *cr)
{
	struct stat dir;
	int err;

	if (!ops->symlink)
		return -EROFS;
	if (!*target)
		return -ENOENT;
	if ((err = may_change_dir(path, cr, &dir)))
		return err;
	return ops->symlink(path, target, cr->uid, dir.st_gid);
}

static long do_link(const char *from, const char *to, const struct cred *cr)
{
	struct fs_node *n;
	struct stat st, dir;
	int err;

	if (!ops->link)
		return -EROFS;
	if ((err = may_change_dir(to, cr, &dir)) || (err = lookup_stat(from, &n, &st)))
		return err;
	put(n);
	if (S_ISDIR(st.st_mode))
		return -EPERM;
	return ops->link(from, to);
}

static long do_rename(const char *from, const char *to, const struct cred *cr)
{
	int err;
	if (!ops->rename)
		return -EROFS;
	if ((err = may_unlink(from, cr)) || (err = may_unlink(to, cr)))
		return err;
	return ops->rename(from, to);
}

/* stat, readlink, chmod, chown and utimes: of the node at path. */
static long do_attr(const struct ipc_msg *req, const char *path, const struct cred *cr,
		    struct ipc_msg *reply)
{
	static struct io_stat io;
	struct stat st;
	struct fs_node *n;
	uid_t uid = req->w[0];
	gid_t gid = req->w[1];
	long err = lookup_stat(path, &n, &st);

	if (err)
		return err;
	switch (IPC_LABEL(req->tag)) {
	case VFS_STAT:
	case VFS_LSTAT:
		io = io_stat_of(&st);
		reply->sbuf = &io;
		reply->slen = sizeof(io);
		break;
	case VFS_READLINK: {
		const char *target;
		if (!S_ISLNK(st.st_mode))
			err = -EINVAL;
		else if ((err = read_link(n, &st, &target)) >= 0) {
			reply->sbuf = target;
			reply->slen = err;
		}
		break;
	}
	case VFS_CHMOD:
		/* The owner and root may change the mode. */
		if (cr->uid != 0 && cr->uid != st.st_uid)
			err = -EPERM;
		else
			err = ops->chmod ? ops->chmod(n, req->w[1] & 07777) : ops->write ? -EPERM : -EROFS;
		break;
	case VFS_CHOWN:
		/* Root may give a node away; its owner may change its group to one of theirs. */
		if (uid == (uid_t)-1)
			uid = st.st_uid;
		if (gid == (gid_t)-1)
			gid = st.st_gid;
		if (cr->uid != 0 && (uid != st.st_uid || cr->uid != st.st_uid ||
				     (gid != st.st_gid && !in_group(cr, gid))))
			err = -EPERM;
		else
			err = ops->chown ? ops->chown(n, uid, gid) : ops->write ? -EPERM : -EROFS;
		break;
	case VFS_UTIMES: {
		/*
		 * The owner and root may set any times; whoever may write
		 * the node may set them to now.
		 */
		int64_t at = req->w[0], mt = req->w[1];
		bool now_only = (at == IO_TIME_NOW || at == IO_TIME_OMIT) &&
				(mt == IO_TIME_NOW || mt == IO_TIME_OMIT);
		time_t t = time(NULL);
		if (at == IO_TIME_OMIT && mt == IO_TIME_OMIT)
			err = 0;
		else if (cr->uid != 0 && cr->uid != st.st_uid &&
			 (!now_only || may(&st, cr, MAY_WRITE) < 0))
			err = now_only ? -EACCES : -EPERM;
		else if (!ops->utimes)
			err = ops->write ? -EPERM : -EROFS;
		else
			err = ops->utimes(n, at == IO_TIME_NOW ? t : at == IO_TIME_OMIT ? st.st_atime : at,
					  mt == IO_TIME_NOW ? t : mt == IO_TIME_OMIT ? st.st_mtime : mt);
		break;
	}
	}
	put(n);
	return err;
}

/*
 * Requests get the message received in 'req' (bulk data in buf) and
 * build their answer in 'reply'; the result goes into reply->w[0].
 * Path requests carry the caller's credentials in front of the path.
 */
const struct cred *fs_caller(void)
{
	return caller;
}

static long path_op(const struct ipc_msg *req, char *buf, const struct cred *cr,
		    struct ipc_msg *reply);

/* A request about a path, from the VFS: who asks, then the path(s). */
static long path_request(const struct ipc_msg *req, char *buf, struct ipc_msg *reply)
{
	struct cred cr;
	if (req->rlen < sizeof(cr))
		return -EINVAL;
	memcpy(&cr, buf, sizeof(cr));
	buf[req->rlen] = '\0';
	caller = &cr;
	long r = path_op(req, buf + sizeof(cr), &cr, reply);
	caller = NULL;
	return r;
}

static long path_op(const struct ipc_msg *req, char *buf, const struct cred *cr,
		    struct ipc_msg *reply)
{
	uint32_t label = IPC_LABEL(req->tag);
	char *path = buf, *path2 = NULL;
	const char *end = buf + req->rlen - sizeof(*cr);

	if (label == VFS_RENAME || label == VFS_LINK || label == VFS_SYMLINK) {
		path2 = path + strlen(path) + 1;
		if (path2 > end)
			return -EINVAL;
	}

	/* The way to each path (a symlink's second string is its target). */
	int flags = req->w[0];
	bool follow = label == VFS_STAT || label == VFS_STATFS || label == VFS_CHMOD ||
		      label == VFS_CHOWN || (label == VFS_UTIMES && !(req->w[2] & IO_NOFOLLOW)) ||
		      (label == VFS_OPEN && !(flags & O_NOFOLLOW) &&
		       (flags & (O_CREAT | O_EXCL)) != (O_CREAT | O_EXCL));
	long err = walk(path, follow, cr, reply);
	reply->w[2] = 0;
	if (err == 0 && path2 && label != VFS_SYMLINK) {
		err = walk(path2, false, cr, reply);
		reply->w[2] = 1;
	}
	if (err)
		return err;

	switch (label) {
	case VFS_OPEN:
		return do_open(path, req->w[0], req->w[1], cr, reply);
	case VFS_MKDIR:
		return do_mkdir(path, req->w[1], cr);
	case VFS_UNLINK:
	case VFS_RMDIR: {
		int err = may_unlink(path, cr);
		if (err)
			return err;
		if (IPC_LABEL(req->tag) == VFS_UNLINK)
			return ops->unlink ? ops->unlink(path) : -EROFS;
		return ops->rmdir ? ops->rmdir(path) : -EROFS;
	}
	case VFS_RENAME:
		return do_rename(path, path2, cr);
	case VFS_SYMLINK:
		return do_symlink(path, path2, cr);
	case VFS_LINK:
		return do_link(path, path2, cr);
	case VFS_STATFS: {
		static struct io_statvfs io;
		struct statvfs sv = { .f_namemax = 255 };
		int err = ops->statfs ? ops->statfs(&sv) : 0;
		if (!ops->write)
			sv.f_flag |= ST_RDONLY;
		sv.f_flag |= ST_NOSUID;         /* (there is no set-user-id) */
		io = io_statvfs_of(&sv);
		reply->sbuf = &io;
		reply->slen = sizeof(io);
		return err;
	}
	case VFS_STAT:
	case VFS_LSTAT:
	case VFS_READLINK:
	case VFS_CHMOD:
	case VFS_CHOWN:
	case VFS_UTIMES:
		return do_attr(req, path, cr, reply);
	default:
		return -ENOSYS;
	}
}

/* ------------------------------------------------------- file requests */

/* The pid of the process making a call. */
static int32_t caller_pid(const struct ipc_msg *req)
{
	struct cred cr;
	return sys_ipc_cred(req->token, &cr);
}

static long file_request(struct open_file *f, const struct ipc_msg *req, char *buf,
			 struct ipc_msg *reply)
{
	struct stat st;
	long r;

	switch (IPC_LABEL(req->tag)) {
	case FILE_READ: {
		size_t len = req->w[1] < IPC_MAX_BULK ? req->w[1] : IPC_MAX_BULK;
		if ((f->flags & O_ACCMODE) == O_WRONLY)
			return -EBADF;
		r = ops->read(f->node, req->w[0], buf, len);
		if (r > 0) {
			reply->sbuf = buf;
			reply->slen = r;
		}
		return r;
	}
	case FILE_WRITE: {
		off_t off = req->w[0];
		if ((f->flags & O_ACCMODE) == O_RDONLY)
			return -EBADF;
		if (req->w[0] == (uint64_t)-1) {        /* append */
			if ((r = ops->stat(f->node, &st)))
				return r;
			off = st.st_size;
		}
		return ops->write(f->node, off, buf, req->rlen);
	}
	case FILE_STAT: {
		static struct io_stat io;
		if ((r = ops->stat(f->node, &st)))
			return r;
		io = io_stat_of(&st);
		reply->sbuf = &io;
		reply->slen = sizeof(io);
		return 0;
	}
	case FILE_READDIR: {
		uint64_t cookie = req->w[0];
		size_t max = req->w[1] < IPC_MAX_BULK ? req->w[1] : IPC_MAX_BULK;
		struct fs_dirbuf b = { buf, 0, max };
		if (!ops->readdir)
			return -ENOTDIR;
		if ((r = ops->readdir(f->node, &cookie, &b)) < 0)
			return r;
		reply->w[1] = cookie;
		reply->sbuf = buf;
		reply->slen = b.len;
		return b.len;
	}
	case FILE_TRUNCATE:
		if ((f->flags & O_ACCMODE) == O_RDONLY)
			return -EBADF;
		return ops->truncate ? ops->truncate(f->node, req->w[0]) : -EROFS;
	case FILE_SYNC:
		return bsync();
	case FILE_LOCK: {
		/* A process's locks need the access they are for; an open file's do not. */
		int32_t pid = caller_pid(req);
		bool whole = req->w[0] & IO_LOCK_FILE;
		int acc = f->flags & O_ACCMODE;
		if (pid < 0)
			return -ESRCH;
		if (!whole && (req->w[0] & IO_LOCK_OP) != IO_LOCK_GET &&
		    ((req->w[1] == IO_LOCK_RD && acc == O_WRONLY) ||
		     (req->w[1] == IO_LOCK_WR && acc == O_RDONLY)))
			return -EBADF;
		if ((r = ops->stat(f->node, &st)))
			return r;
		return lock_request(st.st_ino, whole ? LOCK_FILE_OWNER | req->badge : (uint64_t)pid,
				    pid, endpoint, req, reply);
	}
	case FILE_CLOSE: {
		/* A process closing a descriptor of the file lets go of its locks on it. */
		int32_t pid = caller_pid(req);
		if (pid > 0 && ops->stat(f->node, &st) == 0)
			lock_drop(st.st_ino, pid);
		return 0;
	}
	case FILE_IOCTL:
		return -ENOTTY;
	default:
		return -ENOSYS;
	}
}

/* Open files nobody holds a handle to any more: closed, and their own locks go. */
static void released(void)
{
	uint64_t badge;
	struct stat st;
	while (sys_badge_released(endpoint, &badge) == 0) {
		struct open_file *f = file_get(badge);
		if (!f)
			continue;               /* (a failed open's) */
		if (ops->stat(f->node, &st) == 0)
			lock_drop(st.st_ino, LOCK_FILE_OWNER | badge);
		put(f->node);
		f->node = NULL;
	}
}

/* Does the request modify the file system (so it must be synced)? */
static bool modifies(const struct ipc_msg *req)
{
	switch (IPC_LABEL(req->tag)) {
	case VFS_OPEN:
		return req->badge == BADGE_SERVICE && (req->w[0] & (O_CREAT | O_TRUNC));
	case VFS_MKDIR: case VFS_UNLINK: case VFS_RMDIR: case VFS_RENAME:
	case VFS_SYMLINK: case VFS_LINK: case VFS_CHMOD: case VFS_CHOWN: case VFS_UTIMES:
		return req->badge == BADGE_SERVICE;
	case FILE_WRITE: case FILE_TRUNCATE:
		return req->badge != BADGE_SERVICE;
	default:
		return false;
	}
}

/* Write everything back and go, unless files are open (and the unmount is not forced). */
static long do_unmount(const struct ipc_msg *req, struct ipc_msg *reply)
{
	long r = open_files() && req->w[0] != 1 ? -EBUSY : ops->unmount ? ops->unmount() : 0;
	if (r == 0 && ops->sync)
		r = ops->sync();
	if (r == 0)
		r = bsync();
	if (r == 0) {
		reply->w[0] = 0;
		ipc_reply(req->token, reply);
		exit(0);
	}
	return r;
}

static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	struct open_file *f;
	long r;

	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY) {
		if (req->w[0] & IPC_NOTIFY_RELEASED)
			released();
		if (req->w[0] & ~IPC_NOTIFY_RELEASED)
			lock_reap();    /* a process holding (or waiting for) a lock died */
		return 0;
	}
	if (IPC_LABEL(req->tag) == FILE_POLL && req->badge != BADGE_SERVICE)
		return req->w[0] & (EPOLLIN | EPOLLOUT);  /* files never wait (no watch kept) */
	if (req->tag & IPC_TAG_HANDLE)
		return -EINVAL;                 /* we never take handles */
	if (req->badge == BADGE_SERVICE && IPC_LABEL(req->tag) == VFS_UNMOUNT)
		return do_unmount(req, reply);
	if (req->badge == BADGE_SERVICE)
		r = path_request(req, buf, reply);
	else if ((f = file_get(req->badge)))
		r = file_request(f, req, buf, reply);
	else
		r = -EBADF;
	if (ops->sync && modifies(req)) {
		int err = ops->sync();
		if (err < 0 && r >= 0)
			r = err;
	}
	return r;
}

void fs_serve(const struct fs_ops *fs_ops)
{
	static char buf[IPC_MAX_BULK + 1];

	ops = fs_ops;
	endpoint = sys_endpoint_create();
	if (endpoint < 0 || server_announce(endpoint) < 0)
		exit(1);
	server_run(endpoint, buf, IPC_MAX_BULK, request);
}
