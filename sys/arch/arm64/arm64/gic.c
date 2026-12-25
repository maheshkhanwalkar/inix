/*
 * The GIC, version 2 (ARM Generic Interrupt Controller Architecture
 * Specification, IHI 0048): a distributor, which routes interrupts to
 * CPUs, and an interface in each CPU, which takes them.  Message
 * signalled interrupts go through a v2m frame: a device's write of an
 * interrupt id to its doorbell raises that (shared) interrupt.
 *
 * Shared interrupts are all edge-triggered here, routed to the boot
 * CPU: the kernel forwards device interrupts to drivers as
 * notifications, which have no acknowledgement to wait for.
 */
#include <sys/cpu.h>
#include <sys/systm.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <machine/intr.h>

/* Distributor registers. */
#define GICD_CTLR       0x000
#define GICD_TYPER      0x004
#define GICD_ISENABLER  0x100
#define GICD_ICENABLER  0x180
#define GICD_ICPENDR    0x280
#define GICD_IPRIORITYR 0x400
#define GICD_ITARGETSR  0x800
#define GICD_ICFGR      0xc00
#define GICD_SGIR       0xf00

/* CPU interface registers. */
#define GICC_CTLR       0x000
#define GICC_PMR        0x004
#define GICC_BPR        0x008
#define GICC_IAR        0x00c
#define GICC_EOIR       0x010

/* The v2m frame. */
#define V2M_MSI_TYPER   0x008
#define V2M_MSI_SETSPI  0x040

#define PRIORITY        0xa0

paddr_t gicd_phys, gicc_phys, gicv2m_phys;
static volatile uint8_t *gicd, *gicc, *v2m;
static unsigned nirqs;

static uint32_t rd(volatile uint8_t *base, unsigned reg)
{
	return *(volatile uint32_t *)(base + reg);
}

static void wr(volatile uint8_t *base, unsigned reg, uint32_t v)
{
	*(volatile uint32_t *)(base + reg) = v;
}

void gic_init(void)
{
	if (!gicd_phys || !gicc_phys)
		panic("gic: no GICv2 in the MADT");
	gicd = vm_map_device(gicd_phys, 0x1000, PMAP_NOCACHE);
	gicc = vm_map_device(gicc_phys, 0x2000, PMAP_NOCACHE);
	if (gicv2m_phys)
		v2m = vm_map_device(gicv2m_phys, 0x1000, PMAP_NOCACHE);

	wr(gicd, GICD_CTLR, 0);
	nirqs = MIN(((rd(gicd, GICD_TYPER) & 0x1f) + 1) * 32, (unsigned)GIC_MAX_IRQS);
	for (unsigned i = 32; i < nirqs; i += 32) {
		wr(gicd, GICD_ICENABLER + i / 8, 0xffffffff);
		wr(gicd, GICD_ICPENDR + i / 8, 0xffffffff);
	}
	for (unsigned i = 32; i < nirqs; i++) {
		gicd[GICD_IPRIORITYR + i] = PRIORITY;
		gicd[GICD_ITARGETSR + i] = 1;   /* (set again when enabled) */
	}
	wr(gicd, GICD_CTLR, 1);
	printf("gic: GICv2, %u interrupts%s\n", nirqs, v2m ? ", MSI through v2m" : "");
}

/* This CPU's interface, and its private interrupts. */
void gic_init_cpu(void)
{
	struct cpu *c = this_cpu();

	wr(gicd, GICD_ICENABLER, 0xffff0000);           /* PPIs off, SGIs on */
	wr(gicd, GICD_ISENABLER, 0x0000ffff);
	for (unsigned i = 0; i < 32; i++)
		gicd[GICD_IPRIORITYR + i] = PRIORITY;
	/* The first byte of ITARGETSR is (banked) this CPU's own bit. */
	c->arch.gic_mask = gicd[GICD_ITARGETSR] & 0xff;
	wr(gicc, GICC_PMR, 0xf0);
	wr(gicc, GICC_BPR, 0);
	wr(gicc, GICC_CTLR, 1);
}

int gic_ack(void)
{
	return rd(gicc, GICC_IAR);
}

void gic_eoi(int iar)
{
	wr(gicc, GICC_EOIR, iar);
}

void gic_enable(int irq, bool edge)
{
	if (irq >= 32) {
		unsigned shift = (irq % 16) * 2 + 1;
		uint32_t cfg = rd(gicd, GICD_ICFGR + irq / 16 * 4);
		cfg = edge ? cfg | 1u << shift : cfg & ~(1u << shift);
		wr(gicd, GICD_ICFGR + irq / 16 * 4, cfg);
		gicd[GICD_ITARGETSR + irq] = cpus[0].arch.gic_mask;
	}
	wr(gicd, GICD_ISENABLER + irq / 32 * 4, 1u << (irq % 32));
}

void gic_disable(int irq)
{
	wr(gicd, GICD_ICENABLER + irq / 32 * 4, 1u << (irq % 32));
}

void gic_send_sgi(uint32_t target_mask, int sgi)
{
	__asm__ volatile("dsb ishst" ::: "memory");     /* (what it is about, first) */
	wr(gicd, GICD_SGIR, (target_mask & 0xff) << 16 | sgi);
}

/* The interrupts MSI may raise, and the doorbell to raise them with. */
bool gic_msi(int *first, int *count, uint64_t *doorbell)
{
	if (!v2m)
		return false;
	uint32_t t = rd(v2m, V2M_MSI_TYPER);
	*first = (t >> 16) & 0x3ff;
	*count = t & 0x3ff;
	*doorbell = gicv2m_phys + V2M_MSI_SETSPI;
	return *count > 0;
}
