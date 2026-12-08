/*
 * System call dispatch and the simple system calls.  IPC and interrupt
 * related calls live in kern_ipc.c.
 *
 * Handlers receive the caller's trap frame; arguments are fetched with
 * frame_arg() and the return value is stored by the dispatcher.  Every
 * pointer from user space goes through copyin()/copyout().
 */
#include <sys/boot.h>
#include <sys/cons.h>
#include <sys/devres.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/machdep.h>
#include <sys/proc.h>
#include <sys/reboot.h>
#include <sys/sched.h>
#include <sys/signalvar.h>
#include <sys/spawn.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/systm.h>
#include <sys/version.h>
#include <sys/wait.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>
#include <vm/vm_phys.h>
#include <machine/frame.h>
#include <lib/libkern/libkern.h>

#define ARG(n) frame_arg(f, n)

static bool is_driver(void)
{
	return curproc->p_flags & P_DRIVER;
}

static long sys_debug_write(struct trap_frame *f)
{
	char buf[256];
	size_t len = MIN(ARG(1), sizeof(buf));
	if (copyin((void *)ARG(0), buf, len))
		return -EFAULT;
	printf("%.*s", (int)len, buf);
	return len;
}

static long sys_exit(struct trap_frame *f)
{
	proc_exit(curproc, W_EXITCODE((int)ARG(0), 0));
	return 0;       /* the thread dies in userret() */
}

static long sys_thread_create(struct trap_frame *f)
{
	struct thread *td = thread_alloc(curproc, "thread", curthread->td_prio);
	if (!td)
		return -ENOMEM;
	td->td_sigmask = curthread->td_sigmask;
	cpu_thread_set_user(td, ARG(0), ARG(1), ARG(2), 0);
	sched_add(td);
	return td->td_tid;
}

static long sys_thread_exit(struct trap_frame *f)
{
	thread_exit();
}

static long sys_yield(struct trap_frame *f)
{
	sched_yield();
	return 0;
}

static long sys_sleep(struct trap_frame *f)
{
	return sched_sleep(ARG(0));     /* -EINTR when a signal (or death) cuts it short */
}

static long sys_clock(struct trap_frame *f)
{
	return nanouptime();
}

static long sys_getpid(struct trap_frame *f)
{
	return curproc->p_pid;
}

/* ------------------------------------------------------------- memory */

static long sys_vm_alloc(struct trap_frame *f)
{
	vaddr_t addr = ARG(0);
	int prot = ARG(2) & (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE);
	int err = vm_map_anon(curproc->p_vmspace, &addr, ARG(1), prot | VM_PROT_READ);
	return err ? err : (long)addr;
}

static long sys_vm_free(struct trap_frame *f)
{
	return vm_unmap(curproc->p_vmspace, ARG(0), ARG(1));
}

/*
 * (resource, paddr, size, cache): map device memory that the resource
 * covers.  Whatever the resource, RAM is not device memory: no process
 * maps the kernel's memory or another's.  The one exception is the
 * initrd, which init and tarfs read: that is mapped read-only.
 */
static long sys_vm_map_phys(struct trap_frame *f)
{
	static const int cache[] = { 0, PMAP_NOCACHE, PMAP_WRITE_COMBINE };
	paddr_t pa = ARG(1), size = ALIGN_UP(ARG(2), PAGE_SIZE);
	paddr_t rd = ALIGN_DOWN(boot_info.initrd_phys, PAGE_SIZE);
	paddr_t rd_end = ALIGN_UP(boot_info.initrd_phys + boot_info.initrd_size, PAGE_SIZE);
	int prot = VM_PROT_READ | VM_PROT_WRITE;
	vaddr_t addr = 0;

	if (ARG(3) >= ARRAY_SIZE(cache) || !IS_ALIGNED(pa, PAGE_SIZE) || !size)
		return -EINVAL;
	int err = devres_check(ARG(0), DEVRES_MEM, pa, size);
	if (err)
		return err;
	if (pa >= rd && pa < rd_end && size <= rd_end - pa)
		prot = VM_PROT_READ;
	else if (vm_phys_is_ram(pa, size))
		return -EPERM;
	err = vm_map_phys(curproc->p_vmspace, &addr, pa, size, prot, cache[ARG(3)]);
	return err ? err : (long)addr;
}

