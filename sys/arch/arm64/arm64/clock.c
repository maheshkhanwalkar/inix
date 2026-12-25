/*
 * Timekeeping with the generic timer: its counter (the virtual one, the
 * same on every CPU) gives nanouptime(), each CPU's virtual timer the
 * clock interrupt.  The timer is set once at a time, for the CPU's next
 * tick (hardclock, hz a second) or for the first sleeper's wakeup if
 * that comes sooner, so that sleeps end when they should and not at
 * the next tick.
 *
 * The time of day is the loader's, from the firmware, in whole seconds.
 *
 * The hardware clock that the kernel keeps (resettodr) is QEMU virt's
 * PL031, which the firmware reads the time from at boot.  Nothing
 * describes it to us (ACPI on virt leaves it out), so it is looked for
 * where virt has it, and only on QEMU's machine, by its ACPI tables'
 * maker, and then by its PrimeCell identification.
 */
#include <sys/boot.h>
#include <sys/cpu.h>
#include <sys/kernel.h>
#include <sys/sched.h>
#include <sys/systm.h>
#include <dev/acpi/acpireg.h>
#include <dev/acpi/acpivar.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <lib/libkern/libkern.h>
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

#define PL031_BASE      0x09010000      /* on QEMU virt */
#define PL031_DR        (0x00 / 4)      /* data: the seconds */
#define PL031_LR        (0x08 / 4)      /* load: sets the seconds */
#define PL031_CR        (0x0c / 4)      /* control: bit 0 starts it */
static volatile uint32_t *pl031;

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

/* QEMU virt's PL031, if this is it (by the FADT's maker and its PrimeCell ids). */
static void pl031_find(void)
{
	static const uint8_t id[8] = { 0x31, 0x10, 0x04, 0x00, 0x0d, 0xf0, 0x05, 0xb1 };
	const struct acpi_table_header *fadt = acpi_find_table("FACP", 0);
	if (!fadt || memcmp(fadt->oem_id, "BOCHS ", 6) != 0)
		return;
	volatile uint32_t *r = vm_map_device(PL031_BASE, 0x1000, PMAP_NOCACHE);
	if (!r)
		return;
	/* (The third byte's top half is the revision: any.) */
	for (int i = 0; i < 8; i++)
		if ((r[0xfe0 / 4 + i] & (i == 2 ? 0x0f : 0xff)) != id[i])
			return;
	pl031 = r;
}

bool rtc_present(void)
{
	return pl031 != NULL;
}

int64_t rtc_gettime(void)
{
	return pl031 ? pl031[PL031_DR] : 0;
}

void rtc_settime(int64_t secs)
{
	if (!pl031)
		return;
	pl031[PL031_LR] = (uint32_t)secs;
	pl031[PL031_CR] = 1;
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
	pl031_find();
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
