/*
 * IOMMU drivers and the machine independent part (iommu.c): what each
 * driver (VT-d, AMD-Vi) provides, and what it may use.
 */
#ifndef _DEV_IOMMU_IOMMUVAR_H_
#define _DEV_IOMMU_IOMMUVAR_H_

#include <sys/iommu.h>
#include <sys/types.h>

struct iommu_unit;
struct iommu_domain;

/* Page protection in IOMMU page tables. */
#define IOMMU_READ  1                   /* the device may read */
#define IOMMU_WRITE 2                   /* ... and write */

struct iommu_ops {
	/* Does the unit translate for dev? */
	bool (*covers)(struct iommu_unit *u, uint32_t dev);
	/*
	 * The requester ids dev's DMA may arrive with (behind a bridge, the
	 * bridge's, say): dev first.  How many, at most max.
	 */
	int (*aliases)(struct iommu_unit *u, uint32_t dev, uint32_t *ids, int max);
	/* Translate dev through domain d from now on (and forget what was cached). */
	int (*attach)(struct iommu_unit *u, uint32_t dev, struct iommu_domain *d);
	/* Forget cached translations of d, and wait until they are gone. */
	void (*flush)(struct iommu_unit *u, struct iommu_domain *d);
	/*
	 * A page table entry in a table of 'level' (1: the last): a page at
	 * pa if leaf, else the table below, at pa.  prot: IOMMU_READ, _WRITE.
	 * Bit 0 must be set: it means "present" in both formats.
	 */
	uint64_t (*pte)(paddr_t pa, unsigned level, bool leaf, int prot);
	/* Report faults since the last call. */
	void (*poll)(struct iommu_unit *u);
};

/* One IOMMU.  A driver's own structure begins with it. */
struct iommu_unit {
	const struct iommu_ops *ops;
	int kind;                       /* IOMMU_VTD, IOMMU_AMDVI */
	char name[24];                  /* for messages: "VT-d at 0xfed90000" */
	uint16_t segment;               /* the PCI segment of its devices */
	unsigned levels;                /* of its page tables: 3 (39-bit) or 4 (48-bit) */
	bool coherent;                  /* its table walks see the CPU's caches */
	uint32_t ndomains;              /* domain ids it has: 1 .. ndomains - 1 */
	uint32_t next_domain;
	struct iommu_unit *next;
};

#define IOMMU_ALIASES 8

/* A page table, and the devices translated through it. */
struct iommu_domain {
	struct iommu_unit *unit;
	uint16_t id;                    /* tags its translations in the unit's caches */
	paddr_t root;                   /* top page table */
	int ndevs;
	uint32_t devs[IOMMU_ALIASES * 2];
	struct iommu_domain *next;
};

/*
 * Add a unit that is ready to translate (it need not be turned on
 * yet).  A unit that covers only some devices must come before one
 * that takes all the rest (its covers() is asked first).
 */
void iommu_register(struct iommu_unit *u);

/*
 * Map [pa, pa + size) at the same address for the devices first to last
 * (of one segment): the firmware's own memory (RMRR, IVMD) that devices
 * go on using, mapped before translation is turned on.  A range applies
 * to the devices there are (found at boot), a single device whether it
 * is there or not.
 */
void iommu_reserve(uint32_t first, uint32_t last, paddr_t pa, size_t size, int prot);

/* The PCI functions found at boot (segment 0), and their header types. */
struct iommu_pci {
	uint32_t dev;
	uint8_t header;                 /* 0: a device, 1: a bridge (bit 7 cleared) */
};
extern struct iommu_pci iommu_pci[];
extern int iommu_npci;

/* Make CPU writes to tables visible to a unit whose walks don't snoop (clflush). */
void iommu_sync(const struct iommu_unit *u, const volatile void *p, size_t len);

/* Wait for cond, polling, for up to about a second: false if it never came. */
#define IOMMU_WAIT(cond) ({                                     \
	bool __ok = false;                                      \
	for (uint64_t __t = nanouptime() + 1000000000ull;       \
	     !(__ok = (cond)) && nanouptime() < __t; )          \
		cpu_relax();                                    \
	__ok;                                                   \
})

/* "bb:dd.f" of a requester id, for messages. */
void iommu_dev_name(uint32_t dev, char buf[16]);

/* The drivers (machine dependent): each finds its units and registers them. */
void dmar_init(void);
void amdvi_init(void);

/* PCI configuration space at boot, before the pci server owns it (segment 0). */
uint32_t pci_cfg_read(unsigned bus, unsigned dev, unsigned fn, unsigned reg, unsigned width);

#endif
