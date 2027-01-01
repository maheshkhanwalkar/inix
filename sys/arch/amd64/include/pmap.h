/* amd64 pmap: 4-level page tables. */
#ifndef _MACHINE_PMAP_H_
#define _MACHINE_PMAP_H_

#include <sys/cpu.h>
#include <sys/types.h>

#define PG_V    (1ul << 0)      /* valid (present) */
#define PG_RW   (1ul << 1)      /* writable */
#define PG_U    (1ul << 2)      /* user accessible */
#define PG_WT   (1ul << 3)      /* PAT bit 0 (write-combining with our PAT) */
#define PG_N    (1ul << 4)      /* PAT bit 1 (uncached) */
#define PG_A    (1ul << 5)      /* accessed */
#define PG_M    (1ul << 6)      /* modified */
#define PG_PS   (1ul << 7)      /* large page */
#define PG_G    (1ul << 8)      /* global */
#define PG_HELD (1ul << 9)      /* (software) not present, but the page is mapped:
                                   PROT_NONE */
#define PG_NX   (1ul << 63)     /* no execute */
#define PG_FRAME 0x000ffffffffff000ul

#define PMAP_CPU_WORDS ((MAX_CPUS + 63) / 64)

struct pmap {
	paddr_t pm_root;            /* physical address of the PML4 */
	/* CPUs that currently have this pmap loaded (for TLB shootdowns). */
	volatile uint64_t pm_active[PMAP_CPU_WORDS];
	/* With PCID: its id on each CPU, good while the CPU's generation is gen. */
	struct {
		uint32_t gen;               /* 0: none */
		uint16_t pcid;
	} pm_pcid[MAX_CPUS];
};

void pmap_tlb_poll(void);

#endif
