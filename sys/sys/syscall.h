/*
 * System call numbers (the kernel/user ABI).
 *
 * amd64 convention: number in rax, arguments in rdi, rsi, rdx, r10, r8,
 * r9, result in rax (negative errno on failure).  The IPC calls use more
 * registers; see <sys/ipc.h>.
 */
#ifndef _SYS_SYSCALL_H_
#define _SYS_SYSCALL_H_

#define SYS_klog_write       0   /* (log handle, pri, buf, len): <sys/klog.h> */
#define SYS_exit             1   /* (status): terminate the process */
#define SYS_thread_create    2   /* (entry, stack, arg) -> tid */
#define SYS_thread_exit      3   /* () */
#define SYS_yield            4   /* () */
#define SYS_sleep            5   /* (ns) */
#define SYS_clock            6   /* () -> ns since boot */
#define SYS_getpid           7   /* () -> pid */
#define SYS_vm_alloc         8   /* (addr or 0, size, prot | VM_REPLACE?) -> addr */
#define SYS_vm_free          9   /* (addr, size): unmap what is mapped there */
#define SYS_vm_map_phys     10   /* (resource, paddr, size, cache) -> addr */
#define SYS_vm_alloc_dma    11   /* (PCI function resource, size, paddr_t *out) -> addr */
#define SYS_spawn           12   /* (image, len, struct spawn_args *) -> handle */
#define SYS_wait            13   /* (process handle) -> exit status */
#define SYS_proc_kill       14   /* (process handle): as SIGKILL; the handle is permission */
#define SYS_handle_close    15   /* (handle) */
#define SYS_handle_dup      16   /* (handle, badge, flags: HANDLE_WATCH, _WEAK) -> handle */
#define SYS_endpoint_create 17   /* () -> handle */
#define SYS_ipc_call        18   /* see <sys/ipc.h> */
#define SYS_ipc_recv        19
#define SYS_ipc_reply       20
#define SYS_ipc_reply_recv  21
#define SYS_ipc_notify      22   /* (endpoint, bits): EPIPE if its owner is gone; 0 bits only asks */
#define SYS_irq_bind        23   /* (resource, isa irq, endpoint, bits) */
#define SYS_irq_bind_msi    24   /* (resource, endpoint, bits, uint64_t msg[2]) */
#define SYS_sysinfo         25   /* (struct sys_sysinfo *) */
#define SYS_klog_read       26   /* (buf, len, uint64_t *seq) -> bytes of records */
#define SYS_bootinfo        27   /* (struct sys_bootinfo *)         [driver] */
#define SYS_proc_info       28   /* (after pid, struct proc_info *) -> its pid */
#define SYS_set_tls         29   /* (base): thread pointer (%fs on amd64) */
#define SYS_console_release 30   /* (what): kernel stops writing on screen/serial [driver] */
#define SYS_proc_watch      31   /* (process handle, endpoint, bits): notify on exit */
#define SYS_getcred         32   /* (struct cred *) */
#define SYS_setcred         33   /* (const struct cred *)             [root] */
#define SYS_ipc_cred        34   /* (reply token, struct cred *) -> the caller's pid */
#define SYS_ipc_setcred     35   /* (reply token, const struct cred *) [root] */
#define SYS_getrandom       36   /* (buf, len <= 256) -> len */
#define SYS_reboot          37   /* (RB_* how)                         [root] */
#define SYS_kill            38   /* (pid, sig): see sys_kill() */
#define SYS_sigaction       39   /* (sig, const struct sigaction *, old, sizeof(sigset_t)) */
#define SYS_sigprocmask     40   /* (how, const sigset_t *, sigset_t *old, sizeof(sigset_t)) */
#define SYS_sigreturn       41   /* (): only from the restorer, after a handler */
#define SYS_getpgid         42   /* (pid, 0: us) -> its process group */
#define SYS_devres_create   43   /* (resource, base, size) -> handle to that part */
#define SYS_devres_info     44   /* (resource, struct devres_info *) */
#define SYS_ioport_enable   45   /* (resource): we may use its I/O ports */
#define SYS_memobj_create   46   /* (size, flags, device) -> handle: <sys/memobj.h> */
#define SYS_memobj_size     47   /* (handle) -> size */
#define SYS_vm_map_obj      48   /* (handle, offset, size, prot) -> addr */
#define SYS_ipc_watch       49   /* (reply token, endpoint, bits): notify when the caller exits */
#define SYS_memobj_resize   50   /* (handle, size): grow a memory object */
#define SYS_futex           51   /* (addr, op, val, timeout or n, addr2, val3): <sys/futex.h> */
#define SYS_set_tid_address 52   /* (addr): zeroed and woken as a futex when we exit -> tid */
#define SYS_tkill           53   /* (tid, sig): to one thread */
#define SYS_sigpending      54   /* (sigset_t *, sizeof(sigset_t)) */
#define SYS_sigsuspend      55   /* (const sigset_t *, sizeof(sigset_t)): wait for a signal */
#define SYS_sigtimedwait    56   /* (set, siginfo_t *, timeout, sizeof(sigset_t)) -> signal */
#define SYS_sigaltstack     57   /* (const stack_t *, stack_t *old) */
#define SYS_clone           58   /* (flags, stack, ptid, ctid, tls): <sys/clone.h> */
#define SYS_waitpid         59   /* (pid, options, int *status) -> pid */
#define SYS_vm_protect      60   /* (addr, size, prot) */
#define SYS_getitimer       61   /* (which, struct itimerval *) */
#define SYS_setitimer       62   /* (which, new, old) */
#define SYS_timer_create    63   /* (clock, const struct ksigevent * or NULL: SIGALRM) -> id */
#define SYS_timer_settime   64   /* (id, flags, const struct itimerspec *, old) */
#define SYS_timer_gettime   65   /* (id, struct itimerspec *) */
#define SYS_timer_getoverrun 66  /* (id) -> overruns of the last signal taken */
#define SYS_timer_delete    67   /* (id) */
#define SYS_badge_released  68   /* (endpoint, uint64_t *badge): a watched badge released */
#define SYS_proc_setns      69   /* (handle): it is our namespace */
#define SYS_proc_ns         70   /* (pid, endpoint, uint64_t *badge): its namespace's badge */
#define SYS_proc_info_in    71   /* (domain, after pid, struct proc_info *): as it sees them */
#define SYS_cputime         72   /* (CPUTIME_*) -> ns of CPU time */
#define SYS_rlimit          73   /* (resource, const struct krlimit *new, struct krlimit *old) */
#define SYS_domain_info     74   /* (struct domain_info *): our domain's limits */
#define SYS_realtime        75   /* () -> the time of day, ns since 1970 (<sys/clock.h>) */
#define SYS_clock_adjust    76   /* (CLOCK_*, ns, struct clock_state *): change it (SPAWN_CLOCK) */
#define SYS_memobj_read     77   /* (handle, offset, buf, len) */
#define SYS_memobj_write    78   /* (handle, offset, buf, len, MEMOBJ_FILL or 0) */
#define SYS_klog_watch      79   /* (endpoint, bits): notify when there are records [root] */
#define SYS_klog_level      80   /* (level or -1) -> the consoles' level before [root] */
#define SYS_fork            81   /* (flags, int *pid) -> child handle, or 0 in the child */
#define SYS_setpgid         82   /* (pid, pgid): ours or a child's group */
#define SYS_setsid          83   /* () -> pid: a new session and group, ours */
#define SYS_getsid          84   /* (pid, 0: us) -> its session */
#define SYS_memobj_pages    85   /* (handle, first, paddr_t *out, n, device): a DMA object's pages */
#define SYS_handle_badge    86   /* (endpoint, handle, uint64_t *badge): a handle to it, ours */
#define SYS_vm_map_copy     87   /* (handle, offset, size, prot | VM_REPLACE?, addr) -> addr: COW */
#define SYS_core            88   /* (op, handle, pointer, n, address): core dumps [root] */
#define SYS_timer_take      89   /* (id): a SIGEV_COUNT timer's expirations, taken */
#define SYS_timer_watch     90   /* (id, endpoint, bits): its expirations, or notify at the next */
#define SYS_sig_watch       91   /* (set, setsize, endpoint, bits): pending, or notify when one is */
#define SYS_vm_remap        92   /* (addr, oldsize, newsize) -> addr: longer or shorter */
#define SYS_vm_discard      93   /* (addr, size): its pages freed, zero when touched */
#define SYS_thread_name     94   /* (tid or 0, char name[16], set): one of ours named, or its name */
#define SYS_MAXSYSCALL      95

/* vm_alloc protection bits (same values as the kernel's VM_PROT_*). */
#ifndef PROT_READ                       /* (<sys/mman.h> has them too) */
#define PROT_READ   0x1
#define PROT_WRITE  0x2
#define PROT_EXEC   0x4
#endif

/*
 * With the protection of vm_alloc and vm_map_copy at an address: what is
 * mapped there is unmapped first, in the same call (mmap's MAP_FIXED).
 * Freeing it with vm_free first would leave a hole another thread's
 * mapping could take meanwhile.  (The kernel's VM_REPLACE.)
 */
#define VM_REPLACE  0x100

/* vm_map_phys cache modes. */
#define MAP_CACHED          0
#define MAP_UNCACHED        1
#define MAP_WRITE_COMBINE   2

#endif
