/*
 * Local APIC: per-CPU interrupt controller and timer.
 *
 * Uses x2APIC mode (MSR access) when the CPU supports it and falls back
 * to the memory mapped xAPIC otherwise.  Register numbers below are the
 * xAPIC MMIO offsets; x2APIC MSRs are 0x800 + offset / 16.
 */
#include <sys/systm.h>
#include <vm/pmap.h>
#include <vm/vm.h>
#include <vm/vm_kern.h>
#include <machine/cpufunc.h>
#include <machine/frame.h>
#include <machine/intr.h>

#define LAPIC_ID        0x020
#define LAPIC_TPR       0x080
#define LAPIC_EOI       0x0b0
#define LAPIC_SVR       0x0f0
#define LAPIC_ESR       0x280
#define LAPIC_ICR_LO    0x300
#define LAPIC_ICR_HI    0x310
#define LAPIC_LVT_TIMER 0x320
#define LAPIC_LVT_LINT0 0x350
#define LAPIC_LVT_LINT1 0x360
#define LAPIC_LVT_ERROR 0x370
#define LAPIC_TIMER_INIT 0x380
#define LAPIC_TIMER_DIV 0x3e0

#define APIC_BASE_X2APIC (1ul << 10)
#define APIC_BASE_ENABLE (1ul << 11)
#define SVR_ENABLE       0x100
#define LVT_MASKED       (1u << 16)
#define ICR_PENDING      (1u << 12)
#define ICR_LEVEL_ASSERT (1u << 14)
#define ICR_INIT         0x500
#define ICR_STARTUP      0x600

paddr_t lapic_phys = 0xfee00000;
static volatile uint32_t *lapic_mmio;
static bool use_x2apic;

static uint32_t lapic_read(uint32_t reg)
{
	if (use_x2apic)
		return rdmsr(0x800 + (reg >> 4));
	return lapic_mmio[reg / 4];
}

static void lapic_write(uint32_t reg, uint32_t v)
{
	if (use_x2apic)
		wrmsr(0x800 + (reg >> 4), v);
	else
		lapic_mmio[reg / 4] = v;
}

uint32_t lapic_id(void)
{
	uint32_t id = lapic_read(LAPIC_ID);
	return use_x2apic ? id : id >> 24;
}

void lapic_eoi(void)
{
	lapic_write(LAPIC_EOI, 0);
}

static void send_icr(uint32_t apic_id, uint32_t icr)
{
	if (use_x2apic) {
		wrmsr(0x830, (uint64_t)apic_id << 32 | icr);
		return;
	}
	lapic_write(LAPIC_ICR_HI, apic_id << 24);
	lapic_write(LAPIC_ICR_LO, icr);
	while (lapic_read(LAPIC_ICR_LO) & ICR_PENDING)
		cpu_relax();
}

void lapic_send_ipi(uint32_t apic_id, uint8_t vector)
{
	send_icr(apic_id, vector | ICR_LEVEL_ASSERT);
}

void lapic_send_init(uint32_t apic_id)
{
	send_icr(apic_id, ICR_INIT | ICR_LEVEL_ASSERT);
}

void lapic_send_startup(uint32_t apic_id, uint8_t page)
{
	send_icr(apic_id, ICR_STARTUP | page);
}

/* Enable the local APIC of the calling CPU. */
void lapic_init(void)
{
	uint64_t base = rdmsr(MSR_APIC_BASE) | APIC_BASE_ENABLE;

	/* Firmware may have enabled x2APIC already; once on, it must stay on. */
	use_x2apic = cpu_features.x2apic || (base & APIC_BASE_X2APIC);
	if (use_x2apic)
		base |= APIC_BASE_X2APIC;
	else if (!lapic_mmio)
		lapic_mmio = vm_map_device(lapic_phys, PAGE_SIZE, PMAP_NOCACHE);
	wrmsr(MSR_APIC_BASE, base);

	lapic_write(LAPIC_TPR, 0);
	lapic_write(LAPIC_LVT_LINT0, LVT_MASKED);
	lapic_write(LAPIC_LVT_LINT1, LVT_MASKED);
	lapic_write(LAPIC_LVT_ERROR, LVT_MASKED);
	lapic_write(LAPIC_LVT_TIMER, LVT_MASKED);
	lapic_write(LAPIC_SVR, SVR_ENABLE | VEC_SPURIOUS);
	lapic_write(LAPIC_ESR, 0);
	lapic_eoi();
}

/* Measure the timer: count down from the maximum for 'ns' nanoseconds. */
void lapic_timer_oneshot_max(void)
{
	lapic_write(LAPIC_TIMER_DIV, 0x3);              /* divide by 16 */
	lapic_write(LAPIC_LVT_TIMER, LVT_MASKED);
	lapic_write(LAPIC_TIMER_INIT, 0xffffffff);
}

uint32_t lapic_timer_current(void)
{
	return lapic_read(0x390);
}

/* An interrupt (VEC_TIMER) after count ticks of the timer (divided by 16), once. */
void lapic_timer_oneshot(uint32_t count)
{
	lapic_write(LAPIC_TIMER_DIV, 0x3);
	lapic_write(LAPIC_LVT_TIMER, VEC_TIMER);
	lapic_write(LAPIC_TIMER_INIT, count);
}
