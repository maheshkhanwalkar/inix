/*
 * Thin wrappers around the Inix system calls (<inix/sys/syscall.h>).
 * They return the kernel's result directly: a value, or a negative
 * errno.  The IPC calls are in <inix/ipc.h>.  The signal calls take
 * the kernel's structures (<inix/sys/signal.h>, Linux's), which the
 * C library's own may differ from.
 */
#ifndef _INIX_SYS_H_
#define _INIX_SYS_H_

#include <stddef.h>
#include <stdint.h>
#include <inix/sys/clock.h>
#include <inix/sys/devres.h>
#include <inix/sys/futex.h>
#include <inix/sys/ipc.h>
#include <inix/sys/klog.h>
#include <inix/sys/memobj.h>
#include <inix/sys/rlimit.h>
#include <inix/sys/syscall.h>
#include <inix/sys/spawn.h>
#include <inix/sys/sysinfo.h>
#include <inix/sys/ucred.h>
#include <machine/syscall.h>

/* The kernel's message buffer (<inix/sys/klog.h>): a line or more, at pri (LOG_*). */
static inline long sys_klog_write(int log, int pri, const void *buf, size_t len)
{ return __inix_syscall4(SYS_klog_write, log, pri, (long)buf, len); }

static inline _Noreturn void sys_exit(int status)
{ __inix_syscall1(SYS_exit, status); __builtin_unreachable(); }

/* The raw call: see thread_create() in <inix/thread.h> for the usable one. */
static inline long sys_thread_create(void (*entry)(void *), void *stack, void *arg)
{ return __inix_syscall3(SYS_thread_create, (long)entry, (long)stack, (long)arg); }

static inline _Noreturn void sys_thread_exit(void)
{ __inix_syscall0(SYS_thread_exit); __builtin_unreachable(); }

static inline long sys_yield(void)
{ return __inix_syscall0(SYS_yield); }

static inline long sys_sleep(uint64_t ns)
{ return __inix_syscall1(SYS_sleep, ns); }

static inline uint64_t sys_clock(void)
{ return __inix_syscall0(SYS_clock); }

static inline long sys_getpid(void)
{ return __inix_syscall0(SYS_getpid); }

static inline long sys_vm_alloc(void *addr, size_t size, int prot)
{ return __inix_syscall3(SYS_vm_alloc, (long)addr, size, prot); }

/* Change the protection of mapped memory (PROT_NONE: unreachable, kept). */
static inline long sys_vm_protect(void *addr, size_t size, int prot)
{ return __inix_syscall3(SYS_vm_protect, (long)addr, size, prot); }

static inline long sys_vm_free(void *addr, size_t size)
{ return __inix_syscall2(SYS_vm_free, (long)addr, size); }

/* Map device memory [paddr, paddr + size) (page aligned) that resource res covers. */
static inline long sys_vm_map_phys(int res, uint64_t paddr, size_t size, int cache)
{ return __inix_syscall4(SYS_vm_map_phys, res, paddr, size, cache); }

/* DMA memory for the PCI function a DEVRES_PCI resource names (see <inix/pci.h>). */
static inline long sys_vm_alloc_dma(int device, size_t size, uint64_t *paddr)
{ return __inix_syscall3(SYS_vm_alloc_dma, device, size, (long)paddr); }

/* Memory objects (<sys/memobj.h>): shared memory. */
static inline long sys_memobj_create(size_t size, unsigned flags)
{ return __inix_syscall2(SYS_memobj_create, size, flags); }

/* An object the PCI function (a DEVRES_PCI resource) reaches too: MEMOBJ_DMA. */
static inline long sys_memobj_create_dma(size_t size, int device)
{ return __inix_syscall3(SYS_memobj_create, size, MEMOBJ_DMA, device); }
/* ... mapped write-combining, in no CPU cache: what a display reads (MEMOBJ_WC). */
static inline long sys_memobj_create_wc(size_t size, int device)
{ return __inix_syscall3(SYS_memobj_create, size, MEMOBJ_DMA | MEMOBJ_WC, device); }

/* The physical addresses of pages first.. of a DMA object, for its device. */
static inline long sys_memobj_pages(int h, size_t first, uint64_t *out, size_t n, int device)
{ return __inix_syscall6(SYS_memobj_pages, h, first, (long)out, n, device, 0); }

static inline long sys_memobj_size(int h)
{ return __inix_syscall1(SYS_memobj_size, h); }

/* Grow the object to at least size bytes (never shrinks). */
static inline long sys_memobj_resize(int h, size_t size)
{ return __inix_syscall2(SYS_memobj_resize, h, size); }

/* Map [offset, offset + size) of the object (PROT_READ, PROT_WRITE) at an address of the kernel's choosing. */
static inline long sys_vm_map_obj(int h, uint64_t offset, size_t size, int prot)
{ return __inix_syscall4(SYS_vm_map_obj, h, offset, size, prot); }

