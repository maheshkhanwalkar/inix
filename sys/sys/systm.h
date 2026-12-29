/* Kernel logging and fatal error reporting. */
#ifndef _SYS_SYSTM_H_
#define _SYS_SYSTM_H_

#include <stdarg.h>
#include <sys/types.h>

/*
 * The kernel's lines go to its log (sys/klog.h), printf's at level
 * info, log's at the level it is given (syslog(3)'s levels, below): the
 * consoles show those at the console level or more urgent, notice at
 * first, so what is worth seeing there is logged as notice, a warning or
 * an error.  klog_kernel_level makes printf's more urgent too, as when
 * the kernel is about to stop and every line counts.
 */
#define LOG_KERN        0               /* (syslog(3)'s facility ...) */
#define LOG_EMERG       0               /* (... and levels) */
#define LOG_ALERT       1
#define LOG_CRIT        2
#define LOG_ERR         3
#define LOG_WARNING     4
#define LOG_NOTICE      5
#define LOG_INFO        6
#define LOG_DEBUG       7

void printf(const char *fmt, ...) __printflike(1, 2);
void vprintf(const char *fmt, va_list ap);
void log(int level, const char *fmt, ...) __printflike(2, 3);
void klog_kernel_level(int level);
int snprintf(char *buf, size_t size, const char *fmt, ...) __printflike(3, 4);
int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);
extern volatile int panicking;
void panic(const char *fmt, ...) __printflike(1, 2) __dead;

/*
 * The kernel lock.  Inix uses one lock for the whole kernel, as seL4 does
 * on multiprocessors: every path through the microkernel is short and
 * bounded, so contention stays low and the code stays simple.  The kernel
 * also runs with interrupts disabled and is never preempted.
 */
void kernel_lock(void);
void kernel_unlock(void);
bool kernel_locked(void);

#define KASSERT(cond)                                                       \
	do {                                                               \
		if (unlikely(!(cond)))                                     \
			panic("assertion '%s' failed at %s:%d", #cond,     \
			      __FILE__, __LINE__);                         \
	} while (0)

#ifdef CONFIG_DIAGNOSTIC
#define KDASSERT(cond) KASSERT(cond)
#else
#define KDASSERT(cond) ((void)0)
#endif

#endif
