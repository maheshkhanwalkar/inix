/*
 * 9p: a directory of the host, shared with a virtual machine (QEMU's
 * -virtfs, virtio-9p-pci), as a file system: mount -t 9p tag dir.
 *
 * The device is a virtio one (type 9) whose single queue carries 9P
 * messages, the protocol of Plan 9's file servers, in the dialect Linux
 * speaks (9P2000.L: Linux's open flags, errors, attributes and calls).
 * A request is a T-message the device reads and room for the R-message
 * it writes back; the reply to each is waited for before the next is
 * sent, as libfs serves us one request at a time.  The device is the
 * one whose mount tag (its configuration) is the one given.
 *
 * 9P names files by fids: numbers the client picks, each made to stand
 * for a file by walking from another (Twalk) and given back by clunking
 * (Tclunk).  The share's root is a fid of its own (Tattach); each node
 * libfs looks up is a fid walked to from the root by its path, clunked
 * when libfs puts the node.  A fid that is opened (Tlopen, Tlcreate) can
 * no longer be walked from, so reading and writing go through fids of
 * their own, made from the node's on first use and kept while it is
 * (one each for reading and writing, as libfs asks).  A symbolic link is
 * read with Treadlink; a directory with Treaddir, whose offsets are
 * libfs's cookies.
 *
 * Who may do what is libfs's to say (from what Tgetattr says of each
 * file).  On the host, what is done is done as QEMU's user, and with
 * QEMU's security_model=none files keep their host owners, which a
 * chown here cannot change (EPERM).  Writes go to the host's files as
 * they are made: there is nothing to commit.
 *
 * Plan 9's 9P: "Plan 9 Programmer's Manual", section 5; 9P2000.L:
 * QEMU's and Linux's v9fs documentation (diod's protocol.md); virtio:
 * "virtio-v1.2", 5.4.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <sys/stat.h>
#include <inix/fs.h>
#include <inix/pci.h>
#include <inix/virtio.h>

#define F_MOUNT_TAG             (1ull << 0)     /* the configuration has a tag */

#define MSIZE                   (128 * 1024)    /* the largest message, either way */
#define IOHDR                   24              /* Twrite's and Rread's headers, with room */
#define MAXWELEM                16              /* names in one Twalk */
#define NOFID                   0xffffffffu

/* 9P2000.L's messages (T, and R one more). */
enum {
	Tlerror = 6, Rlerror,
	Tstatfs = 8, Rstatfs,
	Tlopen = 12, Rlopen,
	Tlcreate = 14, Rlcreate,
	Tsymlink = 16, Rsymlink,
	Treadlink = 22, Rreadlink,
	Tgetattr = 24, Rgetattr,
	Tsetattr = 26, Rsetattr,
	Treaddir = 40, Rreaddir,
	Tfsync = 50, Rfsync,
	Tlink = 70, Rlink,
	Tmkdir = 72, Rmkdir,
	Trenameat = 74, Rrenameat,
	Tunlinkat = 76, Runlinkat,
	Tversion = 100, Rversion,
	Tattach = 104, Rattach,
	Twalk = 110, Rwalk,
	Tread = 116, Rread,
	Twrite = 118, Rwrite,
	Tclunk = 120, Rclunk,
};

#define GETATTR_BASIC           0x7ffull        /* mode ... blocks: what stat has */
#define SETATTR_MODE            0x1
#define SETATTR_UID             0x2
#define SETATTR_GID             0x4
#define SETATTR_SIZE            0x8
#define SETATTR_ATIME           0x10
#define SETATTR_MTIME           0x20
#define SETATTR_ATIME_SET       0x80
#define SETATTR_MTIME_SET       0x100
#define L_AT_REMOVEDIR          0x200

/* Linux's open flags, which Tlopen and Tlcreate take. */
#define L_O_RDONLY              0
#define L_O_WRONLY              1
#define L_O_RDWR                2
#define L_O_CREAT               0100
#define L_O_EXCL                0200
#define L_O_DIRECTORY           0200000

