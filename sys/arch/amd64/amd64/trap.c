/*
 * Interrupt descriptor table and trap dispatch.
 *
 * All 256 vectors go through isr_common (vector.S) into trap_dispatch(),
 * which routes exceptions, device interrupts and IPIs.
 */
#include <sys/machdep.h>
#include <sys/cpu.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/signalvar.h>
#include <sys/sched.h>
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <machine/segments.h>
#include <machine/frame.h>
#include <machine/intr.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>

struct idt_entry {
	uint16_t offset_lo;
	uint16_t selector;
	uint8_t ist;
	uint8_t type;           /* present, DPL, gate type */
	uint16_t offset_mid;
	uint32_t offset_hi;
	uint32_t reserved;
} __packed;

struct idt_ptr {
	uint16_t limit;
	uint64_t base;
} __packed;

#define GATE_INTERRUPT 0x8e     /* present, DPL 0, 64-bit interrupt gate */

extern char isr_stubs[];
static struct idt_entry idt[256] __aligned(16);

static void set_gate(int vec, int ist)
{
	uint64_t addr = (uint64_t)isr_stubs + vec * 16;
	idt[vec] = (struct idt_entry){
		.offset_lo = addr & 0xffff,
		.selector = GDT_KERNEL_CODE,
		.ist = ist,
		.type = GATE_INTERRUPT,
		.offset_mid = (addr >> 16) & 0xffff,
		.offset_hi = addr >> 32,
	};
}

void idt_init(void)
{
	for (int i = 0; i < 256; i++)
		set_gate(i, 0);
	set_gate(VEC_DOUBLE_FAULT, IST_DOUBLE_FAULT);
	set_gate(VEC_NMI, IST_NMI);
	set_gate(VEC_MACHINE_CHECK, IST_MACHINE_CHECK);
}

void idt_load(void)
{
	struct idt_ptr p = { sizeof(idt) - 1, (uint64_t)idt };
	__asm__ volatile("lidt %0" : : "m"(p));
}

static const char *const exception_names[32] = {
	"divide error", "debug", "NMI", "breakpoint", "overflow",
	"bound range exceeded", "invalid opcode", "device not available",
	"double fault", "coprocessor segment overrun", "invalid TSS",
	"segment not present", "stack fault", "general protection fault",
	"page fault", "reserved", "x87 floating point error",
	"alignment check", "machine check", "SIMD floating point error",
	"virtualization exception", "control protection exception",
};

void dump_trap_frame(const struct trap_frame *f)
{
	printf("  rip %016lx  cs %04lx  rflags %08lx  rsp %016lx  ss %04lx\n",
	       f->rip, f->cs, f->rflags, f->rsp, f->ss);
	printf("  rax %016lx  rbx %016lx  rcx %016lx  rdx %016lx\n",
	       f->rax, f->rbx, f->rcx, f->rdx);
	printf("  rsi %016lx  rdi %016lx  rbp %016lx  r8  %016lx\n",
	       f->rsi, f->rdi, f->rbp, f->r8);
	printf("  r9  %016lx  r10 %016lx  r11 %016lx  r12 %016lx\n",
	       f->r9, f->r10, f->r11, f->r12);
	printf("  r13 %016lx  r14 %016lx  r15 %016lx  cr2 %016lx\n",
	       f->r13, f->r14, f->r15, read_cr2());
}

static const char *exception_name(uint64_t vec)
{
	const char *name = vec < 32 ? exception_names[vec] : NULL;
	return name ? name : "unknown exception";
}

/* An exception in the kernel is always a bug: on the consoles, all of it. */
static void kernel_exception(struct trap_frame *f)
{
	klog_kernel_level(LOG_ERR);
	printf("\n*** CPU %u: %s (vector %lu, error %#lx)\n",
	       this_cpu()->id, exception_name(f->vector), f->vector, f->error);
	dump_trap_frame(f);
	panic("%s in kernel mode", exception_name(f->vector));
}

/* Page fault error code bits. */
#define PF_P     0x01           /* the page was present (else: not there) */
#define PF_W     0x02           /* a write */
#define PF_I     0x10           /* an instruction fetch */

