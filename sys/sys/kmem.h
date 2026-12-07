/*
 * Kernel memory allocator, modelled on NetBSD's kmem(9): the caller passes
 * the size to kmem_free() as well, so no per-allocation header is needed.
 */
#ifndef _SYS_KMEM_H_
#define _SYS_KMEM_H_

#include <sys/types.h>

void *kmem_alloc(size_t size);      /* NULL if out of memory */
void *kmem_zalloc(size_t size);
void kmem_free(void *ptr, size_t size);

#endif
