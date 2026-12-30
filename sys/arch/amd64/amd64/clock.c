/*
 * Timekeeping: the TSC provides nanouptime(), each CPU's local APIC
 * timer the clock interrupt.  The timer is set once at a time, for the
 * CPU's next tick (hardclock, hz a second) or for the first sleeper's
 * wakeup if that comes sooner, so that sleeps end when they should and
 * not at the next tick.
 *
 * The TSC's rate is the CPU's own word for it where it gives one
 * (CPUID leaf 0x15: the crystal's rate times a ratio; Intel's since
 * Skylake), as Linux's native_calibrate_tsc has it; else it is measured
 * against the legacy PIT (channel 2, the PC speaker channel, which can
 * be polled without interrupts), for 20 ms.  The APIC timer is measured
 * against the TSC, over the same 20 ms.
 *
 * Neither is exact.  Under a hypervisor, whose PIT is slow to read, the
 * PIT's leaves the TSC's rate off by as much as 0.1%, and on some
 * laptops (a Kaby Lake's) the PIT itself is 1% fast; the CPU may not
 * say its crystal's rate, which is then guessed from its base
 * frequency (CPUID leaf 0x16), as Linux does, to 0.5%.  1% is 15
 * minutes a day, and more than slewing can make up.  So, as Linux
 * does, the clock interrupt measures the TSC's rate again at REFINE_NS,
 * since boot, against the ACPI power management timer, whose rate is
 * exact; from then on nanouptime() goes at the new rate, and the APIC
 * timer's is corrected as much.
 *
 * The time of day is the loader's, from the firmware, which is whole
 * seconds: up to one behind, and more by the time the TSC is counted
 * from.  So for the first seconds the clock interrupt also watches the
 * CMOS clock's seconds, and when they change, which is a second's very
 * start, takes the time of day then as exact (to a tick).
 *
 * The CMOS clock (an MC146818's registers) is the hardware clock that
 * the kernel keeps (resettodr), in UTC.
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
#include <lib/libkern/libkern.h>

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
static uint8_t rtc_century;         /* its century's register (the FADT's), 0: none */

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

static void cmos_write(uint8_t reg, uint8_t v)
{
	outb(0x70, reg);
	outb(0x71, v);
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
	if (hz < tsc_hz - tsc_hz / 100 || hz > tsc_hz + tsc_hz / 100) {
		log(LOG_WARNING, "clock: the power management timer says the TSC runs at "
		    "%lu.%03lu MHz: not believed\n", hz / 1000000, (hz / 1000) % 1000);
		return;
	}

	uint64_t now = rdtsc();
	ns_base += (uint64_t)(((unsigned __int128)(now - tsc_base) * ns_mult) >> 32);
	tsc_base = now;
	ns_mult = (1000000000ull << 32) / hz;
	lapic_ticks_per_hz = (uint32_t)((uint64_t)lapic_ticks_per_hz * hz / tsc_hz);
	/* (Logged, not printed: the console is the servers' by now.) */
	log(LOG_INFO, "clock: TSC %lu.%03lu MHz, by the power management timer\n",
	    hz / 1000000, (hz / 1000) % 1000);
	tsc_hz = hz;
}

/*
 * The TSC's rate as the CPU says it (CPUID leaf 0x15), its crystal's
 * from its base frequency (leaf 0x16) if it does not say that: 0 if it
 * says neither.
 */
