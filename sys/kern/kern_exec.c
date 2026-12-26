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
#include <sys/machdep.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/spawn.h>
#include <sys/sysproto.h>
#include <sys/systm.h>
#include <sys/wait.h>
#include <vm/pmap.h>
#include <vm/vm.h>
#include <vm/vm_map.h>
#include <machine/frame.h>
#include <lib/libkern/libkern.h>

/* The main thread's stack: RLIMIT_STACK, within these. */
#define STACK_MIN       (16 * 1024ul)
#define STACK_MAX       (256 * 1024 * 1024ul)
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
	if (eh.e_entry >= USER_TOP)
		return -ENOEXEC;
	*entry = eh.e_entry;
	return 0;
}

/*
 * Create the main thread's stack and copy the startup block (see
 * <sys/spawn.h>) to its top.  Returns the initial stack pointer, which
 * is also where the startup block begins.  The block has room of its
 * own above the stack, which keeps all of its size: a big environment
 * leaves the program as much stack as a small one.  (Pages untouched
 * cost nothing.)
 */
int exec_setup_stack(struct proc *p, struct vmspace *src, uintptr_t startup,
		     size_t len, uintptr_t *sp)
{
	uint64_t want = p->p_rlimit[RLIMIT_STACK].cur;
	size_t size = want == RLIM_INFINITY ? CONFIG_USER_STACK_KB * 1024ul
		    : ALIGN_UP(want < STACK_MIN ? STACK_MIN : want > STACK_MAX ? STACK_MAX : want,
			       PAGE_SIZE);
	if (len > SPAWN_MAX_STARTUP)
		return -E2BIG;
	size += ALIGN_UP(len, PAGE_SIZE);
	vaddr_t base = USER_STACK_TOP - size;
	int err = vm_map_anon(p->p_vmspace, &base, size, VM_PROT_READ | VM_PROT_WRITE);
	if (err)
		return err;
	vaddr_t top = ALIGN_DOWN(USER_STACK_TOP - len, 16);
	if (len && (err = vm_copy(p->p_vmspace, top, src, startup, len)))
		return err;
	*sp = top;
	return 0;
}

/* ---------------------------------------------------- system calls */

/*
 * Is there a process in group pgid (to join it)?  As in POSIX, a group
 * lasts until its last process is reaped: the first command of a
 * pipeline may be done before the last is started.
 */
/* Is pgid a process group we see? */
static bool pgrp_exists(int pgid)
{
	struct proc *p;
	LIST_FOREACH(p, &allproc, p_list)
		if (p->p_pgid == pgid && p != &proc0 && domain_sees(curproc->p_domain, p->p_domain))
			return true;
	return false;
}

long sys_spawn(struct trap_frame *f)
{
	struct spawn_args a;
	int handles[SPAWN_MAX_HANDLES];
	char name[16];
	uintptr_t entry, sp;
	int err;

	if (copyin((void *)frame_arg(f, 2), &a, sizeof(a)))
		return -EFAULT;
	if (a.nhandles < 0 || a.nhandles > SPAWN_MAX_HANDLES)
		return -EINVAL;
	if (a.nhandles && copyin(a.handles, handles, a.nhandles * sizeof(int)))
		return -EFAULT;
	if (copyinstr(a.name, name, sizeof(name)) < 0)
		strlcpy(name, "?", sizeof(name));
	if ((a.flags & SPAWN_DRIVER) && !(curproc->p_flags & P_DRIVER))
		return -EPERM;
	if ((a.flags & SPAWN_CLOCK) && !(curproc->p_flags & P_CLOCK))
		return -EPERM;
	if ((a.flags & (SPAWN_DRIVER | SPAWN_CLOCK)) && (a.flags & SPAWN_ISOLATE))
		return -EINVAL;
	/* By default, ours if we run less urgently than usual (nice), else the usual. */
	int prio = a.priority ? a.priority :
		   curthread->td_prio > PRIO_DEFAULT ? curthread->td_prio : PRIO_DEFAULT;
	if (prio < 1 || prio >= NPRIO - 1 || (prio < PRIO_DEFAULT && !(curproc->p_flags & P_DRIVER)))
		return -EPERM;

	if ((a.flags & SPAWN_SETPGID) && a.pgid && !pgrp_exists(a.pgid))
		return -EPERM;

	/* Other credentials than ours are root's to give (authd's, for sudo). */
	struct cred cred = curproc->p_cred;
	if (a.cred) {
		if (curproc->p_cred.uid != 0)
			return -EPERM;
		if (copyin(a.cred, &cred, sizeof(cred)))
			return -EFAULT;
		if (cred.ngroups > CRED_NGROUPS)
			return -EINVAL;
	}

	/* Validate the handles before creating anything. */
	struct kobj *objs[SPAWN_MAX_HANDLES];
	uint64_t badges[SPAWN_MAX_HANDLES];
	for (int i = 0; i < a.nhandles; i++)
		if (!(objs[i] = handle_get(curproc, handles[i], KOBJ_NONE, &badges[i])))
			return -EBADF;

	struct proc *p = proc_create(name, (a.flags & SPAWN_DRIVER ? P_DRIVER : 0) |
				     (a.flags & SPAWN_CLOCK ? P_CLOCK : 0));
	if (!p)
		return -ENOMEM;
	if (a.flags & SPAWN_SETPGID)
		p->p_pgid = a.pgid ? a.pgid : p->p_pid;
	if (a.flags & SPAWN_ISOLATE) {
		struct domain *d = domain_new(curproc->p_domain, &curproc->p_cred);
		if (!d) {
			err = -ENOMEM;
			goto fail;
		}
		err = a.limits && copyin(a.limits, &d->d_limit, sizeof(d->d_limit)) ? -EFAULT : 0;
		domain_count_proc(p->p_domain, -1);
		domain_put(p->p_domain);
		p->p_domain = p->p_vmspace->vs_domain = d;
		domain_count_proc(d, 1);
		if (err)
			goto fail;              /* (d goes with p) */
	}
	if ((err = domain_proc_check(p->p_domain)))
		goto fail;
	cred_place(&cred, p->p_domain);         /* (whatever was asked) */
	res_set_cred(p, &cred);                 /* (no threads to move yet) */
	struct vmspace *src = curproc->p_vmspace;
	if ((err = exec_load(p, src, frame_arg(f, 0), frame_arg(f, 1), &entry)) ||
	    (err = exec_setup_stack(p, src, (uintptr_t)a.startup, a.startup_len, &sp)))
		goto fail;
	for (int i = 0; i < a.nhandles; i++)
		if ((err = handle_install(p, objs[i], badges[i])) < 0)
			goto fail;

	if ((err = res_thread_check(p)))
		goto fail;
	struct thread *td = thread_alloc(p, name, prio);
	if (!td) {
		err = -ENOMEM;
		goto fail;
	}
	int h = handle_install(curproc, &p->p_kobj, 0);
	if (h < 0) {
		err = h;
		thread_free(td);      /* also makes p a zombie */
		return err;
	}
	cpu_thread_set_user(td, entry, sp, sp, a.startup_len);
	sched_add(td);
	copyout(&p->p_pid, &((struct spawn_args *)frame_arg(f, 2))->pid, sizeof(int));
	return h;

fail:
	/* No threads yet: exit and dispose of the process directly. */
	proc_exit(p, W_EXITCODE(127, 0));
	proc_zombie(p);
	return err;
}
