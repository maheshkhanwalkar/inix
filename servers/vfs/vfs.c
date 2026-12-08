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
 */
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <sys/stat.h>
#include <sys/ucred.h>

#define MAX_MOUNTS 32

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
};

static struct mount mounts[MAX_MOUNTS];

static bool in_use(const struct mount *mp)
{
	return mp->fs || mp->under;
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
 * Find the file system for path.  rel (PATH_MAX bytes) gets the path
 * within it; *top is set if path is a mount point itself.
 */
static struct mount *resolve(const char *path, char *rel, bool *top)
{
	struct mount *best = NULL;

	for (int i = 0; i < MAX_MOUNTS; i++)
		if (in_use(&mounts[i]) && below(path, &mounts[i]) &&
		    (!best || mounts[i].len > best->len))
			best = &mounts[i];
	if (!best)
		return NULL;
	const char *rest = path + best->len;
	while (*rest == '/')
		rest++;
	*top = *rest == '\0';
	if (!best->under) {
		strlcpy(rel, rest, PATH_MAX);
		return best;
	}
	const char *sep = *best->sub && *rest ? "/" : "";
	if ((size_t)snprintf(rel, PATH_MAX, "%s%s%s", best->sub, sep, rest) >= PATH_MAX)
		return NULL;
	return best->under;
}

/* A free table entry for mount point 'path', or NULL with *err set. */
static struct mount *new_mount(const char *path, long *err)
{
	struct mount *free_slot = NULL;

	*err = -EINVAL;
	if (path[0] != '/')
		return NULL;
	for (int i = 0; i < MAX_MOUNTS; i++) {
		if (in_use(&mounts[i]) && strcmp(mounts[i].path, path) == 0) {
			*err = -EBUSY;
			return NULL;
		}
		if (!in_use(&mounts[i]) && !free_slot)
			free_slot = &mounts[i];
	}
	*err = -ENOSPC;
	if (free_slot) {
		*free_slot = (struct mount){ .len = strlen(path) };
		strlcpy(free_slot->path, path, sizeof(free_slot->path));
	}
	return free_slot;
}

static long do_mount(char *buf, size_t len, int fs)
{
	const char *what = memchr(buf, '\0', len) ? buf + strlen(buf) + 1 : "";
	long err;
	struct mount *mp = new_mount(buf, &err);

	if (!mp) {
		sys_handle_close(fs);
		return err;
	}
	strlcpy(mp->what, what < buf + len ? what : "", sizeof(mp->what));
	mp->fs = fs;
	return 0;
}

static long forward(struct mount *mp, uint32_t label, const char *rel, size_t rellen,
		    const struct ipc_msg *req, const struct ucred *cr, struct ipc_msg *reply);

/* Show directory 'target' again at 'path' (bulk "path\0target"). */
static long do_bind(char *buf, size_t len, const struct ucred *cr)
{
	char *path = buf, *target = buf + strlen(buf) + 1, sub[PATH_MAX];
	struct ipc_msg req = { 0 }, reply;
	bool top;
	long err;

	if (target >= buf + len)
		return -EINVAL;
	struct mount *under = resolve(target, sub, &top);
	if (!under)
		return -ENOENT;
	/* It must be a directory the caller can reach. */
	if ((err = forward(under, VFS_STAT, sub, strlen(sub), &req, cr, &reply)) < 0)
		return err;
	if (reply.slen != sizeof(struct stat) || !S_ISDIR(((const struct stat *)reply.sbuf)->st_mode))
		return -ENOTDIR;

	struct mount *mp = new_mount(path, &err);
	if (!mp)
		return err;
	mp->under = under;
	strlcpy(mp->sub, sub, sizeof(mp->sub));
	strlcpy(mp->what, target, sizeof(mp->what));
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
	if (strcmp(path, "/") == 0)
		return -EBUSY;
	for (int i = 0; i < MAX_MOUNTS; i++) {
		struct mount *mp = &mounts[i];
		if (!in_use(mp) || strcmp(mp->path, path) != 0)
			continue;
		for (int j = 0; j < MAX_MOUNTS; j++)
			if (j != i && in_use(&mounts[j]) &&
			    (mounts[j].under == mp ||
			     (mounts[j].len > mp->len && below(mounts[j].path, mp))))
				return -EBUSY;  /* something is mounted inside, or shows it */
		if (mp->fs) {
			struct ipc_msg m = { .tag = VFS_UNMOUNT, .w = { force } };
			long r = ipc_call(mp->fs, &m);
			if (r == 0 && (long)m.w[0] < 0)
				return m.w[0];  /* (a dead file system just goes) */
			sys_handle_close(mp->fs);
		}
		*mp = (struct mount){ 0 };
		return 0;
	}
	return -EINVAL;
}

/*
 * Pass a request on to a file system, with the client's credentials in
 * front of the path.  The reply goes back as it is: a handle moves on,
 * and bulk data (a struct stat) is copied.
 */
static long forward(struct mount *mp, uint32_t label, const char *rel, size_t rellen,
		    const struct ipc_msg *req, const struct ucred *cr, struct ipc_msg *reply)
{
	static char out[sizeof(struct ucred) + 2 * PATH_MAX];
	static struct stat in;

	memcpy(out, cr, sizeof(*cr));
	memcpy(out + sizeof(*cr), rel, rellen);
	*reply = (struct ipc_msg){ .tag = label, .w = { req->w[0], req->w[1] },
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

static long rename_request(char *buf, size_t len, const struct ucred *cr,
			   struct ipc_msg *reply)
{
	char *from = buf, *to = buf + strlen(buf) + 1;
	static char rfrom[PATH_MAX], rto[PATH_MAX], rel[2 * PATH_MAX];
	bool top_from, top_to;

	if (to >= buf + len)
		return -EINVAL;
	struct mount *a = resolve(from, rfrom, &top_from), *b = resolve(to, rto, &top_to);
	if (!a || !b)
		return -ENOENT;
	if (top_from || top_to)
		return -EBUSY;
	if (a != b)
		return -EXDEV;
	size_t n1 = strlen(rfrom) + 1, n2 = strlen(rto);
	memcpy(rel, rfrom, n1);
	memcpy(rel + n1, rto, n2);
	struct ipc_msg req = { 0 };
	return forward(a, VFS_RENAME, rel, n1 + n2, &req, cr, reply);
}

static long request(struct ipc_msg *req, char *buf, const struct ucred *cr,
		    struct ipc_msg *reply)
{
	uint32_t label = IPC_LABEL(req->tag);
	static char rel[PATH_MAX];
	bool top;

	buf[req->rlen] = '\0';
	switch (label) {
	case VFS_MOUNT:
		if (!(req->tag & IPC_TAG_HANDLE))
			return -EINVAL;
		if (cr->uid != 0) {
			sys_handle_close(req->w[3]);
			return -EPERM;
		}
		return do_mount(buf, req->rlen, req->w[3]);
	case VFS_UNMOUNT:
		return cr->uid == 0 ? do_unmount(buf, req->w[0] == 1) : -EPERM;
	case VFS_BIND:
		return cr->uid == 0 ? do_bind(buf, req->rlen, cr) : -EPERM;
	case VFS_MOUNTS: {
		uint64_t i = req->w[0], n = 0;
		for (int j = 0; j < MAX_MOUNTS; j++) {
			if (!in_use(&mounts[j]) || n++ < i)
				continue;
			size_t l1 = mounts[j].len + 1, l2 = strlen(mounts[j].what);
			memcpy(buf, mounts[j].path, l1);
			memcpy(buf + l1, mounts[j].what, l2);
			reply->sbuf = buf;
			reply->slen = l1 + l2;
			return 0;
		}
		return -ENOENT;
	}
	case VFS_RENAME:
		return rename_request(buf, req->rlen, cr, reply);
	case VFS_STAT:
	case VFS_CHMOD:
	case VFS_CHOWN:
	case VFS_OPEN:
	case VFS_MKDIR:
	case VFS_RMDIR:
	case VFS_UNLINK: {
		struct mount *mp = resolve(buf, rel, &top);
		if (!mp)
			return -ENOENT;
		if (top && (label == VFS_MKDIR || label == VFS_RMDIR || label == VFS_UNLINK))
			return -EBUSY;      /* the mount point itself */
		return forward(mp, label, rel, strlen(rel), req, cr, reply);
	}
	default:
		if (req->tag & IPC_TAG_HANDLE)
			sys_handle_close(req->w[3]);
		return -ENOSYS;
	}
}

int main(void)
{
	static char buf[2 * PATH_MAX + 1];
	struct ipc_msg m = { 0 };
	uint64_t token = 0;
	int ep = sys_endpoint_create();

	if (ep < 0 || server_announce(ep) < 0)
		return 1;
	for (;;) {
		if (server_reply_recv(token, ep, &m, buf, sizeof(buf) - 1) < 0) {
			token = 0;
			m = (struct ipc_msg){ 0 };
			continue;
		}
		token = m.token;
		struct ipc_msg req = m;
		struct ucred cr;
		m = (struct ipc_msg){ 0 };
		if (sys_ipc_cred(token, &cr) < 0) {
			if (req.tag & IPC_TAG_HANDLE)
				sys_handle_close(req.w[3]);
			m.w[0] = -ESRCH;
			continue;
		}
		if (req.tag & IPC_TAG_TRUNCATED) {
			if (req.tag & IPC_TAG_HANDLE)
				sys_handle_close(req.w[3]);
			m.w[0] = -ENAMETOOLONG;
			continue;
		}
		m.w[0] = request(&req, buf, &cr, &m);
	}
}
