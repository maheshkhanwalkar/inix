/*
 * Timekeeping: the TSC provides nanouptime(), each CPU's local APIC
 * timer the clock interrupt.  The timer is set once at a time, for the
 * CPU's next tick (hardclock, hz a second) or for the first sleeper's
 * wakeup if that comes sooner, so that sleeps end when they should and
 * not at the next tick.
 *
 * Both are calibrated at boot against the legacy PIT (channel 2, the PC
 * speaker channel, which can be polled without interrupts), for 20 ms.
 * Under a hypervisor, whose PIT is slow to read, that leaves the TSC's
 * rate off by as much as 0.1%: 100 s a day, and more than slewing can
 * make up.  So, as Linux does, the clock interrupt measures it again at
 * REFINE_NS, since boot, against the ACPI power management timer, whose
 * rate is exact; from then on nanouptime() goes at the new rate.
 *
 * The time of day is the loader's, from the firmware, which is whole
 * seconds: up to one behind, and more by the time the TSC is counted
 * from.  So for the first seconds the clock interrupt also watches the
 * CMOS clock's seconds, and when they change, which is a second's very
 * start, takes the time of day then as exact (to a tick).
 */
#include <sys/boot.h>
#include <sys/cpu.h>
#include <sys/kernel.h>
#include <sys/sched.h>
#include <sys/systm.h>
#include <dev/acpi/acpireg.h>
#include <dev/acpi/acpivar.h>
#include <machine/cpufunc.h>
#include <machine/intr.h>

#define PIT_HZ        1193182
#define CALIBRATE_MS  20


static uint64_t tsc_hz;
static uint64_t tsc_boot;
static uint64_t tsc_base;           /* nanouptime() = ns_base + ns since tsc_base
				       (changed under the kernel lock, as it is read) */
static uint64_t ns_base;
static uint64_t ns_mult;            /* ns = tsc * ns_mult >> 32 */
static uint32_t lapic_ticks_per_hz;
static uint64_t tick_ns;            /* between ticks */
static uint64_t next_tick[MAX_CPUS];    /* each CPU's, nanouptime */
static uint64_t armed[MAX_CPUS];        /* when its timer goes off */

static int64_t boot_ns;             /* the time of day at nanouptime 0, ns since 1970 */
static bool rtc_watch;              /* waiting for the CMOS clock's next second */
static int rtc_first;               /* ... from this one */

#define RTC_WATCH_NS    3000000000ull   /* (no change in this long: no CMOS clock) */

#define PMTMR_HZ        3579545         /* the ACPI power management timer's */
#define FADT_TMR_VAL_EXT (1u << 8)      /* ... which has 32 bits, else 24 */
#define REFINE_NS       2000000000ull   /* (less than 24 bits' wrap, 4.7 s) */
static uint16_t pmtmr_port;         /* 0: none, or refined */
static uint32_t pmtmr_mask;
static uint32_t pmtmr_boot;         /* its count at tsc_boot */

static uint8_t cmos(uint8_t reg)
{
	outb(0x70, reg);
	return inb(0x71);
}

/* The CMOS clock's seconds, or -1 while it updates them. */
static int rtc_second(void)
{
	if (cmos(0x0a) & 0x80)
		return -1;
	uint8_t s = cmos(0x00);
	if (!(cmos(0x0b) & 0x04))           /* BCD */
		s = (s >> 4) * 10 + (s & 0x0f);
	return s;
}

/* From the clock interrupt on the first CPU, until the second changes. */
static void rtc_poll(void)
{
	int s = rtc_second();
	if (s < 0)
		return;
	if (rtc_first < 0) {
		rtc_first = s;
	} else if (s != rtc_first) {
		/* The loader's time and this one share their minute, near enough. */
		int64_t secs = boot_info.boot_time + (s - boot_info.boot_time % 60 + 60) % 60;
		boot_ns = secs * 1000000000 - (int64_t)nanouptime();
		rtc_watch = false;
	} else if (nanouptime() > RTC_WATCH_NS) {
		rtc_watch = false;
	}
}

/*
 * The TSC's rate again, against the power management timer since boot.
 * The TSC is read on both sides of the port, which may be slow to read.
 */