static long sys_vm_alloc_dma(struct trap_frame *f)
{
	vaddr_t addr = 0;
	paddr_t pa;

	if (!is_driver())
		return -EPERM;
	int err = vm_map_dma(curproc->p_vmspace, &addr, ARG(0), &pa);
	if (err)
		return err;
	if (copyout(&pa, (void *)ARG(1), sizeof(pa))) {
		vm_unmap(curproc->p_vmspace, addr, ARG(0));
		return -EFAULT;
	}
	return addr;
}

/* ---------------------------------------------------------- processes */

/*
 * Is there a process in group pgid (to join it)?  As in POSIX, a group
 * lasts until its last process is reaped: the first command of a
 * pipeline may be done before the last is started.
 */
static bool pgrp_exists(int pgid)
{
	struct proc *p;
	LIST_FOREACH(p, &allproc, p_list)
		if (p->p_pgid == pgid && p != &proc0)
			return true;
	return false;
}

static long sys_spawn(struct trap_frame *f)
{
	struct spawn_args a;
	int handles[SPAWN_MAX_HANDLES];
	char name[16];
	uintptr_t entry, sp;
	int err;

	if (copyin((void *)ARG(2), &a, sizeof(a)))
		return -EFAULT;
	if (a.nhandles < 0 || a.nhandles > SPAWN_MAX_HANDLES)
		return -EINVAL;
	if (a.nhandles && copyin(a.handles, handles, a.nhandles * sizeof(int)))
		return -EFAULT;
	if (copyinstr(a.name, name, sizeof(name)) < 0)
		strlcpy(name, "?", sizeof(name));
	if ((a.flags & SPAWN_DRIVER) && !is_driver())
		return -EPERM;
	int prio = a.priority ? a.priority : PRIO_DEFAULT;
	if (prio < 1 || prio >= NPRIO - 1 || (prio < PRIO_DEFAULT && !is_driver()))
		return -EPERM;

	if ((a.flags & SPAWN_SETPGID) && a.pgid && !pgrp_exists(a.pgid))
		return -EPERM;

	/* Validate the handles before creating anything. */
	struct kobj *objs[SPAWN_MAX_HANDLES];
	uint64_t badges[SPAWN_MAX_HANDLES];
	for (int i = 0; i < a.nhandles; i++)
		if (!(objs[i] = handle_get(curproc, handles[i], KOBJ_NONE, &badges[i])))
			return -EBADF;

	struct proc *p = proc_create(name, a.flags & SPAWN_DRIVER ? P_DRIVER : 0);
	if (!p)
		return -ENOMEM;
	if (a.flags & SPAWN_SETPGID)
		p->p_pgid = a.pgid ? a.pgid : p->p_pid;
	struct vmspace *src = curproc->p_vmspace;
	if ((err = exec_load(p, src, ARG(0), ARG(1), &entry)) ||
	    (err = exec_setup_stack(p, src, (uintptr_t)a.startup, a.startup_len, &sp)))
		goto fail;
	for (int i = 0; i < a.nhandles; i++)
		if ((err = handle_install(p, objs[i], badges[i])) < 0)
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
	copyout(&p->p_pid, &((struct spawn_args *)ARG(2))->pid, sizeof(int));
	return h;

fail:
	/* No threads yet: exit and dispose of the process directly. */
	proc_exit(p, W_EXITCODE(127, 0));
	proc_zombie(p);
	return err;
}

static long sys_wait(struct trap_frame *f)
{
	struct proc *p = (struct proc *)handle_get(curproc, ARG(0), KOBJ_PROC, NULL);
	if (!p)
		return -EBADF;
	while (!(p->p_flags & P_ZOMBIE)) {
		int err = sched_wait(&p->p_waiters);
		if (err)
			return err;
	}
	return p->p_status;
}