struct fs_node {
	uint32_t fid;                   /* walked to the file, never opened */
	uint32_t rfid, wfid;            /* opened for reading, writing: NOFID until used */
	uint32_t iounit;                /* the most one Tread or Twrite moves (0: ours) */
	char path[];                    /* from the root, as libfs gave it */
};

static struct virtio_dev dev;
static struct virtq q;
static uint8_t *tbuf, *rbuf;            /* the message out, and the reply */
static uint64_t tbuf_pa, rbuf_pa;
static uint32_t msize = MSIZE;
static uint32_t root_fid;
static bool readonly;

/* ----------------------------------------------------------- the fids */

/* Fids in use: a bit each, the first free one found by a scan. */
#define MAX_FIDS 4096
static uint64_t fid_used[MAX_FIDS / 64];

static uint32_t fid_new(void)
{
	for (unsigned i = 0; i < MAX_FIDS / 64; i++)
		if (~fid_used[i]) {
			unsigned b = __builtin_ctzll(~fid_used[i]);
			fid_used[i] |= 1ull << b;
			return i * 64 + b;
		}
	return NOFID;
}

static void fid_free(uint32_t fid)
{
	fid_used[fid / 64] &= ~(1ull << (fid % 64));
}

/* ------------------------------------------------------- the messages */

/* A message being built in tbuf, or taken apart from rbuf. */
struct msg {
	uint8_t *p, *end;
	bool bad;                       /* ran past the end */
};

static void put(struct msg *m, const void *v, size_t n)
{
	if (m->p + n > m->end) {
		m->bad = true;
		return;
	}
	memcpy(m->p, v, n);
	m->p += n;
}

static void put8(struct msg *m, uint8_t v) { put(m, &v, 1); }
static void put16(struct msg *m, uint16_t v) { put(m, &v, 2); }    /* (little endian, as 9P) */
static void put32(struct msg *m, uint32_t v) { put(m, &v, 4); }
static void put64(struct msg *m, uint64_t v) { put(m, &v, 8); }

static void put_str(struct msg *m, const char *s, size_t n)
{
	put16(m, n);
	put(m, s, n);
}

static void get(struct msg *m, void *v, size_t n)
{
	if (m->p + n > m->end) {
		m->bad = true;
		memset(v, 0, n);
		return;
	}
	memcpy(v, m->p, n);
	m->p += n;
}

static uint8_t get8(struct msg *m) { uint8_t v; get(m, &v, 1); return v; }
static uint16_t get16(struct msg *m) { uint16_t v; get(m, &v, 2); return v; }
static uint32_t get32(struct msg *m) { uint32_t v; get(m, &v, 4); return v; }
static uint64_t get64(struct msg *m) { uint64_t v; get(m, &v, 8); return v; }

/* A string, pointed at in the reply (not NUL-terminated): its length, or -1. */
static int get_str(struct msg *m, const char **s)
{
	uint16_t n = get16(m);
	if (m->bad || m->p + n > m->end) {
		m->bad = true;
		return -1;
	}
	*s = (const char *)m->p;
	m->p += n;
	return n;
}

struct qid {
	uint8_t type;
	uint32_t version;
	uint64_t path;
};

static struct qid get_qid(struct msg *m)
{
	struct qid q;
	q.type = get8(m);
	q.version = get32(m);
	q.path = get64(m);
	return q;
}

/* Start a T-message of the type: its header, the size filled in by rpc. */
static struct msg start(uint8_t type)
{
	struct msg m = { tbuf, tbuf + msize, false };
	put32(&m, 0);
	put8(&m, type);
	put16(&m, 0);           /* the tag: one request at a time */
	return m;
}

/*
 * Send the message and wait for its reply, which *r is set to take apart
 * (past its header): 0, or -errno (the server's, Rlerror's).
 */
