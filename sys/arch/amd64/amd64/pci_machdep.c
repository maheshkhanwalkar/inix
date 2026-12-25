/*
 * PCI configuration space for the kernel: only at boot, to find the
 * devices an IOMMU translates for, before the pci server owns the
 * configuration ports.  (Two users of the ports at once would mix
 * up each other's address and data steps.)
 */
#include <sys/systm.h>
#include <dev/iommu/iommuvar.h>
#include <machine/pio.h>

#define CONFIG_ADDRESS 0xcf8
#define CONFIG_DATA    0xcfc

uint32_t pci_cfg_read(unsigned bus, unsigned dev, unsigned fn, unsigned reg, unsigned width)
{
	outl(CONFIG_ADDRESS, 0x80000000u | bus << 16 | dev << 11 | fn << 8 | (reg & 0xfc));
	switch (width) {
	case 1:
		return inb(CONFIG_DATA + (reg & 3));
	case 2:
		return inw(CONFIG_DATA + (reg & 2));
	default:
		return inl(CONFIG_DATA);
	}
}
