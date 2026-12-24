/*
 * vfs: the file name space, a namespace for each process.
 *
 * Keeps mount tables and sends each path request to the file system
 * mounted at the longest matching prefix, with the path made relative to
 * that file system's root.  Opening a file returns a handle to the file
 * system server itself, so reads and writes do not pass through here.
 *
 * Clients send absolute, canonical paths (libc makes them so).  Path
 * requests go on with the client's credentials, as the kernel reports
 * them, in front of the path, and the file system checks permissions.
 *
 * Namespaces (share/doc/namespaces.md): a handle to the VFS is one, and
 * its badge says which.  The system's (BADGE_SERVICE) is init's and the
 * servers'; others are made from one by VFS_NS_FORK (layered on it: an
 * empty table that sees through to its parent's, its own entries
 * shadowing them) or VFS_NS_NEW (only some paths of it, bound where they
 * are).  Their badges are watched, and a namespace goes when the kernel
 * says no handle to it is left.  Mounting, binding and unmounting change
 * the namespace they come on: root's alone in the system's, anyone's who
 * holds it in the others.  Since that needs no privilege, a mount a user
 * makes may have only a few requests waiting on it, so that a server
 * that never answers cannot take every thread.
 *
 * The name service's requests (NS_*) come here too, and go on to what
 * is mounted at /srv/<name> in the caller's namespace (init's name
 * service, usually), as path requests do.
 *
 * Symbolic links are followed here, since one may lead to another file
 * system: a file system that meets one answers FS_FOLLOW, and the
 * request is sent again with the path going through the link's target.
 *
 * A request waits for its file system's answer, and a file system that
 * hangs must not hold up requests to the others.  So requests are served
 * by a pool of threads, which grows while all of them are busy.  They
 * share the tables under a lock that is never held over a call to a file
 * system.  Entries and namespaces are counted: one unmounted, or let go,
 * while requests to it are under way lives until the last of them is
 * done.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/thread.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <inix/sys/ucred.h>

#define MAX_MOUNTS      32      /* entries in one namespace's own table */
#define MAX_LINKS       16      /* links followed for one request */
#define MAX_WORKERS     32      /* threads serving requests */
#define MAX_NS          1024    /* namespaces besides the system's */
#define MAX_NS_USER     64      /* ... made by one user (not root) */
#define NS_BADGE        0x100   /* + index, generation << 32 */
#define USER_WAITING    (MAX_WORKERS / 4)       /* requests on a user's mount */
#define USER_LOOKUPS    (MAX_WORKERS / 4)       /* users' lookups waiting for a name */

/*
 * A mount table entry is a file system, a bind (a directory of another
 * mount shown again elsewhere: "mount -b /data/home /home"), or a file
 * (an open file shown at a path: a session's terminal at /dev/tty).
 * A bind forwards to the mount under it, with its directory put in
 * front of the path.  Entries may be in several tables (a namespace
 * made with VFS_NS_NEW binds its parent's file systems).
 *
 * A file's handle here is not counted by its server (no FILE_DUP): it
 * holds nothing open, and a server that never answers cannot hold up
 * the mount or its end.  Opening the path makes a counted copy.  So the
 * file can be opened there while someone has it open (login, its
 * terminal, for the session), and not once it is closed: file servers
 * put a generation in each file's badge, so a slot reused for another
 * file is not reached through this handle.
 */
struct mount {
	char path[PATH_MAX];        /* "/" or "/a/b": no trailing slash */
	size_t len;
	char what[64];              /* description, for listings */
	int fs;                     /* handle to the file system or file (0: a bind) */
	bool file;                  /* fs is an open file, shown at path itself */
	struct mount *under;        /* a bind: the file system mount it shows */
	char sub[PATH_MAX];         /* a bind: the directory shown, within under */
	int refs;                   /* tables, binds showing it, requests to it */
	bool user;                  /* mounted by a user, not root: waiting limited */
	bool unmounted;             /* told so (VFS_UNMOUNT) */
	int waiting;                /* requests under way (user's mounts only) */
};

