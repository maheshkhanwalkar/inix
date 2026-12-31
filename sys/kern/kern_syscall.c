/*
 * System call dispatch: the table of handlers, by number
 * (<sys/syscall.h>).  The handlers live with what they work on; see
 * <sys/sysproto.h> for where.
 *
 * Handlers receive the caller's trap frame; arguments are fetched with
 * frame_arg() and the return value is stored by the dispatcher.  Every
 * pointer from user space goes through copyin()/copyout().
 */
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/syscall.h>
#include <sys/sysproto.h>
#include <machine/frame.h>

typedef long (*syscall_fn)(struct trap_frame *f);

static syscall_fn const sysent[SYS_MAXSYSCALL] = {
	[SYS_klog_write] = sys_klog_write,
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
	[SYS_memobj_create] = sys_memobj_create,
	[SYS_memobj_pages] = sys_memobj_pages,
	[SYS_handle_badge] = sys_handle_badge,
	[SYS_memobj_size] = sys_memobj_size,
	[SYS_vm_map_obj] = sys_vm_map_obj,
	[SYS_vm_map_copy] = sys_vm_map_copy,
	[SYS_core] = sys_core,
	[SYS_memobj_read] = sys_memobj_read,
	[SYS_memobj_write] = sys_memobj_write,
	[SYS_ipc_watch] = sys_ipc_watch,
	[SYS_memobj_resize] = sys_memobj_resize,
	[SYS_futex] = sys_futex,
	[SYS_set_tid_address] = sys_set_tid_address,
	[SYS_tkill] = sys_tkill,
	[SYS_sigpending] = sys_sigpending,
	[SYS_sigsuspend] = sys_sigsuspend,
	[SYS_sigtimedwait] = sys_sigtimedwait,
	[SYS_sigaltstack] = sys_sigaltstack,
	[SYS_clone] = sys_clone,
	[SYS_waitpid] = sys_waitpid,
	[SYS_vm_protect] = sys_vm_protect,
	[SYS_vm_remap] = sys_vm_remap,
	[SYS_vm_discard] = sys_vm_discard,
	[SYS_thread_name] = sys_thread_name,
	[SYS_getitimer] = sys_getitimer,
	[SYS_setitimer] = sys_setitimer,
	[SYS_timer_create] = sys_timer_create,
	[SYS_timer_settime] = sys_timer_settime,
	[SYS_timer_gettime] = sys_timer_gettime,
	[SYS_timer_getoverrun] = sys_timer_getoverrun,
	[SYS_timer_delete] = sys_timer_delete,
	[SYS_timer_take] = sys_timer_take,
	[SYS_timer_watch] = sys_timer_watch,
	[SYS_sig_watch] = sys_sig_watch,
	[SYS_badge_released] = sys_badge_released,
	[SYS_proc_setns] = sys_proc_setns,
	[SYS_proc_ns] = sys_proc_ns,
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
	[SYS_klog_watch] = sys_klog_watch,
	[SYS_klog_level] = sys_klog_level,
	[SYS_fork] = sys_fork,
	[SYS_setpgid] = sys_setpgid,
	[SYS_setsid] = sys_setsid,
	[SYS_getsid] = sys_getsid,
	[SYS_bootinfo] = sys_bootinfo,
	[SYS_proc_info] = sys_proc_info,
	[SYS_proc_info_in] = sys_proc_info_in,
	[SYS_cputime] = sys_cputime,
	[SYS_rlimit] = sys_rlimit,
	[SYS_domain_info] = sys_domain_info,
	[SYS_realtime] = sys_realtime,
	[SYS_clock_adjust] = sys_clock_adjust,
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

/*
 * Calls that may be made again when a signal interrupts them (see
 * kern_sig.c): those that wait for another process.  Not sleeping, whose
 * caller would sleep all over again.
 */
static bool restartable(uint64_t num)
{
	return num == SYS_ipc_call || num == SYS_wait || num == SYS_waitpid;
}

/* Called by the machine dependent entry code with the kernel lock held. */
void syscall_dispatch(struct trap_frame *f)
{
	uint64_t num = frame_syscall_num(f);
	syscall_fn fn = num < SYS_MAXSYSCALL ? sysent[num] : NULL;
	long r = fn ? fn(f) : -ENOSYS;
	frame_set_retval(f, r);
	curthread->td_restart = r == -EINTR && restartable(num) ? num : 0;
}
