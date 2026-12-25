/*
 * User space system call stubs for arm64 (inline, so a system call costs
 * no more than the instruction itself).  The number goes in x8, the
 * arguments in x0 - x5; the result comes back in x0, and every other
 * register is kept.  (Not __syscallN, which the C library has for
 * Linux's calls.)
 */
#ifndef _MACHINE_SYSCALL_H_
#define _MACHINE_SYSCALL_H_

#define __INIX_SVC(...) \
	__asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), ##__VA_ARGS__ : "memory")

static inline long __inix_syscall0(long n)
{
	register long x8 __asm__("x8") = n, x0 __asm__("x0");
	__INIX_SVC();
	return x0;
}

static inline long __inix_syscall1(long n, long a)
{
	register long x8 __asm__("x8") = n, x0 __asm__("x0") = a;
	__INIX_SVC();
	return x0;
}

static inline long __inix_syscall2(long n, long a, long b)
{
	register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b;
	__INIX_SVC("r"(x1));
	return x0;
}

static inline long __inix_syscall3(long n, long a, long b, long c)
{
	register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c;
	__INIX_SVC("r"(x1), "r"(x2));
	return x0;
}

static inline long __inix_syscall4(long n, long a, long b, long c, long d)
{
	register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c, x3 __asm__("x3") = d;
	__INIX_SVC("r"(x1), "r"(x2), "r"(x3));
	return x0;
}

static inline long __inix_syscall6(long n, long a, long b, long c, long d, long e, long g)
{
	register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c, x3 __asm__("x3") = d, x4 __asm__("x4") = e;
	register long x5 __asm__("x5") = g;
	__INIX_SVC("r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5));
	return x0;
}

#endif