struct ns {
	struct mount *mounts[MAX_MOUNTS];
	struct ns *parent;          /* layered on (VFS_NS_FORK), or NULL */
	int refs;                   /* its handles (one for all), layered children, requests */
	uid_t maker;                /* for the limit on each user */
	uint32_t gen;               /* in the badge: a slot reused is a new namespace */
	bool used;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;   /* the tables, and refs */
static struct ns system_ns = { .refs = 1, .used = true };   /* (never goes) */
static struct ns spaces[MAX_NS];
static int endpoint;                    /* ours, unbadged: it mints namespaces */

/* A user's mount may have only so many requests waiting on it: one more? */
static bool enter(struct mount *mp)
{
	if (!mp->user)
		return true;
	pthread_mutex_lock(&lock);
	bool full = mp->waiting >= USER_WAITING;
	mp->waiting += !full;
	pthread_mutex_unlock(&lock);
	return !full;
}

static void leave(struct mount *mp)
{
	if (mp->user) {
		pthread_mutex_lock(&lock);
		mp->waiting--;
		pthread_mutex_unlock(&lock);
	}
}

static long fs_call(struct mount *mp, uint32_t label, const char *rel, size_t rellen,
		    const struct ipc_msg *req, const struct cred *cr, struct ipc_msg *reply);

/*
 * Done with an entry.  The last reference closes its file system's
 * handle, after telling it to write back and go if nobody has (an entry
 * of a namespace let go; not a user's own server, which may not answer).
 */
static void put(struct mount *mp)
{
	if (!mp)
		return;
	pthread_mutex_lock(&lock);
	bool last = --mp->refs == 0;
	pthread_mutex_unlock(&lock);
	if (!last)
		return;
	if (mp->fs) {
		if (!mp->unmounted && !mp->user && !mp->file)
			ipc_call(mp->fs, &(struct ipc_msg){ .tag = VFS_UNMOUNT, .w = { 1 } });
		sys_handle_close(mp->fs);
	}
	put(mp->under);
	free(mp);
}

/* ------------------------------------------------------------ namespaces */

/* The namespace a badge is (the table locked), or NULL. */
static struct ns *ns_find(uint64_t badge)
{
	if (badge == BADGE_SERVICE)
		return &system_ns;
	uint64_t i = (uint32_t)badge - NS_BADGE;
	if ((uint32_t)badge < NS_BADGE || i >= MAX_NS || !spaces[i].used ||
	    spaces[i].gen != badge >> 32)
		return NULL;
	return &spaces[i];
}

static uint64_t ns_badge(const struct ns *ns)
{
	return (NS_BADGE + (uint64_t)(ns - spaces)) | (uint64_t)ns->gen << 32;
}

/* The namespace a request came on, counted (ns_put() it when done). */
static struct ns *ns_get(uint64_t badge)
{
	pthread_mutex_lock(&lock);
	struct ns *ns = ns_find(badge);
	if (ns)
		ns->refs++;
	pthread_mutex_unlock(&lock);
	return ns;
}

/* Done with a namespace: the last reference lets go of its table and parent. */
static void ns_put(struct ns *ns)
{
	struct mount *mounts[MAX_MOUNTS];

	if (!ns)
		return;
	pthread_mutex_lock(&lock);
	bool last = --ns->refs == 0 && ns != &system_ns;
	struct ns *parent = ns->parent;
	if (last) {
		memcpy(mounts, ns->mounts, sizeof(mounts));
		memset(ns->mounts, 0, sizeof(ns->mounts));
		ns->parent = NULL;
		ns->used = false;
		ns->gen++;
	}
	pthread_mutex_unlock(&lock);
	if (!last)
		return;
	for (int i = 0; i < MAX_MOUNTS; i++)
		put(mounts[i]);
	ns_put(parent);
}

/* A new namespace (the table locked), its one reference its handles'. */
static struct ns *ns_alloc(uid_t maker, long *err)
{
	struct ns *ns = NULL;
	int mine = 0;

