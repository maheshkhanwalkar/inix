/*
 * clone (SYS_clone): a new thread that starts as a copy of the caller.
 * The flags are Linux's; only threads are made, so the flags must
 * share everything (CLONE_THREADS) and name no exit signal.
 *
 *   clone(flags, stack, ptid, ctid, tls)
 *
 * returns the new thread's tid to the caller and 0 to the thread, which
 * runs on stack (and with the caller's registers otherwise).  With
 * CLONE_SETTLS its thread pointer is tls; CLONE_PARENT_SETTID and
 * CLONE_CHILD_SETTID store its tid at ptid and ctid before it runs;
 * CLONE_CHILD_CLEARTID makes ctid its clear-tid word (set_tid_address).
 */
#ifndef _SYS_CLONE_H_
#define _SYS_CLONE_H_

#define CLONE_VM             0x00000100
#define CLONE_FS             0x00000200
#define CLONE_FILES          0x00000400
#define CLONE_SIGHAND        0x00000800
#define CLONE_THREAD         0x00010000
#define CLONE_SYSVSEM        0x00040000
#define CLONE_SETTLS         0x00080000
#define CLONE_PARENT_SETTID  0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_DETACHED       0x00400000     /* (ignored, as by Linux) */
#define CLONE_CHILD_SETTID   0x01000000

#define CLONE_THREADS (CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD)

#endif
