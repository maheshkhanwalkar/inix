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
 * A union directory (Plan 9's bind -a and -b) is an entry of several
 * directories, searched in order: a path below it goes to the first
 * that has its first component (or, if none has, to the first, where new
 * names are made).  Opened itself, the union is a directory we serve,
 * listing each in turn, without the names an earlier one has.
 *
 * A namespace made by VFS_NS_NEW has no root: only the paths kept.  So
 * the directories above its mount points ("/", "/srv" above /srv/pipe)
 * are made up from its table: a read-only directory listing the next
 * component of each mount point below it.  Other namespaces always have
 * "/", and never need one.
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
#include <dirent.h>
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
#include <sys/epoll.h>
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
#define MAX_UNION       8       /* directories in one union */
#define MAX_UDIRS       256     /* union directories open */
#define UDIR_BADGE      0x1000  /* + index, generation << 32 (after the namespaces') */

/*
 * A mount table entry is a file system, a bind (a directory of another
 * mount shown again elsewhere: "mount -b /src/share/doc /mnt"), or a file
 * (an open file shown at a path: a session's terminal at /dev/tty).
 * A bind forwards to the mount under it, with its directory put in
 * front of the path.  A union is a list of binds, which are in no table.
 * Entries may be in several tables (a namespace made with VFS_NS_NEW
 * binds its parent's file systems).
 *
 * A file's handle here is weak (<sys/kobj.h>): it holds nothing open,
 * and a server that never answers cannot hold up the mount or its end.
 * Opening the path makes an ordinary copy.  So the file can be opened
 * there while someone has it open (login, its terminal, for the
 * session), and not once it is closed: file servers put a generation in
 * each file's badge, so a slot reused for another file is not reached
 * through this handle.
 */
struct mount {
	char path[PATH_MAX];        /* "/" or "/a/b": no trailing slash */
	size_t len;
	char what[64];              /* description, for listings */
	int fs;                     /* handle to the file system or file (0: a bind) */
	bool file;                  /* fs is an open file, shown at path itself */
	bool service;               /* fs is a service's handle, shown at path itself */
	struct mount *under;        /* a bind: the file system mount it shows */
	char sub[PATH_MAX];         /* a bind: the directory shown, within under */
	struct mount *member[MAX_UNION]; /* a union: binds, in the order searched */
	int nmembers;               /* (0: not a union) */
	struct ns *made_up;         /* a directory above mount points of this
				       namespace (counted), in no table */
	int refs;                   /* tables, binds showing it, requests to it */
	bool user;                  /* mounted by a user, not root: waiting limited */
	bool unmounted;             /* told so (VFS_UNMOUNT) */
	int waiting;                /* requests under way (user's mounts only) */
};

struct ns {
	struct mount *mounts[MAX_MOUNTS];
	struct ns *parent;          /* layered on (VFS_NS_FORK), or NULL */
	int refs;                   /* its handles (one for all), layered children, requests */
	uint64_t maker;             /* for the limit on each user: domain, uid */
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
static void ns_put(struct ns *ns);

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
		if (!mp->unmounted && !mp->user && !mp->file && !mp->service)
			ipc_call(mp->fs, &(struct ipc_msg){ .tag = VFS_UNMOUNT, .w = { 1 } });
		sys_handle_close(mp->fs);
	}
	put(mp->under);
	for (int i = 0; i < mp->nmembers; i++)
		put(mp->member[i]);
	ns_put(mp->made_up);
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

/*
 * A new namespace (the table locked), its one reference its handles'.
 * Each user may make MAX_NS_USER (a user in a process domain, root too,
 * as many again), the machine's root any number.
 */
static struct ns *ns_alloc(const struct cred *cr, long *err)
{
	struct ns *ns = NULL;
	uint64_t maker = (uint64_t)cr->domain << 32 | cr->uid;
	int mine = 0;

	for (int i = 0; i < MAX_NS; i++) {
		if (spaces[i].used)
			mine += spaces[i].maker == maker;
		else if (!ns)
			ns = &spaces[i];
	}
	*err = -ENOSPC;
	if (!ns || (!cred_is_root(cr) && mine >= MAX_NS_USER))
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

static bool is_udir(uint64_t badge);
static struct udir *udir_get(uint64_t badge);
static void udir_put(struct udir *d);

/* No handle to these namespaces, or open union directories, is left. */
static void released(void)
{
	uint64_t badge;
	while (sys_badge_released(endpoint, &badge) == 0) {
		if (is_udir(badge)) {
			struct udir *d = udir_get(badge);
			if (d) {
				udir_put(d);    /* (ours) */
				udir_put(d);    /* (its handles') */
			}
			continue;
		}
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
 * mount point ("": path is a mount point itself).  A union is returned
 * itself, with rel the part below it: walk() goes on into a member.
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
		if (best->nmembers) {
			strlcpy(rel, r, PATH_MAX);      /* (walk chooses the member) */
		} else if (!best->under) {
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

/* Count one more reference to mp. */
static struct mount *get(struct mount *mp)
{
	pthread_mutex_lock(&lock);
	mp->refs++;
	pthread_mutex_unlock(&lock);
	return mp;
}

/* "sub/name" (name len bytes) into buf (PATH_MAX): its length, or -1. */
static int join(char *buf, const char *sub, const char *name, size_t len)
{
	int n = snprintf(buf, PATH_MAX, "%s%s%.*s", sub, *sub && len ? "/" : "", (int)len, name);
	return n < PATH_MAX ? n : -1;
}

/* Is path a directory above a mount point of ns or those it is layered on?  (The table locked.) */
static bool above_mount(const struct ns *ns, const char *path)
{
	size_t len = strlen(path);
	for (; ns; ns = ns->parent) {
		for (int i = 0; i < MAX_MOUNTS; i++) {
			const struct mount *e = ns->mounts[i];
			if (e && e->len > len && (len == 1 || (strncmp(e->path, path, len) == 0 &&
							       e->path[len] == '/')))
				return true;
		}
	}
	return false;
}

/*
 * For a path no mount point is above: a made-up directory, counted, if
 * it is above mount points of ns (rel and *rest: ""), or else NULL.
 */
static struct mount *made_up(struct ns *ns, const char *path, char *rel, const char **rest)
{
	pthread_mutex_lock(&lock);
	bool above = above_mount(ns, path);
	if (above)
		ns->refs++;
	pthread_mutex_unlock(&lock);
	struct mount *mp = above ? calloc(1, sizeof(*mp)) : NULL;
	if (!mp) {
		if (above)
			ns_put(ns);
		return NULL;
	}
	mp->refs = 1;
	mp->made_up = ns;
	mp->len = strlen(path);
	strlcpy(mp->path, path, sizeof(mp->path));
	*rel = '\0';
	*rest = path + mp->len;
	return mp;
}

/* Would a new name at path be in a made-up directory?  (Then EROFS, not ENOENT.) */
static bool in_made_up(struct ns *ns, const char *path)
{
	char dir[PATH_MAX];
	strlcpy(dir, path, sizeof(dir));
	char *slash = strrchr(dir, '/');
	if (!slash)
		return false;
	slash[slash == dir] = '\0';
	pthread_mutex_lock(&lock);
	bool r = above_mount(ns, dir);
	pthread_mutex_unlock(&lock);
	return r;
}

/*
 * resolve(), and below a union, into the member that has the path's
 * first component (asking each, as the caller), or else the first: the
 * one new names are made in.  A union point itself stays the union.
 */
static struct mount *walk(struct ns *ns, const char *path, char *rel, const char **rest,
			  const struct cred *cr)
{
	static _Thread_local char probe[PATH_MAX];
	struct mount *u = resolve(ns, path, rel, rest);
	if (!u)
		return made_up(ns, path, rel, rest);
	if (!u->nmembers || !**rest)
		return u;
	size_t first = strcspn(*rest, "/");
	int chosen = 0;
	for (int i = 0; i < u->nmembers; i++) {
		struct mount *m = u->member[i];
		struct ipc_msg req = { 0 }, reply;
		int n = join(probe, m->sub, *rest, first);
		if (n >= 0 && fs_call(m->under, VFS_LSTAT, probe, n, &req, cr, &reply) != -ENOENT) {
			chosen = i;
			break;
		}
	}
	struct mount *m = u->member[chosen];
	struct mount *fs = join(rel, m->sub, *rest, strlen(*rest)) >= 0 ? get(m->under) : NULL;
	put(u);
	return fs;
}

/*
 * A new entry for mount point 'path' in ns's own table (the table
 * locked), or NULL with *err set.  The table holds its one reference.
 * One there already is EBUSY; or, if 'replaced' is not NULL, the new
 * one takes its place, and *replaced gets it (the table's reference,
 * for the caller to put() unlocked).
 */
static struct mount *new_mount(struct ns *ns, const char *path, long *err,
			       struct mount **replaced)
{
	int free_slot = -1;

	*err = -EINVAL;
	if (path[0] != '/')
		return NULL;
	for (int i = 0; i < MAX_MOUNTS; i++) {
		if (ns->mounts[i] && strcmp(ns->mounts[i]->path, path) == 0) {
			*err = -EBUSY;
			if (!replaced)
				return NULL;
			*replaced = ns->mounts[i];
			ns->mounts[i] = NULL;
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
	} else if (replaced && *replaced) {
		ns->mounts[free_slot] = *replaced;      /* (as it was) */
		*replaced = NULL;
	}
	return mp;
}

/* Show what 'target' resolves to (counted: under, sub) at 'path' too. */
static long add_bind(struct ns *ns, const char *path, struct mount *under, const char *sub,
		     const char *what)
{
	long err;
	pthread_mutex_lock(&lock);
	struct mount *mp = new_mount(ns, path, &err, NULL);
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

/* kind: 0, VFS_MOUNT_FILE or VFS_MOUNT_SERVICE. */
static long do_mount(struct ns *ns, char *buf, size_t len, int fs, bool user, unsigned kind)
{
	const char *what = memchr(buf, '\0', len) ? buf + strlen(buf) + 1 : "";
	bool replace = kind & VFS_MOUNT_REPLACE;
	struct mount *old = NULL;
	long err;

	kind &= ~VFS_MOUNT_REPLACE;
	if (kind != 0 && kind != VFS_MOUNT_FILE && kind != VFS_MOUNT_SERVICE) {
		sys_handle_close(fs);
		return -EINVAL;
	}
	if (kind == VFS_MOUNT_FILE) {
		int weak = sys_handle_dup_weak(fs);     /* (see struct mount) */
		sys_handle_close(fs);
		if (weak < 0)
			return weak;
		fs = weak;
	}
	pthread_mutex_lock(&lock);
	struct mount *mp = new_mount(ns, buf, &err, replace ? &old : NULL);
	if (mp) {
		strlcpy(mp->what, what < buf + len ? what : "", sizeof(mp->what));
		mp->fs = fs;
		mp->user = user;
		mp->file = kind == VFS_MOUNT_FILE;
		mp->service = kind == VFS_MOUNT_SERVICE;
	}
	pthread_mutex_unlock(&lock);
	put(old);               /* (the last reference tells its server to go) */
	if (!mp) {
		sys_handle_close(fs);
		return err;
	}
	return 0;
}

/*
 * Look up a directory, as the caller: counted, in *mp (rel: the path
 * within it).  It must be there and named without symbolic links.
 */
static long find_dir(struct ns *ns, const char *path, char *rel, const struct cred *cr,
		     struct mount **mp)
{
	struct ipc_msg req = { 0 }, reply;
	const char *rest;
	long err;

	if (!(*mp = walk(ns, path, rel, &rest, cr)))
		return -ENOENT;
	err = (*mp)->made_up ? -EINVAL : fs_call(*mp, VFS_STAT, rel, strlen(rel), &req, cr, &reply);
	if (err == FS_FOLLOW)
		err = -ELOOP;
	else if (err >= 0 && (reply.slen != sizeof(struct io_stat) ||
			      !S_ISDIR(((const struct io_stat *)reply.sbuf)->mode)))
		err = -ENOTDIR;
	if (err < 0) {
		put(*mp);
		*mp = NULL;
	}
	return err;
}

/*
 * What mp (counted; the reference is taken) and rel show, as members of
 * a union, in v[0..MAX_UNION): a union's members (counted again), or a
 * new bind.  How many, or -errno.
 */
static int members(struct mount *mp, const char *rel, const char *what, struct mount **v)
{
	int n = 0;
	if (mp->nmembers) {
		pthread_mutex_lock(&lock);
		for (; n < mp->nmembers; n++) {
			v[n] = mp->member[n];
			v[n]->refs++;
		}
		pthread_mutex_unlock(&lock);
		put(mp);
		return n;
	}
	struct mount *b = calloc(1, sizeof(*b));
	if (!b) {
		put(mp);
		return -ENOMEM;
	}
	b->refs = 1;
	b->under = mp;
	strlcpy(b->sub, rel, sizeof(b->sub));
	strlcpy(b->what, what, sizeof(b->what));
	v[0] = b;
	return 1;
}

/*
 * Make a union of v[0..n) (counted; the references are taken) at path in
 * ns's own table: in place of the entry there if 'replace', else only if
 * there is none.
 */
static long set_union(struct ns *ns, const char *path, struct mount **v, int n, bool replace)
{
	struct mount *u = n <= MAX_UNION ? calloc(1, sizeof(*u)) : NULL, *old = NULL;
	long err = n <= MAX_UNION ? -ENOMEM : -E2BIG;

	if (u) {
		u->refs = 1;
		u->len = strlen(path);
		strlcpy(u->path, path, sizeof(u->path));
		strlcpy(u->what, "union", sizeof(u->what));
		for (int i = 0; i < n; i++) {
			strlcat(u->what, " ", sizeof(u->what));
			strlcat(u->what, v[i]->what, sizeof(u->what));
			u->member[i] = v[i];
		}
		u->nmembers = n;
		pthread_mutex_lock(&lock);
		int slot = -1;
		err = -ENOSPC;
		for (int i = 0; i < MAX_MOUNTS; i++) {
			if (ns->mounts[i] && strcmp(ns->mounts[i]->path, path) == 0) {
				slot = replace ? i : -1;
				err = -EBUSY;
				break;
			}
			if (!ns->mounts[i] && slot < 0)
				slot = i;
		}
		if (slot >= 0) {
			old = ns->mounts[slot];
			ns->mounts[slot] = u;
			err = 0;
		}
		pthread_mutex_unlock(&lock);
		put(old);
		if (err == 0)
			return 0;
		free(u);
	}
	for (int i = 0; i < n; i++)
		put(v[i]);
	return err;
}

/*
 * Show directory 'target' again at 'path' (bulk "path\0target"): in its
 * place (a bind; a union is copied), or with VFS_BIND_BEFORE or _AFTER
 * in a union with what path shows now, in front or behind.
 */
static long do_bind(struct ns *ns, char *buf, size_t len, unsigned flags, const struct cred *cr)
{
	static _Thread_local char sub[PATH_MAX];
	char *path = buf, *target = buf + strlen(buf) + 1;
	struct mount *mp, *v[2 * MAX_UNION];
	long err;

	if (target >= buf + len || (flags & ~(VFS_BIND_BEFORE | VFS_BIND_AFTER)) ||
	    flags == (VFS_BIND_BEFORE | VFS_BIND_AFTER))
		return -EINVAL;
	if ((err = find_dir(ns, target, sub, cr, &mp)) < 0)
		return err;
	if (!flags && !mp->nmembers)
		return add_bind(ns, path, mp, sub, target);
	int nt = members(mp, sub, target, v);
	if (nt < 0)
		return nt;
	if (!flags)
		return set_union(ns, path, v, nt, false);

	/* What path shows now joins it, before or after. */
	int nc = (err = find_dir(ns, path, sub, cr, &mp)) < 0 ? (int)err
							       : members(mp, sub, path, v + nt);
	if (nc < 0) {
		for (int i = 0; i < nt; i++)
			put(v[i]);
		return nc;
	}
	if (flags & VFS_BIND_BEFORE)
		return set_union(ns, path, v, nt + nc, true);
	struct mount *w[2 * MAX_UNION];
	memcpy(w, v + nt, nc * sizeof(*w));
	memcpy(w + nc, v, nt * sizeof(*w));
	return set_union(ns, path, w, nt + nc, true);
}

/* Does entry e show mp (a bind of it, or a union with one)? */
static bool shows(const struct mount *e, const struct mount *mp)
{
	if (!e)
		return false;
	for (int i = 0; i < e->nmembers; i++)
		if (e->member[i]->under == mp)
			return true;
	return e->under == mp;
}

/* Is mp shown by a bind or a union, in any namespace?  (The table locked.) */
static bool shown(const struct mount *mp)
{
	for (int j = 0; j < MAX_MOUNTS; j++)
		if (shows(system_ns.mounts[j], mp))
			return true;
	for (int i = 0; i < MAX_NS; i++)
		for (int j = 0; j < MAX_MOUNTS; j++)
			if (shows(spaces[i].mounts[j], mp))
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

	if (strcmp(path, "/") == 0 && !force)
		return -EBUSY;          /* (init's, last, at shutdown: forced) */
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

	if (mp->fs && !mp->file && !mp->service) {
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

/*
 * VFS_REMOUNT: the file system mounted at path, read-only, made
 * writable in place.  It is looked for in ns's own table, then in those
 * ns is layered on: root's login session sees the system's root so.
 * Only root may remount one of those, as it changes the file system
 * for all who see it.  Its description loses its " (read-only)", if it
 * says so.
 */
static long do_remount(struct ns *ns, const char *path, const struct cred *cr)
{
	static const char ro[] = " (read-only)";
	struct mount *mp = NULL;
	long err = -EINVAL;

	pthread_mutex_lock(&lock);
	for (struct ns *in = ns; in && !mp; in = in->parent)
		for (int i = 0; i < MAX_MOUNTS && !mp; i++)
			if (in->mounts[i] && strcmp(in->mounts[i]->path, path) == 0)
				mp = in->mounts[i], err = in == ns || cred_is_root(cr) ? 0 : -EPERM;
	if (err < 0)
		mp = NULL;
	if (mp)
		mp->refs++;
	pthread_mutex_unlock(&lock);
	if (!mp)
		return err;
	long r;
	if (!mp->fs || mp->file || mp->service) {
		r = -EINVAL;                    /* (a bind, or no file system) */
	} else if (!enter(mp)) {
		r = -EAGAIN;
	} else {
		struct ipc_msg m = { .tag = VFS_REMOUNT };
		r = ipc_call(mp->fs, &m);
		r = r < 0 ? r : (long)m.w[0];
		leave(mp);
	}
	if (r == 0) {
		pthread_mutex_lock(&lock);
		size_t n = strlen(mp->what);
		if (n >= sizeof(ro) - 1 && strcmp(mp->what + n - (sizeof(ro) - 1), ro) == 0)
			mp->what[n - (sizeof(ro) - 1)] = '\0';
		pthread_mutex_unlock(&lock);
	}
	put(mp);
	return r;
}

/*
 * VFS_SYNC: tell every file system ns sees to write everything back
 * (FILE_SYNC, which a file system answers with its handle unbadged).
 * One shown in several places, or shadowed, is merely told twice.
 */
static long do_sync(struct ns *ns)
{
	for (struct ns *s = ns; s; s = s->parent) {
		struct mount *v[MAX_MOUNTS];
		int n = 0;
		pthread_mutex_lock(&lock);
		for (int j = 0; j < MAX_MOUNTS; j++) {
			struct mount *mp = s->mounts[j];
			if (mp && mp->fs && !mp->file && !mp->service && !mp->unmounted) {
				mp->refs++;
				v[n++] = mp;
			}
		}
		pthread_mutex_unlock(&lock);
		for (int i = 0; i < n; i++) {
			/* (A user's server holds up only its own user's sync.) */
			if (enter(v[i])) {
				ipc_call(v[i]->fs, &(struct ipc_msg){ .tag = FILE_SYNC });
				leave(v[i]);
			}
			put(v[i]);
		}
	}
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

	if (pid <= 0 || sys_proc_info_in(cr->domain, pid - 1, &pi) != pid)
		return -ESRCH;          /* (or one the caller's domain does not see) */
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
	struct ns *child = ns_alloc(cr, &err);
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
	struct ns *new = ns_alloc(cr, &err);
	pthread_mutex_unlock(&lock);
	if (!new)
		return err;
	for (size_t i = 0; i < len; i += strlen(buf + i) + 1) {
		const char *path = buf + i;
		struct mount *under = path[0] == '/' ? walk(ns, path, rel, &rest, cr) : NULL;
		err = under ? fs_call(under, VFS_STAT, rel, strlen(rel), &req, cr, &st) : -ENOENT;
		if (err == FS_FOLLOW)
			err = -ELOOP;
		if (err >= 0 && under->made_up)
			err = -EINVAL;          /* (keep what is below it) */
		if (err < 0) {
			put(under);
		} else if (!under->nmembers) {
			err = add_bind(new, path, under, rel, path);
		} else {
			struct mount *v[MAX_UNION];
			int n = members(under, rel, path, v);
			err = n < 0 ? n : set_union(new, path, v, n, false);
		}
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
 * A path request for a file mounted at the path itself: open gives an
 * ordinary copy of our weak handle, if the file is still open (it
 * answers FILE_STAT), stat is its FILE_STAT.  Nothing is below it, and
 * it cannot be changed through the path.
 */
static long file_request(struct mount *mp, uint32_t label, size_t rellen,
			 const struct ipc_msg *req, struct ipc_msg *reply)
{
	static _Thread_local struct io_stat st;
	struct ipc_msg m = { .tag = FILE_STAT, .rbuf = &st, .rmax = sizeof(st) };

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
	if (h < 0)
		return h;
	reply->tag = IPC_TAG_HANDLE;
	reply->w[3] = h;                /* (moved to the caller) */
	return 0;
}

/*
 * A service mounted at its path (VFS_MOUNT_SERVICE): a name, as those of
 * init's /srv are.  A lookup, or an open, gives a copy of its handle.
 */
static long service_request(struct mount *mp, uint32_t label, size_t rellen,
			    const struct ipc_msg *req, struct ipc_msg *reply)
{
	static _Thread_local struct io_stat st;

	if (rellen)
		return -ENOTDIR;                /* (below it) */
	switch (label) {
	case VFS_OPEN:
		if (req->w[0] & O_DIRECTORY)
			return -ENOTDIR;
		/* FALLTHROUGH */
	case NS_LOOKUP: {
		int h = sys_handle_dup(mp->fs, 0);
		if (h < 0)
			return h;
		reply->tag = IPC_TAG_HANDLE;
		reply->w[3] = h;                /* (moved to the caller) */
		return 0;
	}
	case VFS_STAT:
	case VFS_LSTAT: {
		uint64_t h = 14695981039346656037ull;  /* (FNV-1a of the path) */
		for (const char *p = mp->path; *p; p++)
			h = (h ^ (unsigned char)*p) * 1099511628211ull;
		st = (struct io_stat){ .ino = h | 1ull << 63, .mode = S_IFSOCK | 0666,
				       .nlink = 1, .blksize = 512 };
		reply->sbuf = &st;
		reply->slen = sizeof(st);
		return 0;
	}
	case NS_LIST:
		return -ENOTDIR;
	case VFS_READLINK:
		return -EINVAL;
	default:
		return -EPERM;
	}
}

/* ------------------------------------------------------ union directories */

/*
 * An open union directory: each member's directory open, read in turn.
 * Its handles are watched; it goes when the last is closed.
 */
struct udir {
	struct mount *member[MAX_UNION];    /* counted */
	int dir[MAX_UNION];                 /* each one's directory, open */
	int n;
	bool made_up;                       /* a made-up directory, not a union: */
	char *names;                        /* its entries, '\0' after each */
	size_t names_len;
	struct io_stat st;
	int refs;                           /* its handles (one for all), requests */
	uint32_t gen;                       /* in the badge */
	bool used;
};

static struct udir udirs[MAX_UDIRS];

#define COOKIE_BITS     56      /* a member's cookie; the member is above */
#define COOKIE_MASK     ((1ull << COOKIE_BITS) - 1)

static bool is_udir(uint64_t badge)
{
	return (uint32_t)badge >= UDIR_BADGE && (uint32_t)badge < UDIR_BADGE + MAX_UDIRS;
}

/* The open union directory of a badge, counted (udir_put() it), or NULL. */
static struct udir *udir_get(uint64_t badge)
{
	if (!is_udir(badge))
		return NULL;
	struct udir *d = &udirs[(uint32_t)badge - UDIR_BADGE];
	pthread_mutex_lock(&lock);
	bool ok = d->used && d->gen == badge >> 32;
	if (ok)
		d->refs++;
	pthread_mutex_unlock(&lock);
	return ok ? d : NULL;
}

/* The last reference closes the members' directories (telling their servers, but a user's). */
static void udir_put(struct udir *d)
{
	pthread_mutex_lock(&lock);
	bool last = --d->refs == 0;
	pthread_mutex_unlock(&lock);
	if (!last)
		return;
	for (int i = 0; i < d->n; i++) {
		if (!d->member[i]->under->user)
			ipc_call(d->dir[i], &(struct ipc_msg){ .tag = FILE_CLOSE });
		sys_handle_close(d->dir[i]);
		put(d->member[i]);
	}
	free(d->names);
	pthread_mutex_lock(&lock);
	d->n = 0;
	d->names = NULL;
	d->gen++;
	d->used = false;
	pthread_mutex_unlock(&lock);
}

/* A free open directory, with one reference, or NULL. */
static struct udir *udir_alloc(void)
{
	struct udir *d = NULL;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < MAX_UDIRS && !d; i++)
		if (!udirs[i].used)
			d = &udirs[i];
	if (d)
		*d = (struct udir){ .refs = 1, .gen = d->gen, .used = true };
	pthread_mutex_unlock(&lock);
	return d;
}

/* Give the caller a handle to d; let it go if that fails. */
static long udir_hand_out(struct udir *d, struct ipc_msg *reply)
{
	int h = sys_handle_dup_watched(endpoint, UDIR_BADGE + (d - udirs) +
						 ((uint64_t)d->gen << 32));
	if (h < 0) {
		udir_put(d);
		return h;
	}
	reply->tag = IPC_TAG_HANDLE;
	reply->w[3] = h;                /* (moved to the caller) */
	return 0;
}

/*
 * Open union u's directory, as the caller: each member's directory (the
 * first must open; one of the others that does not is left out), and a
 * handle of ours for them all.
 */
static long udir_open(struct mount *u, const struct ipc_msg *req, const struct cred *cr,
		      struct ipc_msg *reply)
{
	struct udir *d;
	long err = 0;

	if ((req->w[0] & O_ACCMODE) != O_RDONLY)
		return -EISDIR;
	if (!(d = udir_alloc()))
		return -ENFILE;
	for (int i = 0; i < u->nmembers && err == 0; i++) {
		struct mount *m = u->member[i];
		struct ipc_msg open = { .tag = VFS_OPEN, .w = { O_RDONLY | O_DIRECTORY } }, r;
		long e = fs_call(m->under, VFS_OPEN, m->sub, strlen(m->sub), &open, cr, &r);
		if (e >= 0 && (r.tag & IPC_TAG_HANDLE)) {
			d->member[d->n] = get(m);
			d->dir[d->n++] = r.w[3];
		} else if (i == 0) {
			err = e < 0 ? e : -EIO;
		}
	}
	if (err) {
		udir_put(d);
		return err;
	}
	return udir_hand_out(d, reply);
}

/* Is the entry of member k hidden by one of an earlier member, of the same name? */
static bool hidden(struct udir *d, int k, const struct io_dirent *e, const struct cred *cr)
{
	static _Thread_local char path[PATH_MAX];
	if ((e->namelen == 1 && e->name[0] == '.') ||
	    (e->namelen == 2 && e->name[0] == '.' && e->name[1] == '.'))
		return true;                    /* (the first member's are the union's) */
	for (int j = 0; j < k; j++) {
		struct ipc_msg req = { 0 }, reply;
		int n = join(path, d->member[j]->sub, e->name, e->namelen);
		if (n >= 0 && fs_call(d->member[j]->under, VFS_LSTAT, path, n, &req, cr,
				      &reply) != -ENOENT)
			return true;
	}
	return false;
}

/* A file request on a member's open directory: its result. */
static long udir_call(struct udir *d, int k, struct ipc_msg *m)
{
	struct mount *fs = d->member[k]->under;
	if (!enter(fs))
		return -EAGAIN;
	long r = ipc_call(d->dir[k], m);
	leave(fs);
	return r < 0 ? r : (long)m->w[0];
}

/*
 * FILE_READDIR: the members in turn, from the cookie on (the member in
 * its top bits, the member's own cookie below), without the names of
 * earlier members.  An empty answer only at the end.
 */
static long udir_readdir(struct udir *d, const struct ipc_msg *req, struct ipc_msg *reply)
{
	static _Thread_local char in[IPC_MAX_BULK], out[IPC_MAX_BULK]
		__attribute__((aligned(8)));
	size_t max = req->w[1] < IPC_MAX_BULK ? req->w[1] : IPC_MAX_BULK, len = 0;
	int k = req->w[0] >> COOKIE_BITS;
	uint64_t cookie = req->w[0] & COOKIE_MASK;
	struct cred cr;

	if (sys_ipc_cred(req->token, &cr) < 0)
		return -ESRCH;
	while (k < d->n && len == 0) {
		struct ipc_msg m = { .tag = FILE_READDIR, .w = { cookie, max },
				     .rbuf = in, .rmax = max };
		long r = udir_call(d, k, &m);
		if (r < 0)
			return r;
		if (m.rlen == 0) {              /* that one is done */
			k++;
			cookie = 0;
			continue;
		}
		if (m.w[1] > COOKIE_MASK)
			return -EOVERFLOW;
		for (size_t at = 0; at + sizeof(struct io_dirent) <= m.rlen; ) {
			const struct io_dirent *e = (const void *)(in + at);
			if (e->reclen == 0 || at + e->reclen > m.rlen)
				break;
			if (k == 0 || !hidden(d, k, e, &cr)) {
				memcpy(out + len, e, e->reclen);
				len += e->reclen;
			}
			at += e->reclen;
		}
		cookie = m.w[1];
	}
	reply->w[1] = (uint64_t)k << COOKIE_BITS | (k < d->n ? cookie : 0);
	reply->sbuf = out;
	reply->slen = len;
	return len;
}

/* ------------------------------------------------------ made-up directories */

static void made_up_stat(const struct mount *mp, struct io_stat *st)
{
	uint64_t h = 14695981039346656037ull;          /* (FNV-1a of the path) */
	for (const char *p = mp->path; *p; p++)
		h = (h ^ (unsigned char)*p) * 1099511628211ull;
	*st = (struct io_stat){ .ino = h | 1ull << 63, .mode = S_IFDIR | 0555, .nlink = 2,
				.blksize = 4096 };
}

/*
 * Open a made-up directory: its entries, the next component of each
 * mount point below it, as the table has them now.
 */
static long made_up_open(struct mount *mp, const struct ipc_msg *req, struct ipc_msg *reply)
{
	size_t cap = 0, len = 0;
	char *names = NULL;
	struct udir *d;

	if ((req->w[0] & O_ACCMODE) != O_RDONLY)
		return -EISDIR;
	pthread_mutex_lock(&lock);
	for (struct ns *ns = mp->made_up; ns; ns = ns->parent) {
		for (int i = 0; i < MAX_MOUNTS; i++) {
			const struct mount *e = ns->mounts[i];
			if (!e || e->len <= mp->len ||
			    (mp->len > 1 && (strncmp(e->path, mp->path, mp->len) != 0 ||
					     e->path[mp->len] != '/')))
				continue;
			const char *name = e->path + (mp->len > 1 ? mp->len + 1 : 1);
			size_t n = strcspn(name, "/");
			bool seen = false;
			for (size_t at = 0; at < len && !seen; at += strlen(names + at) + 1)
				seen = strlen(names + at) == n && !memcmp(names + at, name, n);
			if (seen)
				continue;
			if (len + n + 1 > cap) {
				char *more = realloc(names, cap = (len + n + 1) * 2);
				if (!more)
					break;
				names = more;
			}
			memcpy(names + len, name, n);
			names[len + n] = '\0';
			len += n + 1;
		}
	}
	pthread_mutex_unlock(&lock);
	if (!(d = udir_alloc())) {
		free(names);
		return -ENFILE;
	}
	d->made_up = true;
	d->names = names;
	d->names_len = len;
	made_up_stat(mp, &d->st);
	return udir_hand_out(d, reply);
}

/* Add a directory entry to buf (len so far, max): false if it does not fit. */
static bool add_dirent(char *buf, size_t *len, size_t max, uint64_t ino, const char *name,
		       size_t namelen)
{
	size_t reclen = (sizeof(struct io_dirent) + namelen + 7) & ~(size_t)7;
	if (*len + reclen > max)
		return false;
	struct io_dirent *e = (struct io_dirent *)(buf + *len);
	memset(e, 0, reclen);
	e->ino = ino;
	e->reclen = reclen;
	e->type = DT_UNKNOWN;           /* (a directory or a file: stat says) */
	e->namelen = namelen;
	memcpy(e->name, name, namelen);
	*len += reclen;
	return true;
}

/* FILE_READDIR of a made-up directory: ".", "..", then its names; the cookie counts them. */
static long made_up_readdir(struct udir *d, const struct ipc_msg *req, struct ipc_msg *reply)
{
	static _Thread_local char out[IPC_MAX_BULK] __attribute__((aligned(8)));
	size_t max = req->w[1] < IPC_MAX_BULK ? req->w[1] : IPC_MAX_BULK, len = 0;
	uint64_t i = 0, cookie = req->w[0];
	size_t at = 0;

	for (; at <= d->names_len; i++) {
		const char *name = i == 0 ? "." : i == 1 ? ".." : d->names + at;
		if (i >= 2 && at == d->names_len)
			break;
		size_t n = strlen(name);
		if (i >= cookie && !add_dirent(out, &len, max, d->st.ino ^ i, name, n))
			break;
		if (i >= 2)
			at += n + 1;
	}
	reply->w[1] = i;
	reply->sbuf = out;
	reply->slen = len;
	return len;
}

/* A path request for a made-up directory itself. */
static long made_up_request(struct mount *mp, uint32_t label, const struct ipc_msg *req,
			    struct ipc_msg *reply)
{
	static _Thread_local union {
		struct io_stat st;
		struct io_statvfs sv;
	} out;

	switch (label) {
	case VFS_OPEN:
		return made_up_open(mp, req, reply);
	case VFS_STAT:
	case VFS_LSTAT:
		made_up_stat(mp, &out.st);
		reply->sbuf = &out.st;
		reply->slen = sizeof(out.st);
		return 0;
	case VFS_STATFS:
		out.sv = (struct io_statvfs){ .bsize = 4096, .frsize = 4096, .flag = ST_RDONLY,
					      .namemax = 255 };
		reply->sbuf = &out.sv;
		reply->slen = sizeof(out.sv);
		return 0;
	case VFS_READLINK:
		return -EINVAL;
	case VFS_CHMOD:
	case VFS_CHOWN:
	case VFS_UTIMES:
		return -EROFS;
	default:
		return -ENOSYS;
	}
}

/* A request on an open union or made-up directory. */
static long udir_request(struct ipc_msg *req, struct ipc_msg *reply)
{
	static _Thread_local struct io_stat st;
	struct udir *d = udir_get(req->badge);
	long r;

	if (!d)
		return -EBADF;
	switch (IPC_LABEL(req->tag)) {
	case FILE_READDIR:
		r = d->made_up ? made_up_readdir(d, req, reply) : udir_readdir(d, req, reply);
		break;
	case FILE_STAT: {               /* made up, or a union's first member's */
		struct ipc_msg m = { .tag = FILE_STAT, .rbuf = &st, .rmax = sizeof(st) };
		if (d->made_up)
			st = d->st, r = 0;
		else if ((r = udir_call(d, 0, &m)) >= 0 && m.rlen != sizeof(st))
			r = -EIO;
		if (r >= 0) {
			reply->sbuf = &st;
			reply->slen = sizeof(st);
		}
		break;
	}
	case FILE_CLOSE:                /* (it goes with its last handle) */
	case FILE_SYNC:
		r = 0;
		break;
	case FILE_POLL:
		r = req->w[0] & (EPOLLIN | EPOLLOUT);   /* (never waits) */
		break;
	case FILE_READ:
	case FILE_WRITE:
	case FILE_TRUNCATE:
		r = -EISDIR;
		break;
	case FILE_IOCTL:
		r = -ENOTTY;
		break;
	default:
		r = -ENOSYS;
	}
	udir_put(d);
	return r;
}

/*
 * A path request for a union point itself: open makes a union directory;
 * the rest are the first member's.
 */
static long union_request(struct mount *u, uint32_t label, const struct ipc_msg *req,
			  const struct cred *cr, struct ipc_msg *reply)
{
	if (label == VFS_OPEN)
		return udir_open(u, req, cr, reply);
	struct mount *m = u->member[0];
	return fs_call(m->under, label, m->sub, strlen(m->sub), req, cr, reply);
}

/* A request for what mp holds: its file system's, the file's own, or the union's. */
static long fs_call(struct mount *mp, uint32_t label, const char *rel, size_t rellen,
		    const struct ipc_msg *req, const struct cred *cr, struct ipc_msg *reply)
{
	if (mp->nmembers)
		return union_request(mp, label, req, cr, reply);
	if (mp->made_up)
		return made_up_request(mp, label, req, reply);
	if (mp->file)
		return file_request(mp, label, rellen, req, reply);
	if (mp->service)
		return service_request(mp, label, rellen, req, reply);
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
	bool making = changes_dir || (label == VFS_OPEN && (req->w[0] & O_CREAT));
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
			if (!(mp[i] = walk(ns, path[i], rel[i], &rest[i], cr)))
				r = making && in_made_up(ns, path[i]) ? -EROFS : -ENOENT;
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
	bool counted = label == NS_LOOKUP && req->w[0] && !cred_is_root(cr);
	if (counted && __atomic_add_fetch(&lookups, 1, __ATOMIC_SEQ_CST) > USER_LOOKUPS) {
		__atomic_sub_fetch(&lookups, 1, __ATOMIC_SEQ_CST);
		return -EAGAIN;
	}
	struct mount *mp = walk(ns, path, rel, &rest, cr);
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
	bool changes = label == VFS_MOUNT || label == VFS_UNMOUNT || label == VFS_BIND ||
		       label == VFS_REMOUNT;

	buf[req->rlen] = '\0';
	if (changes && ns == &system_ns && !cred_is_root(cr))
		return -EPERM;          /* (the others are their holders' own) */
	switch (label) {
	case VFS_MOUNT:
		if (!(req->tag & IPC_TAG_HANDLE))
			return -EINVAL;
		return do_mount(ns, buf, req->rlen, server_take_handle(req), !cred_is_root(cr),
				req->w[0]);
	case VFS_UNMOUNT:
		return do_unmount(ns, buf, req->w[0] == 1);
	case VFS_REMOUNT:
		return do_remount(ns, buf, cr);
	case VFS_BIND:
		return do_bind(ns, buf, req->rlen, req->w[0], cr);
	case VFS_MOUNTS:
		if (req->w[1])
			return list_proc_mount(req->w[1], req->w[0], cr, buf, reply);
		return list_mount(ns, req->w[0], buf, reply);
	case VFS_NS_FORK:
		return do_ns_fork(ns, cr, reply);
	case VFS_NS_NEW:
		return do_ns_new(ns, buf, req->rlen, cr, reply);
	case VFS_SYNC:
		return do_sync(ns);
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
	struct ns *ns = is_udir(req->badge) ? NULL : ns_get(req->badge);
	if (is_udir(req->badge))
		r = udir_request(req, reply);
	else if (!ns)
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
