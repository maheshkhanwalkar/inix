/* arm64 pmap: 4-level page tables, the user half through TTBR0. */
#ifndef _MACHINE_PMAP_H_
#define _MACHINE_PMAP_H_

#include <sys/types.h>

struct pmap {
	paddr_t pm_root;            /* physical address of the level 0 table */
	uint64_t pm_asid;           /* generation and address space id (pmap.c) */
};

void pmap_tlb_poll(void);
void pmap_init_cpu(void);

#endif
