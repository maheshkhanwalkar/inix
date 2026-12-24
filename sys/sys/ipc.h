/*
 * Inter-process communication (the kernel/user ABI).
 *
 * Servers own endpoints; clients hold handles to them.  A message is a
 * tag and four words, all passed in registers, optionally followed by a
 * block of bulk data that the kernel copies directly from the sender's
 * memory to the receiver's, and optionally carrying a handle.
 *
 *   call(ep, msg)         send msg and wait for the reply
 *   recv(ep, deadline)    wait for a message (owner of ep only), until
 *                         deadline (the clock's ns; 0: no limit)
 *   reply(token, msg)     answer a call; token identifies the caller
 *   reply_recv(token, ep) reply, then wait for the next message
 *   notify(ep, bits)      set bits in ep's notification word, no waiting
 *
 * A received message carries the badge of the handle it was sent
 * through and a reply token.  Calls hand the processor straight to the
 * receiver and replies straight back, so a round trip costs two system
 * calls and two thread switches, and no buffering.
 *
 * Notifications (and device interrupts, which are delivered as
 * notifications) are received as a message with the label
 * IPC_LABEL_NOTIFY and the accumulated bits in w[0].
 *
 * Watched badges: the owner of an endpoint may mint a badge that the
 * kernel counts (handle_dup with HANDLE_WATCH).  Every handle with it,
 * wherever it goes (copies, spawn, transfers), adds one, and every
 * close, at exit too, takes one away.  When none is left the owner is
 * notified (IPC_NOTIFY_RELEASED) and badge_released tells which: so a
 * server learns that what a badge stands for is no longer anyone's.
 * A weak handle (HANDLE_WEAK) is not counted: who holds one reaches the
 * thing while it lasts, but does not keep it (the VFS, for files shown
 * at a path).
 */
#ifndef _SYS_IPC_H_
#define _SYS_IPC_H_

#include <stdint.h>

/* Tag: the label (meaning defined by each protocol) and flags. */
#define IPC_LABEL(tag)      ((uint32_t)(tag))
#define IPC_TAG_HANDLE      (1ull << 32)    /* w[3] is a handle to transfer */
#define IPC_TAG_TRUNCATED   (1ull << 33)    /* bulk data did not fit (receiver) */

#define IPC_LABEL_NOTIFY    0xffffffffu
#define IPC_NOTIFY_RELEASED (1ull << 63)    /* a watched badge has no handles left */

#define HANDLE_WATCH        1               /* handle_dup: count the badge minted */
#define HANDLE_WEAK         2               /* handle_dup: a copy not counted */

#define IPC_MAX_BULK        (64 * 1024)

#ifndef _KERNEL
#include <stddef.h>

/*
 * A message as user programs see it.  It describes both directions of
 * an operation: what to send (tag, w[], sbuf/slen) and where received
 * bulk data may go (rbuf/rmax).  On return it holds what was received:
 * tag, w[], the sender's badge, the reply token and the bulk byte count.
 */
struct ipc_msg {
	uint64_t tag;
	uint64_t w[4];
	const void *sbuf;           /* bulk data to send */
	size_t slen;
	void *rbuf;                 /* room for bulk data received */
	size_t rmax;
	uint64_t badge;             /* out: badge of the sender's handle */
	uint64_t token;             /* out: reply token (0 for notifications) */
	size_t rlen;                /* out: bulk bytes received */
};
#endif

#endif
