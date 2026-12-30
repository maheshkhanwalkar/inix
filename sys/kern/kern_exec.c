/*
 * Loading ELF executables: into a new process (spawn), or into the
 * caller in place of what it runs (spawn with SPAWN_EXEC: exec).
 *
 * Images are ELF64 executables: static ones (ET_EXEC), at their own
 * addresses below the mmap area, or position independent ones (ET_DYN)
 * at its bottom.  The latter is for the dynamic linker, which libc runs
 * for a program that names one, as it runs a script's interpreter, and
 * which loads the program itself.  Each PT_LOAD segment
 * becomes an anonymous region whose file contents are copied straight
 * from the source address space (a parent process, or the initrd in
 * kernel memory for init).  Unless the source is a read-only copy of a
 * memory object (vm_map_copy: libc maps the program file so, given its
 * contents as an object by a disk file's server): then the segment is a
 * copy of the object too, its pages the object's until written, shared
 * by every process running the program.  Its last page of file data is
 * copied to have zeroes past the data, and the rest of the segment
 * (bss) is anonymous.
 */
#include <sys/errno.h>
#include <sys/exec_elf.h>
#include <sys/ipc.h>
#include <sys/kobj.h>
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

/*
 * [start, end) in 'to', as a copy of the object, data copied from the
 * source, which holds a read-only copy of it at image: 0 if so, 1 if
 * the source is no such copy (the caller copies), or -errno.  'data' is
 * where the segment's file data is (at image + off), and dlen how much.
 */
static int map_segment(struct vmspace *to, vaddr_t start, vaddr_t end, vaddr_t data,
		       size_t dlen, struct vmspace *src, uintptr_t image, size_t off, int prot)
{
	static const char zeroes[256];
	struct memobj *m;
	size_t page;
	vaddr_t src_start = image + off - (data - start);
	vaddr_t dend = data + dlen, fend = ALIGN_UP(dend, PAGE_SIZE);
	int err;

	if (!src || !dlen || (image + off) % PAGE_SIZE != data % PAGE_SIZE ||
	    !vm_copy_source(src, src_start, dend - start, &m, &page))
		return 1;
	if ((err = vm_map_copy(to, &start, m, page, fend - start, prot)))
		return err;
	for (vaddr_t va = dend; va < fend; va += MIN(fend - va, sizeof(zeroes)))
		if ((err = vm_copy_init(to, va, NULL, (vaddr_t)zeroes, MIN(fend - va, sizeof(zeroes)))))
			return err;
	return fend < end ? vm_map_anon(to, &fend, end - fend, prot) : 0;
}

static int read_src(struct vmspace *src, uintptr_t image, size_t len,
		    size_t off, void *buf, size_t n)
{
	if (off > len || n > len - off)
		return -ENOEXEC;
	return vm_copy(NULL, (vaddr_t)buf, src, image + off, n);
}