static int rpc(struct msg *t, struct msg *r)
{
	if (t->bad)
		return -ENAMETOOLONG;   /* (a message too long: names, or data) */
	uint32_t size = t->p - tbuf;
	memcpy(tbuf, &size, 4);
	uint8_t type = tbuf[4];
	struct virtq_buf bufs[2] = { { tbuf_pa, size }, { rbuf_pa, msize } };
	static int token;
	if (virtq_add(&q, bufs, 1, 1, &token) < 0)
		return -EIO;
	virtq_kick(&q);
	uint32_t len;
	while (!virtq_used(&q, &len))
		virtio_wait(&dev, 0);
	uint32_t rsize;
	memcpy(&rsize, rbuf, 4);
	if (len < 7 || rsize < 7 || rsize > len)
		return -EIO;
	*r = (struct msg){ rbuf + 7, rbuf + rsize, false };
	if (rbuf[4] == Rlerror) {
		uint32_t e = get32(r);
		return e && !r->bad ? -(int)e : -EIO;
	}
	return rbuf[4] == type + 1 ? 0 : -EIO;
}

/* Calls whose reply has nothing we want. */
static int rpc_done(struct msg *t)
{
	struct msg r;
	return rpc(t, &r);
}

static void clunk(uint32_t fid)
{
	if (fid == NOFID)
		return;
	struct msg t = start(Tclunk);
	put32(&t, fid);
	rpc_done(&t);           /* (the fid is gone, answered either way) */
	fid_free(fid);
}

/*
 * Walk from fid to newfid by the n names of path (separated by '/'),
 * MAXWELEM at a time: 0, or -errno with newfid not made.
 */
static int walk(uint32_t fid, uint32_t newfid, const char *path, size_t len)
{
	const char *p = path, *end = path + len;
	uint32_t from = fid;
	do {
		struct msg t = start(Twalk);
		put32(&t, from);
		put32(&t, newfid);
		uint8_t *count = t.p;
		put16(&t, 0);
		uint16_t n = 0;
		while (p < end && n < MAXWELEM) {
			const char *slash = memchr(p, '/', end - p);
			size_t l = (slash ? slash : end) - p;
			if (l) {
				put_str(&t, p, l);
				n++;
			}
			p += l + (slash != NULL);
		}
		memcpy(count, &n, 2);
		struct msg r;
		int err = rpc(&t, &r);
		if (err == 0 && get16(&r) != n)
			err = -ENOENT;  /* (a name on the way was not there) */
		if (err) {
			if (from != fid)
				clunk(newfid);
			return err;
		}
		from = newfid;
	} while (p < end);
	return 0;
}

/* A fid for path (from the root: "" is the root itself): 0 or -errno. */
static int walk_path(const char *path, uint32_t *fid)
{
	uint32_t f = fid_new();
	if (f == NOFID)
		return -ENFILE;
	int err = walk(root_fid, f, path, strlen(path));
	if (err) {
		fid_free(f);
		return err;
	}
	*fid = f;
	return 0;
}

/* Split path into its directory's fid (walked to) and its last name. */
static int walk_parent(const char *path, uint32_t *dfid, const char **name)
{
	const char *slash = strrchr(path, '/');
	*name = slash ? slash + 1 : path;
	uint32_t f = fid_new();
	if (f == NOFID)
		return -ENFILE;
	int err = walk(root_fid, f, path, slash ? (size_t)(slash - path) : 0);
	if (err) {
		fid_free(f);
		return err;
	}
	*dfid = f;
	return 0;
}

/* ---------------------------------------------------------- the nodes */

static int p9_lookup(const char *path, struct fs_node **node)
{
	size_t n = strlen(path);
	struct fs_node *nd = malloc(sizeof(*nd) + n + 1);
	if (!nd)
		return -ENOMEM;
	int err = walk_path(path, &nd->fid);
	if (err) {
		free(nd);
		return err;
	}
	nd->rfid = nd->wfid = NOFID;
	nd->iounit = 0;
	memcpy(nd->path, path, n + 1);
	*node = nd;
	return 0;
}

