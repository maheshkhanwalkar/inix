/*
 * Device resources: the right to use a range of device registers.
 *
 * A device resource is a kernel object naming a range of one kind:
 *
 *   DEVRES_MEM    physical addresses, for vm_map_phys (memory mapped
 *                 registers, a framebuffer)
 *   DEVRES_PORT   I/O ports, for ioport_enable (machines that have them)
 *   DEVRES_IRQ    interrupt lines, for irq_bind; DEVRES_IRQ_MSI stands
 *                 for message signalled interrupts, for irq_bind_msi
 *   DEVRES_PCI    PCI functions, numbered segment << 16 | bus << 8 |
 *                 device << 3 | function, for vm_alloc_dma: DMA memory
 *                 is for one device, which an IOMMU lets reach it (and
 *                 nothing else)
 *
 * Holding a handle to one is the permission: there are no device
 * privileges besides.  The kernel gives init one resource of each kind
 * covering everything, in its handles DEVRES_ROOT_*.  A holder can make
 * a resource for part of its range with devres_create and pass that on,
 * so each driver gets the registers of its own devices and nothing else.
 */
#ifndef _SYS_DEVRES_H_
#define _SYS_DEVRES_H_

#include <stdint.h>

#define DEVRES_MEM      1
#define DEVRES_PORT     2
#define DEVRES_IRQ      3
#define DEVRES_PCI      4

/*
 * Interrupt lines are below this, the machine's numbers for them (a PC's
 * ISA lines 0..15, the GIC's interrupt ids on arm64); this one means
 * "MSI vectors".
 */
#define DEVRES_IRQ_MSI  1024

/* init's handles to the root resources. */
#define DEVRES_ROOT_MEM  1
#define DEVRES_ROOT_PORT 2
#define DEVRES_ROOT_IRQ  3
#define DEVRES_ROOT_PCI  4

/* What SYS_devres_info tells about a resource. */
struct devres_info {
	uint32_t type;          /* DEVRES_* */
	uint32_t flags;         /* DEVRES_CONFINED */
	uint64_t base;
	uint64_t size;
};

/* A PCI function (DEVRES_PCI, one) whose DMA an IOMMU confines. */
#define DEVRES_CONFINED 0x1

#ifdef _KERNEL
#include <sys/kobj.h>
#include <sys/types.h>

struct devres {
	struct kobj dr_kobj;    /* must be first */
	int dr_type;
	uint64_t dr_base;
	uint64_t dr_size;
};

struct proc;

/* Give p (init) the root resources, as handles DEVRES_ROOT_*. */
void devres_give_roots(struct proc *p);
void devres_free(struct kobj *o);
/*
 * Check that handle h is a resource of the given type covering
 * [base, base + size): returns 0, -EBADF or -EPERM.
 */
int devres_check(int h, int type, uint64_t base, uint64_t size);
/* The PCI function handle h names (a DEVRES_PCI of one): 0, -EBADF or -EPERM. */
int devres_pci_function(int h, uint32_t *dev);
#endif

#endif
