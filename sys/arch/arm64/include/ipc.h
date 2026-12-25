/*
 * arm64 IPC system call stubs for user space (see <sys/ipc.h>).
 *
 * Registers in:  x8 = call number, x1 = endpoint (or reply token),
 *   x7 = reply token (reply_recv), x2 = tag, x3 - x6 = w[0..3],
 *   x9/x10 = bulk data to send, x11/x12 = buffer for bulk data.
 * Registers out: x0 = status, x1 = reply token, x7 = badge, x2 = tag,
 *   x3 - x6 = w[0..3], x10 = bulk bytes received.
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
	register uint64_t x8 __asm__("x8") = num;
	register uint64_t x0 __asm__("x0");
	register uint64_t x1 __asm__("x1") = target;
	register uint64_t x7 __asm__("x7") = reply_to;
	register uint64_t x2 __asm__("x2") = m->tag;
	register uint64_t x3 __asm__("x3") = m->w[0];
	register uint64_t x4 __asm__("x4") = m->w[1];
	register uint64_t x5 __asm__("x5") = m->w[2];
	register uint64_t x6 __asm__("x6") = m->w[3];
	register uint64_t x9 __asm__("x9") = (uint64_t)m->sbuf;
	register uint64_t x10 __asm__("x10") = m->slen;
	register uint64_t x11 __asm__("x11") = (uint64_t)m->rbuf;
	register uint64_t x12 __asm__("x12") = m->rmax;

	__asm__ volatile("svc #0"
			 : "=r"(x0), "+r"(x1), "+r"(x7), "+r"(x2), "+r"(x3),
			   "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x10)
			 : "r"(x8), "r"(x9), "r"(x11), "r"(x12)
			 : "memory");

	m->tag = x2;
	m->w[0] = x3;
	m->w[1] = x4;
	m->w[2] = x5;
	m->w[3] = x6;
	m->badge = x7;
	m->token = x1;
	m->rlen = x10;
	return x0;
}

#endif