static void p9_put(struct fs_node *nd)
{
	clunk(nd->rfid);
	clunk(nd->wfid);
	clunk(nd->fid);
	free(nd);
}

/* A fid of the node's opened with the flags (*fid, kept): 0 or -errno. */
static int open_fid(struct fs_node *nd, uint32_t *fid, uint32_t flags)
{
	if (*fid != NOFID)
		return 0;
	uint32_t f = fid_new();
	if (f == NOFID)
		return -ENFILE;
	int err = walk(nd->fid, f, "", 0);     /* (a copy of the node's) */
	if (err) {
		fid_free(f);
		return err;
	}
	struct msg t = start(Tlopen), r;
	put32(&t, f);
	put32(&t, flags);
	if ((err = rpc(&t, &r))) {
		clunk(f);
		return err;
	}
	get_qid(&r);
	uint32_t iounit = get32(&r);
	if (iounit && (!nd->iounit || iounit < nd->iounit))
		nd->iounit = iounit;
	*fid = f;
	return 0;
}

/* The most one Tread or Twrite of the node's moves. */
static uint32_t io_max(const struct fs_node *nd)
{
	uint32_t max = msize - IOHDR;
	return nd->iounit && nd->iounit < max ? nd->iounit : max;
}

static int p9_stat(struct fs_node *nd, struct stat *st)
{
	struct msg t = start(Tgetattr), r;
	put32(&t, nd->fid);
	put64(&t, GETATTR_BASIC);
	int err = rpc(&t, &r);
	if (err)
		return err;
	get64(&r);                      /* valid */
	struct qid qid = get_qid(&r);
	memset(st, 0, sizeof(*st));
	st->st_ino = qid.path;
	st->st_mode = get32(&r);
	st->st_uid = get32(&r);
	st->st_gid = get32(&r);
	st->st_nlink = get64(&r);
	st->st_rdev = get64(&r);
	st->st_size = get64(&r);
	st->st_blksize = get64(&r);
	st->st_blocks = get64(&r);
	st->st_atime = get64(&r);
	get64(&r);
	st->st_mtime = get64(&r);
	get64(&r);
	st->st_ctime = get64(&r);
	return r.bad ? -EIO : 0;
}

static ssize_t p9_read(struct fs_node *nd, off_t off, void *buf, size_t len)
{
	struct msg t, r;
	int err;

	if (len == 0)
		return 0;
	/* A link reads as its target (libfs's way with them). */
	struct stat st;
	if (nd->rfid == NOFID && (err = p9_stat(nd, &st)) == 0 && S_ISLNK(st.st_mode)) {
		t = start(Treadlink);
		put32(&t, nd->fid);
		if ((err = rpc(&t, &r)))
			return err;
		const char *target;
		int n = get_str(&r, &target);
		if (n < 0)
			return -EIO;
		if (off >= n)
			return 0;
		size_t give = (size_t)(n - off) < len ? (size_t)(n - off) : len;
		memcpy(buf, target + off, give);
		return give;
	}
	if ((err = open_fid(nd, &nd->rfid, L_O_RDONLY)))
		return err;
	size_t done = 0;
	while (done < len) {
		uint32_t want = len - done < io_max(nd) ? len - done : io_max(nd);
		t = start(Tread);
		put32(&t, nd->rfid);
		put64(&t, off + done);
		put32(&t, want);
		if ((err = rpc(&t, &r)))
			return done ? (ssize_t)done : err;
		uint32_t got = get32(&r);
		if (r.bad || got > want || r.p + got > r.end)
			return -EIO;
		memcpy((char *)buf + done, r.p, got);
		done += got;
		if (got < want)
			break;          /* the end */
	}
	return done;
}

