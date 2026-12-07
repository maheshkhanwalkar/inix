/* amd64 pmap: 4-level page tables. */
#ifndef _MACHINE_PMAP_H_
#define _MACHINE_PMAP_H_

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
#define PG_NX   (1ul << 63)     /* no execute */
#define PG_FRAME 0x000ffffffffff000ul

struct pmap {
	paddr_t pm_root;            /* physical address of the PML4 */
};

#endif
