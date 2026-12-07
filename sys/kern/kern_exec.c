/*
 * Loading ELF executables into a new process.
 *
 * Images are static, non-PIE ELF64 executables.  Each PT_LOAD segment
 * becomes an anonymous region whose file contents are copied straight
 * from the source address space (a parent process, or the initrd in
 * kernel memory for init).
 */
#include <sys/errno.h>
#include <sys/exec_elf.h>
#include <sys/proc.h>
#include <sys/spawn.h>
#include <sys/systm.h>
#include <vm/pmap.h>
#include <vm/vm.h>
#include <vm/vm_map.h>

#define USER_STACK_SIZE (CONFIG_USER_STACK_KB * 1024ul)
#define MAX_PHDRS 16

static int read_src(struct vmspace *src, uintptr_t image, size_t len,
		    size_t off, void *buf, size_t n)
{
	if (off > len || n > len - off)
		return -ENOEXEC;
	return vm_copy(NULL, (vaddr_t)buf, src, image + off, n);
}

int exec_load(struct proc *p, struct vmspace *src, uintptr_t image, size_t len,
	      uintptr_t *entry)
{
	Elf64_Ehdr eh;
	Elf64_Phdr ph[MAX_PHDRS];
	int err;

	if ((err = read_src(src, image, len, 0, &eh, sizeof(eh))))
		return err;
	if (eh.e_magic != ELF_MAGIC || eh.e_class != ELFCLASS64 ||
	    eh.e_data != ELFDATA2LSB || eh.e_type != ET_EXEC ||
	    eh.e_machine != ELF_MACHINE_NATIVE || eh.e_phentsize != sizeof(Elf64_Phdr) ||
	    eh.e_phnum > MAX_PHDRS)
		return -ENOEXEC;
	if ((err = read_src(src, image, len, eh.e_phoff, ph, eh.e_phnum * sizeof(ph[0]))))
		return err;

	for (int i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type != PT_LOAD || ph[i].p_memsz == 0)
			continue;
		if (ph[i].p_filesz > ph[i].p_memsz)
			return -ENOEXEC;
		int prot = (ph[i].p_flags & PF_R ? VM_PROT_READ : 0) |
			   (ph[i].p_flags & PF_W ? VM_PROT_WRITE : 0) |
			   (ph[i].p_flags & PF_X ? VM_PROT_EXECUTE : 0);
		vaddr_t start = ALIGN_DOWN(ph[i].p_vaddr, PAGE_SIZE);
		vaddr_t end = ALIGN_UP(ph[i].p_vaddr + ph[i].p_memsz, PAGE_SIZE);
		if (end <= start || end > USER_MMAP_BASE)
			return -ENOEXEC;
		if ((err = vm_map_anon(p->p_vmspace, &start, end - start, prot)))
			return err;
		if (ph[i].p_offset > len || ph[i].p_filesz > len - ph[i].p_offset)
			return -ENOEXEC;
		/* Segments may be read-only; the kernel writes through the direct map. */
		if ((err = vm_copy_init(p->p_vmspace, ph[i].p_vaddr, src,
				   image + ph[i].p_offset, ph[i].p_filesz)))
			return err;
	}
	*entry = eh.e_entry;
	return 0;
}

/*
 * Create the main thread's stack and copy the startup block (see
 * <sys/spawn.h>) to its top.  Returns the initial stack pointer, which
 * is also where the startup block begins.
 */
int exec_setup_stack(struct proc *p, struct vmspace *src, uintptr_t startup,
		     size_t len, uintptr_t *sp)
{
	vaddr_t base = USER_STACK_TOP - USER_STACK_SIZE;
	int err = vm_map_anon(p->p_vmspace, &base, USER_STACK_SIZE,
			      VM_PROT_READ | VM_PROT_WRITE);
	if (err)
		return err;
	if (len > SPAWN_MAX_STARTUP)
		return -E2BIG;
	vaddr_t top = ALIGN_DOWN(USER_STACK_TOP - len, 16);
	if (len && (err = vm_copy(p->p_vmspace, top, src, startup, len)))
		return err;
	*sp = top;
	return 0;
}