	for (int i = 0; i < MAX_NS; i++) {
		if (spaces[i].used)
			mine += spaces[i].maker == maker;
		else if (!ns)
			ns = &spaces[i];
	}
	*err = -ENOSPC;
	if (!ns || (maker != 0 && mine >= MAX_NS_USER))
		return NULL;
	ns->used = true;
	ns->refs = 1;
	ns->maker = maker;
	return ns;
}

/* Give the caller a handle to a new namespace; let it go if that fails. */
static long hand_out(struct ns *ns, struct ipc_msg *reply)
{
	int h = sys_handle_dup_watched(endpoint, ns_badge(ns));
	if (h < 0) {
		ns_put(ns);
		return h;
	}
	reply->tag = IPC_TAG_HANDLE;
	reply->w[3] = h;                /* (moved to the caller) */
	return 0;
}

/* No handle to these namespaces is left. */
static void released(void)
{
	uint64_t badge;
	while (sys_badge_released(endpoint, &badge) == 0) {
		pthread_mutex_lock(&lock);
		struct ns *ns = ns_find(badge);
		pthread_mutex_unlock(&lock);
		ns_put(ns);                     /* (its handles' reference) */
	}
}

/* ---------------------------------------------------------------- tables */

/* Is 'path' at or below mount point 'mp'? */
static bool below(const char *path, const struct mount *mp)
{
	if (mp->len == 1)
		return path[0] == '/';
	return strncmp(path, mp->path, mp->len) == 0 &&
	       (path[mp->len] == '/' || path[mp->len] == '\0');
}

/*
 * Find the file system for path in namespace ns, counted (put() it
 * when done).  The longest mount point wins, of ns and those it is
 * layered on; of two the same, the nearer.  rel (PATH_MAX bytes) gets
 * the path within the file system; *rest is the part of path below the
 * mount point ("": path is a mount point itself).
 */
static struct mount *resolve(struct ns *ns, const char *path, char *rel, const char **rest)
{
	struct mount *best = NULL, *fs = NULL;

	pthread_mutex_lock(&lock);
	for (struct ns *n = ns; n; n = n->parent)
		for (int i = 0; i < MAX_MOUNTS; i++)
			if (n->mounts[i] && below(path, n->mounts[i]) &&
			    (!best || n->mounts[i]->len > best->len))
				best = n->mounts[i];
	if (best) {
		const char *r = path + best->len;
		while (*r == '/')
			r++;
		*rest = r;
		fs = best;
		if (!best->under) {
			strlcpy(rel, r, PATH_MAX);
		} else {
			const char *sep = *best->sub && *r ? "/" : "";
			fs = best->under;
			if ((size_t)snprintf(rel, PATH_MAX, "%s%s%s", best->sub, sep, r) >= PATH_MAX)
				fs = NULL;
		}
	}
	if (fs)
		fs->refs++;
	pthread_mutex_unlock(&lock);
	return fs;
}

/*
 * A new entry for mount point 'path' in ns's own table (the table
 * locked), or NULL with *err set.  The table holds its one reference.
 */
static struct mount *new_mount(struct ns *ns, const char *path, long *err)
{
	int free_slot = -1;

