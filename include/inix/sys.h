/*
 * Thin wrappers around the Inix system calls (<sys/syscall.h>).  They
 * return the kernel's result directly: a value, or a negative errno.
 * The IPC calls are in <sys/ipc.h>.
 */
#ifndef _INIX_SYS_H_
#define _INIX_SYS_H_

#include <sys/types.h>
#include <sys/devres.h>
#include <sys/futex.h>
#include <sys/memobj.h>
#include <sys/syscall.h>
#include <sys/spawn.h>
#include <sys/signal.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <sys/ucred.h>
#include <machine/syscall.h>

static inline long sys_debug_write(const void *buf, size_t len)
{ return __syscall2(SYS_debug_write, (long)buf, len); }

static inline __dead void sys_exit(int status)
{ __syscall1(SYS_exit, status); __builtin_unreachable(); }

/* The raw call: see thread_create() in <inix/thread.h> for the usable one. */
static inline long sys_thread_create(void (*entry)(void *), void *stack, void *arg)
{ return __syscall3(SYS_thread_create, (long)entry, (long)stack, (long)arg); }

static inline __dead void sys_thread_exit(void)
{ __syscall0(SYS_thread_exit); __builtin_unreachable(); }

static inline long sys_yield(void)
{ return __syscall0(SYS_yield); }

static inline long sys_sleep(uint64_t ns)
{ return __syscall1(SYS_sleep, ns); }

static inline uint64_t sys_clock(void)
{ return __syscall0(SYS_clock); }

static inline long sys_getpid(void)
{ return __syscall0(SYS_getpid); }

static inline long sys_vm_alloc(void *addr, size_t size, int prot)
{ return __syscall3(SYS_vm_alloc, (long)addr, size, prot); }

static inline long sys_vm_free(void *addr, size_t size)
{ return __syscall2(SYS_vm_free, (long)addr, size); }

/* Map device memory [paddr, paddr + size) (page aligned) that resource res covers. */
static inline long sys_vm_map_phys(int res, uint64_t paddr, size_t size, int cache)
{ return __syscall4(SYS_vm_map_phys, res, paddr, size, cache); }

static inline long sys_vm_alloc_dma(size_t size, uint64_t *paddr)
{ return __syscall2(SYS_vm_alloc_dma, size, (long)paddr); }

/* Memory objects (<sys/memobj.h>): shared memory. */
static inline long sys_memobj_create(size_t size)
{ return __syscall1(SYS_memobj_create, size); }

static inline long sys_memobj_size(int h)
{ return __syscall1(SYS_memobj_size, h); }

/* Grow the object to at least size bytes (never shrinks). */
static inline long sys_memobj_resize(int h, size_t size)
{ return __syscall2(SYS_memobj_resize, h, size); }

/* Map [offset, offset + size) of the object (PROT_READ, PROT_WRITE) at an address of the kernel's choosing. */
static inline long sys_vm_map_obj(int h, uint64_t offset, size_t size, int prot)
{ return __syscall4(SYS_vm_map_obj, h, offset, size, prot); }

/* Notify endpoint ep with bits when the process waiting on call 'token' exits. */
static inline long sys_ipc_watch(uint64_t token, int ep, uint64_t bits)
{ return __syscall3(SYS_ipc_watch, token, ep, bits); }

static inline long sys_spawn(const void *image, size_t len, const struct spawn_args *a)
{ return __syscall3(SYS_spawn, (long)image, len, (long)a); }

/* The process's status once it exits (options: WNOHANG, WUNTRACED; <sys/wait.h>). */
static inline long sys_wait(int proc, int options)
{ return __syscall2(SYS_wait, proc, options); }

/* Kill a process we hold a handle to (no permission check: the handle is it). */
static inline long sys_proc_kill(int proc)
{ return __syscall1(SYS_proc_kill, proc); }

/* Signals (<signal.h> wraps these). */
static inline long sys_kill(int pid, int sig)
{ return __syscall2(SYS_kill, pid, sig); }

static inline long sys_sigaction(int sig, const struct sigaction *act, struct sigaction *old,
				 size_t setsize)
{ return __syscall4(SYS_sigaction, sig, (long)act, (long)old, setsize); }

static inline long sys_sigprocmask(int how, const sigset_t *set, sigset_t *old, size_t setsize)
{ return __syscall4(SYS_sigprocmask, how, (long)set, (long)old, setsize); }

static inline long sys_tkill(long tid, int sig)
{ return __syscall2(SYS_tkill, tid, sig); }

static inline long sys_sigpending(sigset_t *set, size_t setsize)
{ return __syscall2(SYS_sigpending, (long)set, setsize); }

