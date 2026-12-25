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
	MADT_GICC = 0xb,            /* arm: a CPU, and its GIC interface */
	MADT_GICD = 0xc,            /* arm: the GIC distributor */
	MADT_GIC_MSI_FRAME = 0xd,   /* arm: a GICv2m frame, for MSI */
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

struct madt_gicc {
	struct madt_entry h;
	uint16_t reserved;
	uint32_t cpu_interface;
	uint32_t uid;
	uint32_t flags;             /* MADT_LAPIC_* */
	uint32_t parking_version;
	uint32_t perf_gsiv;
	uint64_t parked_address;
	uint64_t base;              /* the GICv2 CPU interface */
	uint64_t gicv, gich;
	uint32_t vgic_gsiv;
	uint64_t gicr_base;
	uint64_t mpidr;             /* the CPU's affinity (MPIDR_EL1) */
} __packed;

struct madt_gicd {
	struct madt_entry h;
	uint16_t reserved;
	uint32_t gic_id;
	uint64_t base;
	uint32_t vector_base;
	uint8_t version;            /* 0: (find out), 2, 3, ... */
	uint8_t reserved2[3];
} __packed;

struct madt_gic_msi_frame {
	struct madt_entry h;
	uint16_t reserved;
	uint32_t frame_id;
	uint64_t base;
	uint32_t flags;             /* bit 0: spi_count and spi_base, not the frame's own */
	uint16_t spi_count;
	uint16_t spi_base;
} __packed;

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
#define FADT_ARM_PSCI       (1u << 0)   /* arm_boot_arch: PSCI is there */
#define FADT_ARM_PSCI_HVC   (1u << 1)   /* ... called with hvc (else smc) */
#define FADT_HW_REDUCED     (1u << 20)

/* GTDT: the generic timer (arm). */
struct acpi_gtdt {
	struct acpi_table_header hdr;
	uint64_t cnt_control_base;
	uint32_t reserved;
	uint32_t secure_el1_gsiv, secure_el1_flags;
	uint32_t el1_gsiv, el1_flags;
	uint32_t virtual_gsiv, virtual_flags;
	uint32_t el2_gsiv, el2_flags;
} __packed;

/* SPCR: the firmware's serial console. */
struct acpi_spcr {
	struct acpi_table_header hdr;
	uint8_t interface;          /* SPCR_* */
	uint8_t reserved[3];
	struct acpi_gas base;
	uint8_t interrupt_type;
	uint8_t pc_irq;
	uint32_t gsiv;
	uint8_t baud_rate;
} __packed;

#define SPCR_16550  0
#define SPCR_PL011  3

/* MCFG: PCI configuration space, memory mapped (ECAM). */
struct acpi_mcfg {
	struct acpi_table_header hdr;
	uint64_t reserved;
	struct mcfg_entry {
		uint64_t base;      /* bus 0's configuration space */
		uint16_t segment;
		uint8_t start_bus, end_bus;
		uint32_t reserved;
	} __packed entries[];
} __packed;

/* PM1 control register bits. */
#define PM1_SLP_TYP_SHIFT   10
#define PM1_SLP_EN          (1u << 13)

/*
 * DMAR: Intel's DMA remapping units (VT-d specification, chapter 8).
 * Remapping structures follow the header, each starting with its type
 * and length.
 */
struct acpi_dmar {
	struct acpi_table_header hdr;
	uint8_t host_addr_width;    /* - 1 */
	uint8_t flags;              /* DMAR_* */
	uint8_t reserved[10];
} __packed;

#define DMAR_INTR_REMAP     0x1
#define DMAR_PLATFORM_OPT_IN 0x4    /* firmware protected DMA at boot */

struct dmar_entry {
	uint16_t type;              /* DMAR_DRHD, ... */
	uint16_t length;
} __packed;

#define DMAR_DRHD 0                 /* a remapping unit */
#define DMAR_RMRR 1                 /* memory devices go on using */

