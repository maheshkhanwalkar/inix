/*
 * libfs: the server loop shared by file systems (see <inix/fs.h>).
 *
 * Badge BADGE_SERVICE (the handle the VFS holds) receives path requests;
 * every other badge is an open file, an index into the open file table.
 * Opening a file mints a new badged handle to our endpoint and moves it
 * to the caller.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <inix/bcache.h>
#include <inix/fs.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>

#define FIRST_BADGE 2

struct open_file {
	struct fs_node *node;       /* NULL: free slot */
	int flags;
	int refs;                   /* processes holding it (FILE_DUP/FILE_CLOSE) */
};

static const struct fs_ops *ops;
static int endpoint;
static struct open_file *files;
static size_t nfiles;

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

/* Returns a badge for a new open file, or -errno. */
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
	files[i] = (struct open_file){ n, flags, 1 };
	return i + FIRST_BADGE;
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
	if (badge < FIRST_BADGE || badge - FIRST_BADGE >= nfiles)
		return NULL;
	struct open_file *f = &files[badge - FIRST_BADGE];
	return f->node ? f : NULL;
}

/* ------------------------------------------------------- path requests */

static long do_open(const char *path, int flags, mode_t mode, struct ipc_msg *reply)
{
	struct fs_node *n;
	struct stat st;
	int err = ops->lookup(path, &n);

	if (err == -ENOENT && (flags & O_CREAT))
		err = ops->create ? ops->create(path, mode, &n) : -EROFS;
	else if (err == 0 && (flags & O_CREAT) && (flags & O_EXCL))
		err = -EEXIST;
	if (err)
		return err;
	if ((err = ops->stat(n, &st)))
		goto fail;
	if ((flags & O_DIRECTORY) && !S_ISDIR(st.st_mode)) {
		err = -ENOTDIR;
		goto fail;
	}
	if (S_ISDIR(st.st_mode) && (flags & O_ACCMODE) != O_RDONLY) {
		err = -EISDIR;
		goto fail;
	}
	if ((flags & O_ACCMODE) != O_RDONLY && !ops->write) {
		err = -EROFS;
		goto fail;
	}
	if ((flags & O_TRUNC) && (flags & O_ACCMODE) != O_RDONLY &&
	    (err = ops->truncate ? ops->truncate(n, 0) : -EROFS))
		goto fail;

	long badge = file_new(n, flags);
	if (badge < 0) {
		err = badge;
		goto fail;
	}
	int h = sys_handle_dup(endpoint, badge);
	if (h < 0) {
		files[badge - FIRST_BADGE].node = NULL;
		err = h;
		goto fail;
	}
	reply->tag = IPC_TAG_HANDLE;
	reply->w[3] = h;
	return 0;
fail:
	put(n);
	return err;
}

/*
 * Requests get the message received in 'req' (bulk data in buf) and
 * build their answer in 'reply'; the result goes into reply->w[0].
 */
static long path_request(const struct ipc_msg *req, char *buf, struct ipc_msg *reply)
{
	char *path = buf, *path2;

	buf[req->rlen] = '\0';
	switch (IPC_LABEL(req->tag)) {
	case VFS_OPEN:
		return do_open(path, req->w[0], req->w[1], reply);
	case VFS_MKDIR:
		return ops->mkdir ? ops->mkdir(path, req->w[1]) : -EROFS;
	case VFS_UNLINK:
		return ops->unlink ? ops->unlink(path) : -EROFS;
	case VFS_RMDIR:
		return ops->rmdir ? ops->rmdir(path) : -EROFS;
	case VFS_RENAME:
		path2 = path + strlen(path) + 1;
		if (path2 > buf + req->rlen)
			return -EINVAL;
		return ops->rename ? ops->rename(path, path2) : -EROFS;
	default:
		return -ENOSYS;
	}
}

/* ------------------------------------------------------- file requests */

static long file_request(struct open_file *f, const struct ipc_msg *req, char *buf,
			 struct ipc_msg *reply)
{
	static struct stat st;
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
	case FILE_STAT:
		if ((r = ops->stat(f->node, &st)))
			return r;
		reply->sbuf = &st;
		reply->slen = sizeof(st);
		return 0;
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
	case FILE_DUP:
		f->refs++;
		return 0;
	case FILE_CLOSE:
		if (--f->refs == 0) {
			put(f->node);
			f->node = NULL;
		}
		return 0;
	case FILE_IOCTL:
		return -ENOTTY;
	default:
		return -ENOSYS;
	}
}

/* Does the request modify the file system (so it must be synced)? */
static bool modifies(const struct ipc_msg *req)
{
	switch (IPC_LABEL(req->tag)) {
	case VFS_OPEN:
		return req->badge == BADGE_SERVICE && (req->w[0] & (O_CREAT | O_TRUNC));
	case VFS_MKDIR: case VFS_UNLINK: case VFS_RMDIR: case VFS_RENAME:
		return req->badge == BADGE_SERVICE;
	case FILE_WRITE: case FILE_TRUNCATE:
		return req->badge != BADGE_SERVICE;
	default:
		return false;
	}
}

void fs_serve(const struct fs_ops *fs_ops)
{
	static char buf[IPC_MAX_BULK + 1];
	struct ipc_msg m = { 0 };
	uint64_t token = 0;

	ops = fs_ops;
	endpoint = sys_endpoint_create();
	if (endpoint < 0 || server_announce(endpoint) < 0)
		exit(1);

	for (;;) {
		if (server_reply_recv(token, endpoint, &m, buf, IPC_MAX_BULK) < 0) {
			token = 0;
			m = (struct ipc_msg){ 0 };
			continue;
		}
		token = m.token;

		struct ipc_msg req = m;
		struct open_file *f;
		m = (struct ipc_msg){ 0 };
		if (req.tag & IPC_TAG_HANDLE) {
			sys_handle_close(req.w[3]);     /* we never take handles */
			m.w[0] = -EINVAL;
		} else if (req.badge == BADGE_SERVICE && IPC_LABEL(req.tag) == VFS_UNMOUNT) {
			/* Write everything back and go, unless files are open. */
			long r = open_files() ? -EBUSY : ops->unmount ? ops->unmount() : 0;
			if (r == 0 && ops->sync)
				r = ops->sync();
			if (r == 0)
				r = bsync();
			m.w[0] = r;
			if (r == 0) {
				ipc_reply(token, &m);
				exit(0);
			}
		} else if (req.badge == BADGE_SERVICE) {
			m.w[0] = path_request(&req, buf, &m);
		} else if ((f = file_get(req.badge))) {
			m.w[0] = file_request(f, &req, buf, &m);
		} else {
			m.w[0] = -EBADF;
		}
		if (ops->sync && modifies(&req)) {
			int r = ops->sync();
			if (r < 0 && (long)m.w[0] >= 0)
				m.w[0] = r;
		}
	}
}
