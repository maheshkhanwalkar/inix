/*
 * Files as memory objects, to copy (FILE_MAP with FILE_MAP_COPY): how
 * programs and libraries are mapped, shared by every process that maps
 * them (see <inix/proto.h>).
 *
 * A file's object holds its contents as they were when it was made,
 * read in whole; the caller gets a read-only handle and maps a private
 * copy of it (vm_map_copy), copy on write.  The object never changes:
 * a write to the file, or a truncation, retires it (fs_map_retire), and
 * the next map makes another, while those mapping the old keep it, as
 * the copies they were before.  So it is also checked, before it is
 * given again, against the file's size and modification time, which
 * catch the rest (a file truncated by its open, a node reused).
 *
 * A few objects are kept, the files mapped last, so the next spawn of a
 * program finds its object made; the memory is ours (charged where the
 * object was made).  An object outlives our handle while mapped.
 *
 * Maps are looking requests, run beside reads: the table has a lock of
 * its own, held while an object is filled.  Writes run alone.
 */
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <sys/mman.h>
#include <inix/fs.h>
#include <inix/ipc.h>
#include <inix/sys.h>
#include "filemap.h"

#define PAGE            4096ul
#define CACHED          16              /* objects kept, at most ... */
#define CACHED_BYTES    (128ul << 20)   /* ... and bytes of them */
#define MAX_OBJECT      (256ul << 20)   /* MEMOBJ_MAX: bigger files are copied */

struct mapped {
	int h;                  /* our handle to the object (0: free slot) */
	ino_t ino;
	off_t size;
	struct timespec mtime;
	size_t bytes;           /* the object's size */
	uint64_t used;          /* when last given out (a counter) */
};

static struct mapped cache[CACHED];
static uint64_t uses;
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;

static void drop(struct mapped *m)
{
	sys_handle_close(m->h);
	m->h = 0;
}

/* The slot for a new object of 'bytes': the least recently used dropped as needed. */
static struct mapped *make_room(size_t bytes)
{
	size_t total = bytes;
	for (int i = 0; i < CACHED; i++)
		total += cache[i].h ? cache[i].bytes : 0;
	for (;;) {
		struct mapped *slot = NULL, *old = NULL;
		for (int i = 0; i < CACHED; i++) {
			if (!cache[i].h)
				slot = slot ? slot : &cache[i];
			else if (!old || cache[i].used < old->used)
				old = &cache[i];
		}
		if (slot && total <= CACHED_BYTES)
			return slot;
		if (!old)
			return slot;    /* (one bigger than the cache: kept alone) */
		total -= old->bytes;
		drop(old);
	}
}

/* A new object holding the file's contents (size bytes): its handle, or -errno. */
static int fill(const struct fs_ops *ops, struct fs_node *node, off_t size, size_t bytes)
{
	int h = sys_memobj_create(bytes, 0);
	if (h < 0)
		return h;
	char *p = (char *)sys_vm_map_obj(h, 0, bytes, PROT_READ | PROT_WRITE);
	long r = (long)p;
	for (off_t done = 0; r >= 0 && done < size; done += r)
		if ((r = ops->read(node, done, p + done, size - done)) == 0)
			break;          /* (shorter than it said: the rest stays zeroes) */
	if ((long)p >= 0)
		sys_vm_free(p, bytes);
	if (r < 0) {
		sys_handle_close(h);
		return r;
	}
	return h;
}

long fs_map_copy(const struct fs_ops *ops, struct fs_node *node, uint64_t off,
		 struct ipc_msg *reply)
{
	struct stat st;
	long r;

	if ((r = ops->stat(node, &st)))
		return r;
	if (!S_ISREG(st.st_mode))
		return -EACCES;
	size_t bytes = (st.st_size + PAGE - 1) & ~(PAGE - 1);
	if (off % PAGE || !st.st_size || bytes > MAX_OBJECT)
		return -ENOSYS;         /* (copied instead) */
	if (off > bytes)
		return -EINVAL;

	pthread_mutex_lock(&cache_lock);
	struct mapped *m = NULL;
	for (int i = 0; i < CACHED && !m; i++) {
		struct mapped *c = &cache[i];
		if (c->h && c->ino == st.st_ino) {
			if (c->size == st.st_size && c->mtime.tv_sec == st.st_mtim.tv_sec &&
			    c->mtime.tv_nsec == st.st_mtim.tv_nsec)
				m = c;
			else
				drop(c);        /* (changed since) */
		}
	}
	if (!m) {
		int h = fill(ops, node, st.st_size, bytes);
		if (h < 0) {
			pthread_mutex_unlock(&cache_lock);
			return h;
		}
		m = make_room(bytes);
		*m = (struct mapped){ h, st.st_ino, st.st_size, st.st_mtim, bytes, 0 };
	}
	m->used = ++uses;
	r = sys_handle_dup(m->h, MEMOBJ_RDONLY);
	pthread_mutex_unlock(&cache_lock);
	if (r < 0)
		return r;
	reply->tag = IPC_TAG_HANDLE;
	reply->w[1] = off;
	reply->w[3] = r;
	return 0;
}

void fs_map_retire(const struct fs_ops *ops, struct fs_node *node)
{
	struct stat st;
	if (ops->stat(node, &st))
		return;
	pthread_mutex_lock(&cache_lock);
	for (int i = 0; i < CACHED; i++)
		if (cache[i].h && cache[i].ino == st.st_ino)
			drop(&cache[i]);
	pthread_mutex_unlock(&cache_lock);
}
