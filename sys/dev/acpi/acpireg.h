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

/* Generic address structure: a register in some address space. */
struct acpi_gas {
	uint8_t space;              /* ACPI_GAS_* */
	uint8_t bit_width;
	uint8_t bit_offset;
	uint8_t access_size;
	uint64_t address;
} __packed;

#define ACPI_GAS_MEMORY 0
#define ACPI_GAS_IO     1

/* FADT ("FACP"): fixed hardware registers, up to the fields Inix uses. */
struct acpi_fadt {
	struct acpi_table_header hdr;
	uint32_t firmware_ctrl;
	uint32_t dsdt;
	uint8_t reserved0;
	uint8_t pm_profile;
	uint16_t sci_int;
	uint32_t smi_cmd;
	uint8_t acpi_enable;
	uint8_t acpi_disable;
	uint8_t s4bios_req;
	uint8_t pstate_cnt;
	uint32_t pm1a_evt_blk;
	uint32_t pm1b_evt_blk;
	uint32_t pm1a_cnt_blk;      /* I/O port of the PM1a control register */
	uint32_t pm1b_cnt_blk;
	uint32_t pm2_cnt_blk;
	uint32_t pm_tmr_blk;
	uint32_t gpe0_blk;
	uint32_t gpe1_blk;
	uint8_t pm1_evt_len;
	uint8_t pm1_cnt_len;
	uint8_t pm2_cnt_len;
	uint8_t pm_tmr_len;
	uint8_t gpe0_blk_len;
	uint8_t gpe1_blk_len;
	uint8_t gpe1_base;
	uint8_t cst_cnt;
	uint16_t p_lvl2_lat;
	uint16_t p_lvl3_lat;
	uint16_t flush_size;
	uint16_t flush_stride;
	uint8_t duty_offset;
	uint8_t duty_width;
	uint8_t day_alrm;
	uint8_t mon_alrm;
	uint8_t century;
	uint16_t iapc_boot_arch;
	uint8_t reserved1;
	uint32_t flags;             /* FADT_* */
	struct acpi_gas reset_reg;  /* (ACPI 2.0+) */
	uint8_t reset_value;
	uint16_t arm_boot_arch;
	uint8_t minor_version;
	uint64_t x_firmware_ctrl;
	uint64_t x_dsdt;            /* (ACPI 2.0+) preferred over dsdt */
} __packed;

#define FADT_RESET_REG_SUP  (1u << 10)
#define FADT_HW_REDUCED     (1u << 20)

/* PM1 control register bits. */
#define PM1_SLP_TYP_SHIFT   10
#define PM1_SLP_EN          (1u << 13)

#endif
