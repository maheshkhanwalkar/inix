/* Kernel virtual address space management. */
#ifndef _VM_VM_KERN_H_
#define _VM_VM_KERN_H_

#include <sys/types.h>

/*
 * Map device memory (registers, framebuffers) into the kernel.  'flags'
 * are PMAP_NOCACHE / PMAP_WRITE_COMBINE.  Mappings are permanent.
 */
void *vm_map_device(paddr_t pa, size_t size, int flags);

#endif
