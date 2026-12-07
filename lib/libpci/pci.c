/*
 * PCI configuration space through the legacy mechanism #1 ports: write
 * the function's address to CONFIG_ADDRESS (0xcf8), then access the
 * register through CONFIG_DATA (0xcfc).  It reaches the first 256 bytes
 * of every function, which is all the drivers here need.
 *
 * The two-step access is not atomic: two threads (or two drivers) using
 * it at once could read each other's registers.  Each driver here does
 * its PCI set-up from one thread, and the drivers start one at a time,
 * which keeps that from happening.  More concurrent drivers would want a
 * PCI server, or the memory-mapped (ECAM) configuration space.
 */
#include <inix/pci.h>
#include <inix/sys.h>
#include <machine/pio.h>

#define CONFIG_ADDRESS 0xcf8
#define CONFIG_DATA    0xcfc

static void select_reg(const struct pci_dev *d, unsigned reg)
{
	outl(CONFIG_ADDRESS, 0x80000000u | (uint32_t)d->bus << 16 | (uint32_t)d->dev << 11 |
			     (uint32_t)d->fn << 8 | (reg & 0xfc));
}

uint32_t pci_read32(const struct pci_dev *d, unsigned reg)
{
	select_reg(d, reg);
	return inl(CONFIG_DATA);
}

uint16_t pci_read16(const struct pci_dev *d, unsigned reg)
{
	return pci_read32(d, reg) >> (8 * (reg & 2));
}

uint8_t pci_read8(const struct pci_dev *d, unsigned reg)
{
	return pci_read32(d, reg) >> (8 * (reg & 3));
}

void pci_write32(const struct pci_dev *d, unsigned reg, uint32_t v)
{
	select_reg(d, reg);
	outl(CONFIG_DATA, v);
}

void pci_write16(const struct pci_dev *d, unsigned reg, uint16_t v)
{
	select_reg(d, reg);
	outw(CONFIG_DATA + (reg & 2), v);
}

bool pci_find_class(int class, int subclass, int progif, int n, struct pci_dev *out)
{
	for (unsigned bus = 0; bus < 256; bus++) {
		for (unsigned dev = 0; dev < 32; dev++) {
			for (unsigned fn = 0; fn < 8; fn++) {
				struct pci_dev d = { .bus = bus, .dev = dev, .fn = fn };
				uint32_t id = pci_read32(&d, 0);
				if ((id & 0xffff) == 0xffff) {
					if (fn == 0)
						break;          /* no device */
					continue;
				}
				uint32_t cls = pci_read32(&d, 0x08);
				d.vendor = id & 0xffff;
				d.device = id >> 16;
				d.class = cls >> 24;
				d.subclass = cls >> 16;
				d.progif = cls >> 8;
				if ((class < 0 || d.class == class) &&
				    (subclass < 0 || d.subclass == subclass) &&
				    (progif < 0 || d.progif == progif) && n-- == 0) {
					*out = d;
					return true;
				}
				/* Single-function devices answer for every function. */
				if (fn == 0 && !(pci_read8(&d, 0x0e) & 0x80))
					break;
			}
		}
	}
	return false;
}

uint64_t pci_bar_mem(const struct pci_dev *d, int i)
{
	uint32_t lo = pci_read32(d, PCI_BAR0 + 4 * i);
	if (lo & 1)
		return 0;                       /* an I/O BAR */
	uint64_t addr = lo & ~0xfu;
	if (((lo >> 1) & 3) == 2)               /* 64 bit */
		addr |= (uint64_t)pci_read32(d, PCI_BAR0 + 4 * (i + 1)) << 32;
	return addr;
}

unsigned pci_find_cap(const struct pci_dev *d, uint8_t id)
{
	if (!(pci_read16(d, PCI_STATUS) & PCI_STATUS_CAPS))
		return 0;
	unsigned off = pci_read8(d, PCI_CAP_PTR) & 0xfc;
	for (int limit = 48; off && limit > 0; limit--) {
		if (pci_read8(d, off) == id)
			return off;
		off = pci_read8(d, off + 1) & 0xfc;
	}
	return 0;
}

int pci_enable_msi(const struct pci_dev *d, int ep, uint64_t bits)
{
	unsigned cap = pci_find_cap(d, PCI_CAP_MSI);
	if (!cap)
		return -1;
	uint64_t msg[2];
	int r = sys_irq_bind_msi(ep, bits, msg);
	if (r < 0)
		return r;

	/* Message address and data; the layout depends on 64-bit support. */
	uint16_t ctl = pci_read16(d, cap + 2);
	pci_write32(d, cap + 4, (uint32_t)msg[0]);
	if (ctl & 0x80) {
		pci_write32(d, cap + 8, msg[0] >> 32);
		pci_write16(d, cap + 12, msg[1]);
	} else {
		pci_write16(d, cap + 8, msg[1]);
	}
	/* One vector (MME = 0), enabled; legacy INTx off. */
	pci_write16(d, cap + 2, (ctl & ~0x70) | 1);
	pci_write16(d, PCI_COMMAND, pci_read16(d, PCI_COMMAND) | PCI_CMD_INTX_OFF);
	return 0;
}