static int p9_readdir(struct fs_node *nd, uint64_t *cookie, struct fs_dirbuf *b)
{
	int err = open_fid(nd, &nd->rfid, L_O_RDONLY | L_O_DIRECTORY);
	if (err)
		return err;
	for (;;) {
		struct msg t = start(Treaddir), r;
		put32(&t, nd->rfid);
		put64(&t, *cookie);
		put32(&t, io_max(nd));
		if ((err = rpc(&t, &r)))
			return err;
		uint32_t count = get32(&r);
		if (r.bad || r.p + count > r.end)
			return -EIO;
		if (count == 0)
			return 0;       /* the end */
		struct msg e = { r.p, r.p + count, false };
		while (e.p < e.end) {
			struct qid qid = get_qid(&e);
			uint64_t next = get64(&e);
			uint8_t type = get8(&e);
			const char *name;
			int n = get_str(&e, &name);
			if (e.bad || n < 0)
				return -EIO;
			if (!fs_dirbuf_add(b, qid.path, type, name, n))
				return 0;       /* full: on from this one next time */
			*cookie = next;
		}
	}
}

/* ---------------------------------------------------------- modifying */

static ssize_t p9_write(struct fs_node *nd, off_t off, const void *buf, size_t len)
{
	int err = open_fid(nd, &nd->wfid, L_O_WRONLY);
	if (err)
		return err;
	size_t done = 0;
	while (done < len) {
		uint32_t n = len - done < io_max(nd) ? len - done : io_max(nd);
		struct msg t = start(Twrite), r;
		put32(&t, nd->wfid);
		put64(&t, off + done);
		put32(&t, n);
		put(&t, (const char *)buf + done, n);
		if ((err = rpc(&t, &r)))
			return done ? (ssize_t)done : err;
		uint32_t wrote = get32(&r);
		if (r.bad || wrote > n)
			return -EIO;
		done += wrote;
		if (wrote < n)
			break;
	}
	return done;
}

/* Tsetattr with the fields that valid names. */
static int setattr(struct fs_node *nd, uint32_t valid, mode_t mode, uid_t uid, gid_t gid,
		   uint64_t size, time_t atime, time_t mtime)
{
	struct msg t = start(Tsetattr);
	put32(&t, nd->fid);
	put32(&t, valid);
	put32(&t, mode);
	put32(&t, uid);
	put32(&t, gid);
	put64(&t, size);
	put64(&t, atime);
	put64(&t, 0);
	put64(&t, mtime);
	put64(&t, 0);
	return rpc_done(&t);
}

static int p9_truncate(struct fs_node *nd, off_t len)
{
	return setattr(nd, SETATTR_SIZE, 0, 0, 0, len, 0, 0);
}

static int p9_chmod(struct fs_node *nd, mode_t mode)
{
	return setattr(nd, SETATTR_MODE, mode, 0, 0, 0, 0, 0);
}

static int p9_chown(struct fs_node *nd, uid_t uid, gid_t gid)
{
	return setattr(nd, SETATTR_UID | SETATTR_GID, 0, uid, gid, 0, 0, 0);
}

static int p9_utimes(struct fs_node *nd, time_t atime, time_t mtime)
{
	return setattr(nd, SETATTR_ATIME | SETATTR_ATIME_SET | SETATTR_MTIME | SETATTR_MTIME_SET,
		       0, 0, 0, 0, atime, mtime);
}

static int p9_create(const char *path, mode_t mode, uid_t uid, gid_t gid, struct fs_node **node)
{
	(void)uid;
	const char *name;
	uint32_t f;
	int err = walk_parent(path, &f, &name);
	if (err)
		return err;
	/* f, the directory's, becomes the new file's, opened (for writing). */
	struct msg t = start(Tlcreate), r;
	put32(&t, f);
	put_str(&t, name, strlen(name));
	put32(&t, L_O_RDWR | L_O_CREAT | L_O_EXCL);
	put32(&t, mode & 07777);
	put32(&t, gid);
	if ((err = rpc(&t, &r))) {
		clunk(f);
		return err;
	}
	if ((err = p9_lookup(path, node))) {
		clunk(f);
		return err;
	}
	get_qid(&r);
	(*node)->wfid = f;
	(*node)->iounit = get32(&r);
	return 0;
}

