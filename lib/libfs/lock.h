/* File locks (lock.c), for fs.c. */
#ifndef _LIBFS_LOCK_H_
#define _LIBFS_LOCK_H_

#include <stdint.h>
#include <inix/ipc.h>

/* An owner that is an open file (whole-file locks), not a process. */
#define LOCK_FILE_OWNER (1ull << 63)

/*
 * A FILE_LOCK request on inode ino, for owner (the caller pid, or
 * LOCK_FILE_OWNER | the open file); the callers that hold or wait for a
 * lock are watched through watch_ep.  Returns the result, or SERVER_DEFER
 * for a request that waits (answered by lock.c later).
 */
long lock_request(uint64_t ino, uint64_t owner, int32_t pid, int watch_ep,
		  const struct ipc_msg *req, struct ipc_msg *reply);

/* The owner lets go of all it holds on the inode (closing a file). */
void lock_drop(uint64_t ino, uint64_t owner);

/* A watched caller is gone: forget what dead processes held or waited for. */
void lock_reap(void);

#endif
