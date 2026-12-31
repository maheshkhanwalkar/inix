/*
 * The system call handlers (kernel only), by the file they are in.  Each
 * takes the caller's trap frame and returns the result; kern_syscall.c
 * maps the numbers of <sys/syscall.h> to them.
 */
#ifndef _SYS_SYSPROTO_H_
#define _SYS_SYSPROTO_H_

struct trap_frame;

/* kern_clock.c */
long sys_clock(struct trap_frame *f);
long sys_getitimer(struct trap_frame *f);
long sys_setitimer(struct trap_frame *f);
long sys_timer_create(struct trap_frame *f);
long sys_timer_settime(struct trap_frame *f);
long sys_timer_gettime(struct trap_frame *f);
long sys_timer_getoverrun(struct trap_frame *f);
long sys_timer_delete(struct trap_frame *f);

/* kern_devres.c */
long sys_devres_create(struct trap_frame *f);
long sys_devres_info(struct trap_frame *f);
long sys_ioport_enable(struct trap_frame *f);

/* kern_exec.c */
long sys_spawn(struct trap_frame *f);

/* kern_handle.c */
long sys_handle_close(struct trap_frame *f);

/* kern_info.c */
long sys_sysinfo(struct trap_frame *f);
long sys_bootinfo(struct trap_frame *f);
long sys_console_release(struct trap_frame *f);
long sys_reboot(struct trap_frame *f);

/* kern_ipc.c */
long sys_handle_dup(struct trap_frame *f);
long sys_badge_released(struct trap_frame *f);
long sys_proc_setns(struct trap_frame *f);
long sys_proc_ns(struct trap_frame *f);
long sys_endpoint_create(struct trap_frame *f);
long sys_ipc_call(struct trap_frame *f);
long sys_ipc_recv(struct trap_frame *f);
long sys_ipc_reply(struct trap_frame *f);
long sys_ipc_reply_recv(struct trap_frame *f);
long sys_ipc_notify(struct trap_frame *f);
long sys_irq_bind(struct trap_frame *f);
long sys_irq_bind_msi(struct trap_frame *f);

/* kern_proc.c */
long sys_exit(struct trap_frame *f);
long sys_getpid(struct trap_frame *f);
long sys_wait(struct trap_frame *f);
long sys_proc_kill(struct trap_frame *f);
long sys_proc_watch(struct trap_frame *f);
long sys_ipc_watch(struct trap_frame *f);
long sys_memobj_resize(struct trap_frame *f);
long sys_getpgid(struct trap_frame *f);
long sys_proc_info(struct trap_frame *f);
long sys_proc_info_in(struct trap_frame *f);
long sys_cputime(struct trap_frame *f);
long sys_rlimit(struct trap_frame *f);
long sys_domain_info(struct trap_frame *f);
long sys_realtime(struct trap_frame *f);
long sys_clock_adjust(struct trap_frame *f);
long sys_waitpid(struct trap_frame *f);

/* kern_prot.c */
long sys_getcred(struct trap_frame *f);
long sys_setcred(struct trap_frame *f);
long sys_ipc_cred(struct trap_frame *f);
long sys_ipc_setcred(struct trap_frame *f);

/* kern_random.c */
long sys_getrandom(struct trap_frame *f);

/* kern_futex.c */
long sys_futex(struct trap_frame *f);

/* kern_sig.c */
long sys_kill(struct trap_frame *f);
long sys_sigaction(struct trap_frame *f);
long sys_sigprocmask(struct trap_frame *f);
long sys_sigreturn(struct trap_frame *f);
long sys_tkill(struct trap_frame *f);
long sys_sigpending(struct trap_frame *f);
long sys_sigsuspend(struct trap_frame *f);
long sys_sigtimedwait(struct trap_frame *f);
long sys_sigaltstack(struct trap_frame *f);

/* kern_thread.c */
long sys_thread_create(struct trap_frame *f);
long sys_thread_exit(struct trap_frame *f);
long sys_yield(struct trap_frame *f);
long sys_sleep(struct trap_frame *f);
long sys_set_tls(struct trap_frame *f);
long sys_set_tid_address(struct trap_frame *f);
long sys_clone(struct trap_frame *f);
long sys_thread_name(struct trap_frame *f);

/* subr_prf.c */
long sys_klog_write(struct trap_frame *f);
long sys_klog_read(struct trap_frame *f);
long sys_klog_watch(struct trap_frame *f);
long sys_klog_level(struct trap_frame *f);
long sys_fork(struct trap_frame *f);
long sys_setpgid(struct trap_frame *f);
long sys_setsid(struct trap_frame *f);
long sys_getsid(struct trap_frame *f);

/* vm/vm_syscalls.c */
long sys_vm_alloc(struct trap_frame *f);
long sys_vm_protect(struct trap_frame *f);
long sys_vm_free(struct trap_frame *f);
long sys_vm_map_phys(struct trap_frame *f);
long sys_vm_alloc_dma(struct trap_frame *f);

/* vm_memobj.c */
long sys_memobj_create(struct trap_frame *f);
long sys_memobj_pages(struct trap_frame *f);
long sys_handle_badge(struct trap_frame *f);
long sys_vm_map_copy(struct trap_frame *f);
long sys_vm_remap(struct trap_frame *f);
long sys_vm_discard(struct trap_frame *f);
long sys_core(struct trap_frame *f);
long sys_timer_take(struct trap_frame *f);
long sys_timer_watch(struct trap_frame *f);
long sys_sig_watch(struct trap_frame *f);
long sys_memobj_size(struct trap_frame *f);
long sys_vm_map_obj(struct trap_frame *f);
long sys_memobj_read(struct trap_frame *f);
long sys_memobj_write(struct trap_frame *f);

#endif
