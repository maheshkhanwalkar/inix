/* Boot information handed over by the loader (copied into the kernel). */
#ifndef KERNEL_BOOT_H
#define KERNEL_BOOT_H

#include <inix/bootinfo.h>

#define BOOT_MAX_MEM_RANGES 256

extern struct bootinfo boot_info;
extern struct boot_mem_range boot_mem[BOOT_MAX_MEM_RANGES];

#endif
