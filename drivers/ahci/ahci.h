/*
 * AHCI (Serial ATA Advanced Host Controller Interface 1.3) definitions.
 */
#ifndef _AHCI_H_
#define _AHCI_H_

#include <stdint.h>

/* Generic host control registers (offsets in the ABAR, BAR 5). */
#define HBA_CAP         0x00
#define  CAP_S64A       (1u << 31)      /* 64-bit DMA addresses */
#define HBA_GHC         0x04
#define  GHC_AE         (1u << 31)      /* AHCI enable */
#define  GHC_IE         (1u << 1)       /* interrupt enable */
#define HBA_IS          0x08            /* interrupt status, a bit per port */
#define HBA_PI          0x0c            /* ports implemented */
#define HBA_VS          0x10
#define HBA_CAP2        0x24

/* Port registers, at 0x100 + 0x80 * port. */
#define PORT_BASE(p)    (0x100 + 0x80 * (p))
#define PX_CLB          0x00            /* command list base (1 KiB aligned) */
#define PX_CLBU         0x04
#define PX_FB           0x08            /* received FIS base (256 byte aligned) */
#define PX_FBU          0x0c
#define PX_IS           0x10
#define  IS_TFES        (1u << 30)      /* task file error */
#define  IS_ERRORS      (0xfu << 27)    /* TFES, HBFS, HBDS, IFS */
#define PX_IE           0x14
#define  IE_DHRE        (1u << 0)       /* device to host register FIS */
#define  IE_PSE         (1u << 1)       /* PIO setup FIS (PIO commands end with it) */
#define  IE_DSE         (1u << 2)       /* DMA setup FIS */
#define  IE_SDBE        (1u << 3)       /* set device bits FIS */
#define PX_CMD          0x18
#define  CMD_ST         (1u << 0)       /* start processing the command list */
#define  CMD_FRE        (1u << 4)       /* FIS receive enable */
#define  CMD_FR         (1u << 14)      /* FIS receive running */
#define  CMD_CR         (1u << 15)      /* command list running */
#define PX_TFD          0x20
#define  TFD_ERR        (1u << 0)
#define  TFD_DRQ        (1u << 3)
#define  TFD_BSY        (1u << 7)
#define PX_SIG          0x24
#define  SIG_ATA        0x00000101      /* a disk (ATAPI is 0xeb140101) */
#define PX_SSTS         0x28
#define  SSTS_DET_OK    3               /* device present, link up */
#define PX_SERR         0x30
#define PX_CI           0x38            /* commands issued, a bit per slot */

/* A command list entry. */
struct ahci_cmd_header {
	uint16_t flags;                 /* CFL (FIS dwords) in 0-4, W(rite) = bit 6 */
	uint16_t prdtl;                 /* PRD table entries */
	volatile uint32_t prdbc;        /* bytes transferred */
	uint32_t ctba, ctbau;           /* command table (128 byte aligned) */
	uint32_t reserved[4];
};
#define CMDH_WRITE      (1u << 6)

/* A physical region descriptor: up to 4 MiB of contiguous memory. */
struct ahci_prd {
	uint32_t dba, dbau;
	uint32_t reserved;
	uint32_t dbc;                   /* byte count - 1; bit 31: interrupt */
};

struct ahci_cmd_table {
	uint8_t cfis[64];               /* the command FIS */
	uint8_t acmd[16];
	uint8_t reserved[48];
	struct ahci_prd prdt[1];        /* one is all we use */
};

/* A register host-to-device FIS: an ATA command. */
#define FIS_TYPE_H2D    0x27
struct fis_h2d {
	uint8_t type;
	uint8_t flags;                  /* bit 7: command (not control) */
	uint8_t command, feature_lo;
	uint8_t lba0, lba1, lba2, device;
	uint8_t lba3, lba4, lba5, feature_hi;
	uint8_t count_lo, count_hi, icc, control;
	uint8_t reserved[4];
};

/* ATA commands. */
#define ATA_IDENTIFY        0xec
#define ATA_READ_DMA_EXT    0x25
#define ATA_WRITE_DMA_EXT   0x35
#define ATA_FLUSH_CACHE_EXT 0xea

#endif
