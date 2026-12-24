/*
 * amd64 IPC system call stubs for user space (see <sys/ipc.h>).
 *
 * Registers in:  rax = call number, rdi = endpoint (or reply token),
 *   rbx = reply token (reply_recv), rsi = tag, rdx/r10/r8/r9 = w[0..3],
 *   r12/r13 = bulk data to send, r14/r15 = buffer for bulk data.
 * Registers out: rax = status, rdi = reply token, rbx = badge, rsi = tag,
 *   rdx/r10/r8/r9 = w[0..3], r13 = bulk bytes received.
 *
 * <inix/ipc.h> includes this after <inix/sys/ipc.h> and <inix/sys/syscall.h>.
 */
#ifndef _MACHINE_IPC_H_
#define _MACHINE_IPC_H_

#include <stdint.h>

/* Perform IPC system call 'num' with the message in m (see <inix/ipc.h>). */
static inline long __ipc(long num, uint64_t target, uint64_t reply_to,
			 struct ipc_msg *m)
{
	register uint64_t rax __asm__("rax") = num;
	register uint64_t rdi __asm__("rdi") = target;
	register uint64_t rbx __asm__("rbx") = reply_to;
	register uint64_t rsi __asm__("rsi") = m->tag;
	register uint64_t rdx __asm__("rdx") = m->w[0];
	register uint64_t r10 __asm__("r10") = m->w[1];
	register uint64_t r8 __asm__("r8") = m->w[2];
	register uint64_t r9 __asm__("r9") = m->w[3];
	register uint64_t r12 __asm__("r12") = (uint64_t)m->sbuf;
	register uint64_t r13 __asm__("r13") = m->slen;
	register uint64_t r14 __asm__("r14") = (uint64_t)m->rbuf;
	register uint64_t r15 __asm__("r15") = m->rmax;

	__asm__ volatile("syscall"
			 : "+r"(rax), "+r"(rdi), "+r"(rbx), "+r"(rsi), "+r"(rdx),
			   "+r"(r10), "+r"(r8), "+r"(r9), "+r"(r13)
			 : "r"(r12), "r"(r14), "r"(r15)
			 : "rcx", "r11", "memory");

	m->tag = rsi;
	m->w[0] = rdx;
	m->w[1] = r10;
	m->w[2] = r8;
	m->w[3] = r9;
	m->badge = rbx;
	m->token = rdi;
	m->rlen = r13;
	return rax;
}

#endif