int exec_load(struct vmspace *to, struct vmspace *src, uintptr_t image, size_t len,
	      uintptr_t *entry)
{
	Elf64_Ehdr eh;
	Elf64_Phdr ph[MAX_PHDRS];
	int err;

	if ((err = read_src(src, image, len, 0, &eh, sizeof(eh))))
		return err;
	if (eh.e_magic != ELF_MAGIC || eh.e_class != ELFCLASS64 ||
	    eh.e_data != ELFDATA2LSB || (eh.e_type != ET_EXEC && eh.e_type != ET_DYN) ||
	    eh.e_machine != ELF_MACHINE_NATIVE || eh.e_phentsize != sizeof(Elf64_Phdr) ||
	    eh.e_phnum > MAX_PHDRS)
		return -ENOEXEC;
	if ((err = read_src(src, image, len, eh.e_phoff, ph, eh.e_phnum * sizeof(ph[0]))))
		return err;

	/* Where the image's address 0 goes, and what it must stay below. */
	vaddr_t base = eh.e_type == ET_DYN ? USER_MMAP_BASE : 0;
	vaddr_t limit = eh.e_type == ET_DYN ? USER_STACK_TOP - STACK_MAX - SPAWN_MAX_STARTUP :
					      USER_MMAP_BASE;
	for (int i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type != PT_LOAD || ph[i].p_memsz == 0)
			continue;
		if (ph[i].p_filesz > ph[i].p_memsz)
			return -ENOEXEC;
		int prot = (ph[i].p_flags & PF_R ? VM_PROT_READ : 0) |
			   (ph[i].p_flags & PF_W ? VM_PROT_WRITE : 0) |
			   (ph[i].p_flags & PF_X ? VM_PROT_EXECUTE : 0);
		if (ph[i].p_vaddr >= limit - base || ph[i].p_memsz > limit - base - ph[i].p_vaddr)
			return -ENOEXEC;
		vaddr_t start = ALIGN_DOWN(base + ph[i].p_vaddr, PAGE_SIZE);
		vaddr_t end = ALIGN_UP(base + ph[i].p_vaddr + ph[i].p_memsz, PAGE_SIZE);
		if (end <= start)
			return -ENOEXEC;
		if (ph[i].p_offset > len || ph[i].p_filesz > len - ph[i].p_offset)
			return -ENOEXEC;
		err = map_segment(to, start, end, base + ph[i].p_vaddr, ph[i].p_filesz, src, image,
				  ph[i].p_offset, prot);
		if (err <= 0) {
			if (err)
				return err;
			continue;
		}
		if ((err = vm_map_anon(to, &start, end - start, prot)))
			return err;
		/* Segments may be read-only; the kernel writes through the direct map. */
		if ((err = vm_copy_init(to, base + ph[i].p_vaddr, src,
				   image + ph[i].p_offset, ph[i].p_filesz)))
			return err;
	}
	if (eh.e_entry >= limit - base)
		return -ENOEXEC;
	*entry = base + eh.e_entry;
	return 0;
}

/*
 * Create the main thread's stack in 'to', p's new space, and copy the
 * startup block (see <sys/spawn.h>) to its top.  Returns the initial stack pointer, which
 * is also where the startup block begins.  The block has room of its
 * own above the stack, which keeps all of its size: a big environment
 * leaves the program as much stack as a small one.  (Pages untouched
 * cost nothing.)
 */
int exec_setup_stack(struct proc *p, struct vmspace *to, struct vmspace *src,
		     uintptr_t startup, size_t len, uintptr_t *sp)
{
	uint64_t want = p->p_rlimit[RLIMIT_STACK].cur;
	size_t size = want == RLIM_INFINITY ? CONFIG_USER_STACK_KB * 1024ul
		    : ALIGN_UP(want < STACK_MIN ? STACK_MIN : want > STACK_MAX ? STACK_MAX : want,
			       PAGE_SIZE);
	if (len > SPAWN_MAX_STARTUP)
		return -E2BIG;
	size += ALIGN_UP(len, PAGE_SIZE);
	vaddr_t base = USER_STACK_TOP - size;
	int err = vm_map_anon(to, &base, size, VM_PROT_READ | VM_PROT_WRITE);
	if (err)
		return err;
	vaddr_t top = ALIGN_DOWN(USER_STACK_TOP - len, 16);
	if (len && (err = vm_copy(to, top, src, startup, len)))
		return err;
	*sp = top;
	return 0;
}

/*
 * exec: the caller becomes the program in image, keeping its pid,
 * parent, process group, credentials, domain, limits, alarm, ignored
 * signals, signal mask and pending signals, and the handles given (at
 * 1..n, as a new process has them).  The rest goes: its memory, its
 * other handles, threads and endpoints (their callers hear EPIPE), its
 * POSIX timers and signal handlers.
 *
 * The program is loaded into a new space first, while failing leaves
 * the caller as it was.  Past that, the other threads are killed, and
 * waited for; a thread killed meanwhile (the process killed, or another
 * thread exec'ing first) gives up.
 */
