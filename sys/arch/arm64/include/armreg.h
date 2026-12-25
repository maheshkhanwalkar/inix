/* AArch64 system registers: their bits, and access to them. */
#ifndef _MACHINE_ARMREG_H_
#define _MACHINE_ARMREG_H_

/* Constants for both C and the assembler. */
#ifdef _LOCORE
#define UL(x) x
#else
#define UL(x) x##ul
#endif

#ifndef _LOCORE
#include <sys/types.h>

#define READ_SPECIALREG(r) ({                                   \
	uint64_t __v;                                           \
	__asm__ volatile("mrs %0, " #r : "=r"(__v));            \
	__v;                                                    \
})
#define WRITE_SPECIALREG(r, v) \
	__asm__ volatile("msr " #r ", %0" : : "r"((uint64_t)(v)) : "memory")

static inline void isb(void) { __asm__ volatile("isb" ::: "memory"); }
static inline void dsb_ish(void) { __asm__ volatile("dsb ish" ::: "memory"); }
static inline void dsb_ishst(void) { __asm__ volatile("dsb ishst" ::: "memory"); }
#endif

/* SCTLR_EL1 */
#define SCTLR_M         (UL(1) << 0)      /* MMU */
#define SCTLR_C         (UL(1) << 2)      /* data caches */
#define SCTLR_SA        (UL(1) << 3)      /* EL1 stack alignment check */
#define SCTLR_SA0       (UL(1) << 4)      /* EL0 stack alignment check */
#define SCTLR_I         (UL(1) << 12)     /* instruction caches */
#define SCTLR_DZE       (UL(1) << 14)     /* EL0 may dc zva */
#define SCTLR_UCT       (UL(1) << 15)     /* EL0 may read CTR_EL0 */
#define SCTLR_UCI       (UL(1) << 26)     /* EL0 may clean and invalidate caches (by address) */
#define SCTLR_RES1      UL(0x30d00800)    /* bits 29, 28, 23, 22, 20, 11 */

/* TCR_EL1 */
#define TCR_T0SZ(n)     (UL(n) << 0)
#define TCR_IRGN0_WBWA  (UL(1) << 8)
#define TCR_ORGN0_WBWA  (UL(1) << 10)
#define TCR_SH0_IS      (UL(3) << 12)
#define TCR_TG0_4K      (UL(0) << 14)
#define TCR_T1SZ(n)     (UL(n) << 16)
#define TCR_IRGN1_WBWA  (UL(1) << 24)
#define TCR_ORGN1_WBWA  (UL(1) << 26)
#define TCR_SH1_IS      (UL(3) << 28)
#define TCR_TG1_4K      (UL(2) << 30)
#define TCR_IPS(n)      (UL(n) << 32)   /* ID_AA64MMFR0_EL1.PARange */
#define TCR_AS          (UL(1) << 36)   /* 16-bit ASIDs */
/* 48-bit halves, 4 KiB pages, table walks write-back cacheable and shared. */
#define TCR_INIX        (TCR_T0SZ(16) | TCR_IRGN0_WBWA | TCR_ORGN0_WBWA | TCR_SH0_IS | \
			 TCR_TG0_4K | TCR_T1SZ(16) | TCR_IRGN1_WBWA | TCR_ORGN1_WBWA | \
			 TCR_SH1_IS | TCR_TG1_4K)

/*
 * MAIR_EL1: the memory types page table entries choose by index.
 *   0 normal, write-back;  1 device (nGnRE): registers;
 *   2 normal, uncached: framebuffers (written in bursts, as write combining)
 */
#define MAIR_INIX       UL(0x000000000044ff04)
#define ATTR_DEVICE     0
#define ATTR_NORMAL     1
#define ATTR_NORMAL_NC  2

/* Page table entries (stage 1, 4 KiB granule). */
#define PTE_VALID       (UL(1) << 0)
#define PTE_TABLE       (UL(1) << 1)      /* a table, or at level 3 a page (else a block) */
#define PTE_ATTR(i)     ((uint64_t)(i) << 2)
#define PTE_AP_USER     (UL(1) << 6)      /* EL0 may access */
#define PTE_AP_RO       (UL(1) << 7)      /* read only */
#define PTE_SH_IS       (UL(3) << 8)      /* inner shareable */
#define PTE_AF          (UL(1) << 10)     /* accessed (we always set it) */
#define PTE_NG          (UL(1) << 11)     /* not global: a user mapping */
#define PTE_PXN         (UL(1) << 53)     /* EL1 may not execute */
#define PTE_UXN         (UL(1) << 54)     /* EL0 may not execute */
#define PTE_HELD        (UL(1) << 55)     /* (software) not valid, but mapped: PROT_NONE */
#define PTE_ADDR        UL(0x0000fffffffff000)

/* ESR_EL1: the exception class, and the fault status of aborts. */
#define ESR_EC(esr)     (((esr) >> 26) & 0x3f)
#define EC_UNKNOWN      0x00
#define EC_FP           0x07            /* FP/SIMD access while disabled */
#define EC_SVC64        0x15
#define EC_SYSREG       0x18
#define EC_IABT_EL0     0x20
#define EC_IABT_EL1     0x21
#define EC_PC_ALIGN     0x22
#define EC_DABT_EL0     0x24
#define EC_DABT_EL1     0x25
#define EC_SP_ALIGN     0x26
#define EC_FP_EXC       0x2c
#define EC_SERROR       0x2f
#define EC_BRK          0x3c
#define ISS_WNR         (UL(1) << 6)      /* data abort: a write */
#define ISS_FSC(esr)    ((esr) & 0x3f)
#define FSC_TRANSLATION 0x04            /* (+ level): not mapped */
#define FSC_ACCESS      0x08            /* (+ level): access flag */
#define FSC_PERMISSION  0x0c            /* (+ level): mapped, but not for this */
#define FSC_ALIGNMENT   0x21

/* SPSR_EL1 / PSTATE */
#define PSR_M_MASK      UL(0xf)
#define PSR_M_EL0T      UL(0x0)
#define PSR_M_EL1H      UL(0x5)
#define PSR_F           (UL(1) << 6)
#define PSR_I           (UL(1) << 7)
#define PSR_A           (UL(1) << 8)
#define PSR_D           (UL(1) << 9)
#define PSR_NZCV        UL(0xf0000000)    /* the flags EL0 may change */

/* CPACR_EL1: FP and SIMD at EL0 and EL1. */
#define CPACR_FPEN      (UL(3) << 20)

/* Generic timer control (CNTV_CTL_EL0). */
#define CNT_CTL_ENABLE  (UL(1) << 0)
#define CNT_CTL_IMASK   (UL(1) << 1)

#endif
