/*
 * IPC for user programs (see <inix/sys/ipc.h> for the model).
 *
 * Every operation takes a struct ipc_msg (defined in <inix/sys/ipc.h>):
 *
 *	struct ipc_msg m = { .tag = FILE_READ, .w = { off, len }, .rbuf = buf, .rmax = len };
 *	if (ipc_rpc(file, &m) >= 0) ... m.rlen bytes are in buf ...
 */
#ifndef _INIX_IPC_H_
#define _INIX_IPC_H_

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <inix/sys/ipc.h>
#include <inix/sys/syscall.h>
#include <machine/ipc.h>
#include <machine/syscall.h>

/* Send m and wait for the reply, which replaces it. */
static inline long ipc_call(int ep, struct ipc_msg *m)
{
	return __ipc(SYS_ipc_call, ep, 0, m);
}

/*
 * A request: send m, wait for the reply, which replaces it, and return
 * the reply's result (w[0], by the convention of <inix/proto.h>), or
 * the error of the call itself.
 */
static inline long ipc_rpc(int ep, struct ipc_msg *m)
{
	long r = ipc_call(ep, m);
	return r < 0 ? r : (long)m->w[0];
}

/*
 * ipc_rpc, with the reply's bulk data a string: at most len - 1 bytes of
 * it in buf, then a '\0' ("" if the call fails).  -EINVAL if buf has no
 * room even for that.  m's rbuf and rmax are set here.
 */
static inline long ipc_rpc_str(int ep, struct ipc_msg *m, char *buf, size_t len)
{
	if (len == 0)
		return -EINVAL;
	m->rbuf = buf;
	m->rmax = len - 1;
	long r = ipc_call(ep, m);
	buf[r < 0 ? 0 : m->rlen] = '\0';
	return r < 0 ? r : (long)m->w[0];
}

/* Wait for a message on an endpoint we own. */
static inline long ipc_recv(int ep, struct ipc_msg *m)
{
	return __ipc(SYS_ipc_recv, ep, 0, m);
}

/*
 * The same, giving up with -ETIMEDOUT at 'deadline' (sys_clock() time;
 * one already past: only take what is there).
 */
static inline long ipc_recv_until(int ep, uint64_t deadline, struct ipc_msg *m)
{
	return __ipc(SYS_ipc_recv, ep, deadline ? deadline : 1, m);
}

/* Answer the call identified by token. */
static inline long ipc_reply(uint64_t token, struct ipc_msg *m)
{
	return __ipc(SYS_ipc_reply, token, 0, m);
}

/* Answer (if token != 0), then wait for the next message: a server's loop. */
static inline long ipc_reply_recv(uint64_t token, int ep, struct ipc_msg *m)
{
	return __ipc(SYS_ipc_reply_recv, ep, token, m);
}

/*
 * Set bits in ep's notification word, waking a receiver.  Fails with
 * EPIPE if ep's server is gone: so no bits at all only asks whether it
 * is.
 */
static inline long ipc_notify(int ep, uint64_t bits)
{
	return __inix_syscall2(SYS_ipc_notify, ep, bits);
}

#endif
