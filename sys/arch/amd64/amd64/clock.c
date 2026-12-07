/*
 * Timekeeping: the TSC provides nanouptime(), each CPU's local APIC
 * timer provides the periodic clock interrupt (hardclock).
 *
 * Both are calibrated once against the legacy PIT (channel 2, the PC
 * speaker channel, which can be polled without interrupts).
 */
#include <sys/kernel.h>
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <machine/intr.h>

#define PIT_HZ        1193182
#define CALIBRATE_MS  20

void intr_set_handler(int vec, void (*fn)(void *), void *arg);

static uint64_t tsc_hz;
static uint64_t tsc_boot;
static uint64_t ns_mult;            /* ns = tsc * ns_mult >> 32 */
static uint32_t lapic_ticks_per_hz;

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
	lapic_timer_oneshot_max();
	uint64_t t0 = rdtsc();
	bool ok = pit_wait();
	uint64_t t1 = rdtsc();
	uint32_t elapsed = 0xffffffff - lapic_timer_current();

	if (!ok)
		panic("clock: no PIT to calibrate the timers against");

	tsc_hz = (t1 - t0) * 1000 / CALIBRATE_MS;
	lapic_ticks_per_hz = (uint64_t)elapsed * 1000 / CALIBRATE_MS / hz;
	ns_mult = (1000000000ull << 32) / tsc_hz;
	tsc_boot = t0;
	printf("clock: TSC %lu.%03lu MHz%s, APIC timer %u ticks per %u Hz tick\n",
	       tsc_hz / 1000000, (tsc_hz / 1000) % 1000,
	       cpu_features.invariant_tsc ? " (invariant)" : "",
	       lapic_ticks_per_hz, hz);
	if (!cpu_features.invariant_tsc)
		printf("clock: warning: TSC may drift with CPU power states\n");

	intr_set_handler(VEC_TIMER, (void (*)(void *))hardclock, NULL);
}

/* Start the periodic clock interrupt on the calling CPU. */
void clock_init_cpu(void)
{
	lapic_timer_start(lapic_ticks_per_hz);
}

uint64_t nanouptime(void)
{
	return (uint64_t)(((unsigned __int128)(rdtsc() - tsc_boot) * ns_mult) >> 32);
}
