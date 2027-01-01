/*
 * The directory entry cache: what a name in a directory was found to
 * be, the inode it names or none (ENOENT), so that a path looked up
 * again is not searched for in its directories' blocks again.  libfs
 * looks up each directory on a request's way from the root (its walk),
 * so a path is looked up many times over.
 *
 * A table of DCACHE_SIZE entries, one place for each (directory, name):
 * a name found or missed takes its place, whatever was there.  Names
 * longer than DCACHE_NAME are not kept.  The directory primitives that
 * change entries (dir_add, dir_remove: dir.c) drop the name they change,
 * and a directory's inode freed drops all of its names, since its number
 * may be used again for another.  Lookups fill it several threads at
 * once, under its lock; changes run alone (<inix/fs.h>), so no entry is
 * found while its directory is being changed.
 */
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include "ext2fs.h"

#define DCACHE_SIZE     4096            /* (a power of two) */
#define DCACHE_NAME     54              /* (an entry is 64 bytes) */

struct dentry {
	uint32_t dir;                   /* 0: unused */
	uint32_t ino;                   /* 0: no such name */
	uint8_t len;
	char name[DCACHE_NAME];
};

static struct dentry table[DCACHE_SIZE];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

/* (FNV-1a, of the directory's number and the name.) */
static struct dentry *place(uint32_t dir, const char *name, size_t len)
{
	uint32_t h = 2166136261u ^ dir;
	for (size_t i = 0; i < len; i++)
		h = (h ^ (uint8_t)name[i]) * 16777619u;
	return &table[(h ^ h >> 16) & (DCACHE_SIZE - 1)];
}

static bool is(const struct dentry *d, uint32_t dir, const char *name, size_t len)
{
	return d->dir == dir && d->len == len && memcmp(d->name, name, len) == 0;
}

/* Is name in dir known?  1 with its inode in *ino (0: there is none), else 0. */
int dcache_find(uint32_t dir, const char *name, size_t len, uint32_t *ino)
{
	if (len > DCACHE_NAME)
		return 0;
	struct dentry *d = place(dir, name, len);
	pthread_mutex_lock(&lock);
	bool hit = is(d, dir, name, len);
	if (hit)
		*ino = d->ino;
	pthread_mutex_unlock(&lock);
	return hit;
}

/* Name in dir was found to be inode ino (0: not found). */
void dcache_enter(uint32_t dir, const char *name, size_t len, uint32_t ino)
{
	if (len > DCACHE_NAME)
		return;
	struct dentry *d = place(dir, name, len);
	pthread_mutex_lock(&lock);
	d->dir = dir;
	d->ino = ino;
	d->len = len;
	memcpy(d->name, name, len);
	pthread_mutex_unlock(&lock);
}

/* Name in dir is changing. */
void dcache_drop(uint32_t dir, const char *name, size_t len)
{
	if (len > DCACHE_NAME)
		return;
	struct dentry *d = place(dir, name, len);
	pthread_mutex_lock(&lock);
	if (is(d, dir, name, len))
		d->dir = 0;
	pthread_mutex_unlock(&lock);
}

/* Directory dir's inode is freed: none of its names are known. */
void dcache_purge(uint32_t dir)
{
	pthread_mutex_lock(&lock);
	for (size_t i = 0; i < DCACHE_SIZE; i++)
		if (table[i].dir == dir)
			table[i].dir = 0;
	pthread_mutex_unlock(&lock);
}
