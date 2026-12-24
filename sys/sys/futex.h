/*
 * Futexes (SYS_futex): sleeping until a word of user memory changes,
 * the operations and their numbers as in Linux.
 *
 *   futex(addr, FUTEX_WAIT, val, timeout)   sleep if *addr == val, until
 *       woken, timeout (a relative struct timespec *, or NULL) or a
 *       signal: 0, -EAGAIN (*addr != val), -ETIMEDOUT or -EINTR;
 *   futex(addr, FUTEX_WAKE, n)              wake up to n sleepers on
 *       addr: the number woken;
 *   futex(addr, FUTEX_REQUEUE, n, m, addr2) wake up to n, move up to m
 *       of the others to wait on addr2;
 *   futex(addr, FUTEX_CMP_REQUEUE, n, m, addr2, val)   the same, if
 *       *addr == val (else -EAGAIN).
 *
 * With FUTEX_PRIVATE_FLAG a futex is a word of the caller's address
 * space; without, a word of memory, which processes sharing it (a
 * memory object mapped by each) wait on and wake together.
 */
#ifndef _SYS_FUTEX_H_
#define _SYS_FUTEX_H_

#define FUTEX_WAIT          0
#define FUTEX_WAKE          1
#define FUTEX_REQUEUE       3
#define FUTEX_CMP_REQUEUE   4
#define FUTEX_PRIVATE_FLAG  128

#endif
