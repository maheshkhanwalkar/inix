/*
 * Core dumps.
 *
 * The kernel has no files to write a core to, so a server does it (the
 * dumper: sbin/coredumpd).  A process that would die of a signal that
 * dumps core (core_signal), with a core limit (RLIMIT_CORE) other than
 * 0, while a dumper is there, is frozen rather than killed: its threads
 * wait on their way back to user mode, as when stopped, with every
 * register as it was, and no signal handler runs.  Nothing is said to
 * its parent, which is still waiting.  The dumper is told (its endpoint
 * is notified) and asks the kernel about it:
 *
 *   core(CORE_WATCH, endpoint, bits)   tell this endpoint of frozen
 *                                      processes (bits 0: no more)
 *   core(CORE_TAKE, 0, struct core_info *) -> a handle to the next
 *                                      one, or -EAGAIN if none
 *   core(CORE_REGIONS, proc, struct core_region *, n) -> how many
 *                                      regions its memory has (gives at
 *                                      most n of them)
 *   core(CORE_THREADS, proc, struct core_thread *, n) -> how many
 *                                      threads (the frozen one first)
 *   core(CORE_READ, proc, buf, len, addr): len bytes of its memory at
 *                                      addr; pages never touched read as
 *                                      zeroes (and are not made)
 *   core(CORE_DONE, proc, dumped)      it is dealt with: it dies, of its
 *                                      signal, with WCOREFLAG if dumped
 *
 * Device memory (vm_map_phys, DMA) is not read: it is in the regions,
 * with CORE_SKIP.  SIGKILL still kills a frozen process, and if the
 * dumper goes, those frozen die as they would have.  Root's alone, in
 * the system's domain.
 */
#ifndef _SYS_CORE_H_
#define _SYS_CORE_H_

#include <stdint.h>

#define CORE_WATCH      0
#define CORE_TAKE       1
#define CORE_REGIONS    2
#define CORE_THREADS    3
#define CORE_READ       4
#define CORE_DONE       5

/* What dies and why. */
struct core_info {
	int pid, ppid, pgid, sid;
	uint32_t uid, gid;
	int sig;                        /* the signal, */
	int code;                       /* ... its si_code */
	uint64_t addr;                  /* ... and the faulting address, if a fault */
	uint64_t limit;                 /* its RLIMIT_CORE: bytes */
	uint32_t nthreads;
	uint32_t credchanged;           /* its credentials changed since it began */
	char name[16];
};

/* A region of its memory. */
struct core_region {
	uint64_t start, end;
	uint32_t prot;                  /* PROT_* */
	uint32_t flags;
};
#define CORE_SKIP       0x1             /* device memory: not read */

/*
 * A thread's registers, in the layouts of Linux's core notes (what
 * debuggers read): NT_PRSTATUS's general registers (amd64: struct
 * user_regs_struct, 27 of them; arm64: x0 - x30, sp, pc, pstate) and
 * NT_FPREGSET or NT_PRFPREG (FXSAVE's 512 bytes; arm64: struct
 * user_fpsimd_state, 528).
 */
#define CORE_NREGS      34
#define CORE_FPSIZE     528
struct core_thread {
	uint32_t tid;
	uint32_t nregs;                 /* regs[] used */
	uint32_t fpsize;                /* fp[] used */
	uint32_t pad;
	uint64_t tls;                   /* the thread pointer (arm64's NT_ARM_TLS) */
	uint64_t regs[CORE_NREGS];
	uint8_t fp[CORE_FPSIZE] __attribute__((aligned(16)));
};

#ifdef _KERNEL
#include <sys/types.h>

struct proc;
struct thread;
struct ksiginfo;
/* p dies of sig: freeze it to dump it, if it dumps core (kern_core.c). */
bool core_begin(struct proc *p, struct thread *td, int sig, const struct ksiginfo *ki);
void core_dumper_exit(struct proc *p);          /* p is going: if the dumper, let go */
void cpu_core_thread(struct thread *td, struct core_thread *ct);  /* (machdep) */
#endif

#endif
