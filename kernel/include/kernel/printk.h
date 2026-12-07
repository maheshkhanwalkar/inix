/* Kernel logging and fatal error reporting. */
#ifndef KERNEL_PRINTK_H
#define KERNEL_PRINTK_H

#include <stdarg.h>
#include <kernel/types.h>

void printk(const char *fmt, ...) __printf(1, 2);
void vprintk(const char *fmt, va_list ap);
void panic(const char *fmt, ...) __printf(1, 2) __noreturn;

/* Copy up to 'size' bytes of the kernel log ring buffer, oldest first. */
size_t klog_read(char *buf, size_t size);

#define assert(cond)                                                       \
	do {                                                               \
		if (unlikely(!(cond)))                                     \
			panic("assertion '%s' failed at %s:%d", #cond,     \
			      __FILE__, __LINE__);                         \
	} while (0)

#ifdef CONFIG_DEBUG_KERNEL
#define debug_assert(cond) assert(cond)
#else
#define debug_assert(cond) ((void)0)
#endif

#endif