static uint64_t tsc_cpuid_hz(void)
{
	uint32_t r[4];
	cpuid(0, 0, r);
	uint32_t max = r[0];
	if (max < 0x15)
		return 0;
	cpuid(0x15, 0, r);
	uint64_t den = r[0], num = r[1], crystal = r[2];
	if (!den || !num)
		return 0;
	if (!crystal && max >= 0x16) {
		cpuid(0x16, 0, r);
		crystal = (uint64_t)(r[0] & 0xffff) * 1000000 * den / num;
	}
	return crystal * num / den;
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

bool rtc_present(void)
{
	return true;
}

static uint8_t bcd(int v)
{
	return (uint8_t)((v / 10) << 4 | v % 10);
}

/* The CMOS clock's registers: sec, min, hour, day, month, year, century. */
static void cmos_read_all(uint8_t r[7])
{
	static const uint8_t reg[6] = { 0x00, 0x02, 0x04, 0x07, 0x08, 0x09 };
	for (int i = 0; i < 6; i++)
		r[i] = cmos(reg[i]);
	r[6] = rtc_century ? cmos(rtc_century) : 0;
}

/*
 * Read the CMOS clock: outside its updates (UIP, bit 7 of register A),
 * and the same twice running, so that no update came in between.
 */
int64_t rtc_gettime(void)
{
	uint8_t r[7], again[7];
	int tries = 0;
	do {
		for (int spins = 0; (cmos(0x0a) & 0x80) && spins < 100000; spins++)
			continue;
		cmos_read_all(r);
		cmos_read_all(again);
	} while (memcmp(r, again, sizeof(r)) != 0 && ++tries < 10);

	uint8_t b = cmos(0x0b);
	bool pm = !(b & 0x02) && (r[2] & 0x80);
	r[2] &= 0x7f;
	if (!(b & 0x04))
		for (int i = 0; i < 7; i++)
			r[i] = (r[i] >> 4) * 10 + (r[i] & 0x0f);
	struct clock_ymdhms dt = {
		.dt_year = (rtc_century && r[6] ? r[6] * 100 : 2000) + r[5],
		.dt_mon = r[4], .dt_day = r[3],
		.dt_hour = !(b & 0x02) ? r[2] % 12 + (pm ? 12 : 0) : r[2],
		.dt_min = r[1], .dt_sec = r[0],
	};
	if (dt.dt_mon < 1 || dt.dt_mon > 12 || dt.dt_day < 1 || dt.dt_day > 31 ||
	    dt.dt_hour > 23 || dt.dt_min > 59 || dt.dt_sec > 59)
		return 0;
	return clock_ymdhms_to_secs(&dt);
}

/*
 * Set the CMOS clock: in binary or BCD, 24 or 12 hours, as its register
 * B says, with updates held (SET) meanwhile.
 */
void rtc_settime(int64_t secs)
{
	struct clock_ymdhms dt;
	clock_secs_to_ymdhms(secs, &dt);

	uint8_t b = cmos(0x0b), pm = 0;
	bool binary = b & 0x04;
	int hour = dt.dt_hour;
	if (!(b & 0x02)) {                  /* 12 hours: 12, 1..11, and bit 7 for p.m. */
		pm = hour >= 12 ? 0x80 : 0;
		hour = hour % 12 ? hour % 12 : 12;
	}
#define V(x) (binary ? (uint8_t)(x) : bcd(x))
	cmos_write(0x0b, b | 0x80);
	cmos_write(0x00, V(dt.dt_sec));
	cmos_write(0x02, V(dt.dt_min));
	cmos_write(0x04, V(hour) | pm);
	cmos_write(0x06, V(dt.dt_wday + 1));
	cmos_write(0x07, V(dt.dt_day));
	cmos_write(0x08, V(dt.dt_mon));
	cmos_write(0x09, V(dt.dt_year % 100));
	if (rtc_century)
		cmos_write(rtc_century, V(dt.dt_year / 100));
	cmos_write(0x0b, b & ~0x80);
#undef V
	rtc_watch = false;                  /* (its seconds now say nothing of boot) */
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

	uint64_t said = tsc_cpuid_hz();
	tsc_hz = said ? said : (t1 - t0) * 1000 / CALIBRATE_MS;
	lapic_ticks_per_hz = (uint32_t)((uint64_t)elapsed * tsc_hz / (t1 - t0) / hz);
	tick_ns = 1000000000ull / hz;
	ns_mult = (1000000000ull << 32) / tsc_hz;
	tsc_boot = tsc_base = t0;
	printf("clock: TSC %lu.%03lu MHz (%s%s), APIC timer %u ticks per %u Hz tick\n",
	       tsc_hz / 1000000, (tsc_hz / 1000) % 1000,
	       cpu_features.invariant_tsc ? "invariant, " : "", said ? "the CPU's" : "by the PIT",
	       lapic_ticks_per_hz, hz);
	if (!cpu_features.invariant_tsc)
		log(LOG_WARNING, "clock: TSC may drift with CPU power states\n");

	boot_ns = boot_info.boot_time * 1000000000;
	if (fadt && fadt->hdr.length > offsetof(struct acpi_fadt, century))
		rtc_century = fadt->century;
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
