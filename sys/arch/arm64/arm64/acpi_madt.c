/*
 * The processors and the interrupt controller, from ACPI's MADT: a GICC
 * entry for each CPU (its affinity, and its GIC interface), the GIC
 * distributor, and any v2m frame for MSI.
 */
#include <sys/cpu.h>
#include <sys/systm.h>
#include <dev/acpi/acpivar.h>
#include <machine/intr.h>

#define MPIDR_AFF 0xff00fffffful

static void add_cpu(const struct madt_gicc *g)
{
	if (!(g->flags & (MADT_LAPIC_ENABLED | MADT_LAPIC_ONLINE_CAPABLE)))
		return;
	if ((g->mpidr & MPIDR_AFF) == cpus[0].arch.mpidr)
		return;                 /* the boot CPU is always cpus[0] */
	if (cpu_count == MAX_CPUS) {
		printf("madt: ignoring CPU with affinity %#lx (MAX_CPUS = %d)\n",
		       g->mpidr, MAX_CPUS);
		return;
	}
	struct cpu *c = &cpus[cpu_count];
	c->id = cpu_count++;
	c->arch.mpidr = g->mpidr & MPIDR_AFF;
}

void madt_init(void)
{
	const struct acpi_madt *madt = (const void *)acpi_find_table("APIC", 0);
	if (!madt)
		panic("madt: no MADT, so no interrupt controller");

	const uint8_t *p = madt->entries;
	const uint8_t *end = (const uint8_t *)madt + madt->hdr.length;
	for (; p + 2 <= end && p[1] >= 2; p += p[1]) {
		const struct madt_entry *e = (const void *)p;
		switch (e->type) {
		case MADT_GICC: {
			const struct madt_gicc *g = (const void *)e;
			if (e->length < offsetof(struct madt_gicc, mpidr) + 8)
				break;
			gicc_phys = g->base;
			add_cpu(g);
			break;
		}
		case MADT_GICD: {
			const struct madt_gicd *d = (const void *)e;
			if (d->version != 0 && d->version != 2)
				panic("madt: GIC version %u; only version 2 is supported", d->version);
			gicd_phys = d->base;
			break;
		}
		case MADT_GIC_MSI_FRAME:
			if (!gicv2m_phys)
				gicv2m_phys = ((const struct madt_gic_msi_frame *)e)->base;
			break;
		}
	}
	printf("madt: %u CPU%s found\n", cpu_count, cpu_count == 1 ? "" : "s");
}
