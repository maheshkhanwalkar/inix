/*
 * musl's system calls on Inix.  musl makes Linux's calls (with Linux's
 * numbers, <bits/syscall.h>); each becomes a call of __syscall_dispatch
 * (lib/libc/syscall), which does what Linux would do with Inix's own
 * system calls and servers, and returns the result or a negative errno
 * as Linux does.  This replaces musl's arch/aarch64/syscall_arch.h.
 */
#define __SYSCALL_LL_E(x) (x)
#define __SYSCALL_LL_O(x) (x)

long __syscall_dispatch(long n, long a, long b, long c, long d, long e, long f);

static __inline long __syscall0(long n)
{
	return __syscall_dispatch(n, 0, 0, 0, 0, 0, 0);
}

static __inline long __syscall1(long n, long a)
{
	return __syscall_dispatch(n, a, 0, 0, 0, 0, 0);
}

static __inline long __syscall2(long n, long a, long b)
{
	return __syscall_dispatch(n, a, b, 0, 0, 0, 0);
}

static __inline long __syscall3(long n, long a, long b, long c)
{
	return __syscall_dispatch(n, a, b, c, 0, 0, 0);
}

static __inline long __syscall4(long n, long a, long b, long c, long d)
{
	return __syscall_dispatch(n, a, b, c, d, 0, 0);
}

static __inline long __syscall5(long n, long a, long b, long c, long d, long e)
{
	return __syscall_dispatch(n, a, b, c, d, e, 0);
}

static __inline long __syscall6(long n, long a, long b, long c, long d, long e, long f)
{
	return __syscall_dispatch(n, a, b, c, d, e, f);
}

#define IPC_64 0
