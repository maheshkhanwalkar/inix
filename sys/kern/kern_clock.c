/* The periodic clock interrupt. */
#include <sys/cpu.h>
#include <sys/kernel.h>
#include <sys/sched.h>
#include <sys/sysproto.h>

const int hz = CONFIG_HZ;
volatile uint64_t ticks;

void hardclock(void)
{
	if (this_cpu()->id == 0)
		ticks++;
	sched_clock();
}

/* ---------------------------------------------------- system calls */

long sys_clock(struct trap_frame *f)
{
	return nanouptime();
}