static inline long sys_sigsuspend(const sigset_t *mask, size_t setsize)
{ return __syscall2(SYS_sigsuspend, (long)mask, setsize); }

static inline long sys_sigtimedwait(const sigset_t *set, siginfo_t *info,
				    const struct timespec *timeout, size_t setsize)
{ return __syscall4(SYS_sigtimedwait, (long)set, (long)info, (long)timeout, setsize); }

static inline long sys_sigaltstack(const stack_t *ss, stack_t *old)
{ return __syscall2(SYS_sigaltstack, (long)ss, (long)old); }

static inline long sys_getpgid(int pid)
{ return __syscall1(SYS_getpgid, pid); }

static inline long sys_handle_close(int h)
{ return __syscall1(SYS_handle_close, h); }

/* Copy a handle; an unbadged one gets 'badge', a badged one keeps its own. */
static inline long sys_handle_dup(int h, uint64_t badge)
{ return __syscall2(SYS_handle_dup, h, badge); }

static inline long sys_endpoint_create(void)
{ return __syscall0(SYS_endpoint_create); }

/* Notify ep with 'bits' on an interrupt; res: a DEVRES_IRQ resource covering it. */
static inline long sys_irq_bind(int res, int irq, int ep, uint64_t bits)
{ return __syscall4(SYS_irq_bind, res, irq, ep, bits); }

/* The same for a new MSI vector (res covers DEVRES_IRQ_MSI); msg: what to program. */
static inline long sys_irq_bind_msi(int res, int ep, uint64_t bits, uint64_t msg[2])
{ return __syscall4(SYS_irq_bind_msi, res, ep, bits, (long)msg); }

/* Device resources (<sys/devres.h>). */
static inline long sys_devres_create(int res, uint64_t base, uint64_t size)
{ return __syscall3(SYS_devres_create, res, base, size); }

static inline long sys_devres_info(int res, struct devres_info *di)
{ return __syscall2(SYS_devres_info, res, (long)di); }

/* Use the I/O ports of a resource from now on (for in and out, <machine/pio.h>). */
static inline long sys_ioport_enable(int res)
{ return __syscall1(SYS_ioport_enable, res); }

static inline long sys_sysinfo(struct sysinfo *si)
{ return __syscall1(SYS_sysinfo, (long)si); }

static inline long sys_klog_read(char *buf, size_t len)
{ return __syscall2(SYS_klog_read, (long)buf, len); }

static inline long sys_bootinfo(struct sys_bootinfo *bi)
{ return __syscall1(SYS_bootinfo, (long)bi); }

/* The first process with a pid above 'after': returns its pid, 0 at the end. */
static inline long sys_proc_info(long after, struct proc_info *pi)
{ return __syscall2(SYS_proc_info, after, (long)pi); }

/* Futexes: <sys/futex.h>. */
static inline long sys_futex(volatile uint32_t *addr, int op, uint32_t val, long timeout_or_n,
			     volatile uint32_t *addr2, uint32_t val3)
{ return __syscall6(SYS_futex, (long)addr, op, val, timeout_or_n, (long)addr2, val3); }

/* When this thread exits, *addr becomes 0 and is woken as a futex.  Returns the tid. */
static inline long sys_set_tid_address(volatile uint32_t *addr)
{ return __syscall1(SYS_set_tid_address, (long)addr); }

static inline long sys_set_tls(void *base)
{ return __syscall1(SYS_set_tls, (long)base); }

static inline long sys_proc_watch(int proc, int ep, uint64_t bits)
{ return __syscall3(SYS_proc_watch, proc, ep, bits); }

static inline long sys_console_release(void)
{ return __syscall0(SYS_console_release); }

/* Credentials (see <sys/ucred.h>). */
static inline long sys_getcred(struct ucred *cr)
{ return __syscall1(SYS_getcred, (long)cr); }

static inline long sys_setcred(const struct ucred *cr)
{ return __syscall1(SYS_setcred, (long)cr); }

/* The credentials of the caller waiting for the reply 'token'; returns its pid. */
static inline long sys_ipc_cred(uint64_t token, struct ucred *cr)
{ return __syscall2(SYS_ipc_cred, token, (long)cr); }

/* Restart or stop the machine (RB_*, <sys/reboot.h>); root only. */
static inline long sys_reboot(int how)
{ return __syscall1(SYS_reboot, how); }

/* Up to 256 random bytes. */
static inline long sys_getrandom(void *buf, size_t len)
{ return __syscall2(SYS_getrandom, (long)buf, len); }

static inline long sys_ipc_setcred(uint64_t token, const struct ucred *cr)
{ return __syscall2(SYS_ipc_setcred, token, (long)cr); }

#endif
