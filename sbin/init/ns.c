/*
 * The name service: a table from names to handles.  Servers register
 * the (badged) handles clients should use; lookups get a copy.  A lookup
 * may wait for a name that is not registered yet, which keeps the boot
 * order simple: clients can start before the servers they need.  A name
 * whose server has died goes, when next looked up or listed, so that a
 * lookup waits for the server init starts again (init.c) rather than
 * getting a dead handle.
 *
 * It is also a file system, mounted at /srv (share/doc/namespaces.md):
 * blk/sd0p1 is /srv/blk/sd0p1, and a name's parts before a slash are
 * directories, to list.  Processes reach the names through their
 * namespace: the VFS passes their NS_* requests on to whatever is
 * mounted at /srv for them.  The badges, then:
 *
 *   BADGE_SERVICE  NS_* requests straight from the caller, who the
 *                  kernel says it is (the VFS itself, started before
 *                  there was a namespace to give it);
 *   BADGE_MOUNT    the VFS's: requests with the caller's credentials and
 *                  the path within /srv in front, as for file systems;
 *   BADGE_CONTROL  the name "init": INIT_REBOOT, which ends the system
 *                  (root's to send).
 *
 * Opening a name gives the service's handle; a directory, a handle (one
 * badge for each, BADGE_DIR + its number) to read it with.
 *
 * The table is shared with init's boot thread, which registers the
 * servers it starts; a spinlock protects it.  Only root may register:
 * clients trust what they look up (the disks, the authentication
 * server), so a user must not be able to put a name there first.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "init.h"

#define NAME_MAX_LEN 64
#define BADGE_DIR    16         /* + the directory's number, in dirs[] */
#define MAX_DIRS     32
#define MAX_CHILDREN 64         /* names in one directory */

struct name {
	struct name *next;
	char name[NAME_MAX_LEN];
	int handle;
};

struct waiter {
	struct waiter *next;
	char name[NAME_MAX_LEN];
	uint64_t token;
};

static struct name *names;
static struct waiter *waiters;
static volatile int lock;
static char dirs[MAX_DIRS][NAME_MAX_LEN];       /* those opened, kept for good */
static int ndirs;
static int ns_endpoint;                         /* ours, unbadged: it mints */

static void acquire(void)
{
	while (__atomic_exchange_n(&lock, 1, __ATOMIC_ACQUIRE))
		sys_yield();
}

static void release(void)
{
	__atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
}

static struct name *find(const char *name)
{
	for (struct name *n = names; n; n = n->next)
		if (strcmp(n->name, name) == 0)
			return n;
	return NULL;
}

/* Is the name's server gone?  (Notifying it of nothing asks.) */
static bool dead(const struct name *n)
{
	return ipc_notify(n->handle, 0) == -EPIPE;
}

/* Forget names whose servers are gone; only name, if given.  (Locked.) */
static void prune(const char *name)
{
	for (struct name **np = &names; *np;) {
		struct name *n = *np;
		if ((!name || strcmp(n->name, name) == 0) && dead(n)) {
			*np = n->next;
			sys_handle_close(n->handle);
			free(n);
		} else {
			np = &n->next;
		}
	}
}

/* Answer with a copy of handle (the reply moves it to the caller). */
static void reply_handle(uint64_t token, int handle)
{
	struct ipc_msg m = { .tag = IPC_TAG_HANDLE, .w = { 0, 0, 0, sys_handle_dup(handle, 0) } };
	if ((int)m.w[3] < 0)
		m = (struct ipc_msg){ .w = { m.w[3] } };
	ipc_reply(token, &m);
}

/* Register (or replace) a name; takes over the handle. */
void ns_add(const char *name, size_t len, int handle)
{
	char key[NAME_MAX_LEN];

	if (len >= sizeof(key)) {
		sys_handle_close(handle);
		return;
	}
	memcpy(key, name, len);
	key[len] = '\0';

	acquire();
	struct name *n = find(key);
	if (n) {
		sys_handle_close(n->handle);
	} else if ((n = calloc(1, sizeof(*n)))) {
		strcpy(n->name, key);
		n->next = names;
		names = n;
	} else {
		release();
		sys_handle_close(handle);
		return;
	}
	n->handle = handle;

	/* Answer everyone who was waiting for this name. */
	for (struct waiter **wp = &waiters; *wp;) {
		struct waiter *w = *wp;
		if (strcmp(w->name, key) == 0) {
			reply_handle(w->token, handle);
			*wp = w->next;
			free(w);
		} else {
			wp = &w->next;
		}
	}
	release();
}

