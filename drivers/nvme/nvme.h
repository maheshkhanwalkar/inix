/*
 * NVM Express (base specification 1.4) definitions: the controller's
 * registers, and the commands this driver uses.
 */
#ifndef _NVME_H_
#define _NVME_H_

#include <stdint.h>

/* Controller registers (BAR 0). */
#define NVME_CAP        0x00            /* capabilities (64 bits) */
#define  CAP_MQES(c)    ((c) & 0xffff)  /* largest queue, less one */
#define  CAP_TO(c)      (((c) >> 24) & 0xff)    /* ready timeout, 500 ms units */
#define  CAP_DSTRD(c)   (((c) >> 32) & 0xf)     /* doorbell stride: 4 << DSTRD */
#define  CAP_CSS_NVM(c) (((c) >> 37) & 1)       /* the NVM command set */
#define  CAP_MPSMIN(c)  (((c) >> 48) & 0xf)     /* smallest page: 4 KiB << MPSMIN */
#define NVME_VS         0x08
#define NVME_INTMS      0x0c            /* interrupt mask set (not with MSI-X) */
#define NVME_CC         0x14            /* controller configuration */
#define  CC_EN          (1u << 0)
#define  CC_CSS_NVM     (0u << 4)
#define  CC_MPS_4K      (0u << 7)
#define  CC_IOSQES      (6u << 16)      /* 64 byte submission entries */
#define  CC_IOCQES      (4u << 20)      /* 16 byte completion entries */
#define NVME_CSTS       0x1c            /* controller status */
#define  CSTS_RDY       (1u << 0)
#define  CSTS_CFS       (1u << 1)       /* fatal status */
#define NVME_AQA        0x24            /* admin queue sizes, less one */
#define NVME_ASQ        0x28            /* admin submission queue (64 bits) */
#define NVME_ACQ        0x30            /* admin completion queue (64 bits) */
#define NVME_DOORBELL   0x1000          /* SQ y tail at 2y, CQ y head at 2y+1 (strides) */

/* A submission queue entry. */
struct nvme_cmd {
	uint8_t opcode, flags;
	uint16_t cid;                   /* command id, echoed in the completion */
	uint32_t nsid;
	uint64_t rsvd, mptr;
	uint64_t prp1, prp2;            /* data: physical pages (PRPs) */
	uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};

/* A completion queue entry. */
struct nvme_cpl {
	uint32_t result, rsvd;
	uint16_t sqhd, sqid;
	uint16_t cid;
	uint16_t status;                /* bit 0: phase; the rest: status code */
};

_Static_assert(sizeof(struct nvme_cmd) == 64, "submission entry");
_Static_assert(sizeof(struct nvme_cpl) == 16, "completion entry");

/* Admin commands. */
#define ADM_CREATE_SQ   0x01            /* cdw10: size-1 << 16 | qid, cdw11: cqid << 16 | PC */
#define ADM_CREATE_CQ   0x05            /* cdw10: size-1 << 16 | qid, cdw11: IV << 16 | IEN | PC */
#define ADM_IDENTIFY    0x06            /* cdw10: CNS */
#define  CNS_NS         0x00            /* a namespace (nsid) */
#define  CNS_CTRL       0x01            /* the controller */
#define  CNS_NS_LIST    0x02            /* active namespace ids above nsid */
#define  Q_PC           (1u << 0)       /* physically contiguous */
#define  CQ_IEN         (1u << 1)       /* interrupts enabled */

/* NVM commands. */
#define NVM_FLUSH       0x00
#define NVM_WRITE       0x01            /* cdw10/11: first LBA, cdw12: count-1 */
#define NVM_READ        0x02

/* Identify controller: the fields used. */
#define IDC_MN          24              /* model number, 40 bytes, space padded */
#define IDC_MDTS        77              /* largest transfer: 2^MDTS min pages (0: any) */
#define IDC_NN          516             /* namespaces (32 bits) */
#define IDC_VWC         525             /* bit 0: volatile write cache */

/* Identify namespace: the fields used. */
#define IDN_NSZE        0               /* size in blocks (64 bits) */
#define IDN_FLBAS       26              /* bits 3:0: the LBA format in use */
#define IDN_LBAF        128             /* LBA formats, 4 bytes each: */
#define  LBAF_MS(f)     ((f) & 0xffff)  /* metadata bytes */
#define  LBAF_LBADS(f)  (((f) >> 16) & 0xff)    /* block size: 2^LBADS */

#endif