static int p9_mkdir(const char *path, mode_t mode, uid_t uid, gid_t gid)
{
	(void)uid;
	const char *name;
	uint32_t d;
	int err = walk_parent(path, &d, &name);
	if (err)
		return err;
	struct msg t = start(Tmkdir);
	put32(&t, d);
	put_str(&t, name, strlen(name));
	put32(&t, mode & 07777);
	put32(&t, gid);
	err = rpc_done(&t);
	clunk(d);
	return err;
}

static int unlinkat(const char *path, uint32_t flags)
{
	const char *name;
	uint32_t d;
	int err = walk_parent(path, &d, &name);
	if (err)
		return err;
	struct msg t = start(Tunlinkat);
	put32(&t, d);
	put_str(&t, name, strlen(name));
	put32(&t, flags);
	err = rpc_done(&t);
	clunk(d);
	return err;
}

static int p9_unlink(const char *path)
{
	return unlinkat(path, 0);
}

static int p9_rmdir(const char *path)
{
	return unlinkat(path, L_AT_REMOVEDIR);
}

static int p9_rename(const char *from, const char *to)
{
	const char *fname, *tname;
	uint32_t fd, td;
	int err = walk_parent(from, &fd, &fname);
	if (err)
		return err;
	if ((err = walk_parent(to, &td, &tname))) {
		clunk(fd);
		return err;
	}
	struct msg t = start(Trenameat);
	put32(&t, fd);
	put_str(&t, fname, strlen(fname));
	put32(&t, td);
	put_str(&t, tname, strlen(tname));
	err = rpc_done(&t);
	clunk(fd);
	clunk(td);
	return err;
}

static int p9_symlink(const char *path, const char *target, uid_t uid, gid_t gid)
{
	(void)uid;
	const char *name;
	uint32_t d;
	int err = walk_parent(path, &d, &name);
	if (err)
		return err;
	struct msg t = start(Tsymlink);
	put32(&t, d);
	put_str(&t, name, strlen(name));
	put_str(&t, target, strlen(target));
	put32(&t, gid);
	err = rpc_done(&t);
	clunk(d);
	return err;
}

static int p9_link(const char *from, const char *to)
{
	const char *name;
	uint32_t d, f;
	int err = walk_parent(to, &d, &name);
	if (err)
		return err;
	if ((err = walk_path(from, &f))) {
		clunk(d);
		return err;
	}
	struct msg t = start(Tlink);
	put32(&t, d);
	put32(&t, f);
	put_str(&t, name, strlen(name));
	err = rpc_done(&t);
	clunk(f);
	clunk(d);
	return err;
}

/* The host writes what it is given as it comes: nothing waits here. */
static int p9_sync(void)
{
	return 0;
}

static int p9_statfs(struct statvfs *sv)
{
	struct msg t = start(Tstatfs), r;
	put32(&t, root_fid);
	int err = rpc(&t, &r);
	if (err)
		return err;
	get32(&r);                      /* type */
	uint32_t bsize = get32(&r);
	sv->f_bsize = sv->f_frsize = bsize;
	sv->f_blocks = get64(&r);
	sv->f_bfree = get64(&r);
	sv->f_bavail = get64(&r);
	sv->f_files = get64(&r);
	sv->f_ffree = sv->f_favail = get64(&r);
	sv->f_fsid = get64(&r);
	sv->f_namemax = get32(&r);
	return r.bad ? -EIO : 0;
}

