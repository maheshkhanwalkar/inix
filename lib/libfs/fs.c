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
 * a descriptor of it, which lets go of the process's locks on it.)  A
 * watch of a file (FILE_WATCH, watch.c) is an open file too; the
 * requests that change things give its events.
 * Permissions are checked here, on path requests, with the credentials
 * the VFS sends along; an open file then allows what it was opened for,
 * as in Unix.
 *
 * Threads.  A file system that says it may (ops->concurrent) is served
 * by a pool of threads, which grows while all of them are busy, so that
 * a request waiting for the disk does not hold up the others.  Requests
 * that only look (lookups, stat, read, readdir) run together; the rest
 * (those that modify, and the few that keep tables of their own here:
 * locks, statfs, sync) run alone, with no other request under way: see
 * runs_alone().  That is fs_lock, a readers-writer lock that lets a
 * waiting writer in before new readers.  The open file table, which
 * opens add to while others look, has a lock of its own; what a request
 * builds its answer in is its thread's.
 *
 * Commits.  A modifying request leaves its changes in memory (the block
 * cache, the file system's own tables) and marks the file system dirty.
 * A thread of their own commits them (ops->sync) COMMIT_SECONDS after
 * the first, running alone, so a commit holds whole requests; so do one
 * asked for by the file system (ops->sync_due), and fsync and sync,
 * which also flush the disk's cache (bsync).  A file system that can
 * (ops->sync_prepare) has the commit thread's, fsync's and sync's go
 * beside reads: alone only while it prepares, then writing to the disk
 * with looking requests let in again (fs_lock's 'committing'),
 * modifying ones not.
 * A commit that writes the journal, flushes the disk's cache, writes
 * the blocks in place and flushes again takes a good part of a second
 * on a real disk; a program reading meanwhile (a sound file, as it
 * plays) is not stopped for it.
 */
#include <errno.h>
#include <sys/epoll.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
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
#include <inix/thread.h>
#include "filemap.h"
#include "lock.h"
#include "watch.h"

#define FIRST_BADGE 2           /* + index, + generation << 32 */
#define MAX_WORKERS 8           /* threads serving requests (ops->concurrent) */

/* An open file's position (IO_POSITION): the slot's, for as long as the table lives. */
struct position {
	pthread_mutex_t lock;       /* held while it is read or written at */
	off_t offset;
};

struct open_file {
	struct fs_node *node;       /* NULL: free slot, or a watch */
	int flags;
	uint32_t gen;               /* of the slot: one more for each file */
	struct position *pos;
	bool device;                /* opened by ops->open, with ... */
	void *state;                /* ... its state */
	struct fs_watch *watch;     /* a watch (no node) */
	uint64_t ino;               /* the node's, for its watches */
	uint64_t dir_ino;           /* the directory it was opened in, and its name */
	char *name;                 /* there, if anything was watched then; or NULL */
};

static bool slot_used(const struct open_file *f)
{
	return f->node || f->watch;
}

static const struct fs_ops *ops;
static int endpoint;
static bool serving;                    /* endpoint is set (atomic) */
#define NOTIFY_DEVICE   (1ull << 62)    /* fs_notify's (bit 0 is the locks', lock.c) */
static struct open_file *files;         /* (files_lock) */
static size_t nfiles;
static pthread_mutex_t files_lock = PTHREAD_MUTEX_INITIALIZER;
static __thread const struct cred *caller;      /* (path requests': fs_caller) */

/* ------------------------------------------------------------ fs_lock */

static struct {
	pthread_mutex_t m;
	pthread_cond_t cv;
	int readers;                    /* requests running together */
	bool writer;                    /* one running alone */
	bool committing;                /* a commit, beside readers (no writer) */
	int writers_waiting;
} fs_lock = { .m = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static void rw_enter(bool alone)
{
	pthread_mutex_lock(&fs_lock.m);
	if (alone) {
		fs_lock.writers_waiting++;
		while (fs_lock.writer || fs_lock.readers || fs_lock.committing)
			pthread_cond_wait(&fs_lock.cv, &fs_lock.m);
		fs_lock.writers_waiting--;
		fs_lock.writer = true;
	} else {
		/* (A writer waiting goes first, but not while a commit holds it up too.) */
		while (fs_lock.writer || (fs_lock.writers_waiting && !fs_lock.committing))
			pthread_cond_wait(&fs_lock.cv, &fs_lock.m);
		fs_lock.readers++;
	}
	pthread_mutex_unlock(&fs_lock.m);
}

static void rw_exit(bool alone)
{
	pthread_mutex_lock(&fs_lock.m);
	if (alone)
		fs_lock.writer = false;
	if (alone || --fs_lock.readers == 0)
		pthread_cond_broadcast(&fs_lock.cv);
	pthread_mutex_unlock(&fs_lock.m);
}

/* Running alone, let readers in again, but no writer, until rw_commit_exit. */
static void rw_commit_enter(void)
{
	pthread_mutex_lock(&fs_lock.m);
	fs_lock.writer = false;
	fs_lock.committing = true;
	pthread_cond_broadcast(&fs_lock.cv);
	pthread_mutex_unlock(&fs_lock.m);
}

static void rw_commit_exit(void)
{
	pthread_mutex_lock(&fs_lock.m);
	fs_lock.committing = false;
	pthread_cond_broadcast(&fs_lock.cv);
	pthread_mutex_unlock(&fs_lock.m);
}

/* ------------------------------------------------------------ commits */

static struct {
	pthread_mutex_t m;
	pthread_cond_t cv;              /* signalled when it becomes dirty */
	bool dirty;                     /* changed since the last commit */
	bool each;                      /* no committer thread: commit every change */
} commit = { .m = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static void set_dirty(bool dirty)
{
	pthread_mutex_lock(&commit.m);
	if (dirty && !commit.dirty)
		pthread_cond_signal(&commit.cv);
	commit.dirty = dirty;
	pthread_mutex_unlock(&commit.m);
}

/* Commit what changed (running alone). */
static int commit_now(void)
{
	if (!ops->sync)
		return 0;
	set_dirty(false);
	int r = ops->sync_prepare ? ops->sync_prepare() : 0;
	if (r == 0)
		r = ops->sync();
	if (r < 0)
		set_dirty(true);        /* (try again later) */
	return r;
}

static int sync_all(void);

/*
 * A commit (and with 'all', the disk's cache flushed too: fsync, sync),
 * entered alone and leaving fs_lock: prepared alone, then written
 * beside readers, if the file system can (ops->sync_prepare).
 */
static int commit_beside_readers(bool all)
{
	if (!ops->sync || !ops->sync_prepare || !ops->concurrent) {
		int r = all ? sync_all() : commit_now();
		rw_exit(true);
		return r;
	}
	set_dirty(false);
	int r = ops->sync_prepare();
	if (r < 0) {
		set_dirty(true);
		rw_exit(true);
		return r;
	}
	rw_commit_enter();
	if ((r = ops->sync()) < 0)
		set_dirty(true);
	else if (all)
		r = bsync();
	rw_commit_exit();
	return r;
}

/* After a request that may have changed something (running alone). */
static void changed(void)
{
	if (!ops->sync)
		return;
	set_dirty(true);
	if (commit.each || (ops->sync_due && ops->sync_due()))
		commit_now();
}

/*
 * fsync and sync: everything on the medium (running alone).  Not if the
 * commit failed: what it left dirty must not go in place unjournaled.
 */
static int sync_all(void)
{
	int r = commit_now();
	return r < 0 ? r : bsync();
}

/*
 * The committer: once something changes, wait COMMIT_SECONDS and commit
 * whatever has by then (unless a sync did meanwhile).
 */
static void committer(void *arg)
{
	(void)arg;
	for (;;) {
		pthread_mutex_lock(&commit.m);
		while (!commit.dirty)
			pthread_cond_wait(&commit.cv, &commit.m);
		pthread_mutex_unlock(&commit.m);
		struct timespec ts = { COMMIT_SECONDS, 0 };
		while (nanosleep(&ts, &ts) < 0)
			;
		rw_enter(true);
		pthread_mutex_lock(&commit.m);
		bool dirty = commit.dirty;
		pthread_mutex_unlock(&commit.m);
		int r = 0;
		if (dirty)
			r = commit_beside_readers(false);
		else
			rw_exit(true);
		if (r < 0)
			fprintf(stderr, "fs: commit: %s\n", strerror(-r));
	}
}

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

/* A new open file like *init (a node's, or a watch): its badge, or -errno. */
static int64_t file_new(const struct open_file *init)
{
	size_t i;
	int64_t r;

	pthread_mutex_lock(&files_lock);
	for (i = 0; i < nfiles; i++)
		if (!slot_used(&files[i]))
			break;
	if (i == nfiles) {
		size_t nn = nfiles ? nfiles * 2 : 64;
		struct open_file *f = realloc(files, nn * sizeof(*f));
		if (!f) {
			r = -ENOMEM;
			goto out;
		}
		memset(f + nfiles, 0, (nn - nfiles) * sizeof(*f));
		files = f;
		nfiles = nn;
	}
	struct position *pos = files[i].pos;
	if (!pos && (pos = malloc(sizeof(*pos))))
		pthread_mutex_init(&pos->lock, NULL);
	if (!pos) {
		r = -ENOMEM;
		goto out;
	}
	pos->offset = 0;
	uint32_t gen = files[i].gen + 1;
	files[i] = *init;
	files[i].gen = gen;
	files[i].pos = pos;
	r = FIRST_BADGE + i + ((uint64_t)files[i].gen << 32);
out:
	pthread_mutex_unlock(&files_lock);
	return r;
}

static size_t open_files(void)
{
	size_t n = 0;
	pthread_mutex_lock(&files_lock);
	for (size_t i = 0; i < nfiles; i++)
		n += files[i].node != NULL;     /* (not watches: an unmount ends them) */
	pthread_mutex_unlock(&files_lock);
	return n;
}

/*
 * The open file a badge reaches, copied into *f (the table may move), or
 * false.  With 'close', it is closed too: its node is the caller's to put.
 */
static bool file_get(uint64_t badge, struct open_file *f, bool close)
{
	uint64_t i = (uint32_t)badge - (uint64_t)FIRST_BADGE;
	bool found = false;

	pthread_mutex_lock(&files_lock);
	if ((uint32_t)badge >= FIRST_BADGE && i < nfiles && slot_used(&files[i]) &&
	    files[i].gen == badge >> 32) {
		*f = files[i];
		found = true;
		if (close) {
			files[i].node = NULL;
			files[i].watch = NULL;
		}
	}
	pthread_mutex_unlock(&files_lock);
	return found;
}

int fs_device_file(struct fs_node *n, int flags, void *state)
{
	struct stat st;
	struct open_file init = { .node = n, .flags = flags, .device = true, .state = state,
				  .ino = ops->stat(n, &st) == 0 ? st.st_ino : 0 };
	int64_t badge = file_new(&init);
	if (badge < 0)
		return badge;
	int h = sys_handle_dup_watched(endpoint, badge);
	if (h < 0) {
		struct open_file f;
		file_get(badge, &f, true);
	}
	return h;
}

void *fs_device_state(int h)
{
	uint64_t badge;
	struct open_file f;
	if (sys_handle_badge(endpoint, h, &badge) < 0 || !file_get(badge, &f, false))
		return NULL;
	return f.device ? f.state : NULL;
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

/* Read link n's target into the thread's buffer (not terminated); returns its length. */
static ssize_t read_link(struct fs_node *n, const struct stat *st, const char **target)
{
	static __thread char buf[PATH_MAX];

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

/* --------------------------------------------------------------- events */

/* The last component of path (not ""), and its length. */
static const char *base(const char *path, size_t *len)
{
	const char *slash = strrchr(path, '/');
	const char *name = slash ? slash + 1 : path;
	*len = strlen(name);
	return name;
}

/* An event of the entry at path, for its directory's watches. */
static void entry_event(const char *path, unsigned mask, uint32_t cookie)
{
	struct stat dir;
	size_t len;
	if (*path && watching() && stat_parent(path, &dir) == 0) {
		const char *name = base(path, &len);
		watch_event(dir.st_ino, mask, cookie, name, len);
	}
}

/* An event of an open file, for its watches and its directory's. */
static void file_event(const struct open_file *f, unsigned mask)
{
	if (watching()) {
		watch_event(f->ino, mask, 0, NULL, 0);
		if (f->name)
			watch_event(f->dir_ino, mask, 0, f->name, strlen(f->name));
	}
}

/* What the events of a node removed or renamed say, looked at before. */
struct node_info {
	bool found;
	uint64_t ino;
	unsigned isdir;                 /* NOTIFY_ISDIR or 0 */
	bool last;                      /* its last name: removing it deletes it */
};

static struct node_info node_info(const char *path)
{
	struct node_info i = { 0 };
	struct fs_node *n;
	struct stat st;
	if (watching() && lookup_stat(path, &n, &st) == 0) {
		put(n);
		i = (struct node_info){ true, st.st_ino, S_ISDIR(st.st_mode) ? NOTIFY_ISDIR : 0,
					S_ISDIR(st.st_mode) || st.st_nlink <= 1 };
	}
	return i;
}

/* The entry at path is removed (unlink, rmdir); i was its node. */
static void removed(const char *path, const struct node_info *i)
{
	if (!i->found)
		return;
	entry_event(path, NOTIFY_DELETE | i->isdir, 0);
	if (i->last)
		watch_event(i->ino, NOTIFY_DELETE_SELF | i->isdir, 0, NULL, 0);
}

/* A watch of the open file f, for the events in mask: its handle, in the reply. */
static long watch_file(const struct open_file *f, unsigned mask, struct ipc_msg *reply)
{
	struct open_file init = { .flags = O_RDONLY, .ino = f->ino };
	if (!(init.watch = watch_new(f->ino, mask & (NOTIFY_EVENTS | NOTIFY_ONESHOT))))
		return -ENOMEM;
	int64_t badge = file_new(&init);
	int h = badge < 0 ? badge : sys_handle_dup_watched(endpoint, badge);
	if (h < 0) {
		struct open_file dead;
		if (badge >= 0)
			file_get(badge, &dead, true);
		watch_free(init.watch);
		return h;
	}
	reply->tag = IPC_TAG_HANDLE;
	reply->w[3] = h;
	return 0;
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
	bool device = ops->open && !S_ISDIR(st.st_mode);
	if (!created && (err = may(&st, cr, want)))
		goto fail;
	if (acc != O_RDONLY && !ops->write && !device) {
		err = -EROFS;
		goto fail;
	}
	if ((flags & O_TRUNC) && acc != O_RDONLY &&
	    (err = ops->truncate ? ops->truncate(n, 0) : -EROFS))
		goto fail;
	void *state = NULL;
	if (device && (err = ops->open(n, flags, cr, &state)))
		goto fail;

	/* Where it is, for its directory's watches (its writes, its close). */
	struct open_file init = { .node = n, .flags = flags, .device = device, .state = state,
				  .ino = st.st_ino };
	if (*path && watching() && stat_parent(path, &dir) == 0) {
		size_t len;
		const char *name = base(path, &len);
		init.dir_ino = dir.st_ino;
		init.name = strndup(name, len);
	}
	int64_t badge = file_new(&init);
	if (badge < 0) {
		free(init.name);
		err = badge;
		goto fail_device;
	}
	int h = sys_handle_dup_watched(endpoint, badge);
	if (h < 0) {
		struct open_file f;
		file_get(badge, &f, true);
		free(f.name);
		err = h;
		goto fail_device;
	}
	if (created)
		entry_event(path, NOTIFY_CREATE, 0);
	else if ((flags & O_TRUNC) && acc != O_RDONLY)
		file_event(&init, NOTIFY_MODIFY);
	reply->tag = IPC_TAG_HANDLE;
	reply->w[3] = h;
	return 0;
fail_device:
	if (device && ops->release)
		ops->release(state);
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
	if ((err = ops->mkdir(path, mode, cr->uid, dir.st_gid)) == 0)
		entry_event(path, NOTIFY_CREATE | NOTIFY_ISDIR, 0);
	return err;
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
	if ((err = ops->symlink(path, target, cr->uid, dir.st_gid)) == 0)
		entry_event(path, NOTIFY_CREATE, 0);
	return err;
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
	if ((err = ops->link(from, to)) == 0) {
		watch_event(st.st_ino, NOTIFY_ATTRIB, 0, NULL, 0);     /* (its link count) */
		entry_event(to, NOTIFY_CREATE, 0);
	}
	return err;
}

static long do_rename(const char *from, const char *to, const struct cred *cr)
{
	int err;
	if (!ops->rename)
		return -EROFS;
	if ((err = may_unlink(from, cr)) || (err = may_unlink(to, cr)))
		return err;
	struct node_info old = node_info(from), replaced = node_info(to);
	if ((err = ops->rename(from, to)) || !old.found)
		return err;
	static uint32_t cookies;        /* (alone) */
	uint32_t cookie = ++cookies ? cookies : ++cookies;
	entry_event(from, NOTIFY_MOVED_FROM | old.isdir, cookie);
	entry_event(to, NOTIFY_MOVED_TO | old.isdir, cookie);
	watch_event(old.ino, NOTIFY_MOVE_SELF | old.isdir, 0, NULL, 0);
	if (replaced.found && replaced.ino != old.ino && replaced.last)
		watch_event(replaced.ino, NOTIFY_DELETE_SELF | replaced.isdir, 0, NULL, 0);
	return 0;
}

/* stat, readlink, chmod, chown and utimes: of the node at path. */
static long do_attr(const struct ipc_msg *req, const char *path, const struct cred *cr,
		    struct ipc_msg *reply)
{
	static __thread struct io_stat io;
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
	if (err == 0 && watching() && (IPC_LABEL(req->tag) == VFS_CHMOD ||
	    IPC_LABEL(req->tag) == VFS_CHOWN || IPC_LABEL(req->tag) == VFS_UTIMES)) {
		unsigned isdir = S_ISDIR(st.st_mode) ? NOTIFY_ISDIR : 0;
		watch_event(st.st_ino, NOTIFY_ATTRIB | isdir, 0, NULL, 0);
		entry_event(path, NOTIFY_ATTRIB | isdir, 0);
	}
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

	/* The way to each path (a symlink's second string is its target);
	 * lchown and utimensat's AT_SYMLINK_NOFOLLOW stop at a link. */
	int flags = req->w[0];
	bool follow = label == VFS_STAT || label == VFS_STATFS || label == VFS_CHMOD ||
		      ((label == VFS_CHOWN || label == VFS_UTIMES) && !(req->w[2] & IO_NOFOLLOW)) ||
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
		struct node_info i = node_info(path);
		if (IPC_LABEL(req->tag) == VFS_UNLINK)
			err = ops->unlink ? ops->unlink(path) : -EROFS;
		else
			err = ops->rmdir ? ops->rmdir(path) : -EROFS;
		if (err == 0)
			removed(path, &i);
		return err;
	}
	case VFS_RENAME:
		return do_rename(path, path2, cr);
	case VFS_SYMLINK:
		return do_symlink(path, path2, cr);
	case VFS_LINK:
		return do_link(path, path2, cr);
	case VFS_STATFS: {
		static __thread struct io_statvfs io;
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

/* A read or write at the position is done: it moves to 'to', which the reply says. */
static void position_done(struct position *pos, off_t to, struct ipc_msg *reply)
{
	pos->offset = to;
	reply->w[1] = to;
	reply->w[2] = IO_POSITION;
	pthread_mutex_unlock(&pos->lock);
}

static long file_request(const struct open_file *f, struct ipc_msg *req, char *buf,
			 struct ipc_msg *reply)
{
	struct stat st;
	long r;

	if (f->watch)
		return watch_request(f->watch, req, buf, reply);
	if (f->device && (r = ops->request(f->state, req, buf, reply)) != FS_UNHANDLED)
		return r;
	if (req->tag & IPC_TAG_HANDLE)
		return -EINVAL;                 /* (only a device takes handles) */
	switch (IPC_LABEL(req->tag)) {
	case FILE_READ: {
		size_t len = req->w[1] < IPC_MAX_BULK ? req->w[1] : IPC_MAX_BULK;
		bool at_pos = req->w[2] & IO_POSITION;
		if ((f->flags & O_ACCMODE) == O_WRONLY)
			return -EBADF;
		if (at_pos)
			pthread_mutex_lock(&f->pos->lock);
		r = ops->read(f->node, at_pos ? f->pos->offset : (off_t)req->w[0], buf, len);
		if (r > 0) {
			reply->sbuf = buf;
			reply->slen = r;
		}
		if (at_pos)
			position_done(f->pos, r > 0 ? f->pos->offset + r : f->pos->offset, reply);
		return r;
	}
	case FILE_WRITE: {
		off_t off = req->w[0];
		bool at_pos = req->w[2] & IO_POSITION;
		if ((f->flags & O_ACCMODE) == O_RDONLY)
			return -EBADF;
		if (at_pos) {
			pthread_mutex_lock(&f->pos->lock);
			off = f->pos->offset;
		}
		if (req->w[0] == (uint64_t)-1) {        /* append */
			if ((r = ops->stat(f->node, &st))) {
				if (at_pos)
					position_done(f->pos, f->pos->offset, reply);
				return r;
			}
			off = st.st_size;
		}
		r = ops->write(f->node, off, buf, req->rlen);
		if (r > 0) {
			fs_map_retire(ops, f->node);
			file_event(f, NOTIFY_MODIFY);
		}
		if (at_pos)
			position_done(f->pos, r > 0 ? off + r : f->pos->offset, reply);
		return r;
	}
	case FILE_SEEK: {
		off_t to = req->w[0];
		pthread_mutex_lock(&f->pos->lock);
		if (req->w[1] == SEEK_CUR) {
			to += f->pos->offset;
		} else if (req->w[1] == SEEK_END) {
			if ((r = ops->stat(f->node, &st))) {
				pthread_mutex_unlock(&f->pos->lock);
				return r;
			}
			to += st.st_size;
		} else if (req->w[1] != SEEK_SET) {
			to = -1;
		}
		if (to >= 0)
			f->pos->offset = to;
		pthread_mutex_unlock(&f->pos->lock);
		return to >= 0 ? to : -EINVAL;
	}
	case FILE_STAT: {
		static __thread struct io_stat io;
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
		if (!ops->truncate)
			return -EROFS;
		fs_map_retire(ops, f->node);
		if ((r = ops->truncate(f->node, req->w[0])) == 0)
			file_event(f, NOTIFY_MODIFY);
		return r;
	case FILE_MAP:
		/* Only to copy (programs, libraries): a shared, writable mapping is not. */
		if (!(req->w[2] & FILE_MAP_COPY))
			return -ENOSYS;
		if ((f->flags & O_ACCMODE) == O_WRONLY)
			return -EACCES;
		return fs_map_copy(ops, f->node, req->w[0], reply);
	case FILE_SYNC:
		return sync_all();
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
	case FILE_WATCH:
		return watch_file(f, req->w[0], reply);
	case FILE_IOCTL:
		return -ENOTTY;
	case FILE_POLL:
		return req->w[0] & (EPOLLIN | EPOLLOUT);  /* (a device's that never waits) */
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
		struct open_file f;
		if (!file_get(badge, &f, true))
			continue;               /* (a failed open's) */
		if (f.watch) {
			watch_free(f.watch);
			continue;
		}
		if ((f.flags & O_ACCMODE) != O_RDONLY)
			file_event(&f, NOTIFY_CLOSE_WRITE);
		free(f.name);
		if (ops->stat(f.node, &st) == 0)
			lock_drop(st.st_ino, LOCK_FILE_OWNER | badge);
		if (f.device && ops->release)
			ops->release(f.state);
		put(f.node);            /* (the last of a file unlinked while open frees it) */
		changed();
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
	if (r == 0)
		r = sync_all();
	if (r == 0) {
		reply->w[0] = 0;
		ipc_reply(req->token, reply);
		exit(0);
	}
	return r;
}

/*
 * Must the request run alone?  Those that modify; notifications (which
 * close files and reap locks); and those using tables kept here or in
 * the file system that looking requests do not lock: the locks
 * (FILE_LOCK, FILE_CLOSE), the watches (FILE_WATCH), statfs (which may
 * count and remember), sync and unmount.  Everything, if the file system cannot do better.
 */
static bool runs_alone(const struct ipc_msg *req)
{
	if (!ops->concurrent || modifies(req))
		return true;
	switch (IPC_LABEL(req->tag)) {
	case IPC_LABEL_NOTIFY:
	case FILE_LOCK: case FILE_CLOSE: case FILE_SYNC: case FILE_WATCH:
	case VFS_STATFS: case VFS_UNMOUNT: case VFS_REMOUNT:
		return true;
	default:
		return false;
	}
}

/* Does the badge reach a watch? */
static bool is_watch(uint64_t badge)
{
	struct open_file f;
	return badge != BADGE_SERVICE && file_get(badge, &f, false) && f.watch;
}

static long serve(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	struct open_file f;
	long r;

	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY) {
		if (req->w[0] & IPC_NOTIFY_RELEASED)
			released();
		if ((req->w[0] & NOTIFY_DEVICE) && ops->notify)
			ops->notify();
		if (req->w[0] & ~(IPC_NOTIFY_RELEASED | NOTIFY_DEVICE))
			lock_reap();    /* a process holding (or waiting for) a lock died */
		return 0;
	}
	if ((req->tag & IPC_TAG_HANDLE) &&
	    (req->badge == BADGE_SERVICE || (!ops->request && !is_watch(req->badge))))
		return -EINVAL;                 /* (only a device takes handles, and a watch's poll) */
	if (req->badge == BADGE_SERVICE && IPC_LABEL(req->tag) == VFS_UNMOUNT)
		return do_unmount(req, reply);
	if (req->badge == BADGE_SERVICE && IPC_LABEL(req->tag) == VFS_REMOUNT)
		return ops->write ? 0 : ops->remount ? ops->remount() : -EROFS;
	if (req->badge == BADGE_SERVICE && IPC_LABEL(req->tag) == FILE_SYNC)
		return sync_all();              /* (the VFS's, for sync) */
	if (req->badge == BADGE_SERVICE)
		r = path_request(req, buf, reply);
	else if (file_get(req->badge, &f, false))
		r = file_request(&f, req, buf, reply);
	else
		r = -EBADF;
	if (modifies(req))
		changed();
	return r;
}

static int workers = 1, idle = 1;       /* (atomic) */

static void worker(void *arg);

/*
 * The last idle thread has taken a request: start another, so that one
 * is always waiting while there may be more.  (They stay: a pool as big
 * as the busiest moment so far.)
 */
static void add_worker(void)
{
	if (__atomic_add_fetch(&workers, 1, __ATOMIC_SEQ_CST) > MAX_WORKERS) {
		__atomic_sub_fetch(&workers, 1, __ATOMIC_SEQ_CST);
		return;
	}
	__atomic_add_fetch(&idle, 1, __ATOMIC_SEQ_CST);
	if (thread_create(worker, NULL, 0) < 0) {
		__atomic_sub_fetch(&idle, 1, __ATOMIC_SEQ_CST);
		__atomic_sub_fetch(&workers, 1, __ATOMIC_SEQ_CST);
	}
}

/* fsync (of an open file), or the VFS's sync, of a file system that commits beside readers. */
static bool is_sync(const struct ipc_msg *req)
{
	struct open_file f;
	return ops->sync_prepare && IPC_LABEL(req->tag) == FILE_SYNC &&
	       !(req->tag & IPC_TAG_HANDLE) &&
	       (req->badge == BADGE_SERVICE || file_get(req->badge, &f, false));
}

static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	if (IPC_LABEL(req->tag) == FILE_POLL && req->badge != BADGE_SERVICE && !ops->request &&
	    !is_watch(req->badge))
		return req->w[0] & (EPOLLIN | EPOLLOUT);  /* files never wait (no watch kept) */
	if (ops->concurrent && __atomic_sub_fetch(&idle, 1, __ATOMIC_SEQ_CST) == 0)
		add_worker();
	bool alone = runs_alone(req);
	rw_enter(alone);
	/*
	 * A file closed before this request was made is closed for it: its
	 * release notification may have gone to another thread, not yet
	 * done.  (Only requests that run alone can tell.)
	 */
	if (alone && ops->concurrent && IPC_LABEL(req->tag) != IPC_LABEL_NOTIFY)
		released();
	long r;
	if (alone && is_sync(req)) {
		/* (A program's fsync, say a settings file saved, holds no reads up.) */
		r = commit_beside_readers(true);
	} else {
		r = serve(req, buf, reply);
		rw_exit(alone);
	}
	if (ops->concurrent)
		__atomic_add_fetch(&idle, 1, __ATOMIC_SEQ_CST);
	return r;
}

static void worker(void *arg)
{
	char *buf = malloc(IPC_MAX_BULK + 1);
	if (!buf) {
		__atomic_sub_fetch(&idle, 1, __ATOMIC_SEQ_CST);
		__atomic_sub_fetch(&workers, 1, __ATOMIC_SEQ_CST);
		return;
	}
	server_run(endpoint, buf, IPC_MAX_BULK, request);
}

void fs_changed(void)
{
	if (ops && ops->sync)
		set_dirty(true);
}

void fs_notify(void)
{
	if (__atomic_load_n(&serving, __ATOMIC_ACQUIRE))
		ipc_notify(endpoint, NOTIFY_DEVICE);
}

void fs_serve(const struct fs_ops *fs_ops)
{
	ops = fs_ops;
	endpoint = sys_endpoint_create();
	if (endpoint < 0 || server_announce(endpoint) < 0)
		exit(1);
	__atomic_store_n(&serving, true, __ATOMIC_RELEASE);
	/* (Read-only, one that may be remounted needs it later.) */
	if ((ops->sync || ops->remount) && thread_create(committer, NULL, 0) < 0)
		commit.each = true;
	worker(NULL);
	exit(1);                /* (no memory for even one) */
}