/*
 * A private copy of the object from offset, copy on write (PROT_READ,
 * PROT_WRITE, PROT_EXEC; zeroes past its end), at addr, or where the
 * kernel likes if 0.
 */
static inline long sys_vm_map_copy(int h, uint64_t offset, size_t size, int prot, void *addr)
{ return __inix_syscall6(SYS_vm_map_copy, h, offset, size, prot, (long)addr, 0); }

/* Make a mapping longer (a memory object's: moved) or shorter -> where it is now. */
static inline long sys_vm_remap(void *addr, size_t oldsize, size_t newsize)
{ return __inix_syscall3(SYS_vm_remap, (long)addr, oldsize, newsize); }
/* Free a range's pages: zero again when touched (a shared mapping's stay: the object's). */
static inline long sys_vm_discard(void *addr, size_t size)
{ return __inix_syscall2(SYS_vm_discard, (long)addr, size); }
static inline long sys_core(int op, int h, void *p, size_t n, uint64_t addr)
{ return __inix_syscall6(SYS_core, op, h, (long)p, n, addr, 0); }

/* timerfd and signalfd (libc): a counting timer's expirations, and polling. */
static inline long sys_timer_take(int id)
{ return __inix_syscall1(SYS_timer_take, id); }
static inline long sys_timer_watch(int id, int ep, uint64_t bits)
{ return __inix_syscall3(SYS_timer_watch, id, ep, bits); }
static inline long sys_sig_watch(const void *set, size_t setsize, int ep, uint64_t bits)
{ return __inix_syscall4(SYS_sig_watch, (long)set, setsize, ep, bits); }

/* Copy out of, or into, the object (a discardable one's way in: -ENOENT if a page was taken back). */
static inline long sys_memobj_read(int h, uint64_t offset, void *buf, size_t len)
{ return __inix_syscall4(SYS_memobj_read, h, offset, (long)buf, len); }

static inline long sys_memobj_write(int h, uint64_t offset, const void *buf, size_t len,
				    unsigned flags)
{ return __inix_syscall6(SYS_memobj_write, h, offset, (long)buf, len, flags, 0); }

/* Notify endpoint ep with bits when the process waiting on call 'token' exits. */
static inline long sys_ipc_watch(uint64_t token, int ep, uint64_t bits)
{ return __inix_syscall3(SYS_ipc_watch, token, ep, bits); }

static inline long sys_spawn(const void *image, size_t len, const struct spawn_args *a)
{ return __inix_syscall3(SYS_spawn, (long)image, len, (long)a); }
/* A copy of us: a handle to it, its pid in *pid; 0 in the copy (flags: 0). */
static inline long sys_fork(unsigned flags, int *pid)
{ return __inix_syscall2(SYS_fork, flags, (long)pid); }
/* Put process pid (0: us), us or a child of ours, in group pgid (0: its own). */
static inline long sys_setpgid(int pid, int pgid)
{ return __inix_syscall2(SYS_setpgid, pid, pgid); }
/* A new session, led by us, in a new group of our own: our pid. */
static inline long sys_setsid(void)
{ return __inix_syscall0(SYS_setsid); }

/* The process's status once it exits (options: WNOHANG, WUNTRACED; <sys/wait.h>). */
static inline long sys_wait(int proc, int options)
{ return __inix_syscall2(SYS_wait, proc, options); }

/* A child's exit (or stop): its pid and status (see sys_waitpid in kern_proc.c). */
static inline long sys_waitpid(long pid, int options, int *status)
{ return __inix_syscall3(SYS_waitpid, pid, options, (long)status); }

/* The interval timer (ITIMER_REAL: SIGALRM), as getitimer and setitimer. */
static inline long sys_getitimer(int which, void *value)
{ return __inix_syscall2(SYS_getitimer, which, (long)value); }

static inline long sys_setitimer(int which, const void *value, void *old)
{ return __inix_syscall3(SYS_setitimer, which, (long)value, (long)old); }

/* POSIX timers (clock, struct ksigevent * or NULL: SIGALRM) -> id; and the rest, by id. */
static inline long sys_timer_create(int clock, const void *ev)
{ return __inix_syscall2(SYS_timer_create, clock, (long)ev); }

static inline long sys_timer_settime(int id, int flags, const void *value, void *old)
{ return __inix_syscall4(SYS_timer_settime, id, flags, (long)value, (long)old); }

static inline long sys_timer_gettime(int id, void *value)
{ return __inix_syscall2(SYS_timer_gettime, id, (long)value); }

static inline long sys_timer_getoverrun(int id)
{ return __inix_syscall1(SYS_timer_getoverrun, id); }

static inline long sys_timer_delete(int id)
{ return __inix_syscall1(SYS_timer_delete, id); }

