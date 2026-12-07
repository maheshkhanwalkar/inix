/* ACPI table layouts (ACPI specification 6.x, only what Inix uses). */
#ifndef _DEV_ACPI_ACPIREG_H_
#define _DEV_ACPI_ACPIREG_H_

#include <sys/types.h>

struct acpi_rsdp {
	char signature[8];          /* "RSD PTR " */
	uint8_t checksum;
	char oem_id[6];
	uint8_t revision;           /* 0 = ACPI 1.0 (RSDT only), 2+ = XSDT */
	uint32_t rsdt_address;
	uint32_t length;
	uint64_t xsdt_address;
	uint8_t extended_checksum;
	uint8_t reserved[3];
} __packed;

struct acpi_table_header {
	char signature[4];
	uint32_t length;
	uint8_t revision;
	uint8_t checksum;
	char oem_id[6];
	char oem_table_id[8];
	uint32_t oem_revision;
	uint32_t creator_id;
	uint32_t creator_revision;
} __packed;

/* MADT ("APIC"): interrupt controllers and processors. */
struct acpi_madt {
	struct acpi_table_header hdr;
	uint32_t lapic_address;
	uint32_t flags;             /* bit 0: legacy 8259 PICs present */
	uint8_t entries[];
} __packed;

enum {
	MADT_LAPIC = 0,
	MADT_IOAPIC = 1,
	MADT_ISO = 2,               /* interrupt source override */
	MADT_LAPIC_ADDR = 5,
	MADT_X2APIC = 9,
};

struct madt_entry {
	uint8_t type;
	uint8_t length;
} __packed;

struct madt_lapic {
	struct madt_entry h;
	uint8_t processor_id;
	uint8_t apic_id;
	uint32_t flags;             /* bit 0 enabled, bit 1 online capable */
} __packed;

struct madt_ioapic {
	struct madt_entry h;
	uint8_t id;
	uint8_t reserved;
	uint32_t address;
	uint32_t gsi_base;
} __packed;

struct madt_iso {
	struct madt_entry h;
	uint8_t bus;
	uint8_t source;             /* ISA IRQ */
	uint32_t gsi;
	uint16_t flags;             /* polarity bits 0-1, trigger bits 2-3 */
} __packed;

struct madt_lapic_addr {
	struct madt_entry h;
	uint16_t reserved;
	uint64_t address;
} __packed;

struct madt_x2apic {
	struct madt_entry h;
	uint16_t reserved;
	uint32_t x2apic_id;
	uint32_t flags;
	uint32_t processor_uid;
} __packed;

#define MADT_LAPIC_ENABLED        0x1
#define MADT_LAPIC_ONLINE_CAPABLE 0x2

#endif