/* A handle to the named service in the reply, or SERVER_DEFER until it appears. */
static long lookup(const char *key, bool wait, uint64_t token, struct ipc_msg *reply)
{
	long r = 0;

	acquire();
	prune(key);
	struct name *n = find(key);
	if (n) {
		/* A copy, since the name may be replaced before we reply. */
		int h = sys_handle_dup(n->handle, 0);
		if (h < 0) {
			r = h;
		} else {
			reply->tag = IPC_TAG_HANDLE;
			reply->w[3] = h;
		}
	} else if (wait) {
		struct waiter *w = calloc(1, sizeof(*w));
		if (w) {
			strcpy(w->name, key);
			w->token = token;
			w->next = waiters;
			waiters = w;
			r = SERVER_DEFER;
		} else {
			r = -ENOMEM;
		}
	} else {
		r = -ENOENT;
	}
	release();
	return r;
}

/* The i-th name (in no particular order), for listings. */
static long list(uint64_t i, struct ipc_msg *reply)
{
	static char out[NAME_MAX_LEN];
	long r = -ENOENT;

	acquire();
	if (i == 0)
		prune(NULL);
	for (struct name *n = names; n; n = n->next) {
		if (i-- == 0) {
			strcpy(out, n->name);
			reply->sbuf = out;
			reply->slen = strlen(out);
			r = 0;
			break;
		}
	}
	release();
	return r;
}

static bool caller_is_root(uint64_t token)
{
	struct cred cr;
	return sys_ipc_cred(token, &cr) >= 0 && cred_is_root(&cr);
}

/* -------------------------------------------------------- the file system */

/* Is name below directory dir ("": the top)?  Then where its part there starts. */
static const char *below(const char *name, const char *dir)
{
	size_t len = strlen(dir);
	if (!len)
		return name;
	return strncmp(name, dir, len) == 0 && name[len] == '/' ? name + len + 1 : NULL;
}

/* Is path a directory: the top, or the start of a name before a slash? */
static bool is_dir(const char *path)
{
	if (!*path)
		return true;
	for (struct name *n = names; n; n = n->next)
		if (below(n->name, path))
			return true;
	return false;
}

/* What path is: 0 none, S_IFDIR, or S_IFSOCK (a name).  (Locked.) */
static unsigned kind(const char *path)
{
	return find(path) ? S_IFSOCK : is_dir(path) ? S_IFDIR : 0;
}

static void fill_stat(struct io_stat *st, const char *path, unsigned type)
{
	uint64_t ino = 5381;
	for (const char *c = path; *c; c++)
		ino = ino * 33 + (unsigned char)*c;
	*st = (struct io_stat){ .ino = ino, .nlink = type == S_IFDIR ? 2 : 1, .blksize = 512,
				.mode = type | (type == S_IFDIR ? 0555 : 0666) };
}

static long do_stat(const char *path, struct ipc_msg *reply)
{
	static struct io_stat st;
	acquire();
	unsigned type = kind(path);
	release();
	if (!type)
		return -ENOENT;
	fill_stat(&st, path, type);
	reply->sbuf = &st;
	reply->slen = sizeof(st);
	return 0;
}

/* Open a name (its service's handle) or a directory (one to read it with). */
static long do_open(const char *path, int flags, struct ipc_msg *reply)
{
	long r = -ENOENT;
	int h = -1;

	acquire();
	prune(path);
	struct name *n = find(path);
	if (n && (flags & O_DIRECTORY)) {
		r = -ENOTDIR;
	} else if (n) {
		h = sys_handle_dup(n->handle, 0);
	} else if (is_dir(path)) {
		int d = 0;
		while (d < ndirs && strcmp(dirs[d], path) != 0)
			d++;
		if (d == ndirs && ndirs < MAX_DIRS)
			strcpy(dirs[ndirs++], path);
		r = d < ndirs ? 0 : -ENFILE;
		if (r == 0)
			h = sys_handle_dup(ns_endpoint, BADGE_DIR + d);
	}
	release();
	if (h < 0)
		return r < 0 ? r : h;
	reply->tag = IPC_TAG_HANDLE;
	reply->w[3] = h;
	return 0;
}

/* FILE_READDIR on directory d: from the cookie-th entry, as many as fit. */
static long read_dir(int d, uint64_t cookie, size_t max, struct ipc_msg *reply)
{
	static char out[IPC_MAX_BULK];
	char children[MAX_CHILDREN][NAME_MAX_LEN];
	bool sub[MAX_CHILDREN];
	int nchildren = 0;
	size_t len = 0;

	acquire();
	if (cookie == 0)
		prune(NULL);
	for (struct name *n = names; n; n = n->next) {
		const char *part = below(n->name, dirs[d]);
		if (!part)
			continue;
		size_t plen = strcspn(part, "/");
		int c = 0;
		while (c < nchildren && (strlen(children[c]) != plen ||
					 strncmp(children[c], part, plen) != 0))
			c++;
		if (c == nchildren && nchildren < MAX_CHILDREN) {
			memcpy(children[c], part, plen);
			children[c][plen] = '\0';
			sub[nchildren++] = part[plen] == '/';
		}
	}
	release();

	if (max > sizeof(out))
		max = sizeof(out);
	uint64_t i = cookie;
	for (; i < (uint64_t)nchildren; i++) {
		size_t nlen = strlen(children[i]);
		size_t reclen = (sizeof(struct io_dirent) + nlen + 7) & ~(size_t)7;
		if (len + reclen > max)
			break;
		struct io_dirent *e = (struct io_dirent *)(out + len);
		*e = (struct io_dirent){ .ino = i + 1, .reclen = reclen, .namelen = nlen,
					 .type = sub[i] ? DT_DIR : DT_SOCK };
		memcpy(e->name, children[i], nlen);
		len += reclen;
	}
	reply->sbuf = out;
	reply->slen = len;
	reply->w[1] = i;
	return 0;
}

