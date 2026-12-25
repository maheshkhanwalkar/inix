/*
 * Timekeeping with the generic timer: its counter (the virtual one, the
 * same on every CPU) gives nanouptime(), each CPU's virtual timer the
 * clock interrupt.  The timer is set once at a time, for the CPU's next
 * tick (hardclock, hz a second) or for the first sleeper's wakeup if
 * that comes sooner, so that sleeps end when they should and not at
 * the next tick.
 *
 * The time of day is the loader's, from the firmware, in whole seconds.
 */
#include <sys/boot.h>
#include <sys/cpu.h>
#include <sys/kernel.h>
#include <sys/sched.h>
#include <sys/systm.h>
#include <dev/acpi/acpivar.h>
#include <machine/armreg.h>
#include <machine/cpufunc.h>
#include <machine/intr.h>

#define TIMER_PPI 27                    /* the virtual timer's, if the GTDT is silent */

static uint64_t freq;                   /* counts a second */
static uint64_t count_boot;
static uint64_t ns_mult;                /* ns = counts * ns_mult >> 32 */
static uint64_t tick_ns;                /* between ticks */
static uint64_t next_tick[MAX_CPUS];    /* each CPU's, nanouptime */
static uint64_t armed[MAX_CPUS];        /* when its timer goes off */
static int64_t boot_ns;                 /* the time of day at nanouptime 0, ns since 1970 */
static int timer_irq = TIMER_PPI;

/* Set this CPU's timer to go off at deadline (or now, if that has gone). */
static void arm(uint64_t deadline)
{
	uint64_t now = nanouptime(), delta = deadline > now ? deadline - now : 0;
	if (delta > tick_ns)
		delta = tick_ns;
	armed[this_cpu()->id] = deadline;
	/* (rounded up: early, it would only be set again; no overflow, delta <= a tick) */
	uint64_t counts = (delta * freq + 999999999) / 1000000000;
	WRITE_SPECIALREG(cntv_cval_el0, cntvct() + counts);
	WRITE_SPECIALREG(cntv_ctl_el0, CNT_CTL_ENABLE);
	isb();
}

static void clock_intr(void *arg)
{
	(void)arg;
	unsigned id = this_cpu()->id;
	uint64_t now = nanouptime();
	if (now >= next_tick[id]) {
		hardclock();
		next_tick[id] += tick_ns;
		if (next_tick[id] <= now)       /* (ticks missed: on from now) */
			next_tick[id] = now + tick_ns;
	}
	uint64_t wake = clock_events(now);
	arm(wake < next_tick[id] ? wake : next_tick[id]);
}

void clock_wakeup_at(uint64_t deadline)
{
	if (deadline < armed[this_cpu()->id])
		arm(deadline);
}

int64_t boottime_ns(void)
{
	return boot_ns;
}

void clock_init(void)
{
	const struct acpi_gtdt *gtdt = (const void *)acpi_find_table("GTDT", 0);
	if (gtdt && gtdt->hdr.length >= sizeof(*gtdt) && gtdt->virtual_gsiv)
		timer_irq = gtdt->virtual_gsiv;

	freq = READ_SPECIALREG(cntfrq_el0);
	if (!freq)
		panic("clock: the generic timer's frequency is not set");
	count_boot = cntvct();
	tick_ns = 1000000000ull / hz;
	ns_mult = (1000000000ull << 32) / freq;
	boot_ns = boot_info.boot_time * 1000000000;
	printf("clock: generic timer, %lu.%03lu MHz, interrupt %d\n", freq / 1000000,
	       (freq / 1000) % 1000, timer_irq);
	intr_set_handler(timer_irq, clock_intr, NULL);
}

/* Start the clock interrupt on the calling CPU. */
void clock_init_cpu(void)
{
	unsigned id = this_cpu()->id;
	gic_enable(timer_irq, false);
	next_tick[id] = nanouptime() + tick_ns;
	arm(next_tick[id]);
}

uint64_t nanouptime(void)
{
	return (uint64_t)(((unsigned __int128)(cntvct() - count_boot) * ns_mult) >> 32);
}