	*err = -EINVAL;
	if (path[0] != '/')
		return NULL;
	for (int i = 0; i < MAX_MOUNTS; i++) {
		if (ns->mounts[i] && strcmp(ns->mounts[i]->path, path) == 0) {
			*err = -EBUSY;
			return NULL;
		}
		if (!ns->mounts[i] && free_slot < 0)
			free_slot = i;
	}
	*err = -ENOSPC;
	struct mount *mp = free_slot < 0 ? NULL : calloc(1, sizeof(*mp));
	if (mp) {
		mp->len = strlen(path);
		mp->refs = 1;
		strlcpy(mp->path, path, sizeof(mp->path));
		ns->mounts[free_slot] = mp;
	}
	return mp;
}

/* Show what 'target' resolves to (counted: under, sub) at 'path' too. */
static long add_bind(struct ns *ns, const char *path, struct mount *under, const char *sub,
		     const char *what)
{
	long err;
	pthread_mutex_lock(&lock);
	struct mount *mp = new_mount(ns, path, &err);
	if (mp) {
		mp->under = under;      /* (the caller's reference is now the bind's) */
		strlcpy(mp->sub, sub, sizeof(mp->sub));
		strlcpy(mp->what, what, sizeof(mp->what));
	}
	pthread_mutex_unlock(&lock);
	if (!mp) {
		put(under);
		return err;
	}
	return 0;
}

static long do_mount(struct ns *ns, char *buf, size_t len, int fs, bool user, bool file)
{
	const char *what = memchr(buf, '\0', len) ? buf + strlen(buf) + 1 : "";
	long err;

	pthread_mutex_lock(&lock);
	struct mount *mp = new_mount(ns, buf, &err);
	if (mp) {
		strlcpy(mp->what, what < buf + len ? what : "", sizeof(mp->what));
		mp->fs = fs;
		mp->user = user;
		mp->file = file;
	}
	pthread_mutex_unlock(&lock);
	if (!mp) {
		sys_handle_close(fs);
		return err;
	}
	return 0;
}

/* Show directory 'target' again at 'path' (bulk "path\0target"). */
static long do_bind(struct ns *ns, char *buf, size_t len, const struct cred *cr)
{
	char *path = buf, *target = buf + strlen(buf) + 1, sub[PATH_MAX];
	struct ipc_msg req = { 0 }, reply;
	const char *rest;
	long err;

	if (target >= buf + len)
		return -EINVAL;
	struct mount *under = resolve(ns, target, sub, &rest);
	if (!under)
		return -ENOENT;
	/* It must be a directory the caller can reach, named without symbolic links. */
	err = fs_call(under, VFS_STAT, sub, strlen(sub), &req, cr, &reply);
	if (err == FS_FOLLOW)
		err = -ELOOP;
	else if (err >= 0 && (reply.slen != sizeof(struct io_stat) ||
			      !S_ISDIR(((const struct io_stat *)reply.sbuf)->mode)))
		err = -ENOTDIR;
	if (err < 0) {
		put(under);
		return err;
	}
	return add_bind(ns, path, under, sub, target);
}

/* Is mp shown by a bind, in any namespace?  (The table locked.) */
static bool shown(const struct mount *mp)
{
	for (int j = 0; j < MAX_MOUNTS; j++)
		if (system_ns.mounts[j] && system_ns.mounts[j]->under == mp)
			return true;
	for (int i = 0; i < MAX_NS; i++)
		for (int j = 0; j < MAX_MOUNTS; j++)
			if (spaces[i].mounts[j] && spaces[i].mounts[j]->under == mp)
				return true;
	return false;
}

/*
 * Unmount an entry of ns's own table: the file system is asked first,
 * and refuses while files are open unless forced (at shutdown);
 * otherwise it writes everything back and exits.  A bind just goes.
 * The root stays; and, unless forced, so does a file system with
 * another mounted inside it, or shown by a bind.
 */
static long do_unmount(struct ns *ns, const char *path, bool force)
{
	struct mount *mp = NULL;
	long err = -EINVAL;

	if (strcmp(path, "/") == 0)
		return -EBUSY;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < MAX_MOUNTS && !mp; i++)
		if (ns->mounts[i] && strcmp(ns->mounts[i]->path, path) == 0)
			mp = ns->mounts[i];
	for (int j = 0; j < MAX_MOUNTS && mp && !force; j++)
		if (ns->mounts[j] && ns->mounts[j] != mp && ns->mounts[j]->len > mp->len &&
		    below(ns->mounts[j]->path, mp))
			mp = NULL, err = -EBUSY;
	if (mp && !force && shown(mp))
		mp = NULL, err = -EBUSY;
	if (mp)
		mp->refs++;
	pthread_mutex_unlock(&lock);
	if (!mp)
		return err;

	if (mp->fs && !mp->file) {
		struct ipc_msg m = { .tag = VFS_UNMOUNT, .w = { force } };
		long r = ipc_call(mp->fs, &m);
		if (r == 0 && (long)m.w[0] < 0) {
			put(mp);
			return m.w[0];  /* (a dead file system just goes) */
		}
		mp->unmounted = true;
	}
	/* Out of the table; requests under way still hold it. */
	bool removed = false;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < MAX_MOUNTS; i++)
		if (ns->mounts[i] == mp)
			ns->mounts[i] = NULL, removed = true;
	pthread_mutex_unlock(&lock);
	if (removed)
		put(mp);                /* the table's reference */
	put(mp);
	return 0;
}

/* Was 'path' an entry of a namespace nearer than 'upto'?  (The table locked.) */
static bool shadowed(const struct ns *ns, const struct ns *upto, const char *path)
{
	for (; ns != upto; ns = ns->parent)
		for (int j = 0; j < MAX_MOUNTS; j++)
			if (ns->mounts[j] && strcmp(ns->mounts[j]->path, path) == 0)
				return true;
	return false;
}

