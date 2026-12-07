/* Kernel logging and fatal error reporting. */
#ifndef _SYS_SYSTM_H_
#define _SYS_SYSTM_H_

#include <stdarg.h>
#include <sys/types.h>

void printf(const char *fmt, ...) __printflike(1, 2);
void vprintf(const char *fmt, va_list ap);
void panic(const char *fmt, ...) __printflike(1, 2) __dead;

/* Copy up to 'size' bytes of the kernel log ring buffer, oldest first. */
size_t klog_read(char *buf, size_t size);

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
