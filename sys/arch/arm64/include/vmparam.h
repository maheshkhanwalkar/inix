/*
 * arm64 virtual memory layout (4 KiB pages, 48-bit addresses).  User space
 * is translated through TTBR0, the kernel half through TTBR1.
 *
 *   0000000000000000 - 00007fffffffffff   user space (128 TiB)
 *   ffff800000000000 - ffffbfffffffffff   direct map of physical memory
 *   ffffc00000000000 - ffffc0ffffffffff   kernel virtual area (MMIO, stacks)
 *   ffffffff80000000 - ffffffffffffffff   kernel image
 */
#ifndef _MACHINE_VMPARAM_H_
#define _MACHINE_VMPARAM_H_

#define PAGE_SHIFT     12
#define PAGE_SIZE      (1ul << PAGE_SHIFT)

#define USER_BASE      0x0000000000001000ul
#define USER_TOP       0x0000800000000000ul
#define HHDM_BASE      0xffff800000000000ul
#define HHDM_SIZE      0x0000400000000000ul
#define KVA_BASE       0xffffc00000000000ul
#define KVA_SIZE       0x0000010000000000ul
#define KERNEL_VBASE   0xffffffff80000000ul

/* User address space layout. */
#define USER_MMAP_BASE  0x0000100000000000ul  /* vm_alloc() and friends */
#define USER_STACK_TOP  0x00007ffffffff000ul  /* main thread stack grows down */

#endif
