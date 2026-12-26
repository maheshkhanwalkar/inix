/*
 * xHCI (eXtensible Host Controller Interface, revision 1.2): registers,
 * transfer request blocks and contexts, as drivers/usb/xhci.c uses them.
 */
#ifndef _XHCI_H_
#define _XHCI_H_

#include <stdint.h>

/* Capability registers. */
#define CAP_CAPLENGTH   0x00            /* 8 bits */
#define CAP_HCIVERSION  0x02            /* 16 bits */
#define CAP_HCSPARAMS1  0x04
#define  HCS1_SLOTS(v)   ((v) & 0xff)
#define  HCS1_PORTS(v)   ((v) >> 24)
#define CAP_HCSPARAMS2  0x08
#define  HCS2_SCRATCH(v) (((v) >> 27 & 0x1f) | ((v) >> 21 & 0x1f) << 5)
#define CAP_HCCPARAMS1  0x10
#define  HCC1_AC64       (1u << 0)
#define  HCC1_CSZ        (1u << 2)      /* 64 byte contexts */
#define  HCC1_PPC        (1u << 3)      /* ports have power switches */
#define  HCC1_XECP(v)    ((v) >> 16)    /* extended capabilities, in dwords */
#define CAP_DBOFF       0x14
#define CAP_RTSOFF      0x18

/* Operational registers (from CAPLENGTH). */
#define OP_USBCMD       0x00
#define  CMD_RUN         (1u << 0)
#define  CMD_HCRST       (1u << 1)
#define  CMD_INTE        (1u << 2)
#define OP_USBSTS       0x04
#define  STS_HCH         (1u << 0)      /* halted */
#define  STS_HSE         (1u << 2)      /* host system error */
#define  STS_EINT        (1u << 3)
#define  STS_PCD         (1u << 4)
#define  STS_CNR         (1u << 11)     /* not ready */
#define OP_CRCR         0x18
#define  CRCR_RCS        (1u << 0)
#define OP_DCBAAP       0x30
#define OP_CONFIG       0x38
#define OP_PORTSC(n)    (0x400 + 0x10 * ((n) - 1))

/* PORTSC. */
#define PORT_CCS        (1u << 0)       /* connected */
#define PORT_PED        (1u << 1)       /* enabled (writing 1 disables) */
#define PORT_PR         (1u << 4)       /* reset */
#define PORT_PLS(v)     ((v) >> 5 & 0xf)
#define PORT_PP         (1u << 9)       /* powered */
#define PORT_SPEED(v)   ((v) >> 10 & 0xf)
#define PORT_CSC        (1u << 17)      /* changes, cleared by writing 1 */
#define PORT_PEC        (1u << 18)
#define PORT_WRC        (1u << 19)
#define PORT_OCC        (1u << 20)
#define PORT_PRC        (1u << 21)
#define PORT_PLC        (1u << 22)
#define PORT_CEC        (1u << 23)
#define PORT_CHANGES    (PORT_CSC | PORT_PEC | PORT_WRC | PORT_OCC | PORT_PRC | \
			 PORT_PLC | PORT_CEC)
/* What to write back to leave a port as it is: its read-only and sticky bits. */
#define PORT_KEEP       (PORT_CCS | 1u << 3 | 0xfu << 10 | 1u << 30 | \
			 0xfu << 5 | PORT_PP | 3u << 14 | 7u << 25)

/* Runtime registers: interrupter 0. */
#define RT_IMAN         0x20
#define  IMAN_IP         (1u << 0)
#define  IMAN_IE         (1u << 1)
#define RT_IMOD         0x24
#define RT_ERSTSZ       0x28
#define RT_ERSTBA       0x30
#define RT_ERDP         0x38
#define  ERDP_EHB        (1u << 3)

/* Extended capabilities. */
#define XCAP_ID(v)      ((v) & 0xff)
#define XCAP_NEXT(v)    ((v) >> 8 & 0xff)       /* in dwords */
#define XCAP_LEGACY     1
#define  LEGACY_BIOS     (1u << 16)
#define  LEGACY_OS       (1u << 24)
#define XCAP_PROTOCOL   2