/* Kill a process we hold a handle to (its parent, say): no other check. */
static long sys_proc_kill(struct trap_frame *f)
{
	struct proc *p = (struct proc *)handle_get(curproc, ARG(0), KOBJ_PROC, NULL);
	if (!p)
		return -EBADF;
	proc_exit(p, W_EXITCODE(0, SIGKILL));
	return 0;
}

/*
 * Have the process's death delivered as a notification, so a server
 * can supervise children while it waits for messages.  One watcher per
 * process; a new one replaces the old.
 */
static long sys_proc_watch(struct trap_frame *f)
{
	struct proc *p = (struct proc *)handle_get(curproc, ARG(0), KOBJ_PROC, NULL);
	struct kobj *ep = handle_get(curproc, ARG(1), KOBJ_ENDPOINT, NULL);
	if (!p || !ep)
		return -EBADF;
	if (p->p_flags & P_ZOMBIE) {
		ipc_notify_obj(ep, ARG(2));
		return 0;
	}
	kobj_ref(ep);
	if (p->p_watch)
		kobj_unref(p->p_watch);
	p->p_watch = ep;
	p->p_watch_bits = ARG(2);
	return 0;
}

static long sys_handle_close(struct trap_frame *f)
{
	return handle_close(curproc, ARG(0));
}

/* -------------------------------------------------------- information */

static long sys_sysinfo(struct trap_frame *f)
{
	struct sysinfo si = { 0 };
	struct vm_phys_stats st;

	vm_phys_stats(&st);
	si.uptime_ns = nanouptime();
	si.boot_time = boot_info.boot_time;
	si.mem_total = st.total_pages * PAGE_SIZE;
	si.mem_free = st.free_pages * PAGE_SIZE;
	for (unsigned i = 0; i < cpu_count; i++)
		si.ncpus += cpus[i].online;
	si.nprocs = nprocs;
	si.nthreads = nthreads;
	si.hz = hz;
	strlcpy(si.sysname, INIX_NAME, sizeof(si.sysname));
	strlcpy(si.release, INIX_VERSION, sizeof(si.release));
	strlcpy(si.machine, CONFIG_ARCH, sizeof(si.machine));
	return copyout(&si, (void *)ARG(0), sizeof(si));
}

static long sys_klog_read(struct trap_frame *f)
{
	static char buf[CONFIG_KERNEL_LOG_SIZE];
	size_t n = klog_read(buf, MIN(ARG(1), sizeof(buf)));
	return copyout(buf, (void *)ARG(0), n) ? -EFAULT : (long)n;
}

static long sys_bootinfo(struct trap_frame *f)
{
	struct sys_bootinfo b = {
		.fb_phys = boot_info.fb.phys,
		.fb_size = boot_info.fb.size,
		.fb_width = boot_info.fb.width,
		.fb_height = boot_info.fb.height,
		.fb_pitch = boot_info.fb.pitch,
		.fb_red_shift = boot_info.fb.red_shift,
		.fb_green_shift = boot_info.fb.green_shift,
		.fb_blue_shift = boot_info.fb.blue_shift,
		.initrd_phys = boot_info.initrd_phys,
		.initrd_size = boot_info.initrd_size,
	};
	if (!is_driver())
		return -EPERM;
	return copyout(&b, (void *)ARG(0), sizeof(b));
}

/*
 * Information about the process with the smallest pid above ARG(0);
 * returns that pid, or 0 if there is none.  Iterating by pid rather than
 * by list position stays consistent while processes come and go.
 */