static void tsc_refine(void)
{
	uint64_t t0 = rdtsc();
	uint32_t pm = inl(pmtmr_port);
	uint64_t t1 = rdtsc();
	uint64_t counts = (pm - pmtmr_boot) & pmtmr_mask;
	pmtmr_port = 0;
	if (!counts)
		return;
	uint64_t hz = (t0 / 2 + t1 / 2 - tsc_boot) * PMTMR_HZ / counts;
	if (hz < tsc_hz - tsc_hz / 100 || hz > tsc_hz + tsc_hz / 100)
		return;                         /* (not believable) */

	uint64_t now = rdtsc();
	ns_base += (uint64_t)(((unsigned __int128)(now - tsc_base) * ns_mult) >> 32);
	tsc_base = now;
	ns_mult = (1000000000ull << 32) / hz;
	tsc_hz = hz;            /* (not printed: the console is the servers' by now) */
}

/* Set this CPU's timer to go off at deadline (or now, if that has gone). */
static void arm(uint64_t deadline)
{
	uint64_t now = nanouptime(), delta = deadline > now ? deadline - now : 0;
	if (delta > tick_ns)
		delta = tick_ns;
	/* (rounded up: early, it would only be set again) */
	uint64_t count = (delta * lapic_ticks_per_hz + tick_ns - 1) / tick_ns;
	armed[this_cpu()->id] = deadline;
	lapic_timer_oneshot(count ? (uint32_t)count : 1);
}

static void clock_intr(void *arg)
{
	(void)arg;
	unsigned id = this_cpu()->id;
	uint64_t now = nanouptime();
	if (now >= next_tick[id]) {
		if (rtc_watch && id == 0)
			rtc_poll();
		if (pmtmr_port && id == 0 && now >= REFINE_NS)
			tsc_refine();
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

/* Busy-wait CALIBRATE_MS using PIT channel 2.  Returns false without a PIT. */
static bool pit_wait(void)
{
	uint16_t count = PIT_HZ * CALIBRATE_MS / 1000;
	uint8_t gate = inb(0x61);

	outb(0x61, (gate & ~0x02) | 0x01);  /* speaker off, gate on */
	outb(0x43, 0xb0);                   /* channel 2, lo/hi byte, mode 0 */
	outb(0x42, count & 0xff);
	outb(0x42, count >> 8);
	/* Mode 0: OUT2 (bit 5 of port 0x61) goes high when the count expires. */
	for (uint64_t spins = 0; !(inb(0x61) & 0x20); spins++)
		if (spins > 100000000)
			return false;
	return true;
}

void clock_init(void)
{
	const struct acpi_fadt *fadt = (const void *)acpi_find_table("FACP", 0);
	if (fadt && fadt->hdr.length > offsetof(struct acpi_fadt, flags) && fadt->pm_tmr_blk &&
	    fadt->pm_tmr_blk <= 0xffff) {
		pmtmr_port = fadt->pm_tmr_blk;
		pmtmr_mask = fadt->flags & FADT_TMR_VAL_EXT ? 0xffffffff : 0xffffff;
	}

	lapic_timer_oneshot_max();
	uint64_t t0 = rdtsc();
	if (pmtmr_port)
		pmtmr_boot = inl(pmtmr_port);
	bool ok = pit_wait();
	uint64_t t1 = rdtsc();
	uint32_t elapsed = 0xffffffff - lapic_timer_current();

	if (!ok)
		panic("clock: no PIT to calibrate the timers against");

	tsc_hz = (t1 - t0) * 1000 / CALIBRATE_MS;
	lapic_ticks_per_hz = (uint64_t)elapsed * 1000 / CALIBRATE_MS / hz;
	tick_ns = 1000000000ull / hz;
	ns_mult = (1000000000ull << 32) / tsc_hz;
	tsc_boot = tsc_base = t0;
	printf("clock: TSC %lu.%03lu MHz%s, APIC timer %u ticks per %u Hz tick\n",
	       tsc_hz / 1000000, (tsc_hz / 1000) % 1000,
	       cpu_features.invariant_tsc ? " (invariant)" : "",
	       lapic_ticks_per_hz, hz);
	if (!cpu_features.invariant_tsc)
		printf("clock: warning: TSC may drift with CPU power states\n");

	boot_ns = boot_info.boot_time * 1000000000;
	rtc_first = -1;
	rtc_watch = boot_info.boot_time != 0;
	intr_set_handler(VEC_TIMER, clock_intr, NULL);
}

/* Start the clock interrupt on the calling CPU. */
void clock_init_cpu(void)
{
	unsigned id = this_cpu()->id;
	next_tick[id] = nanouptime() + tick_ns;
	arm(next_tick[id]);
}

uint64_t nanouptime(void)
{
	return ns_base + (uint64_t)(((unsigned __int128)(rdtsc() - tsc_base) * ns_mult) >> 32);
}