/* A transfer request block. */
struct trb {
	uint64_t param;
	uint32_t status;
	uint32_t control;
};

#define TRB_CYCLE       (1u << 0)
#define TRB_TC          (1u << 1)       /* (link) toggle the cycle */
#define TRB_ISP         (1u << 2)       /* interrupt on a short packet */
#define TRB_CHAIN       (1u << 4)
#define TRB_IOC         (1u << 5)
#define TRB_IDT         (1u << 6)       /* the data is in param */
#define TRB_DIR_IN      (1u << 16)      /* (data, status stages) */
#define TRB_TRT_OUT     (2u << 16)      /* (setup stage) */
#define TRB_TRT_IN      (3u << 16)
#define TRB_TYPE(t)     ((uint32_t)(t) << 10)
#define TRB_GET_TYPE(c) ((c) >> 10 & 0x3f)
#define TRB_SLOT(s)     ((uint32_t)(s) << 24)
#define TRB_GET_SLOT(c) ((c) >> 24)
#define TRB_EP(e)       ((uint32_t)(e) << 16)
#define TRB_GET_EP(c)   ((c) >> 16 & 0x1f)
#define TRB_LEN(l)      ((uint32_t)(l) & 0x1ffff)
#define TRB_TD_SIZE(n)  ((uint32_t)((n) > 31 ? 31 : (n)) << 17)
#define TRB_CODE(s)     ((s) >> 24)
#define TRB_RESIDUE(s)  ((s) & 0xffffff)

/* TRB types. */
#define T_NORMAL        1
#define T_SETUP         2
#define T_DATA          3
#define T_STATUS        4
#define T_LINK          6
#define T_ENABLE_SLOT   9
#define T_DISABLE_SLOT  10
#define T_ADDRESS       11
#define T_CONFIGURE     12
#define T_EVALUATE      13
#define T_RESET_EP      14
#define T_STOP_EP       15
#define T_SET_DEQUEUE   16
#define T_TRANSFER_EV   32
#define T_COMMAND_EV    33
#define T_PORT_EV       34

/* Completion codes. */
#define CC_SUCCESS      1
#define CC_TRANSACTION  4
#define CC_STALL        6
#define CC_SHORT        13

/* Contexts: dword indices (32 or 64 bytes each, by HCC1_CSZ). */
#define ICC_DROP        0               /* input control context */
#define ICC_ADD         1
#define SLOT_ROUTE(r)   ((r) & 0xfffff)                 /* dword 0 */
#define SLOT_SPEED(s)   ((uint32_t)(s) << 20)
#define SLOT_MTT        (1u << 25)
#define SLOT_HUB        (1u << 26)
#define SLOT_ENTRIES(n) ((uint32_t)(n) << 27)
#define SLOT_ROOT_PORT(p) ((uint32_t)(p) << 16)         /* dword 1 */
#define SLOT_NPORTS(n)  ((uint32_t)(n) << 24)
#define SLOT_TT_SLOT(s) ((uint32_t)(s))                 /* dword 2 */
#define SLOT_TT_PORT(p) ((uint32_t)(p) << 8)
#define SLOT_TTT(t)     ((uint32_t)(t) << 16)
#define EP_STATE(v)     ((v) & 7)                       /* dword 0 */
#define EP_INTERVAL(i)  ((uint32_t)(i) << 16)
#define EP_ESIT_HI(e)   ((uint32_t)((e) >> 16) << 24)
#define EP_CERR(n)      ((uint32_t)(n) << 1)            /* dword 1 */
#define EP_TYPE(t)      ((uint32_t)(t) << 3)
#define EP_BURST(b)     ((uint32_t)(b) << 8)
#define EP_MPS(m)       ((uint32_t)(m) << 16)
#define EP_AVG_TRB(l)   ((uint32_t)(l))                 /* dword 4 */
#define EP_ESIT_LO(e)   ((uint32_t)((e) & 0xffff) << 16)
#define EPT_CONTROL     4                               /* endpoint types */
#define EPT_OUT(xfer)   (xfer)                          /* isoch 1, bulk 2, interrupt 3 */
#define EPT_IN(xfer)    ((xfer) + 4)
#define EPS_HALTED      2

#endif