static long sys_proc_info(struct trap_frame *f)
{
	struct proc *p, *best = NULL;
	pid_t after = ARG(0);

	LIST_FOREACH(p, &allproc, p_list)
		if (p->p_pid > after && (!best || p->p_pid < best->p_pid))
			best = p;
	if (!best)
		return 0;
	struct proc_info pi = {
		.pid = best->p_pid,
		.ppid = best->p_ppid,
		.nthreads = best->p_nthreads,
		.flags = best->p_flags,
		.mem = best->p_vmspace ? best->p_vmspace->vs_size : 0,
		.uid = best->p_cred.uid,
		.gid = best->p_cred.gid,
		.pgid = best->p_pgid,
	};
	strlcpy(pi.name, best->p_name, sizeof(pi.name));
	return copyout(&pi, (void *)ARG(1), sizeof(pi)) ? -EFAULT : best->p_pid;
}

static long sys_set_tls(struct trap_frame *f)
{
	if (ARG(0) >= USER_TOP)
		return -EINVAL;
	cpu_set_tls(curthread, ARG(0));
	return 0;
}

static long sys_console_release(struct trap_frame *f)
{
	if (!is_driver())
		return -EPERM;
#ifdef CONFIG_FB_CONSOLE
	fbcon_disable();
#endif
	return 0;
}

/* -------------------------------------------------------- credentials */

static long sys_getcred(struct trap_frame *f)
{
	return copyout(&curproc->p_cred, (void *)ARG(0), sizeof(struct ucred)) ? -EFAULT : 0;
}

/* Read new credentials from user space and check them. */
static int get_cred(uintptr_t uaddr, struct ucred *cr)
{
	if (curproc->p_cred.uid != 0)
		return -EPERM;
	if (copyin((void *)uaddr, cr, sizeof(*cr)))
		return -EFAULT;
	return cr->ngroups <= NGROUPS_MAX ? 0 : -EINVAL;
}

static long sys_setcred(struct trap_frame *f)
{
	struct ucred cr;
	int err = get_cred(ARG(0), &cr);
	if (err == 0)
		curproc->p_cred = cr;
	return err;
}

static long sys_ipc_cred(struct trap_frame *f)
{
	struct proc *p = ipc_caller(ARG(0));
	if (!p)
		return -ESRCH;
	return copyout(&p->p_cred, (void *)ARG(1), sizeof(struct ucred)) ? -EFAULT : p->p_pid;
}

static long sys_ipc_setcred(struct trap_frame *f)
{
	struct ucred cr;
	struct proc *p = ipc_caller(ARG(0));
	int err = get_cred(ARG(1), &cr);
	if (err == 0 && !p)
		err = -ESRCH;
	if (err == 0)
		p->p_cred = cr;
	return err;
}

/*
 * Restart or stop the machine at once.  Whoever calls this has written
 * back what matters (init unmounts every file system first).
 */
static long sys_reboot(struct trap_frame *f)
{
	int how = ARG(0);

	if (curproc->p_cred.uid != 0)
		return -EPERM;
	if (how != RB_AUTOBOOT && how != RB_HALT && how != RB_POWEROFF)
		return -EINVAL;
	printf("%s\n", how == RB_AUTOBOOT ? "rebooting" : how == RB_HALT ? "halting" : "powering off");
	cpu_halt_others();
	cpu_reboot(how);
}

/* ------------------------------------------------------------ signals */

static long sys_kill(struct trap_frame *f)
{
	return kern_kill(ARG(0), ARG(1));
}

static long sys_sigaction(struct trap_frame *f)
{
	return kern_sigaction(ARG(0), ARG(1), ARG(2));
}

static long sys_sigprocmask(struct trap_frame *f)
{
	return kern_sigprocmask(ARG(0), ARG(1), ARG(2));
}

static long sys_sigreturn(struct trap_frame *f)
{
	return kern_sigreturn(f);
}

static long sys_getpgid(struct trap_frame *f)
{
	struct proc *p = ARG(0) ? proc_find(ARG(0)) : curproc;
	return p && !(p->p_flags & P_ZOMBIE) ? p->p_pgid : -ESRCH;
}

/* kern_random.c */
long kern_getrandom(void *ubuf, size_t len);

