/*
 * A simple and fast general purpose allocator.
 *
 * Small requests (up to 2 KiB with the header) are served from
 * power-of-two size classes: each class keeps a free list of blocks
 * carved from 64 KiB arenas obtained with vm_alloc.  Freed small blocks
 * return to their class's free list; arenas are never released.  Large
 * requests get their own pages and are returned to the kernel on free.
 *
 * Every block starts with a 16 byte header recording its size class (or
 * page count), which keeps the returned pointers 16 byte aligned.
 * A spinlock makes it safe for multithreaded programs.
 */
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <inix/sys.h>

#define MIN_SHIFT   4                       /* 16 bytes */
#define MAX_SHIFT   11                      /* 2 KiB */
#define NCLASSES    (MAX_SHIFT - MIN_SHIFT + 1)
#define ARENA_SIZE  (64 * 1024)
#define PAGE_SIZE   4096
#define LARGE       0xffffffffu

struct header {
	uint32_t class;             /* size class, or LARGE */
	uint32_t magic;
	uint64_t size;              /* LARGE: bytes mapped, including the header */
};

#define MAGIC 0xa110cu

struct free_block {
	struct free_block *next;
};

static struct free_block *free_lists[NCLASSES];
static char *arena_pos, *arena_end;
static volatile int lock;

static void acquire(void)
{
	while (__atomic_exchange_n(&lock, 1, __ATOMIC_ACQUIRE))
		while (lock)
			__builtin_ia32_pause();
}

static void release(void)
{
	__atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
}

static int size_class(size_t total)
{
	int c = 0;
	while (((size_t)1 << (c + MIN_SHIFT)) < total)
		c++;
	return c;
}

static void *alloc_small(int c)
{
	size_t bsize = (size_t)1 << (c + MIN_SHIFT);
	struct free_block *b = free_lists[c];

	if (b) {
		free_lists[c] = b->next;
		return b;
	}
	if (arena_end - arena_pos < (ptrdiff_t)bsize) {
		/* The tail of the old arena is lost; it is smaller than 2 KiB. */
		long r = sys_vm_alloc(NULL, ARENA_SIZE, PROT_READ | PROT_WRITE);
		if (r < 0)
			return NULL;
		arena_pos = (char *)r;
		arena_end = arena_pos + ARENA_SIZE;
	}
	void *p = arena_pos;
	arena_pos += bsize;
	return p;
}

void *malloc(size_t size)
{
	struct header *h;

	if (size > ((size_t)1 << 46)) {
		errno = ENOMEM;
		return NULL;
	}
	size_t total = size + sizeof(*h);
	if (total <= ((size_t)1 << MAX_SHIFT)) {
		int c = size_class(total);
		acquire();
		h = alloc_small(c);
		release();
		if (!h) {
			errno = ENOMEM;
			return NULL;
		}
		h->class = c;
	} else {
		total = (total + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
		long r = sys_vm_alloc(NULL, total, PROT_READ | PROT_WRITE);
		if (r < 0) {
			errno = ENOMEM;
			return NULL;
		}
		h = (struct header *)r;
		h->class = LARGE;
		h->size = total;
	}
	h->magic = MAGIC;
	return h + 1;
}

static size_t usable_size(struct header *h)
{
	if (h->class == LARGE)
		return h->size - sizeof(*h);
	return ((size_t)1 << (h->class + MIN_SHIFT)) - sizeof(*h);
}

void free(void *ptr)
{
	if (!ptr)
		return;
	struct header *h = (struct header *)ptr - 1;
	if (h->magic != MAGIC)
		abort();                /* double free or corruption */
	h->magic = 0;
	if (h->class == LARGE) {
		sys_vm_free(h, h->size);
		return;
	}
	struct free_block *b = (struct free_block *)h;
	acquire();
	b->next = free_lists[h->class];
	free_lists[h->class] = b;
	release();
}

void *calloc(size_t n, size_t size)
{
	if (size && n > SIZE_MAX / size) {
		errno = ENOMEM;
		return NULL;
	}
	void *p = malloc(n * size);
	/* Fresh large blocks are already zero, but small ones may be reused. */
	if (p)
		memset(p, 0, n * size);
	return p;
}

void *realloc(void *ptr, size_t size)
{
	if (!ptr)
		return malloc(size);
	if (!size) {
		free(ptr);
		return NULL;
	}
	size_t old = usable_size((struct header *)ptr - 1);
	if (size <= old && size > old / 2)
		return ptr;
	void *p = malloc(size);
	if (p) {
		memcpy(p, ptr, size < old ? size : old);
		free(ptr);
	}
	return p;
}