static struct fs_ops ops = {
	.lookup = p9_lookup, .put = p9_put, .stat = p9_stat, .read = p9_read,
	.readdir = p9_readdir, .sync = p9_sync, .statfs = p9_statfs,
};

/* ---------------------------------------------------------- the device */

/* The device's mount tag (its configuration: a length, and the name). */
static void device_tag(char *tag, size_t size)
{
	uint16_t n = *(volatile uint16_t *)dev.device;
	if (n >= size)
		n = size - 1;
	for (uint16_t i = 0; i < n; i++)
		tag[i] = dev.device[2 + i];
	tag[n] = 0;
}

/* Take the virtio-9p device whose tag is the one given: 0, or -errno. */
static int find_device(const char *want)
{
	while (virtio_find(VIRTIO_ID_9P, &dev)) {
		int err = virtio_init(&dev, F_MOUNT_TAG);
		char tag[64] = "";
		if (err == 0 && (dev.features & F_MOUNT_TAG))
			device_tag(tag, sizeof(tag));
		if (err == 0 && strcmp(tag, want) == 0)
			return 0;
		if (err == 0)
			virtio_fail(&dev);      /* (another's: left as found, reset) */
		pci_release(&dev.pci);
	}
	return -ENODEV;
}

/* Agree on the dialect and the message size, and attach to the share's root. */
static int attach(void)
{
	struct msg t = start(Tversion), r;
	put32(&t, MSIZE);
	put_str(&t, "9P2000.L", 8);
	tbuf[5] = tbuf[6] = 0xff;       /* (NOTAG) */
	int err = rpc(&t, &r);
	if (err)
		return err;
	uint32_t m = get32(&r);
	const char *version;
	int n = get_str(&r, &version);
	if (r.bad || n != 8 || memcmp(version, "9P2000.L", 8) != 0)
		return -EPROTONOSUPPORT;
	if (m < msize)
		msize = m;
	if (msize < 4096)
		return -EPROTO;

	root_fid = fid_new();
	t = start(Tattach);
	put32(&t, root_fid);
	put32(&t, NOFID);               /* (no authentication) */
	put_str(&t, "root", 4);
	put_str(&t, "", 0);
	put32(&t, 0);                   /* n_uname: uid 0 */
	return rpc(&t, &r);
}

int main(int argc, char **argv)
{
	openlog("9p", 0, LOG_DAEMON);
	int i = 1;
	if (i < argc && strcmp(argv[i], "-r") == 0) {
		readonly = true;
		i++;
	}
	if (argc - i != 1) {
		fprintf(stderr, "usage: 9p [-r] tag   (mount -t 9p tag dir)\n");
		return 2;
	}
	const char *tag = argv[i];
	int err = find_device(tag);
	if (err == 0)
		err = virtio_queue(&dev, 0, 16, &q);
	if (err == 0) {
		tbuf = pci_dma_alloc(&dev.pci, MSIZE, &tbuf_pa);
		rbuf = pci_dma_alloc(&dev.pci, MSIZE, &rbuf_pa);
		if (!tbuf || !rbuf)
			err = -ENOMEM;
	}
	if (err == 0) {
		virtio_ready(&dev);
		err = attach();
	}
	if (err) {
		syslog(LOG_ERR, "%s: %s", tag, err == -ENODEV ? "no such share" : strerror(-err));
		if (err != -ENODEV)
			virtio_fail(&dev);
		return 1;
	}
	if (!readonly) {
		ops.write = p9_write;
		ops.truncate = p9_truncate;
		ops.create = p9_create;
		ops.mkdir = p9_mkdir;
		ops.unlink = p9_unlink;
		ops.rmdir = p9_rmdir;
		ops.rename = p9_rename;
		ops.symlink = p9_symlink;
		ops.link = p9_link;
		ops.chmod = p9_chmod;
		ops.chown = p9_chown;
		ops.utimes = p9_utimes;
	}
	fs_serve(&ops);
}
