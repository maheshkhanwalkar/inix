/*
 * Exceptions, interrupts and system calls, from the vectors in locore.S.
 *
 * As on every port, the kernel runs with interrupts masked: only user
 * mode and the idle loop are interrupted.  The kernel lock is taken
 * here and let go on the way out.
 */
#include <sys/machdep.h>
#include <sys/cpu.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/signalvar.h>
#include <sys/systm.h>
#include <machine/armreg.h>
#include <machine/cpufunc.h>
#include <machine/frame.h>
#include <machine/intr.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>

/* (locore.S) */
#define K_SYNC_EL1 0
#define K_IRQ_EL1  1
#define K_SYNC_EL0 2
#define K_IRQ_EL0  3
#define K_ERROR    4

_Static_assert(sizeof(struct trap_frame) == TF_SIZE, "TF_SIZE");

void syscall_dispatch(struct trap_frame *f);
void arm64_trap(struct trap_frame *f, int kind);

void dump_trap_frame(const struct trap_frame *f)
{
	for (int i = 0; i < 31; i += 2) {
		if (i == 30)
			printf("  x30 %016lx  sp  %016lx\n", f->x[30], f->sp);
		else
			printf("  x%-2d %016lx  x%-2d %016lx\n", i, f->x[i], i + 1, f->x[i + 1]);
	}
	printf("  elr %016lx  spsr %08lx  esr %08lx  far %016lx\n", f->elr, f->spsr,
	       f->esr, f->far);
}

static const char *exception_name(uint64_t esr)
{
	switch (ESR_EC(esr)) {
	case EC_UNKNOWN:  return "undefined instruction";
	case EC_FP:       return "FP/SIMD access";
	case EC_SVC64:    return "system call";
	case EC_SYSREG:   return "system register access";
	case EC_IABT_EL0:
	case EC_IABT_EL1: return "instruction abort";
	case EC_PC_ALIGN: return "misaligned pc";
	case EC_DABT_EL0:
	case EC_DABT_EL1: return "data abort";
	case EC_SP_ALIGN: return "misaligned stack pointer";
	case EC_FP_EXC:   return "floating point exception";
	case EC_SERROR:   return "system error";
	case EC_BRK:      return "breakpoint";
	default:          return "exception";
	}
}

/* An exception in the kernel is always a bug: on the consoles, all of it. */
static void kernel_exception(struct trap_frame *f, const char *what)
{
	klog_kernel_level(LOG_ERR);
	printf("\n*** CPU %u: %s in kernel mode (esr %#lx)\n", this_cpu()->id, what, f->esr);
	dump_trap_frame(f);
	panic("%s in kernel mode", what);
}

/*
 * A page not there: demand-zero memory touched for the first time gets
 * its page (vm_fault).  A page there, written: it may be shared copy on
 * write (fork), and get a copy of its own.  Returns 0 if the thread may
 * go on, else the reason it may not (-EFAULT, -EACCES, -ENOMEM).
 */
static int page_fault(const struct trap_frame *f)
{
	unsigned fsc = ISS_FSC(f->esr) & ~3u;   /* (without the level) */
	int access = ESR_EC(f->esr) == EC_IABT_EL0 ? VM_PROT_EXECUTE :
		     f->esr & ISS_WNR ? VM_PROT_WRITE : VM_PROT_READ;
	if (fsc == FSC_PERMISSION && access != VM_PROT_WRITE)
		return -EACCES;                 /* (there, but not for this) */
	if (fsc != FSC_TRANSLATION && fsc != FSC_PERMISSION)
		return -EFAULT;
	return vm_fault(curproc->p_vmspace, f->far, access);
}

/* A user thread faulted: a signal for it (or the end of its process). */
static void user_exception(struct trap_frame *f)
{
	struct thread *td = curthread;
	int sig, code, err;
	uintptr_t at = f->elr;           /* what the handler is told (si_addr) */

	switch (ESR_EC(f->esr)) {
	case EC_UNKNOWN:
	case EC_SYSREG:   sig = SIGILL;  code = ILL_ILLOPN; break;
	case EC_BRK:      sig = SIGTRAP; code = TRAP_BRKPT; break;
	case EC_FP_EXC:   sig = SIGFPE;  code = 0; break;
	case EC_PC_ALIGN:
	case EC_SP_ALIGN: sig = SIGBUS;  code = BUS_ADRALN; break;
	case EC_IABT_EL0:
	case EC_DABT_EL0:
		if (ISS_FSC(f->esr) == FSC_ALIGNMENT) {
			sig = SIGBUS;
			code = BUS_ADRALN;
			at = f->far;
			break;
		}
		if ((err = page_fault(f)) == 0)
			return;
		sig = err == -ENOMEM ? SIGBUS : SIGSEGV;
		code = err == -ENOMEM ? BUS_ADRERR : err == -EACCES ? SEGV_ACCERR : SEGV_MAPERR;
		at = f->far;
		break;
	default:          sig = SIGSEGV; code = SI_KERNEL; at = 0; break;
	}

	/* A caught signal runs the handler; otherwise the process dies. */
	if (!trapsignal(td, sig, code, at))
		printf("%s[%d] thread %#x: %s at %#lx (esr %#lx, address %#lx), killed\n",
		       td->td_proc->p_name, td->td_proc->p_pid, td->td_tid,
		       exception_name(f->esr), f->elr, f->esr, f->far);
}

static void syscall(struct trap_frame *f)
{
	f->orig_x0 = f->x[0];
	/*
	 * A killed thread makes no more calls.  Its process may have begun
	 * to exit on another CPU while this one waited for the lock, and
	 * proc_exit() has already let go of the handles, endpoints and
	 * timers that a call could add to.
	 */
	if (!curthread->td_killed)
		syscall_dispatch(f);
}

void arm64_trap(struct trap_frame *f, int kind)
{
	switch (kind) {
	case K_SYNC_EL1:
		kernel_exception(f, exception_name(f->esr));
		break;
	case K_ERROR:
		if (trap_from_user(f) && ESR_EC(f->esr) == EC_SERROR)
			break;                  /* (reported below, for the thread) */
		kernel_exception(f, "unexpected exception");
		break;
	}

	kernel_lock();
	if (kind == K_IRQ_EL0 || kind == K_IRQ_EL1)
		intr_dispatch(f);
	else if (ESR_EC(f->esr) == EC_SVC64)
		syscall(f);
	else
		user_exception(f);

	if (trap_from_user(f))
		userret();
	else if (sched_has_work())
		sched_switch();         /* the idle loop was interrupted */
	kernel_unlock();
}

void arch_backtrace(void)
{
	/* Walk the frame records (the kernel keeps its frame pointer). */
	uint64_t *fp = __builtin_frame_address(0);
	printf("  backtrace:");
	for (int depth = 0; depth < 16 && fp; depth++) {
		uint64_t ret = fp[1];
		if (ret < KERNEL_VBASE)
			break;
		printf(" %lx", ret);
		fp = (uint64_t *)fp[0];
		if ((uint64_t)fp < HHDM_BASE)
			break;
	}
	printf("\n");
}

void arch_halt(void)
{
	for (;;) {
		intr_disable();
		__asm__ volatile("wfi");
	}
}