/* The i-th entry of what ns shows: its own, then what it sees through to. */
static long list_mount(struct ns *ns, uint64_t i, char *buf, struct ipc_msg *reply)
{
	uint64_t n = 0;
	long r = -ENOENT;

	pthread_mutex_lock(&lock);
	for (struct ns *s = ns; s && r < 0; s = s->parent) {
		for (int j = 0; j < MAX_MOUNTS && r < 0; j++) {
			struct mount *mp = s->mounts[j];
			if (!mp || shadowed(ns, s, mp->path) || n++ < i)
				continue;
			size_t l1 = mp->len + 1, l2 = strlen(mp->what);
			memcpy(buf, mp->path, l1);
			memcpy(buf + l1, mp->what, l2);
			reply->sbuf = buf;
			reply->slen = l1 + l2;
			r = 0;
		}
	}
	pthread_mutex_unlock(&lock);
	return r;
}

/* VFS_NS_FORK: a namespace layered on ns. */
/*
 * Entry i of process pid's namespace, for /proc/N/ns: the one it said is
 * its own (SYS_proc_ns).  Its user's, or root's, to see.
 */
static long list_proc_mount(int pid, uint64_t i, const struct cred *cr, char *buf,
			    struct ipc_msg *reply)
{
	struct proc_info pi;
	uint64_t badge;

	if (pid <= 0 || sys_proc_info(pid - 1, &pi) != pid)
		return -ESRCH;
	if (cr->uid != 0 && cr->uid != pi.uid)
		return -EACCES;
	long r = sys_proc_ns(pid, endpoint, &badge);
	if (r < 0)
		return r;
	struct ns *ns = ns_get(badge);
	if (!ns)
		return -ENOENT;
	r = list_mount(ns, i, buf, reply);
	ns_put(ns);
	return r;
}

static long do_ns_fork(struct ns *ns, const struct cred *cr, struct ipc_msg *reply)
{
	long err;
	pthread_mutex_lock(&lock);
	struct ns *child = ns_alloc(cr->uid, &err);
	if (child) {
		child->parent = ns;
		ns->refs++;
	}
	pthread_mutex_unlock(&lock);
	return child ? hand_out(child, reply) : err;
}

/*
 * VFS_NS_NEW: a namespace of only these paths (bulk "path\0path..."),
 * from ns.  Each must be there for the caller, named without symbolic
 * links; a file will do as well as a directory (a service in /srv).
 */
static long do_ns_new(struct ns *ns, char *buf, size_t len, const struct cred *cr,
		      struct ipc_msg *reply)
{
	static _Thread_local char rel[PATH_MAX];
	struct ipc_msg req = { 0 }, st;
	const char *rest;
	long err;

	pthread_mutex_lock(&lock);
	struct ns *new = ns_alloc(cr->uid, &err);
	pthread_mutex_unlock(&lock);
	if (!new)
		return err;
	for (size_t i = 0; i < len; i += strlen(buf + i) + 1) {
		const char *path = buf + i;
		struct mount *under = path[0] == '/' ? resolve(ns, path, rel, &rest) : NULL;
		err = under ? fs_call(under, VFS_STAT, rel, strlen(rel), &req, cr, &st) : -ENOENT;
		if (err == FS_FOLLOW)
			err = -ELOOP;
		if (err >= 0)
			err = add_bind(new, path, under, rel, path);
		else
			put(under);
		if (err < 0) {
			ns_put(new);
			return err;
		}
	}
	return hand_out(new, reply);
}

/*
 * Pass a request on to a file system, with the client's credentials in
 * front of the path, and the request's handle if it has one.  The reply
 * goes back as it is: a handle moves on, and bulk data (a struct
 * io_stat, say) is copied.  (Its buffers are
 * each thread's own: the reply is sent from them after we return.)
 */
