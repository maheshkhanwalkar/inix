/*
 * I/O APIC: routes external (non-MSI) interrupts to local APICs.
 *
 * ISA IRQs are identity mapped onto global system interrupts (GSIs)
 * unless the MADT carries an interrupt source override for them.
 */
#include <sys/errno.h>
#include <sys/systm.h>
#include <vm/pmap.h>
#include <vm/vm.h>
#include <vm/vm_kern.h>
#include <machine/intr.h>

#define IOAPIC_MAX   8
#define IOREGSEL     0
#define IOWIN        4          /* in 32-bit words: offset 0x10 */
#define IOAPICVER    0x01
#define IOREDTBL(n)  (0x10 + 2 * (n))

#define RED_MASKED     (1u << 16)
#define RED_LEVEL      (1u << 15)
#define RED_ACTIVE_LOW (1u << 13)

struct ioapic {
	volatile uint32_t *regs;
	uint32_t gsi_base;
	uint32_t npins;
};

static struct ioapic ioapics[IOAPIC_MAX];
static int nioapics;

/* ISA IRQ -> GSI and polarity/trigger flags (MPS INTI format). */
static struct {
	uint32_t gsi;
	uint16_t flags;
} isa_map[16];

static uint32_t ioapic_read(struct ioapic *io, uint32_t reg)
{
	io->regs[IOREGSEL] = reg;
	return io->regs[IOWIN];
}

static void ioapic_write(struct ioapic *io, uint32_t reg, uint32_t v)
{
	io->regs[IOREGSEL] = reg;
	io->regs[IOWIN] = v;
}

void ioapic_add(uint8_t id, paddr_t addr, uint32_t gsi_base)
{
	if (nioapics == IOAPIC_MAX)
		return;
	struct ioapic *io = &ioapics[nioapics++];
	io->regs = vm_map_device(addr, PAGE_SIZE, PMAP_NOCACHE);
	io->gsi_base = gsi_base;
	io->npins = ((ioapic_read(io, IOAPICVER) >> 16) & 0xff) + 1;
	for (uint32_t i = 0; i < io->npins; i++)
		ioapic_write(io, IOREDTBL(i), RED_MASKED);
	printf("ioapic%d: id %u, GSIs %u-%u\n", nioapics - 1, id, gsi_base,
	       gsi_base + io->npins - 1);

	if (nioapics == 1)
		for (int irq = 0; irq < 16; irq++)
			isa_map[irq].gsi = irq;
}

void ioapic_add_override(uint8_t isa_irq, uint32_t gsi, uint16_t flags)
{
	if (isa_irq < 16) {
		isa_map[isa_irq].gsi = gsi;
		isa_map[isa_irq].flags = flags;
	}
}

static struct ioapic *find(uint32_t gsi, uint32_t *pin)
{
	for (int i = 0; i < nioapics; i++) {
		struct ioapic *io = &ioapics[i];
		if (gsi >= io->gsi_base && gsi < io->gsi_base + io->npins) {
			*pin = gsi - io->gsi_base;
			return io;
		}
	}
	return NULL;
}

int ioapic_route_isa(int irq, uint8_t vector, uint32_t dest_apic)
{
	uint32_t pin;
	struct ioapic *io = irq < 16 ? find(isa_map[irq].gsi, &pin) : NULL;
	if (!io)
		return -ENODEV;

	/* ISA defaults are edge triggered, active high; overrides may differ. */
	uint32_t lo = vector;
	uint16_t f = isa_map[irq].flags;
	if ((f & 0x3) == 0x3)
		lo |= RED_ACTIVE_LOW;
	if (((f >> 2) & 0x3) == 0x3)
		lo |= RED_LEVEL;
	ioapic_write(io, IOREDTBL(pin) + 1, dest_apic << 24);
	ioapic_write(io, IOREDTBL(pin), lo);
	return 0;
}

void ioapic_mask_isa(int irq)
{
	uint32_t pin;
	struct ioapic *io = irq < 16 ? find(isa_map[irq].gsi, &pin) : NULL;
	if (io)
		ioapic_write(io, IOREDTBL(pin), RED_MASKED);
}
