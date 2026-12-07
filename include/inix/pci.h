/*
 * PCI configuration access for user-space drivers (Inix specific).
 * Drivers need the SPAWN_DRIVER privilege, which grants port I/O.
 */
#ifndef _INIX_PCI_H_
#define _INIX_PCI_H_

#include <stdbool.h>
#include <stdint.h>

struct pci_dev {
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

uint32_t pci_read32(const struct pci_dev *d, unsigned reg);
uint16_t pci_read16(const struct pci_dev *d, unsigned reg);
uint8_t pci_read8(const struct pci_dev *d, unsigned reg);
void pci_write32(const struct pci_dev *d, unsigned reg, uint32_t v);
void pci_write16(const struct pci_dev *d, unsigned reg, uint16_t v);

/*
 * Find the n-th (from 0) function with the given class, subclass and
 * programming interface (-1 matches any).  Returns false if there is none.
 */
bool pci_find_class(int class, int subclass, int progif, int n, struct pci_dev *out);

/* The physical address of memory BAR i (32 or 64 bit), 0 if it is not one. */
uint64_t pci_bar_mem(const struct pci_dev *d, int i);

/* Offset of capability 'id' in configuration space, 0 if absent. */
unsigned pci_find_cap(const struct pci_dev *d, uint8_t id);

/*
 * Route the function's interrupt to notification 'bits' on endpoint ep
 * through MSI, and disable its legacy interrupt line.  Returns 0, or a
 * negative errno if the function has no MSI (or no vector was free).
 */
int pci_enable_msi(const struct pci_dev *d, int ep, uint64_t bits);

#endif