static long forward(struct mount *mp, uint32_t label, const char *rel, size_t rellen,
		    const struct ipc_msg *req, const struct cred *cr, struct ipc_msg *reply)
{
	static _Thread_local char out[sizeof(struct cred) + 2 * PATH_MAX];
	static _Thread_local union {
		struct io_stat st;
		struct io_statvfs sv;
		char target[PATH_MAX];  /* of a link */
	} in;

	if (!enter(mp))
		return -EAGAIN;
	memcpy(out, cr, sizeof(*cr));
	memcpy(out + sizeof(*cr), rel, rellen);
	*reply = (struct ipc_msg){ .tag = label | (req->tag & IPC_TAG_HANDLE),
				   .w = { req->w[0], req->w[1], req->w[2], req->w[3] },
				   .sbuf = out, .slen = sizeof(*cr) + rellen,
				   .rbuf = &in, .rmax = sizeof(in) };
	long r = ipc_call(mp->fs, reply);
	leave(mp);
	if (r < 0)
		return r;
	reply->sbuf = reply->rlen ? &in : NULL;
	reply->slen = reply->rlen;
	reply->tag &= IPC_TAG_HANDLE;
	return reply->w[0];
}

/*
 * A path request for a file mounted at the path itself: open gives a
 * copy of it (counted by its server: FILE_DUP), stat is its FILE_STAT.
 * Nothing is below it, and it cannot be changed through the path.
 */
