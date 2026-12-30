/*
 * PCI for drivers (Inix specific): the pci server's protocol (PCI_* in
 * <inix/proto.h>) as calls.  init gives drivers the server as their
 * startup handle "pci".
 */
#ifndef _INIX_PCI_H_
#define _INIX_PCI_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct pci_dev {
	int handle;                     /* to the server, for this function */
	int dma;                        /* its device resource, for DMA (0: not got yet) */
	int next;                       /* where pci_find_class goes on from */
	uint8_t bus, dev, fn;
	uint16_t vendor, device;
	uint8_t class, subclass, progif;
};

/* Standard configuration space registers. */
#define PCI_COMMAND       0x04
#define  PCI_CMD_IO       0x0001
#define  PCI_CMD_MEMORY   0x0002
#define  PCI_CMD_MASTER   0x0004
#define  PCI_CMD_INTX_OFF 0x0400
#define PCI_STATUS        0x06
#define  PCI_STATUS_CAPS  0x0010
#define PCI_BAR0          0x10
#define PCI_CAP_PTR       0x34

#define PCI_CAP_MSI       0x05
#define PCI_CAP_MSIX      0x11

/*
 * Take the next function after *d with the given class, subclass and
 * programming interface (-1 matches any) that no driver has, into *d.
 * Start with a zeroed *d.  Returns false if there is none.
 *
 *	struct pci_dev d = { 0 };
 *	while (pci_find_class(1, 6, 1, &d))
 *		... d is ours ...
 */
bool pci_find_class(int class, int subclass, int progif, struct pci_dev *d);

/* Give a function back (one we cannot drive) and close its handle. */
void pci_release(struct pci_dev *d);

/* Configuration space; a read that fails gives all ones. */
uint32_t pci_read32(const struct pci_dev *d, unsigned reg);
uint16_t pci_read16(const struct pci_dev *d, unsigned reg);
uint8_t pci_read8(const struct pci_dev *d, unsigned reg);
/* Writes reach only PCI_COMMAND and registers from 0x40 on. */
int pci_write32(const struct pci_dev *d, unsigned reg, uint32_t v);
int pci_write16(const struct pci_dev *d, unsigned reg, uint16_t v);

/*
 * Map memory BAR i (MAP_UNCACHED, ... from <sys/syscall.h>) and return
 * its address, storing its size in *size if size is not NULL; NULL if
 * the function has no such memory BAR.
 */
volatile void *pci_map_bar(const struct pci_dev *d, int i, int cache, uint64_t *size);

/*
 * Route the function's interrupt to notification 'bits' on endpoint ep
 * through MSI (or MSI-X's first vector, for a function without MSI), and
 * disable its legacy interrupt line.  Returns 0, or a negative errno if
 * the function has neither (or no vector was free).
 */
int pci_enable_msi(const struct pci_dev *d, int ep, uint64_t bits);

/* A function, as PCI_LIST tells of it. */
struct pci_info {
	uint8_t bus, dev, fn;
	uint8_t header;                 /* its header's type: 0, 1 a bridge, 2 a CardBus one */
	uint16_t vendor, device;
	uint16_t subvendor, subdevice;  /* (0 for a bridge) */
	uint8_t class, subclass, progif, revision;
	uint8_t claimed;                /* a driver has it */
	uint8_t pad[3];
};

/* Every function there is, at most max into list: how many, or -errno. */
int pci_list(struct pci_info *list, int max);

/*
 * An Intel GPU's Video BIOS Table (how the board is wired: its outputs,
 * its panel), from the firmware's OpRegion: its length (at most max
 * bytes are copied), or -errno (-ENODEV: there is none).
 */
long pci_vbt(const struct pci_dev *d, void *buf, size_t max);

/*
 * DMA memory for the function to reach: zeroed and physically
 * contiguous; returns its address, and its physical address (the one to
 * give the device) in *pa, or NULL.  Where an IOMMU confines the device,
 * this memory is all it can reach.
 */
void *pci_dma_alloc(struct pci_dev *d, size_t size, uint64_t *pa);

/*
 * Give back memory of pci_dma_alloc (the address and size it was given):
 * its pages are freed, and the device no longer reaches them.  The
 * device must have stopped using it.  (Memory a client maps too, the
 * driver makes a DMA memory object of instead, sys_memobj_create_dma:
 * that goes with its last mapping and handle.)
 */
void pci_dma_free(void *va, size_t size);

/*
 * The function's device resource (DEVRES_PCI), for the DMA system
 * calls: memory objects it reaches (sys_memobj_create_dma) and their
 * pages' addresses (sys_memobj_pages).  Negative: none.
 */
int pci_dma_resource(struct pci_dev *d);

#endif
