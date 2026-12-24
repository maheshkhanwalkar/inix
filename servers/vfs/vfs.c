/*
 * vfs: the file name space.
 *
 * Keeps the mount table and sends each path request to the file system
 * mounted at the longest matching prefix, with the path made relative to
 * that file system's root.  Opening a file returns a handle to the file
 * system server itself, so reads and writes do not pass through here.
 *
 * Clients send absolute, canonical paths (libc makes them so).  Path
 * requests go on with the client's credentials, as the kernel reports
 * them, in front of the path, and the file system checks permissions.
 * Only root may mount and unmount.
 *
 * Symbolic links are followed here, since one may lead to another file
 * system: a file system that meets one answers FS_FOLLOW, and the
 * request is sent again with the path going through the link's target.
 *
 * A request waits for its file system's answer, and a file system that
 * hangs must not hold up requests to the others.  So requests are served
 * by a pool of threads, which grows while all of them are busy.  They
 * share the mount table under a lock that is never held over a call to a
 * file system.  An entry is counted: one unmounted while requests to it
 * are under way lives until the last of them is done.
 */
#include <errno.h>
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

#define MAX_MOUNTS  32
#define MAX_LINKS   16          /* links followed for one request */
#define MAX_WORKERS 32          /* threads serving requests */

/*
 * A mount table entry is a file system or a bind: a directory of
 * another mount shown again elsewhere ("mount -b /data/home /home").
 * A bind forwards to the file system under it, with its directory put
 * in front of the path.
 */
struct mount {
	char path[PATH_MAX];        /* "/" or "/a/b": no trailing slash */
	size_t len;
	char what[64];              /* description, for listings */
	int fs;                     /* handle to the file system (0: a bind) */
	struct mount *under;        /* a bind: the file system mount it shows */
	char sub[PATH_MAX];         /* a bind: the directory shown, within under */
	int refs;                   /* the table, binds showing it, requests to it */
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;   /* the table, and refs */
static struct mount *mounts[MAX_MOUNTS];

/* Done with an entry: the last reference closes its file system's handle. */
static void put(struct mount *mp)
{
	if (!mp)
		return;
	pthread_mutex_lock(&lock);
	bool last = --mp->refs == 0;
	pthread_mutex_unlock(&lock);
	if (!last)
		return;
	if (mp->fs)
		sys_handle_close(mp->fs);
	put(mp->under);
	free(mp);
}

/* Is 'path' at or below mount point 'mp'? */
static bool below(const char *path, const struct mount *mp)
{
	if (mp->len == 1)
		return path[0] == '/';
	return strncmp(path, mp->path, mp->len) == 0 &&
	       (path[mp->len] == '/' || path[mp->len] == '\0');
}

/*
 * Find the file system for path, counted (put() it when done).  rel
 * (PATH_MAX bytes) gets the path within it; *rest is the part of path
 * below the mount point ("": path is a mount point itself).
 */
static struct mount *resolve(const char *path, char *rel, const char **rest)
{
	struct mount *best = NULL, *fs = NULL;

	pthread_mutex_lock(&lock);
	for (int i = 0; i < MAX_MOUNTS; i++)
		if (mounts[i] && below(path, mounts[i]) && (!best || mounts[i]->len > best->len))
			best = mounts[i];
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
 * A new table entry for mount point 'path' (the table locked), or NULL
 * with *err set.  The table holds its one reference.
 */
static struct mount *new_mount(const char *path, long *err)
{
	int free_slot = -1;

	*err = -EINVAL;
	if (path[0] != '/')
		return NULL;
	for (int i = 0; i < MAX_MOUNTS; i++) {
		if (mounts[i] && strcmp(mounts[i]->path, path) == 0) {
			*err = -EBUSY;
			return NULL;
		}
		if (!mounts[i] && free_slot < 0)
			free_slot = i;
	}
	*err = -ENOSPC;
	struct mount *mp = free_slot < 0 ? NULL : calloc(1, sizeof(*mp));
	if (mp) {
		mp->len = strlen(path);
		mp->refs = 1;
		strlcpy(mp->path, path, sizeof(mp->path));
		mounts[free_slot] = mp;
	}
	return mp;
}

static long do_mount(char *buf, size_t len, int fs)
{
	const char *what = memchr(buf, '\0', len) ? buf + strlen(buf) + 1 : "";
	long err;

	pthread_mutex_lock(&lock);
	struct mount *mp = new_mount(buf, &err);
	if (mp) {
		strlcpy(mp->what, what < buf + len ? what : "", sizeof(mp->what));
		mp->fs = fs;
	}
	pthread_mutex_unlock(&lock);
	if (!mp) {
		sys_handle_close(fs);
		return err;
	}
	return 0;
}

static long forward(struct mount *mp, uint32_t label, const char *rel, size_t rellen,
		    const struct ipc_msg *req, const struct cred *cr, struct ipc_msg *reply);

/* Show directory 'target' again at 'path' (bulk "path\0target"). */
static long do_bind(char *buf, size_t len, const struct cred *cr)
{
	char *path = buf, *target = buf + strlen(buf) + 1, sub[PATH_MAX];
	struct ipc_msg req = { 0 }, reply;
	const char *rest;
	long err;

	if (target >= buf + len)
		return -EINVAL;
	struct mount *under = resolve(target, sub, &rest);
	if (!under)
		return -ENOENT;
	/* It must be a directory the caller can reach, named without symbolic links. */
	err = forward(under, VFS_STAT, sub, strlen(sub), &req, cr, &reply);
	if (err == FS_FOLLOW)
		err = -ELOOP;
	else if (err >= 0 && (reply.slen != sizeof(struct io_stat) ||
			      !S_ISDIR(((const struct io_stat *)reply.sbuf)->mode)))
		err = -ENOTDIR;
	if (err < 0) {
		put(under);
		return err;
	}

	pthread_mutex_lock(&lock);
	struct mount *mp = new_mount(path, &err);
	if (mp) {
		mp->under = under;      /* (our reference is now the bind's) */
		strlcpy(mp->sub, sub, sizeof(mp->sub));
		strlcpy(mp->what, target, sizeof(mp->what));
	}
	pthread_mutex_unlock(&lock);
	if (!mp) {
		put(under);
		return err;
	}
	return 0;
}

/*
 * Unmount: the file system is asked first, and refuses while files are
 * open unless forced (at shutdown); otherwise it writes everything back
 * and exits.  A bind just goes.  The root stays, and so does a file
 * system shown by a bind.
 */
static long do_unmount(const char *path, bool force)
{
	struct mount *mp = NULL;
	long err = -EINVAL;

	if (strcmp(path, "/") == 0)
		return -EBUSY;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < MAX_MOUNTS && !mp; i++)
		if (mounts[i] && strcmp(mounts[i]->path, path) == 0)
			mp = mounts[i];
	for (int j = 0; j < MAX_MOUNTS && mp; j++)
		if (mounts[j] && mounts[j] != mp &&
		    (mounts[j]->under == mp || (mounts[j]->len > mp->len && below(mounts[j]->path, mp))))
			mp = NULL, err = -EBUSY;        /* something is mounted inside, or shows it */
	if (mp)
		mp->refs++;
	pthread_mutex_unlock(&lock);
	if (!mp)
		return err;