struct dmar_drhd {
	struct dmar_entry h;
	uint8_t flags;              /* bit 0: covers every device not in another's scope */
	uint8_t size;               /* (3.x) of its registers: 2^size pages */
	uint16_t segment;
	uint64_t base;              /* its registers */
	/* device scopes follow */
} __packed;

#define DRHD_INCLUDE_PCI_ALL 0x1

struct dmar_rmrr {
	struct dmar_entry h;
	uint16_t reserved;
	uint16_t segment;
	uint64_t base;
	uint64_t limit;             /* the last byte */
	/* device scopes follow */
} __packed;

/* A device scope: a device found by its path of (device, function) from a bus. */
struct dmar_scope {
	uint8_t type;               /* DMAR_SCOPE_* */
	uint8_t length;
	uint16_t reserved;
	uint8_t enum_id;
	uint8_t start_bus;
	/* (device, function) pairs follow */
} __packed;

#define DMAR_SCOPE_ENDPOINT 1       /* a PCI endpoint */
#define DMAR_SCOPE_BRIDGE   2       /* a bridge, and every device below it */

/*
 * IVRS: AMD's I/O virtualisation reporting structure (AMD IOMMU
 * specification, 5.2).  Blocks follow the header: IVHDs describing the
 * IOMMUs and the devices they cover, IVMDs memory devices go on using.
 */
struct acpi_ivrs {
	struct acpi_table_header hdr;
	uint32_t iv_info;
	uint64_t reserved;
} __packed;

struct ivrs_block {
	uint8_t type;               /* IVHD_TYPE_*, IVMD_TYPE_* */
	uint8_t flags;
	uint16_t length;
	uint16_t devid;
} __packed;

#define IVHD_TYPE_10 0x10           /* the first kind of IVHD */
#define IVHD_TYPE_11 0x11           /* with the extended features */
#define IVHD_TYPE_40 0x40           /* ... and ACPI devices */
#define IVMD_TYPE_ALL    0x20       /* memory every device uses */
#define IVMD_TYPE_SELECT 0x21       /* ... one device */
#define IVMD_TYPE_RANGE  0x22       /* ... devices devid to aux */

struct ivhd {
	struct ivrs_block h;        /* devid: the IOMMU's own */
	uint16_t cap_offset;
	uint64_t base;              /* its registers */
	uint16_t segment;
	uint16_t info;
	uint32_t attr;
	/* types 11h, 40h: */
	uint64_t efr;               /* its extended feature register */
	uint64_t reserved;
	/* device entries follow: at 24 bytes for type 10h, 40 otherwise */
} __packed;

#define IVHD_FLAG_HT_TUN    0x01
#define IVHD_FLAG_PASS_PW   0x02
#define IVHD_FLAG_RES_PASS_PW 0x04
#define IVHD_FLAG_ISOC      0x08

/* IVHD device entries: types below 64 are 4 bytes, below 128 are 8. */
#define IVHD_DEV_ALL        1
#define IVHD_DEV_SELECT     2
#define IVHD_DEV_RANGE      3       /* starts a range ... */
#define IVHD_DEV_RANGE_END  4       /* ... this ends it */
#define IVHD_DEV_ALIAS      0x42    /* a device, and the id its DMA comes with */
#define IVHD_DEV_ALIAS_RANGE 0x43   /* a range starts, all with that alias */
#define IVHD_DEV_EXT        0x46
#define IVHD_DEV_EXT_RANGE  0x47
#define IVHD_DEV_SPECIAL    0x48    /* an IOAPIC or HPET */
#define IVHD_DEV_ACPI       0xf0    /* an ACPI device: 22 bytes and its UID */

struct ivmd {
	struct ivrs_block h;        /* devid: the device, or the first of a range */
	uint16_t aux;               /* the last of the range */
	uint64_t reserved;
	uint64_t start;
	uint64_t length;
} __packed;

#define IVMD_FLAG_UNITY 0x1         /* map it, at the same address */
#define IVMD_FLAG_IR    0x2         /* readable */
#define IVMD_FLAG_IW    0x4         /* writable */
#define IVMD_FLAG_EXCL  0x8         /* an exclusion range (we map it as unity) */

#endif