static long exec_self(struct trap_frame *f, const struct spawn_args *a, const char *name,
		      const int *handles)
{
	struct proc *p = curproc;
	struct thread *td = curthread;
	struct kobj *objs[SPAWN_MAX_HANDLES];
	uint64_t badges[SPAWN_MAX_HANDLES];
	uintptr_t entry, sp;
	int err;

	if (a->flags != SPAWN_EXEC || a->priority || a->cred || a->limits)
		return -EINVAL;
	for (int i = 0; i < a->nhandles; i++)
		if (!(objs[i] = handle_get(p, handles[i], KOBJ_NONE, &badges[i])))
			return -EBADF;

	struct vmspace *vs = vmspace_create(), *old = p->p_vmspace;
	if (!vs)
		return -ENOMEM;
	vs->vs_maxsize = p->p_rlimit[RLIMIT_AS].cur;
	vs->vs_domain = p->p_domain;
	if ((err = exec_load(vs, old, frame_arg(f, 0), frame_arg(f, 1), &entry)) ||
	    (err = exec_setup_stack(p, vs, old, (uintptr_t)a->startup, a->startup_len, &sp))) {
		vmspace_release(vs);
		return err;
	}

	/* The other threads go (holding on to what we pass, which they may close). */
	if (p->p_flags & P_EXEC) {
		vmspace_release(vs);
		return -EINTR;          /* (another thread execs, and kills us) */
	}
	p->p_flags |= P_EXEC;
	struct thread *other;
	LIST_FOREACH(other, &p->p_threads, td_plist)
		if (other != td)
			thread_kill(other);
	for (int i = 0; i < a->nhandles; i++)
		kobj_ref(objs[i]);
	while (p->p_nthreads > 1 && !td->td_killed)
		sched_wait(&p->p_lastq);        /* (a signal only wakes us: wait on) */
	p->p_flags &= ~P_EXEC;
	if (td->td_killed) {
		err = -EINTR;
	} else {
		ipc_proc_exit(p);               /* our endpoints, and our callers */
		err = handle_exec(p, objs, badges, a->nhandles);
	}
	for (int i = 0; i < a->nhandles; i++)
		kobj_unref(objs[i]);
	if (err) {
		vmspace_release(vs);
		if (!td->td_killed)
			proc_exit(p, W_EXITCODE(0, SIGKILL));   /* (past going back) */
		return err;
	}

	p->p_ns = 0;                            /* (the program says which, if any) */
	p->p_flags &= ~P_CREDCHANGED;           /* (its memory is all new) */
	proc_timers_clear(p, false);
	for (int sig = 1; sig < NSIG; sig++)
		if (p->p_sigacts[sig].sa_handler != SIG_IGN)
			memset(&p->p_sigacts[sig], 0, sizeof(p->p_sigacts[sig]));
	td->td_altstack = 0;
	td->td_altstack_size = 0;
	td->td_cleartid = 0;
	strlcpy(p->p_name, name, sizeof(p->p_name));
	strlcpy(td->td_name, name, sizeof(td->td_name));

	/* The new space in, the old one out (or our parent's, back to it). */
	proc_vfork_done(p);
	p->p_vmspace = vs;
	p->p_pmap = vs->vs_pmap;
	pmap_activate(p->p_pmap);
	vmspace_release(old);
	cpu_thread_exec(td, entry, sp, sp, a->startup_len);
	return frame_retval(f);
}

/* ---------------------------------------------------- system calls */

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
	/* (A longer name is cut short, as Linux's comm is: ps, the log and cores say it.) */
	err = copyinstr(a.name, name, sizeof(name));
	if (err == -ENAMETOOLONG)
		name[sizeof(name) - 1] = '\0';
	else if (err < 0)
		strlcpy(name, "?", sizeof(name));
	if (a.flags & SPAWN_EXEC)
		return exec_self(f, &a, name, handles);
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
	if ((err = exec_load(p->p_vmspace, src, frame_arg(f, 0), frame_arg(f, 1), &entry)) ||
	    (err = exec_setup_stack(p, p->p_vmspace, src, (uintptr_t)a.startup, a.startup_len,
				    &sp)))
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