/*
 * A page not there: demand-zero memory touched for the first time gets
 * its page (vm_fault).  A page there, written: it may be shared copy on
 * write (fork), and get a copy of its own.  Returns 0 if the thread may
 * go on, else the reason it may not (-EFAULT, -EACCES, -ENOMEM).
 */
static int page_fault(const struct trap_frame *f, uint64_t addr)
{
	if ((f->error & PF_P) && !(f->error & PF_W))
		return -EACCES;         /* (there, but not for this) */
	int access = f->error & PF_W ? VM_PROT_WRITE :
		     f->error & PF_I ? VM_PROT_EXECUTE : VM_PROT_READ;
	return vm_fault(curproc->p_vmspace, addr, access);
}

/* A user thread faulted: report it and terminate the thread. */
static void user_exception(struct trap_frame *f)
{
	struct thread *td = curthread;
	uint64_t addr = read_cr2();
	int sig, code, err;
	uintptr_t at = f->rip;           /* what the handler is told (si_addr) */

	switch (f->vector) {
	case VEC_DIVIDE:     sig = SIGFPE;  code = FPE_INTDIV; break;
	case VEC_INVALID_OP: sig = SIGILL;  code = ILL_ILLOPN; break;
	case VEC_BREAKPOINT: sig = SIGTRAP; code = TRAP_BRKPT; break;
	case VEC_PAGE_FAULT:
		if ((err = page_fault(f, addr)) == 0)
			return;
		sig = err == -ENOMEM ? SIGBUS : SIGSEGV;
		code = err == -ENOMEM ? BUS_ADRERR : err == -EACCES ? SEGV_ACCERR : SEGV_MAPERR;
		at = addr;
		break;
	default:             sig = SIGSEGV; code = SI_KERNEL;  at = 0; break;
	}

	/* A caught signal runs the handler; otherwise the process dies. */
	if (!trapsignal(td, sig, code, at))
		printf("%s[%d] thread %#x: %s at %#lx (error %#lx, address %#lx), killed\n",
		       td->td_proc->p_name, td->td_proc->p_pid, td->td_tid,
		       exception_name(f->vector), f->rip, f->error, addr);
}

/*
 * Common entry for exceptions and interrupts (from vector.S).  The kernel
 * lock is taken here and released on the way out; with interrupts
 * disabled throughout, only user mode and the idle loop can be interrupted.
 */
void trap_dispatch(struct trap_frame *f)
{
	bool user = trap_from_user(f);

	if (!user && f->vector < VEC_IRQ_BASE)
		kernel_exception(f);
	if (intr_dispatch_nolock(f))
		return;

	kernel_lock();
	if (f->vector < VEC_IRQ_BASE) {
		/* A stale I/O port bitmap is no fault of the thread's. */
		if (f->vector != VEC_GP || !iomap_fault(curproc))
			user_exception(f);
	} else {
		intr_dispatch(f);
	}

	if (user)
		userret();
	else if (sched_has_work())
		sched_switch();     /* the idle loop was interrupted */
	kernel_unlock();
}

void arch_backtrace(void)
{
	/* Walk the frame pointer chain (the kernel uses -fno-omit-frame-pointer). */
	uint64_t *fp = __builtin_frame_address(0);
	printf("  backtrace:");
	for (int depth = 0; depth < 16 && fp; depth++) {
		uint64_t ret = fp[1];
		if (ret < 0xffffffff80000000ul)
			break;
		printf(" %lx", ret);
		fp = (uint64_t *)fp[0];
		if ((uint64_t)fp < 0xffff800000000000ul)
			break;
	}
	printf("\n");
}

void arch_halt(void)
{
	for (;;) {
		cli();
		hlt();
	}
}

void syscall_dispatch(struct trap_frame *f);

/* C part of the system call entry (vector.S). */
void syscall_entry_c(struct trap_frame *f)
{
	kernel_lock();
	/*
	 * A killed thread makes no more calls.  Its process may have begun
	 * to exit on another CPU while this one waited for the lock, and
	 * proc_exit() has already let go of the handles, endpoints and
	 * timers that a call could add to.
	 */
	if (!curthread->td_killed)
		syscall_dispatch(f);
	userret();
	kernel_unlock();
}