/* Kill a process we hold a handle to (no permission check: the handle is it). */
static inline long sys_proc_kill(int proc)
{ return __inix_syscall1(SYS_proc_kill, proc); }

/* Signals (<signal.h> wraps these). */
static inline long sys_kill(int pid, int sig)
{ return __inix_syscall2(SYS_kill, pid, sig); }

static inline long sys_sigaction(int sig, const void *act, void *old, size_t setsize)
{ return __inix_syscall4(SYS_sigaction, sig, (long)act, (long)old, setsize); }

static inline long sys_sigprocmask(int how, const void *set, void *old, size_t setsize)
{ return __inix_syscall4(SYS_sigprocmask, how, (long)set, (long)old, setsize); }

static inline long sys_tkill(long tid, int sig)
{ return __inix_syscall2(SYS_tkill, tid, sig); }

static inline long sys_sigpending(void *set, size_t setsize)
{ return __inix_syscall2(SYS_sigpending, (long)set, setsize); }

static inline long sys_sigsuspend(const void *mask, size_t setsize)
{ return __inix_syscall2(SYS_sigsuspend, (long)mask, setsize); }

/* timeout: a relative struct timespec, or NULL. */
static inline long sys_sigtimedwait(const void *set, void *info, const void *timeout,
				    size_t setsize)
{ return __inix_syscall4(SYS_sigtimedwait, (long)set, (long)info, (long)timeout, setsize); }

static inline long sys_sigaltstack(const void *ss, void *old)
{ return __inix_syscall2(SYS_sigaltstack, (long)ss, (long)old); }

static inline long sys_getpgid(int pid)
{ return __inix_syscall1(SYS_getpgid, pid); }
/* Process pid's (0: our) session: its leader's pid. */
static inline long sys_getsid(int pid)
{ return __inix_syscall1(SYS_getsid, pid); }

static inline long sys_handle_close(int h)
{ return __inix_syscall1(SYS_handle_close, h); }

/* Copy a handle; an unbadged one gets 'badge', a badged one keeps its own. */
static inline long sys_handle_dup(int h, uint64_t badge)
{ return __inix_syscall3(SYS_handle_dup, h, badge, 0); }

/* The same, minting a watched badge (<sys/ipc.h>): we hear when its last handle goes. */
static inline long sys_handle_dup_watched(int h, uint64_t badge)
{ return __inix_syscall3(SYS_handle_dup, h, badge, HANDLE_WATCH); }

/* A weak copy of a badged handle: not counted for its watched badge (<sys/kobj.h>). */
static inline long sys_handle_dup_weak(int h)
{ return __inix_syscall3(SYS_handle_dup, h, 0, HANDLE_WEAK); }

/* The next watched badge of an endpoint of ours with no handles left, or -EAGAIN. */
static inline long sys_badge_released(int ep, uint64_t *badge)
{ return __inix_syscall2(SYS_badge_released, ep, (long)badge); }

static inline long sys_endpoint_create(void)
{ return __inix_syscall0(SYS_endpoint_create); }

/* Notify ep with 'bits' on an interrupt; res: a DEVRES_IRQ resource covering it. */
static inline long sys_irq_bind(int res, int irq, int ep, uint64_t bits)
{ return __inix_syscall4(SYS_irq_bind, res, irq, ep, bits); }

/* The same for a new MSI vector (res covers DEVRES_IRQ_MSI); msg: what to program. */
static inline long sys_irq_bind_msi(int res, int ep, uint64_t bits, uint64_t msg[2])
{ return __inix_syscall4(SYS_irq_bind_msi, res, ep, bits, (long)msg); }

/* Device resources (<sys/devres.h>). */
static inline long sys_devres_create(int res, uint64_t base, uint64_t size)
{ return __inix_syscall3(SYS_devres_create, res, base, size); }

static inline long sys_devres_info(int res, struct devres_info *di)
{ return __inix_syscall2(SYS_devres_info, res, (long)di); }

/* Use the I/O ports of a resource from now on (for in and out, <machine/pio.h>). */
static inline long sys_ioport_enable(int res)
{ return __inix_syscall1(SYS_ioport_enable, res); }

static inline long sys_sysinfo(struct sys_sysinfo *si)
{ return __inix_syscall1(SYS_sysinfo, (long)si); }

/*
 * The records of the kernel's message buffer numbered *seq or later
 * (from the oldest kept, if that one is gone), as many as fit in len
 * bytes; *seq moves past them.
 */
static inline long sys_klog_read(void *buf, size_t len, uint64_t *seq)
{ return __inix_syscall3(SYS_klog_read, (long)buf, len, (long)seq); }
/* Notify endpoint ep with bits when there are new records (bits 0: stop). */
static inline long sys_klog_watch(int ep, uint64_t bits)
{ return __inix_syscall2(SYS_klog_watch, ep, bits); }
/* The level the consoles show records at (LOG_*), before: set it, or (-1) ask. */
static inline long sys_klog_level(int level)
{ return __inix_syscall1(SYS_klog_level, level); }

