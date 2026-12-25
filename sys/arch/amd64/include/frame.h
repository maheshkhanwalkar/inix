/* Interrupt/exception/syscall register frame for x86_64. */
#ifndef _MACHINE_FRAME_H_
#define _MACHINE_FRAME_H_

#include <sys/types.h>
#include <machine/vmparam.h>

/*
 * Pushed on the kernel stack on every entry from interrupts, exceptions
 * and system calls (see vector.S).  The layout must match the
 * assembly exactly.
 */
struct trap_frame {
	uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
	uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
	uint64_t vector;
	uint64_t error;
	/* Pushed by the CPU. */
	uint64_t rip, cs, rflags, rsp, ss;
};

/* Exception vectors. */
#define VEC_DIVIDE        0
#define VEC_DEBUG         1
#define VEC_NMI           2
#define VEC_BREAKPOINT    3
#define VEC_INVALID_OP    6
#define VEC_NO_FPU        7
#define VEC_DOUBLE_FAULT  8
#define VEC_GP            13
#define VEC_PAGE_FAULT    14
#define VEC_MACHINE_CHECK 18

/* Hardware interrupts start right after the exceptions. */
#define VEC_IRQ_BASE      32
#define VEC_SPURIOUS      0xff

static inline bool trap_from_user(const struct trap_frame *f)
{
	return (f->cs & 3) != 0;
}

/* Marks frames created by the syscall instruction (see vector.S). */
#define VEC_SYSCALL 0x100
/*
 * A system call frame the kernel rewrote (for signals): it returns with
 * iretq, which restores every register, rather than sysret, which loses
 * rcx and r11.
 */
#define VEC_FULL_RETURN 0x101

/* System call arguments and result (see <sys/syscall.h>). */
static inline uint64_t frame_user_sp(const struct trap_frame *f)
{
	return f->rsp;
}

static inline uint64_t frame_arg(const struct trap_frame *f, int n)
{
	switch (n) {
	case 0: return f->rdi;
	case 1: return f->rsi;
	case 2: return f->rdx;
	case 3: return f->r10;
	case 4: return f->r8;
	default: return f->r9;
	}
}

#define frame_syscall_num(f)    ((f)->rax)
#define frame_set_retval(f, v)  ((f)->rax = (uint64_t)(v))
#define frame_retval(f)         ((f)->rax)

/*
 * Make the system call 'num' that returned through f again: back over
 * the syscall instruction (2 bytes), with its number (its arguments are
 * still in their registers).
 */
static inline void frame_restart(struct trap_frame *f, uint64_t num)
{
	f->rax = num;
	f->rip -= 2;
}

/*
 * May the thread return to user mode at f's instruction pointer?  Only
 * at a user address: iretq faults on a non-canonical one in the kernel,
 * and sysretq (on Intel) faults there on the user's stack, so the thread
 * would take the kernel down rather than itself.  A syscall in the last
 * bytes of user space leaves such an address to return to.
 */
static inline bool frame_user_pc_ok(const struct trap_frame *f)
{
	return f->rip < USER_TOP;
}

/*
 * IPC message registers (see <sys/ipc.h> for the user view).  The
 * machine independent IPC code only uses these accessors.
 */
#define FRAME_IPC_STATUS(f)    ((f)->rax)   /* out: 0 or -errno */
#define FRAME_IPC_TARGET(f)    ((f)->rdi)   /* in: endpoint handle or reply token */
#define FRAME_IPC_TOKEN(f)     ((f)->rdi)   /* out: reply token of the sender */
#define FRAME_IPC_TAG(f)       ((f)->rsi)
#define FRAME_IPC_MR0(f)       ((f)->rdx)
#define FRAME_IPC_MR1(f)       ((f)->r10)
#define FRAME_IPC_MR2(f)       ((f)->r8)
#define FRAME_IPC_MR3(f)       ((f)->r9)
#define FRAME_IPC_BADGE(f)     ((f)->rbx)   /* out: badge of the sender's handle */
#define FRAME_IPC_REPLY_TO(f)  ((f)->rbx)   /* in (reply_recv): reply token */
#define FRAME_IPC_SBUF(f)      ((f)->r12)   /* in: bulk data to send */
#define FRAME_IPC_SLEN(f)      ((f)->r13)
#define FRAME_IPC_RLEN_OUT(f)  ((f)->r13)   /* out: bulk bytes received */
#define FRAME_IPC_RBUF(f)      ((f)->r14)   /* in: buffer for bulk data received */
#define FRAME_IPC_RMAX(f)      ((f)->r15)

void trap_dispatch(struct trap_frame *f);
void dump_trap_frame(const struct trap_frame *f);

#endif
