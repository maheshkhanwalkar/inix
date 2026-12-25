/* Exception and system call register frame for arm64. */
#ifndef _MACHINE_FRAME_H_
#define _MACHINE_FRAME_H_

#include <sys/types.h>
#include <machine/vmparam.h>

/*
 * Saved on the kernel stack on every exception (see locore.S); the
 * layout must match the assembly exactly.  From user mode it is at the
 * top of the thread's kernel stack (td_frame).
 */
struct trap_frame {
	uint64_t x[31];             /* x0 - x30 (x30: the link register) */
	uint64_t sp;                /* the stack pointer before the exception */
	uint64_t elr;               /* where to return to */
	uint64_t spsr;              /* the processor state to return with */
	uint64_t esr;               /* why (synchronous exceptions) */
	uint64_t far;               /* the address that faulted */
	uint64_t orig_x0;           /* x0 at a system call (x0 returns the result) */
	uint64_t pad;
};

#define TF_SIZE 304             /* (for the assembly) */

static inline bool trap_from_user(const struct trap_frame *f)
{
	return (f->spsr & 0xf) == 0;    /* EL0t */
}

/*
 * System calls: svc #0, the number in x8, arguments in x0 - x5, the
 * result in x0.  Every other register is kept.
 */
static inline uint64_t frame_user_sp(const struct trap_frame *f)
{
	return f->sp;
}

static inline uint64_t frame_arg(const struct trap_frame *f, int n)
{
	return f->x[n];
}

#define frame_syscall_num(f)    ((f)->x[8])
#define frame_set_retval(f, v)  ((f)->x[0] = (uint64_t)(v))
#define frame_retval(f)         ((f)->x[0])

/* Make the call 'num' that returned through f again: back over the svc. */
static inline void frame_restart(struct trap_frame *f, uint64_t num)
{
	f->x[8] = num;
	f->x[0] = f->orig_x0;
	f->elr -= 4;
}

/* May the thread return to user mode at f's pc? */
static inline bool frame_user_pc_ok(const struct trap_frame *f)
{
	return f->elr < USER_TOP;
}

/*
 * IPC message registers (see <machine/ipc.h> for the user view).  The
 * status is in x0, so the target (and the token) is in x1: a call made
 * again after a signal still finds it.
 */
#define FRAME_IPC_STATUS(f)    ((f)->x[0])    /* out: 0 or -errno */
#define FRAME_IPC_TARGET(f)    ((f)->x[1])    /* in: endpoint handle or reply token */
#define FRAME_IPC_TOKEN(f)     ((f)->x[1])    /* out: reply token of the sender */
#define FRAME_IPC_TAG(f)       ((f)->x[2])
#define FRAME_IPC_MR0(f)       ((f)->x[3])
#define FRAME_IPC_MR1(f)       ((f)->x[4])
#define FRAME_IPC_MR2(f)       ((f)->x[5])
#define FRAME_IPC_MR3(f)       ((f)->x[6])
#define FRAME_IPC_BADGE(f)     ((f)->x[7])    /* out: badge of the sender's handle */
#define FRAME_IPC_REPLY_TO(f)  ((f)->x[7])    /* in (reply_recv): reply token */
#define FRAME_IPC_SBUF(f)      ((f)->x[9])    /* in: bulk data to send */
#define FRAME_IPC_SLEN(f)      ((f)->x[10])
#define FRAME_IPC_RLEN_OUT(f)  ((f)->x[10])   /* out: bulk bytes received */
#define FRAME_IPC_RBUF(f)      ((f)->x[11])   /* in: buffer for bulk data received */
#define FRAME_IPC_RMAX(f)      ((f)->x[12])

void dump_trap_frame(const struct trap_frame *f);

#endif