static long file_request(struct mount *mp, uint32_t label, size_t rellen,
			 const struct ipc_msg *req, struct ipc_msg *reply)
{
	static _Thread_local struct io_stat st;
	struct ipc_msg m = { .tag = label == VFS_OPEN ? FILE_DUP : FILE_STAT,
			     .rbuf = &st, .rmax = sizeof(st) };

	if (rellen)
		return -ENOTDIR;                /* (below it) */
	switch (label) {
	case VFS_OPEN:
		if (req->w[0] & O_DIRECTORY)
			return -ENOTDIR;
		if ((req->w[0] & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
			return -EEXIST;
		break;
	case VFS_STAT:
	case VFS_LSTAT:
		break;
	case VFS_READLINK:
		return -EINVAL;
	default:
		return -EPERM;
	}
	if (!enter(mp))
		return -EAGAIN;
	long r = ipc_call(mp->fs, &m);
	leave(mp);
	if (r < 0 || (r = m.w[0]) < 0)
		return r == -EPIPE ? -ENXIO : r;        /* (its server is gone) */
	if (label != VFS_OPEN) {
		if (m.rlen != sizeof(st))
			return -EIO;
		reply->sbuf = &st;
		reply->slen = sizeof(st);
		return 0;
	}
	int h = sys_handle_dup(mp->fs, 0);
	if (h < 0) {
		ipc_call(mp->fs, &(struct ipc_msg){ .tag = FILE_CLOSE });
		return h;
	}
	reply->tag = IPC_TAG_HANDLE;
	reply->w[3] = h;                /* (moved to the caller) */
	return 0;
}

/* A request for what mp holds: its file system's, or the file's own. */
static long fs_call(struct mount *mp, uint32_t label, const char *rel, size_t rellen,
		    const struct ipc_msg *req, const struct cred *cr, struct ipc_msg *reply)
{
	if (mp->file)
		return file_request(mp, label, rellen, req, reply);
	return forward(mp, label, rel, rellen, req, cr, reply);
}

/* Make an absolute path canonical in place: no ".", "..", or repeated slashes. */
static void canonical(char *path)
{
	char *in = path, *out = path;

	while (*in) {
		while (*in == '/')
			in++;
		size_t n = strcspn(in, "/");
		if (n == 0 || (n == 1 && in[0] == '.')) {
			/* nothing */
		} else if (n == 2 && in[0] == '.' && in[1] == '.') {
			while (out > path && *--out != '/')
				;
		} else {
			*out++ = '/';
			memmove(out, in, n);
			out += n;
		}
		in += n;
	}
	if (out == path)
		*out++ = '/';
	*out = '\0';
}

/*
 * Make path go through a symbolic link's target: the link is the
 * component 'after' components from the end of path, and at most
 * 'below' from the end are in the link's file system.  A relative
 * target is in the link's directory.
 */
static long follow(char *path, size_t below, const char *target, size_t tlen, size_t after)
{
	char joined[2 * PATH_MAX + 2];
	size_t end = strlen(path);

	if (after >= below || tlen == 0)
		return -ENOENT;     /* (a link in a bound directory's own path) */
	for (size_t i = 0; i < after; i++) {
		while (path[end - 1] != '/')
			end--;
		end--;
	}
	size_t dir = end;
	while (path[dir - 1] != '/')
		dir--;
	if (target[0] == '/')
		dir = 0;
	if ((size_t)snprintf(joined, sizeof(joined), "%.*s/%.*s%s", (int)dir, path,
			     (int)tlen, target, path + end) >= PATH_MAX)
		return -ENAMETOOLONG;
	canonical(joined);
	strcpy(path, joined);
	return 0;
}

static size_t components(const char *rel)
{
	size_t n = *rel != '\0';
	for (; *rel; rel++)
		n += *rel == '/';
	return n;
}

/*
 * A request about one path, or two for rename and link (in one file
 * system); symlink's second string, the target, goes along as it is.
 * Links on the way are followed until the file system answers.
 */
static long path_request(struct ns *ns, uint32_t label, char *buf, size_t len,
			 const struct ipc_msg *req, const struct cred *cr, struct ipc_msg *reply)
{
	static _Thread_local char path[2][PATH_MAX], rel[2][PATH_MAX], out[2 * PATH_MAX];
	bool two = label == VFS_RENAME || label == VFS_LINK || label == VFS_SYMLINK;
	int npaths = two && label != VFS_SYMLINK ? 2 : 1;
	bool changes_dir = label == VFS_MKDIR || label == VFS_RMDIR || label == VFS_UNLINK ||
			   label == VFS_RENAME || label == VFS_LINK || label == VFS_SYMLINK;
	const char *second = buf + strlen(buf) + 1;
	struct mount *mp[2];
	const char *rest[2];

	if (two && second > buf + len)
		return -EINVAL;
	if (strlcpy(path[0], buf, PATH_MAX) >= PATH_MAX ||
	    (two && strlcpy(path[1], second, PATH_MAX) >= PATH_MAX))
		return -ENAMETOOLONG;
	for (int hops = 0;; hops++) {
		long r = 0;
		mp[0] = mp[1] = NULL;
		for (int i = 0; i < npaths && r == 0; i++) {
			if (!(mp[i] = resolve(ns, path[i], rel[i], &rest[i])))
				r = -ENOENT;
			else if (changes_dir && !*rest[i])
				r = -EBUSY;         /* the mount point itself */
		}
		if (r == 0 && npaths == 2 && mp[0] != mp[1])
			r = -EXDEV;
		if (r == 0) {
			/* rel[0], and the second path or the target after a '\0'. */
			size_t n = strlen(rel[0]);
			memcpy(out, rel[0], n);
			if (two) {
				out[n++] = '\0';
				n += strlcpy(out + n, npaths == 2 ? rel[1] : path[1], sizeof(out) - n);
			}
			r = fs_call(mp[0], label, out, n, req, cr, reply);
		}
		put(mp[0]);
		put(mp[1]);
		if (r != FS_FOLLOW)
			return r;
		if (hops == MAX_LINKS)
			return -ELOOP;
		int i = reply->w[2] < (uint64_t)npaths ? reply->w[2] : 0;
		if ((r = follow(path[i], components(rest[i]), reply->sbuf, reply->slen,
				reply->w[1])) < 0)
			return r;
	}
}

/*
 * A name service request: for /srv/<name> (NS_LIST: /srv) in ns.  A
 * name is a path within /srv, canonical and not empty.  Lookups that
 * wait hold a thread each, so users may have only a few waiting.
 */
static long ns_request(struct ns *ns, uint32_t label, const char *name,
		       const struct ipc_msg *req, const struct cred *cr, struct ipc_msg *reply)
{
	static _Thread_local char path[PATH_MAX], rel[PATH_MAX];
	static int lookups;
	const char *rest;

	if (label == NS_LIST) {
		strcpy(path, "/srv");
	} else {
		if (snprintf(path, sizeof(path), "/srv/%s", name) >= (int)sizeof(path))
			return -ENAMETOOLONG;
		canonical(path);
		if (!*name || strncmp(path, "/srv/", 5) != 0 || strcmp(path + 5, name) != 0)
			return -EINVAL;
	}
	bool counted = label == NS_LOOKUP && req->w[0] && cr->uid != 0;
	if (counted && __atomic_add_fetch(&lookups, 1, __ATOMIC_SEQ_CST) > USER_LOOKUPS) {
		__atomic_sub_fetch(&lookups, 1, __ATOMIC_SEQ_CST);
		return -EAGAIN;
	}
	struct mount *mp = resolve(ns, path, rel, &rest);
	long r = mp ? fs_call(mp, label, rel, strlen(rel), req, cr, reply) : -ENOENT;
	put(mp);
	if (counted)
		__atomic_sub_fetch(&lookups, 1, __ATOMIC_SEQ_CST);
	return r == -ENOSYS || r == FS_FOLLOW ? -ENOENT : r;  /* (not a name service) */
}

static long vfs_request(struct ns *ns, struct ipc_msg *req, char *buf, const struct cred *cr,
			struct ipc_msg *reply)
{
	uint32_t label = IPC_LABEL(req->tag);
	bool changes = label == VFS_MOUNT || label == VFS_UNMOUNT || label == VFS_BIND;

	buf[req->rlen] = '\0';
	if (changes && ns == &system_ns && cr->uid != 0)
		return -EPERM;          /* (the others are their holders' own) */
	switch (label) {
	case VFS_MOUNT:
		if (!(req->tag & IPC_TAG_HANDLE))
			return -EINVAL;
		return do_mount(ns, buf, req->rlen, server_take_handle(req), cr->uid != 0,
				req->w[0] & VFS_MOUNT_FILE);
	case VFS_UNMOUNT:
		return do_unmount(ns, buf, req->w[0] == 1);
	case VFS_BIND:
		return do_bind(ns, buf, req->rlen, cr);
	case VFS_MOUNTS:
		if (req->w[1])
			return list_proc_mount(req->w[1], req->w[0], cr, buf, reply);
		return list_mount(ns, req->w[0], buf, reply);
	case VFS_NS_FORK:
		return do_ns_fork(ns, cr, reply);
	case VFS_NS_NEW:
		return do_ns_new(ns, buf, req->rlen, cr, reply);
	case NS_REGISTER:
	case NS_LOOKUP:
	case NS_LIST:
		return ns_request(ns, label, buf, req, cr, reply);
	case VFS_RENAME:
	case VFS_LINK:
	case VFS_SYMLINK:
	case VFS_STAT:
	case VFS_LSTAT:
	case VFS_STATFS:
	case VFS_READLINK:
	case VFS_CHMOD:
	case VFS_CHOWN:
	case VFS_UTIMES:
	case VFS_OPEN:
	case VFS_MKDIR:
	case VFS_RMDIR:
	case VFS_UNLINK:
		return path_request(ns, label, buf, req->rlen, req, cr, reply);
	default:
		return -ENOSYS;
	}
}

/* ------------------------------------------------------------ threads */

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

/*
 * Every request is on behalf of its caller, whose credentials go along,
 * in the namespace its handle is.  The kernel's notifications say which
 * namespaces nobody holds any more.
 */
static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	struct cred cr;
	long r;

	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY) {
		if (req->w[0] & IPC_NOTIFY_RELEASED)
			released();
		return 0;               /* (no one to answer) */
	}
	if (__atomic_sub_fetch(&idle, 1, __ATOMIC_SEQ_CST) == 0)
		add_worker();
	struct ns *ns = ns_get(req->badge);
	if (!ns)
		r = -EBADF;
	else if (sys_ipc_cred(req->token, &cr) < 0)
		r = -ESRCH;
	else if (req->tag & IPC_TAG_TRUNCATED)
		r = -ENAMETOOLONG;
	else
		r = vfs_request(ns, req, buf, &cr, reply);
	ns_put(ns);
	__atomic_add_fetch(&idle, 1, __ATOMIC_SEQ_CST);
	return r;
}

static void worker(void *arg)
{
	static _Thread_local char buf[2 * PATH_MAX + 1];
	(void)arg;
	server_run(endpoint, buf, sizeof(buf) - 1, request);
}

int main(void)
{
	endpoint = sys_endpoint_create();
	if (endpoint < 0 || server_announce(endpoint) < 0)
		return 1;
	worker(NULL);
}
