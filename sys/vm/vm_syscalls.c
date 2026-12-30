/*
 * The memory system calls: anonymous memory, device memory (with a
 * device resource) and DMA memory (for drivers).
 */
#include <sys/boot.h>
#include <sys/devres.h>
#include <sys/errno.h>
#include <sys/iommu.h>
#include <sys/proc.h>
#include <sys/sysproto.h>
#include <sys/systm.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>
#include <vm/vm_phys.h>
#include <machine/frame.h>
#include <lib/libkern/libkern.h>

/* ------------------------------------------------------------- memory */

/*
 * With VM_REPLACE and an address, what is mapped there goes first, in
 * this call: under the kernel lock, so no other thread's mapping can
 * take the place between.  (If the new mapping then fails, the old one
 * is gone anyway, as with Linux's MAP_FIXED.)
 */
int vm_replace(vaddr_t addr, size_t size, int flags)
{
	if (!(flags & VM_REPLACE) || !addr)
		return 0;
	return vm_unmap(curproc->p_vmspace, addr, ALIGN_UP(size, PAGE_SIZE));
}

long sys_vm_alloc(struct trap_frame *f)
{
	vaddr_t addr = frame_arg(f, 0);
	int prot = frame_arg(f, 2) & (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE);
	int err = vm_replace(addr, frame_arg(f, 1), frame_arg(f, 2));
	if (!err)
		err = vm_map_anon(curproc->p_vmspace, &addr, frame_arg(f, 1), prot);
	return err ? err : (long)addr;
}

long sys_vm_free(struct trap_frame *f)
{
	return vm_unmap(curproc->p_vmspace, frame_arg(f, 0), frame_arg(f, 1));
}

/* (addr, oldsize, newsize) -> where it is now: as mremap with MREMAP_MAYMOVE. */
long sys_vm_remap(struct trap_frame *f)
{
	vaddr_t to;
	int err = vm_remap(curproc->p_vmspace, frame_arg(f, 0), frame_arg(f, 1), frame_arg(f, 2),
			   &to);
	return err ? err : (long)to;
}

/* (addr, size): as madvise with MADV_DONTNEED. */
long sys_vm_discard(struct trap_frame *f)
{
	return vm_discard(curproc->p_vmspace, frame_arg(f, 0), frame_arg(f, 1));
}

/* (addr, size, prot): as mprotect. */
long sys_vm_protect(struct trap_frame *f)
{
	int prot = frame_arg(f, 2);
	if (prot & ~(VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE))
		return -EINVAL;
	return vm_protect(curproc->p_vmspace, frame_arg(f, 0), frame_arg(f, 1), prot);
}

/*
 * (resource, paddr, size, cache): map device memory that the resource
 * covers.  Whatever the resource, RAM is not device memory: no process
 * maps the kernel's memory or another's.  The one exception is the
 * initrd, which init and tarfs read: that is mapped read-only.
 */
long sys_vm_map_phys(struct trap_frame *f)
{
	static const int cache[] = { 0, PMAP_NOCACHE, PMAP_WRITE_COMBINE };
	paddr_t pa = frame_arg(f, 1), size = ALIGN_UP(frame_arg(f, 2), PAGE_SIZE);
	paddr_t rd = ALIGN_DOWN(boot_info.initrd_phys, PAGE_SIZE);
	paddr_t rd_end = ALIGN_UP(boot_info.initrd_phys + boot_info.initrd_size, PAGE_SIZE);
	int prot = VM_PROT_READ | VM_PROT_WRITE;
	vaddr_t addr = 0;

	if (frame_arg(f, 3) >= ARRAY_SIZE(cache) || !IS_ALIGNED(pa, PAGE_SIZE) || !size)
		return -EINVAL;
	int err = devres_check(frame_arg(f, 0), DEVRES_MEM, pa, size);
	if (err)
		return err;
	if (pa >= rd && pa < rd_end && size <= rd_end - pa)
		prot = VM_PROT_READ;
	else if (vm_phys_is_ram(pa, size))
		return -EPERM;
	err = vm_map_phys(curproc->p_vmspace, &addr, pa, size, prot, cache[frame_arg(f, 3)]);
	return err ? err : (long)addr;
}

/*
 * (device, size, paddr_t *out): DMA memory for the PCI function the
 * device resource names.  Where an IOMMU confines the device, the
 * resource is permission enough: the device reaches this memory and no
 * other.  Where none does, the device could reach anything, and so
 * driver rights are needed too.
 */
long sys_vm_alloc_dma(struct trap_frame *f)
{
	vaddr_t addr = 0;
	paddr_t pa;
	uint32_t dev;

	int err = devres_pci_function(frame_arg(f, 0), &dev);
	if (err)
		return err;
	if (!iommu_confines(dev) && !(curproc->p_flags & P_DRIVER))
		return -EPERM;
	if ((err = vm_map_dma(curproc->p_vmspace, &addr, frame_arg(f, 1), dev, &pa)))
		return err;
	if (copyout(&pa, (void *)frame_arg(f, 2), sizeof(pa))) {
		vm_unmap(curproc->p_vmspace, addr, frame_arg(f, 1));
		return -EFAULT;
	}
	return addr;
}