/* A request on a directory's handle. */
static long dir_request(int d, struct ipc_msg *req, struct ipc_msg *reply)
{
	static struct io_stat st;

	if (d < 0 || d >= ndirs)
		return -EBADF;
	switch (IPC_LABEL(req->tag)) {
	case FILE_READDIR:
		return read_dir(d, req->w[0], req->w[1], reply);
	case FILE_STAT:
		fill_stat(&st, dirs[d], S_IFDIR);
		reply->sbuf = &st;
		reply->slen = sizeof(st);
		return 0;
	case FILE_CLOSE:
		return 0;               /* (nothing kept for an open directory) */
	case FILE_READ:
	case FILE_WRITE:
		return -EISDIR;
	default:
		return -ENOSYS;
	}
}

/*
 * A request from the VFS: the caller's credentials, then the path within
 * /srv (NS_*: the name), in buf (len bytes), which we terminate.
 */
static long mount_request(struct ipc_msg *req, char *buf, size_t len, struct ipc_msg *reply)
{
	static struct io_statvfs sv = { .bsize = 512, .frsize = 512, .namemax = NAME_MAX_LEN - 1 };
	struct cred cr;

	if (len < sizeof(cr))
		return -EINVAL;
	memcpy(&cr, buf, sizeof(cr));
	char *path = buf + sizeof(cr);
	switch (IPC_LABEL(req->tag)) {
	case NS_REGISTER:
		if (!cred_is_root(&cr))
			return -EPERM;
		if (!(req->tag & IPC_TAG_HANDLE))
			return -EINVAL;
		ns_add(path, strlen(path), server_take_handle(req));
		return 0;
	case NS_LOOKUP:
		return lookup(path, req->w[0], req->token, reply);
	case NS_LIST:
		return list(req->w[0], reply);
	case VFS_STAT:
	case VFS_LSTAT:
		return do_stat(path, reply);
	case VFS_OPEN:
		return do_open(path, req->w[0], reply);
	case VFS_STATFS:
		reply->sbuf = &sv;
		reply->slen = sizeof(sv);
		return 0;
	case VFS_UNMOUNT:
		return 0;               /* (at shutdown: nothing to write back) */
	case VFS_READLINK:
		return -EINVAL;
	case VFS_MKDIR:
	case VFS_RMDIR:
	case VFS_UNLINK:
	case VFS_RENAME:
	case VFS_LINK:
	case VFS_SYMLINK:
	case VFS_CHMOD:
	case VFS_CHOWN:
	case VFS_UTIMES:
		return -EROFS;          /* (names come and go by NS_REGISTER) */
	default:
		return -ENOSYS;
	}
}

/* Bulk data: a name, or the VFS's credentials and path; we terminate it. */
static long request(struct ipc_msg *req, void *data, struct ipc_msg *reply)
{
	char *buf = data;

	if (req->tag & IPC_TAG_TRUNCATED)
		return -ENAMETOOLONG;
	buf[req->rlen] = '\0';
	if (req->badge == BADGE_MOUNT)
		return mount_request(req, buf, req->rlen, reply);
	if (req->badge >= BADGE_DIR)
		return dir_request(req->badge - BADGE_DIR, req, reply);
	if (req->badge == BADGE_CONTROL) {
		if (IPC_LABEL(req->tag) != INIT_REBOOT)
			return -ENOSYS;
		return caller_is_root(req->token) ? shutdown_system(req->w[0]) : -EPERM;
	}
	switch (IPC_LABEL(req->tag)) {
	case NS_REGISTER:
		if (!caller_is_root(req->token))
			return -EPERM;
		if (!(req->tag & IPC_TAG_HANDLE))
			return -EINVAL;
		ns_add(buf, req->rlen, server_take_handle(req));
		return 0;
	case NS_LOOKUP:
		return lookup(buf, req->w[0], req->token, reply);
	case NS_LIST:
		return list(req->w[0], reply);
	default:
		return -ENOSYS;
	}
}

void ns_init(int ep)
{
	ns_endpoint = ep;
}

void ns_serve(void)
{
	static char buf[sizeof(struct cred) + PATH_MAX + 1];
	server_run(ns_endpoint, buf, sizeof(buf) - 1, request);
}