	if (mp->fs) {
		struct ipc_msg m = { .tag = VFS_UNMOUNT, .w = { force } };
		long r = ipc_call(mp->fs, &m);
		if (r == 0 && (long)m.w[0] < 0) {
			put(mp);
			return m.w[0];  /* (a dead file system just goes) */
		}
	}
	/* Out of the table; requests under way still hold it. */
	bool removed = false;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < MAX_MOUNTS; i++)
		if (mounts[i] == mp)
			mounts[i] = NULL, removed = true;
	pthread_mutex_unlock(&lock);
	if (removed)
		put(mp);                /* the table's reference */
	put(mp);
	return 0;
}

/*
 * Pass a request on to a file system, with the client's credentials in
 * front of the path.  The reply goes back as it is: a handle moves on,
 * and bulk data (a struct io_stat, say) is copied.  (Its buffers are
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

	memcpy(out, cr, sizeof(*cr));
	memcpy(out + sizeof(*cr), rel, rellen);
	*reply = (struct ipc_msg){ .tag = label, .w = { req->w[0], req->w[1], req->w[2] },
				   .sbuf = out, .slen = sizeof(*cr) + rellen,
				   .rbuf = &in, .rmax = sizeof(in) };
	long r = ipc_call(mp->fs, reply);
	if (r < 0)
		return r;
	reply->sbuf = reply->rlen ? &in : NULL;
	reply->slen = reply->rlen;
	reply->tag &= IPC_TAG_HANDLE;
	return reply->w[0];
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
static long path_request(uint32_t label, char *buf, size_t len, const struct ipc_msg *req,
			 const struct cred *cr, struct ipc_msg *reply)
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
			if (!(mp[i] = resolve(path[i], rel[i], &rest[i])))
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
			r = forward(mp[0], label, out, n, req, cr, reply);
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

static long vfs_request(struct ipc_msg *req, char *buf, const struct cred *cr,
			struct ipc_msg *reply)
{
	uint32_t label = IPC_LABEL(req->tag);

	buf[req->rlen] = '\0';
	switch (label) {
	case VFS_MOUNT:
		if (cr->uid != 0)
			return -EPERM;
		if (!(req->tag & IPC_TAG_HANDLE))
			return -EINVAL;
		return do_mount(buf, req->rlen, server_take_handle(req));
	case VFS_UNMOUNT:
		return cr->uid == 0 ? do_unmount(buf, req->w[0] == 1) : -EPERM;
	case VFS_BIND:
		return cr->uid == 0 ? do_bind(buf, req->rlen, cr) : -EPERM;
	case VFS_MOUNTS: {
		uint64_t i = req->w[0], n = 0;
		long r = -ENOENT;
		pthread_mutex_lock(&lock);
		for (int j = 0; j < MAX_MOUNTS; j++) {
			if (!mounts[j] || n++ < i)
				continue;
			size_t l1 = mounts[j]->len + 1, l2 = strlen(mounts[j]->what);
			memcpy(buf, mounts[j]->path, l1);
			memcpy(buf + l1, mounts[j]->what, l2);
			reply->sbuf = buf;
			reply->slen = l1 + l2;
			r = 0;
			break;
		}
		pthread_mutex_unlock(&lock);
		return r;
	}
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
		return path_request(label, buf, req->rlen, req, cr, reply);
	default:
		return -ENOSYS;
	}
}

/* ------------------------------------------------------------ threads */

static int endpoint;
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

/* Every request is on behalf of its caller, whose credentials go along. */
static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	struct cred cr;
	long r;

	if (__atomic_sub_fetch(&idle, 1, __ATOMIC_SEQ_CST) == 0)
		add_worker();
	if (sys_ipc_cred(req->token, &cr) < 0)
		r = -ESRCH;
	else if (req->tag & IPC_TAG_TRUNCATED)
		r = -ENAMETOOLONG;
	else
		r = vfs_request(req, buf, &cr, reply);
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