static inline long sys_bootinfo(struct sys_bootinfo *bi)
{ return __inix_syscall1(SYS_bootinfo, (long)bi); }

/* The first process with a pid above 'after': returns its pid, 0 at the end. */
static inline long sys_proc_info(long after, struct proc_info *pi)
{ return __inix_syscall2(SYS_proc_info, after, (long)pi); }
/* The same, as process domain 'domain' sees them (for servers of domain 0). */
static inline long sys_proc_info_in(uint32_t domain, long after, struct proc_info *pi)
{ return __inix_syscall3(SYS_proc_info_in, domain, after, (long)pi); }
/* ns of CPU time (CPUTIME_*: ours, this thread's, our children's that are gone). */
static inline long sys_cputime(int which)
{ return __inix_syscall1(SYS_cputime, which); }
/* Our resource limit (<sys/rlimit.h>): set it to *new, and/or get it into *old. */
static inline long sys_rlimit(int resource, const struct krlimit *new, struct krlimit *old)
{ return __inix_syscall3(SYS_rlimit, resource, (long)new, (long)old); }
/* Our process domain's limits, and what it has (<sys/rlimit.h>). */
static inline long sys_domain_info(struct domain_info *di)
{ return __inix_syscall1(SYS_domain_info, (long)di); }

/* The time of day, ns since 1970 (<inix/sys/clock.h>). */
static inline int64_t sys_realtime(void)
{ return __inix_syscall0(SYS_realtime); }
/* Change it (CLOCK_*; the time server's alone), and/or get the clock's state. */
static inline long sys_clock_adjust(int op, int64_t ns, struct clock_state *st)
{ return __inix_syscall3(SYS_clock_adjust, op, ns, (long)st); }

/* Namespaces (share/doc/namespaces.md): say which handle is ours; the VFS asks. */
static inline long sys_proc_setns(int h)
{ return __inix_syscall1(SYS_proc_setns, h); }
static inline long sys_proc_ns(int pid, int ep, uint64_t *badge)
{ return __inix_syscall3(SYS_proc_ns, pid, ep, (long)badge); }
/* The badge of a handle we were given, if it is to ep (ours): -ENOENT if not. */
static inline long sys_handle_badge(int ep, int h, uint64_t *badge)
{ return __inix_syscall3(SYS_handle_badge, ep, h, (long)badge); }

/* Futexes: <sys/futex.h>. */
static inline long sys_futex(volatile uint32_t *addr, int op, uint32_t val, long timeout_or_n,
			     volatile uint32_t *addr2, uint32_t val3)
{ return __inix_syscall6(SYS_futex, (long)addr, op, val, timeout_or_n, (long)addr2, val3); }

/* When this thread exits, *addr becomes 0 and is woken as a futex.  Returns the tid. */
static inline long sys_set_tid_address(volatile uint32_t *addr)
{ return __inix_syscall1(SYS_set_tid_address, (long)addr); }

static inline long sys_set_tls(void *base)
{ return __inix_syscall1(SYS_set_tls, (long)base); }

/* Name a thread of ours (tid 0: this one; at most 15 characters), or get its name (16 bytes). */
static inline long sys_thread_name(uint32_t tid, char *name, int set)
{ return __inix_syscall3(SYS_thread_name, tid, (long)name, set); }

static inline long sys_proc_watch(int proc, int ep, uint64_t bits)
{ return __inix_syscall3(SYS_proc_watch, proc, ep, bits); }

static inline long sys_console_release(unsigned what)
{ return __inix_syscall1(SYS_console_release, what); }

/* Credentials (see <sys/ucred.h>). */
static inline long sys_getcred(struct cred *cr)
{ return __inix_syscall1(SYS_getcred, (long)cr); }

static inline long sys_setcred(const struct cred *cr)
{ return __inix_syscall1(SYS_setcred, (long)cr); }

/* The credentials of the caller waiting for the reply 'token'; returns its pid. */
static inline long sys_ipc_cred(uint64_t token, struct cred *cr)
{ return __inix_syscall2(SYS_ipc_cred, token, (long)cr); }

/* Restart or stop the machine (RB_*, <sys/reboot.h>); root only. */
static inline long sys_reboot(unsigned how)
{ return __inix_syscall1(SYS_reboot, how); }

/* Up to 256 random bytes. */
static inline long sys_getrandom(void *buf, size_t len)
{ return __inix_syscall2(SYS_getrandom, (long)buf, len); }

static inline long sys_ipc_setcred(uint64_t token, const struct cred *cr)
{ return __inix_syscall2(SYS_ipc_setcred, token, (long)cr); }

#endif
