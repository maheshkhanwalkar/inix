/*
 * ACPI static table discovery.
 *
 * Inix does not interpret AML; it only reads static tables such as the
 * MADT, and picks the sleep state values for powering off out of the
 * DSDT by pattern.  At boot every table listed in the XSDT (or RSDT) is mapped once
 * and remembered, so lookups are a simple scan.
 */
#include <sys/boot.h>
#include <sys/systm.h>
#include <dev/acpi/acpivar.h>
#include <vm/vm_kern.h>
#include <lib/libkern/libkern.h>

#define ACPI_MAX_TABLES 64

static const struct acpi_table_header *tables[ACPI_MAX_TABLES];
static int ntables;

static bool checksum_ok(const void *p, size_t len)
{
	uint8_t sum = 0;
	for (size_t i = 0; i < len; i++)
		sum += ((const uint8_t *)p)[i];
	return sum == 0;
}

/* Map a whole table: first the header to learn its length, then the rest. */
static const struct acpi_table_header *map_table(paddr_t pa)
{
	const struct acpi_table_header *h = vm_map_device(pa, sizeof(*h), 0);
	return vm_map_device(pa, h->length, 0);
}

bool acpi_init(void)
{
	if (!boot_info.acpi_rsdp) {
		log(LOG_WARNING, "acpi: no RSDP from firmware\n");
		return false;
	}
	const struct acpi_rsdp *rsdp = vm_map_device(boot_info.acpi_rsdp, sizeof(*rsdp), 0);
	if (memcmp(rsdp->signature, "RSD PTR ", 8) || !checksum_ok(rsdp, 20)) {
		log(LOG_WARNING, "acpi: bad RSDP\n");
		return false;
	}

	/* Prefer the XSDT (64-bit pointers) when the firmware provides one. */
	bool xsdt = rsdp->revision >= 2 && rsdp->xsdt_address;
	const struct acpi_table_header *sdt =
		map_table(xsdt ? rsdp->xsdt_address : rsdp->rsdt_address);
	size_t entry_size = xsdt ? 8 : 4;
	size_t n = (sdt->length - sizeof(*sdt)) / entry_size;
	const uint8_t *entries = (const uint8_t *)(sdt + 1);

	for (size_t i = 0; i < n && ntables < ACPI_MAX_TABLES; i++) {
		uint64_t pa = 0;
		memcpy(&pa, entries + i * entry_size, entry_size);
		const struct acpi_table_header *t = map_table(pa);
		if (!checksum_ok(t, t->length)) {
			log(LOG_WARNING, "acpi: skipping %.4s with bad checksum\n", t->signature);
			continue;
		}
		tables[ntables++] = t;
	}

	printf("acpi: %.6s, %d tables:", rsdp->oem_id, ntables);
	for (int i = 0; i < ntables; i++)
		printf(" %.4s", tables[i]->signature);
	printf("\n");
	return true;
}

const struct acpi_table_header *acpi_find_table(const char sig[4], int index)
{
	for (int i = 0; i < ntables; i++)
		if (!memcmp(tables[i]->signature, sig, 4) && index-- == 0)
			return tables[i];
	return NULL;
}

/*
 * Sleep states are named packages in the DSDT, nearly always written as
 *
 *   NameOp (08) "_S5_" PackageOp (12) PkgLength NumElements
 *       SLP_TYPa SLP_TYPb ...
 *
 * where each value is a BytePrefix (0A) and a byte, or ZeroOp/OneOp (00,
 * 01) standing for themselves.  Matching that is far simpler than an AML
 * interpreter and works on the firmware Inix runs on.
 */
bool acpi_sleep_type(const char name[4], uint8_t *typa, uint8_t *typb)
{
	const struct acpi_fadt *fadt = (const void *)acpi_find_table("FACP", 0);
	if (!fadt)
		return false;
	paddr_t pa = fadt->hdr.length >= offsetof(struct acpi_fadt, x_dsdt) + 8 && fadt->x_dsdt
		     ? fadt->x_dsdt : fadt->dsdt;
	if (!pa)
		return false;
	const struct acpi_table_header *dsdt = map_table(pa);
	const uint8_t *p = (const uint8_t *)dsdt, *end = p + dsdt->length;

	for (p += sizeof(*dsdt) + 1; p + 12 < end; p++) {
		if (memcmp(p, name, 4) != 0 || !(p[-1] == 0x08 || (p[-1] == '\\' && p[-2] == 0x08)))
			continue;
		const uint8_t *q = p + 4;
		if (*q++ != 0x12)
			continue;
		q += (*q >> 6) + 1;     /* PkgLength: 1 to 4 bytes */
		q++;                    /* NumElements */
		if (*q == 0x0a)
			q++;
		*typa = *q++;
		if (*q == 0x0a)
			q++;
		*typb = *q;
		return true;
	}
	return false;
}
