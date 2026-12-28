/* System information structures returned by the kernel (ABI). */
#ifndef _SYS_SYSINFO_H_
#define _SYS_SYSINFO_H_

#include <stdint.h>

struct sys_sysinfo {
	uint64_t uptime_ns;
	int64_t boot_time;      /* seconds since 1970 (UTC) at boot, 0 if unknown */
	uint64_t mem_total;     /* bytes */
	uint64_t mem_free;
	uint32_t ncpus;
	uint32_t nprocs;
	uint32_t nthreads;
	uint32_t hz;
	char sysname[16];
	char release[16];
	char machine[16];
	int64_t boot_time_ns;   /* the time of day less uptime_ns: boot_time in ns,
				   more exact, and moved as the clock was set */
	uint32_t iommu;         /* what confines devices' DMA: IOMMU_* */
	uint32_t mem_cached_kib; /* KiB of caches the kernel takes back when it runs out
				    (discardable memory objects): in use, but as good as free */
};

/* What confines devices' DMA (struct sys_sysinfo's iommu). */
#define IOMMU_NONE  0
#define IOMMU_VTD   1                   /* Intel VT-d */
#define IOMMU_AMDVI 2                   /* AMD-Vi */

struct proc_info {
	int32_t pid;
	int32_t ppid;
	uint32_t nthreads;
	uint32_t flags;         /* PI_* */
	uint64_t mem;           /* bytes of memory owned (mapped, charged) */
	char name[16];
	uint32_t uid, gid;
	int32_t pgid;
	uint32_t domain;        /* its process domain (0: the system's) */
	uint32_t prio;          /* its first thread's priority (0 is the most urgent) */
	uint64_t cpu_ns;        /* CPU time it has had */
	uint64_t resident;      /* bytes of it in memory: pages touched (demand zero) */
};

/* SYS_cputime's which. */
#define CPUTIME_PROC     0
#define CPUTIME_THREAD   1
#define CPUTIME_CHILDREN 2

/* proc_info flags (the kernel's P_* of the same values). */
#define PI_EXITING      0x2     /* its threads are dying */
#define PI_ZOMBIE       0x4     /* gone, but for its exit status */
#define PI_STOPPED      0x8     /* stopped (SIGSTOP, ...) */

/* What SYS_bootinfo tells driver processes. */
struct sys_bootinfo {
	uint64_t fb_phys;
	uint64_t fb_size;
	uint32_t fb_width, fb_height, fb_pitch;
	uint8_t fb_red_shift, fb_green_shift, fb_blue_shift, fb_pad;
	uint64_t initrd_phys;
	uint64_t initrd_size;
	/* The serial console's registers and interrupt line (a DEVRES_IRQ number). */
	uint32_t serial_type;           /* SERIAL_* */
	uint32_t serial_irq;
	uint64_t serial_base;           /* an I/O port, or a physical address */
	/* PCI configuration space: memory mapped (ECAM, bus 0's), or 0: I/O ports 0xcf8. */
	uint64_t pci_ecam;
	uint32_t pci_buses;             /* (from bus 0) */
	uint32_t pad2;
	/* The boot partition's GPT unique GUID (as on disk), or zero. */
	uint8_t boot_part[16];
	/* The root file system's device, as the loader was told it (loader.conf), or "". */
	char root[64];
};

#define SERIAL_NONE  0
#define SERIAL_16550 1                  /* a PC's COM port, at I/O ports */
#define SERIAL_PL011 2                  /* ARM's PL011, memory mapped */

#endif
