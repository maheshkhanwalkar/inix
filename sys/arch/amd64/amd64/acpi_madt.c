/*
 * Read the processor and interrupt controller layout from the ACPI MADT.
 */
#include <sys/cpu.h>
#include <sys/systm.h>
#include <dev/acpi/acpivar.h>
#include <machine/intr.h>

static void add_cpu(uint32_t apic_id, uint32_t flags, uint32_t bsp_id)
{
	if (!(flags & (MADT_LAPIC_ENABLED | MADT_LAPIC_ONLINE_CAPABLE)))
		return;
	if (apic_id == bsp_id)
		return;                 /* the boot CPU is always cpus[0] */
	if (cpu_count == MAX_CPUS) {
		printf("madt: ignoring CPU with APIC id %u (MAX_CPUS = %d)\n",
		       apic_id, MAX_CPUS);
		return;
	}
	struct cpu *c = &cpus[cpu_count];
	c->id = cpu_count++;
	c->arch.apic_id = apic_id;
}

void madt_init(void)
{
	const struct acpi_madt *madt = (const void *)acpi_find_table("APIC", 0);
	uint32_t bsp = lapic_id();

	cpus[0].arch.apic_id = bsp;
	if (!madt) {
		log(LOG_WARNING, "madt: no MADT, running on the boot CPU only\n");
		return;
	}

	const uint8_t *p = madt->entries;
	const uint8_t *end = (const uint8_t *)madt + madt->hdr.length;
	for (; p + 2 <= end && p[1] >= 2; p += p[1]) {
		const struct madt_entry *e = (const void *)p;
		switch (e->type) {
		case MADT_LAPIC: {
			const struct madt_lapic *l = (const void *)e;
			add_cpu(l->apic_id, l->flags, bsp);
			break;
		}
		case MADT_X2APIC: {
			const struct madt_x2apic *x = (const void *)e;
			add_cpu(x->x2apic_id, x->flags, bsp);
			break;
		}
		case MADT_IOAPIC: {
			const struct madt_ioapic *io = (const void *)e;
			ioapic_add(io->id, io->address, io->gsi_base);
			break;
		}
		case MADT_ISO: {
			const struct madt_iso *iso = (const void *)e;
			ioapic_add_override(iso->source, iso->gsi, iso->flags);
			break;
		}
		case MADT_LAPIC_ADDR: {
			const struct madt_lapic_addr *a = (const void *)e;
			lapic_phys = a->address;
			break;
		}
		}
	}
	printf("madt: %u CPU%s found\n", cpu_count, cpu_count == 1 ? "" : "s");
}
