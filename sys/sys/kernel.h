/* Global kernel timekeeping. */
#ifndef _SYS_KERNEL_H_
#define _SYS_KERNEL_H_

#include <sys/types.h>

#define hz CONFIG_HZ                 /* clock interrupts per second */

extern volatile uint64_t ticks;      /* clock interrupts since boot (CPU 0) */

/* Called from each CPU's periodic clock interrupt. */
void hardclock(void);

/* Monotonic time since boot in nanoseconds (machine dependent). */
uint64_t nanouptime(void);

#endif
