/* Boot information handed over by the loader (copied into the kernel). */
#ifndef _SYS_BOOT_H_
#define _SYS_BOOT_H_

#include <sys/bootinfo.h>

#define BOOT_MAX_MEM_RANGES 256

extern struct bootinfo boot_info;
extern struct boot_mem_range boot_mem[BOOT_MAX_MEM_RANGES];

#endif
