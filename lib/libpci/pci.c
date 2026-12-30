/* PCI for drivers: requests to the pci server (see <inix/pci.h>). */
#include <errno.h>
#include <inix/ipc.h>
#include <inix/pci.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>

/* The server: from init (drivers), or /srv/pci (root, by hand). */
static int server(void)
{
	static int h;
	if (h <= 0 && (h = startup_handle("pci")) < 0)
		h = ns_lookup("pci", false);
	return h;
}

bool pci_find_class(int class, int subclass, int progif, struct pci_dev *d)
{
	struct ipc_msg m = { .tag = PCI_FIND, .w = { class, subclass, progif, d->next } };
	if (ipc_rpc(server(), &m) < 0)
		return false;
	*d = (struct pci_dev){
		.handle = m.w[3],
		.next = (m.w[2] >> 32) + 1,
		.bus = m.w[2] >> 16, .dev = m.w[2] >> 8, .fn = m.w[2],
		.vendor = m.w[1], .device = m.w[1] >> 16,
		.class = m.w[1] >> 32, .subclass = m.w[1] >> 40, .progif = m.w[1] >> 48,
	};
	return true;
}

int pci_list(struct pci_info *list, int max)
{
	struct ipc_msg m = { .tag = PCI_LIST, .rbuf = list, .rmax = max * sizeof(*list) };
	long n = ipc_rpc(server(), &m);
	return n < 0 ? (int)n : (int)(m.rlen / sizeof(*list));
}

long pci_vbt(const struct pci_dev *d, void *buf, size_t max)
{
	struct ipc_msg m = { .tag = PCI_VBT, .rbuf = buf, .rmax = max };
	return ipc_rpc(d->handle, &m);
}

static uint32_t read_reg(const struct pci_dev *d, unsigned reg, unsigned width)
{
	struct ipc_msg m = { .tag = PCI_READ, .w = { reg, width } };
	return ipc_rpc(d->handle, &m) < 0 ? 0xffffffff : (uint32_t)m.w[1];
}

static int write_reg(const struct pci_dev *d, unsigned reg, unsigned width, uint32_t v)
{
	struct ipc_msg m = { .tag = PCI_WRITE, .w = { reg, width, v } };
	return ipc_rpc(d->handle, &m);
}

uint32_t pci_read32(const struct pci_dev *d, unsigned reg) { return read_reg(d, reg, 4); }
uint16_t pci_read16(const struct pci_dev *d, unsigned reg) { return read_reg(d, reg, 2); }
uint8_t pci_read8(const struct pci_dev *d, unsigned reg) { return read_reg(d, reg, 1); }

int pci_write32(const struct pci_dev *d, unsigned reg, uint32_t v)
{
	return write_reg(d, reg, 4, v);
}

int pci_write16(const struct pci_dev *d, unsigned reg, uint16_t v)
{
	return write_reg(d, reg, 2, v);
}

volatile void *pci_map_bar(const struct pci_dev *d, int i, int cache, uint64_t *size)
{
	struct ipc_msg m = { .tag = PCI_BAR, .w = { i } };
	if (ipc_rpc(d->handle, &m) < 0)
		return NULL;
	int res = m.w[3];
	uint64_t base = m.w[1], len = m.w[2], off = base & 0xfff;
	struct devres_info di;
	long va = -1;
	if (sys_devres_info(res, &di) == 0 && di.type == DEVRES_MEM)
		va = sys_vm_map_phys(res, base - off, (len + off + 0xfff) & ~0xfffull, cache);
	sys_handle_close(res);
	if (va < 0)
		return NULL;
	if (size)
		*size = len;
	return (volatile uint8_t *)va + off;
}

int pci_enable_msi(const struct pci_dev *d, int ep, uint64_t bits)
{
	struct ipc_msg m = { .tag = PCI_MSI | IPC_TAG_HANDLE, .w = { bits, 0, 0, ep } };
	return ipc_rpc(d->handle, &m);
}

int pci_dma_resource(struct pci_dev *d)
{
	if (!d->dma) {
		struct ipc_msg m = { .tag = PCI_DEVICE };
		long r = ipc_rpc(d->handle, &m);
		if (r < 0)
			return r;
		if (!(m.tag & IPC_TAG_HANDLE))
			return -ENXIO;
		d->dma = m.w[3];
	}
	return d->dma;
}

void *pci_dma_alloc(struct pci_dev *d, size_t size, uint64_t *pa)
{
	int res = pci_dma_resource(d);
	long va = res < 0 ? res : sys_vm_alloc_dma(res, size, pa);
	return va < 0 ? NULL : (void *)va;
}

void pci_dma_free(void *va, size_t size)
{
	if (va)
		sys_vm_free(va, size);
}

void pci_release(struct pci_dev *d)
{
	struct ipc_msg m = { .tag = PCI_RELEASE };
	ipc_rpc(d->handle, &m);
	sys_handle_close(d->handle);
	if (d->dma > 0)
		sys_handle_close(d->dma);
	d->handle = -1;
	d->dma = 0;
}