static long sys_getrandom(struct trap_frame *f)
{
	return kern_getrandom((void *)ARG(0), ARG(1));
}

/* ------------------------------------------------------------ dispatch */

/* kern_ipc.c */
long sys_handle_dup(struct trap_frame *f);
long sys_endpoint_create(struct trap_frame *f);
long sys_ipc_call(struct trap_frame *f);
long sys_ipc_recv(struct trap_frame *f);
long sys_ipc_reply(struct trap_frame *f);
long sys_ipc_reply_recv(struct trap_frame *f);
long sys_ipc_notify(struct trap_frame *f);
long sys_irq_bind(struct trap_frame *f);
long sys_irq_bind_msi(struct trap_frame *f);

/* kern_devres.c */
long sys_devres_create(struct trap_frame *f);
long sys_devres_info(struct trap_frame *f);
long sys_ioport_enable(struct trap_frame *f);

typedef long (*syscall_fn)(struct trap_frame *f);

static syscall_fn const sysent[SYS_MAXSYSCALL] = {
	[SYS_debug_write] = sys_debug_write,
	[SYS_exit] = sys_exit,
	[SYS_thread_create] = sys_thread_create,
	[SYS_thread_exit] = sys_thread_exit,
	[SYS_yield] = sys_yield,
	[SYS_sleep] = sys_sleep,
	[SYS_clock] = sys_clock,
	[SYS_getpid] = sys_getpid,
	[SYS_vm_alloc] = sys_vm_alloc,
	[SYS_vm_free] = sys_vm_free,
	[SYS_vm_map_phys] = sys_vm_map_phys,
	[SYS_vm_alloc_dma] = sys_vm_alloc_dma,
	[SYS_spawn] = sys_spawn,
	[SYS_wait] = sys_wait,
	[SYS_proc_kill] = sys_proc_kill,
	[SYS_handle_close] = sys_handle_close,
	[SYS_handle_dup] = sys_handle_dup,
	[SYS_endpoint_create] = sys_endpoint_create,
	[SYS_ipc_call] = sys_ipc_call,
	[SYS_ipc_recv] = sys_ipc_recv,
	[SYS_ipc_reply] = sys_ipc_reply,
	[SYS_ipc_reply_recv] = sys_ipc_reply_recv,
	[SYS_ipc_notify] = sys_ipc_notify,
	[SYS_irq_bind] = sys_irq_bind,
	[SYS_irq_bind_msi] = sys_irq_bind_msi,
	[SYS_sysinfo] = sys_sysinfo,
	[SYS_klog_read] = sys_klog_read,
	[SYS_bootinfo] = sys_bootinfo,
	[SYS_proc_info] = sys_proc_info,
	[SYS_set_tls] = sys_set_tls,
	[SYS_console_release] = sys_console_release,
	[SYS_proc_watch] = sys_proc_watch,
	[SYS_getcred] = sys_getcred,
	[SYS_setcred] = sys_setcred,
	[SYS_ipc_cred] = sys_ipc_cred,
	[SYS_ipc_setcred] = sys_ipc_setcred,
	[SYS_getrandom] = sys_getrandom,
	[SYS_reboot] = sys_reboot,
	[SYS_kill] = sys_kill,
	[SYS_sigaction] = sys_sigaction,
	[SYS_sigprocmask] = sys_sigprocmask,
	[SYS_sigreturn] = sys_sigreturn,
	[SYS_getpgid] = sys_getpgid,
	[SYS_devres_create] = sys_devres_create,
	[SYS_devres_info] = sys_devres_info,
	[SYS_ioport_enable] = sys_ioport_enable,
};

/* Called by the machine dependent entry code with the kernel lock held. */
void syscall_dispatch(struct trap_frame *f)
{
	uint64_t num = frame_syscall_num(f);
	syscall_fn fn = num < SYS_MAXSYSCALL ? sysent[num] : NULL;
	frame_set_retval(f, fn ? fn(f) : -ENOSYS);
}
