/*
 * Device resources (see <sys/devres.h>): ranges of physical addresses,
 * I/O ports, interrupt lines or PCI functions, held through handles.
 * The calls that reach devices (vm_map_phys, ioport_enable, irq_bind,
 * irq_bind_msi, vm_alloc_dma) take one and check that it covers what
 * they are asked for.
 */
#include <sys/devres.h>
#include <sys/errno.h>
#include <sys/iommu.h>
#include <sys/kmem.h>
#include <sys/machdep.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <machine/frame.h>
#include <machine/vmparam.h>
#include <vm/vm_map.h>
#include <lib/libkern/libkern.h>

static struct devres *devres_alloc(int type, uint64_t base, uint64_t size)
{
	struct devres *r = kmem_zalloc(sizeof(*r));
	if (r) {
		r->dr_kobj.ko_type = KOBJ_DEVRES;
		r->dr_type = type;
		r->dr_base = base;
		r->dr_size = size;
	}
	return r;
}

void devres_free(struct kobj *o)
{
	kmem_free(o, sizeof(struct devres));
}

/* Is [base, base + size) within [rbase, rbase + rsize)?  Nothing overflows. */
static bool within(uint64_t base, uint64_t size, uint64_t rbase, uint64_t rsize)
{
	return size <= rsize && base >= rbase && base - rbase <= rsize - size;
}

/* Does r cover [base, base + size)? */
static bool covers(const struct devres *r, uint64_t base, uint64_t size)
{
	uint64_t rbase = r->dr_base, rsize = r->dr_size;

	/* Memory is mapped by pages: a resource covers the pages it touches. */
	if (r->dr_type == DEVRES_MEM) {
		uint64_t end = rbase + rsize;
		rbase = ALIGN_DOWN(rbase, PAGE_SIZE);
		if (end > rbase && end < UINT64_MAX - PAGE_SIZE)
			rsize = ALIGN_UP(end, PAGE_SIZE) - rbase;
	}
	return within(base, size, rbase, rsize);
}

static struct devres *get(int h)
{
	return (struct devres *)handle_get(curproc, h, KOBJ_DEVRES, NULL);
}

int devres_check(int h, int type, uint64_t base, uint64_t size)
{
	struct devres *r = get(h);
	if (!r)
		return -EBADF;
	return r->dr_type == type && size && covers(r, base, size) ? 0 : -EPERM;
}

int devres_pci_function(int h, uint32_t *dev)
{
	struct devres *r = get(h);
	if (!r)
		return -EBADF;
	if (r->dr_type != DEVRES_PCI || r->dr_size != 1)
		return -EPERM;
	*dev = r->dr_base;
	return 0;
}

void devres_give_roots(struct proc *p)
{
	static const struct { int type, handle; uint64_t size; } roots[] = {
		{ DEVRES_MEM, DEVRES_ROOT_MEM, UINT64_MAX },
		{ DEVRES_PORT, DEVRES_ROOT_PORT, 0x10000 },
		{ DEVRES_IRQ, DEVRES_ROOT_IRQ, DEVRES_IRQ_MSI + 1 },
		{ DEVRES_PCI, DEVRES_ROOT_PCI, 1ull << 32 },
	};
	for (size_t i = 0; i < ARRAY_SIZE(roots); i++) {
		struct devres *r = devres_alloc(roots[i].type, 0, roots[i].size);
		if (!r || handle_install(p, &r->dr_kobj, 0) != roots[i].handle)
			panic("cannot give init its device resources");
	}
}

/* (parent, base, size) -> handle to a resource for that part of parent. */
long sys_devres_create(struct trap_frame *f)
{
	struct devres *parent = get(frame_arg(f, 0));
	uint64_t base = frame_arg(f, 1), size = frame_arg(f, 2);

	if (!parent)
		return -EBADF;
	if (!size || !within(base, size, parent->dr_base, parent->dr_size))
		return -EPERM;  /* exactly within the parent, not rounded to pages */
	struct devres *r = devres_alloc(parent->dr_type, base, size);
	if (!r)
		return -ENOMEM;
	int h = handle_install(curproc, &r->dr_kobj, 0);
	if (h < 0)
		devres_free(&r->dr_kobj);
	return h;
}

/* (handle, struct devres_info *) */
long sys_devres_info(struct trap_frame *f)
{
	struct devres *r = get(frame_arg(f, 0));
	if (!r)
		return -EBADF;
	struct devres_info di = { .type = r->dr_type, .base = r->dr_base, .size = r->dr_size };
	if (r->dr_type == DEVRES_PCI && r->dr_size == 1 && iommu_confines(r->dr_base))
		di.flags |= DEVRES_CONFINED;
	return copyout(&di, (void *)frame_arg(f, 1), sizeof(di)) ? -EFAULT : 0;
}

/* (resource): let the process use the I/O ports of the resource, until it exits. */
long sys_ioport_enable(struct trap_frame *f)
{
	struct devres *r = get(frame_arg(f, 0));
	if (!r)
		return -EBADF;
	if (r->dr_type != DEVRES_PORT)
		return -EPERM;
	return cpu_ioport_enable(curproc, r->dr_base, r->dr_size);
}
