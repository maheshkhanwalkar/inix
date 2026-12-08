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
#include <stdlib.h>
#include <string.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <sys/stat.h>
#include <sys/ucred.h>

#define MAX_MOUNTS 32

struct mount {
	char path[PATH_MAX];        /* "/" or "/a/b": no trailing slash */
	size_t len;
	char what[64];              /* description, for listings */
	int fs;                     /* handle to the file system (0: free) */
};

static struct mount mounts[MAX_MOUNTS];

/* Is 'path' at or below mount point 'mp'? */
static bool below(const char *path, const struct mount *mp)
{
	if (mp->len == 1)
		return path[0] == '/';
	return strncmp(path, mp->path, mp->len) == 0 &&
	       (path[mp->len] == '/' || path[mp->len] == '\0');
}

/* Find the file system for path; *rel is set to the path inside it. */
static struct mount *resolve(const char *path, const char **rel)
{
	struct mount *best = NULL;

	for (int i = 0; i < MAX_MOUNTS; i++)
		if (mounts[i].fs && below(path, &mounts[i]) &&
		    (!best || mounts[i].len > best->len))
			best = &mounts[i];
	if (best) {
		*rel = path + best->len;
		while (**rel == '/')
			(*rel)++;
	}
	return best;
}

static long do_mount(char *buf, size_t len, int fs)
{
	const char *what = memchr(buf, '\0', len) ? buf + strlen(buf) + 1 : "";
	struct mount *free_slot = NULL;

	if (buf[0] != '/') {
		sys_handle_close(fs);
		return -EINVAL;
	}
	for (int i = 0; i < MAX_MOUNTS; i++) {
		if (mounts[i].fs && strcmp(mounts[i].path, buf) == 0) {
			sys_handle_close(fs);
			return -EBUSY;
		}
		if (!mounts[i].fs && !free_slot)
			free_slot = &mounts[i];
	}
	if (!free_slot) {
		sys_handle_close(fs);
		return -ENOSPC;
	}
	strlcpy(free_slot->path, buf, sizeof(free_slot->path));
	free_slot->len = strlen(free_slot->path);
	strlcpy(free_slot->what, what < buf + len ? what : "", sizeof(free_slot->what));
	free_slot->fs = fs;
	return 0;
}

/*
 * Unmount: the file system is asked first, and refuses while files are
 * open; otherwise it writes everything back and exits.  The root stays.
 */
static long do_unmount(const char *path)
{
	if (strcmp(path, "/") == 0)
		return -EBUSY;
	for (int i = 0; i < MAX_MOUNTS; i++) {
		if (mounts[i].fs && strcmp(mounts[i].path, path) == 0) {
			for (int j = 0; j < MAX_MOUNTS; j++)
				if (j != i && mounts[j].fs && mounts[j].len > mounts[i].len &&
				    below(mounts[j].path, &mounts[i]))
					return -EBUSY;      /* something is mounted inside */
			struct ipc_msg m = { .tag = VFS_UNMOUNT };
			long r = ipc_call(mounts[i].fs, &m);
			if (r == 0 && (long)m.w[0] < 0)
				return m.w[0];          /* (a dead file system just goes) */
			sys_handle_close(mounts[i].fs);
			mounts[i].fs = 0;
			return 0;
		}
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
	const char *rfrom, *rto;
	char rel[2 * PATH_MAX];

	if (to >= buf + len)
		return -EINVAL;
	struct mount *a = resolve(from, &rfrom), *b = resolve(to, &rto);
	if (!a || !b)
		return -ENOENT;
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
	const char *rel;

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
		return cr->uid == 0 ? do_unmount(buf) : -EPERM;
	case VFS_MOUNTS: {
		uint64_t i = req->w[0], n = 0;
		for (int j = 0; j < MAX_MOUNTS; j++) {
			if (!mounts[j].fs || n++ < i)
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
		struct mount *mp = resolve(buf, &rel);
		if (!mp)
			return -ENOENT;
		if (*rel == '\0' && (label == VFS_MKDIR || label == VFS_RMDIR || label == VFS_UNLINK))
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
