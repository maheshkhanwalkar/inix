/*
 * Intel graphics, Gen 9 and 9.5 (Skylake, Kaby Lake, Coffee Lake and
 * their kin): the registers this driver uses, from Intel's programmer's
 * reference manuals (the display engine's volume, "Display Engine
 * Registers").  Offsets are in the register BAR (GTTMMADR, BAR 0),
 * whose second half is the global GTT.
 */
#ifndef _I915REG_H_
#define _I915REG_H_

/* Configuration space. */
#define GGC                     0x50            /* graphics control (16 bits) */
#define  GGC_GMS(v)             (((v) >> 8) & 0xff)     /* stolen memory, coded */
#define  GGC_GGMS(v)            (((v) >> 6) & 0x3)      /* the GTT's size, coded */
#define BDSM                    0x5c            /* stolen memory's base (bits 31:20) */

/* Pipes A, B, C and their transcoders' timings, 0x1000 apart. */
#define PIPE_STRIDE             0x1000
#define HTOTAL(p)               (0x60000 + (p) * PIPE_STRIDE)   /* total-1 <<16 | active-1 */
#define HBLANK(p)               (0x60004 + (p) * PIPE_STRIDE)   /* end-1 <<16 | start-1 */
#define HSYNC(p)                (0x60008 + (p) * PIPE_STRIDE)   /* end-1 <<16 | start-1 */
#define VTOTAL(p)               (0x6000c + (p) * PIPE_STRIDE)
#define VBLANK(p)               (0x60010 + (p) * PIPE_STRIDE)
#define VSYNC(p)                (0x60014 + (p) * PIPE_STRIDE)
#define DATA_M(p)               (0x60030 + (p) * PIPE_STRIDE)   /* DisplayPort's data M/N */
#define  DATA_M_TU(n)           ((uint32_t)((n) - 1) << 25)     /* the transfer unit's size */
#define DATA_N(p)               (0x60034 + (p) * PIPE_STRIDE)
#define LINK_M(p)               (0x60040 + (p) * PIPE_STRIDE)   /* DisplayPort's link M/N */
#define LINK_N(p)               (0x60044 + (p) * PIPE_STRIDE)
#define PIPESRC(p)              (0x6001c + (p) * PIPE_STRIDE)   /* width-1 <<16 | height-1 */
#define TRANS_DDI_FUNC_CTL(p)   (0x60400 + (p) * PIPE_STRIDE)
#define TRANS_MSA_MISC(p)       (0x60410 + (p) * PIPE_STRIDE)   /* DisplayPort's MSA: the format */
#define  MSA_SYNC_CLOCK         (1u << 0)
#define  MSA_8_BPC              (1u << 5)
#define TRANS_CLK_SEL(p)        (0x46140 + (p) * 4)     /* the transcoder's clock: a DDI's */
#define  TRANS_CLK_SEL_PORT(ddi) ((uint32_t)((ddi) + 1) << 29)
#define WM_LINETIME(p)          (0x45270 + (p) * 4)     /* a line's time, in 1/8 us */
#define PIPEMISC(p)             (0x70030 + (p) * PIPE_STRIDE)   /* 0: 8 bits a colour */
#define PIPECONF(p)             (0x70008 + (p) * PIPE_STRIDE)
#define  PIPECONF_ENABLE        (1u << 31)
#define  PIPECONF_STATE         (1u << 30)      /* it is running */

/*
 * The eDP transcoder: the built-in panel's, fed from one of the pipes;
 * its timings' registers are as a pipe's, at TRANS_EDP.
 */
#define TRANS_EDP               0x6f000
#define HTOTAL_EDP              0x6f000
#define VTOTAL_EDP              0x6f00c
#define TRANS_DDI_FUNC_CTL_EDP  0x6f400
#define PIPECONF_EDP            0x7f008
#define  DDI_FUNC_ENABLE        (1u << 31)
#define  DDI_FUNC_PORT(v)       (((v) >> 28) & 0x7)     /* DDI A, B, ... */
#define  DDI_FUNC_MODE(v)       (((v) >> 24) & 0x7)     /* 0 HDMI, 1 DVI, 2 DP, 3 DP MST */
#define  DDI_FUNC_MODE_DVI      (1u << 24)
#define  DDI_FUNC_MODE_DP_SST   (2u << 24)
#define  DDI_FUNC_DP_WIDTH(l)   ((uint32_t)((l) - 1) << 1)
#define  DDI_FUNC_EDP_INPUT(v)  (((v) >> 12) & 0x7)     /* 0, 4: pipe A; 5: B; 6: C */
#define  DDI_FUNC_PVSYNC        (1u << 17)      /* the syncs' polarities: positive */
#define  DDI_FUNC_PHSYNC        (1u << 16)

/* The clocks: which DPLL each DDI takes, and the DPLLs' DisplayPort link rates. */
#define DPLL_CTRL1              0x6c058
#define  DPLL_CTRL1_LINK_RATE(v, pll) (((v) >> ((pll) * 6 + 1)) & 0x7)
#define  DPLL_CTRL1_OVERRIDE    (1u << 0)       /* (each DPLL's six bits, at pll * 6) */
#define  DPLL_CTRL1_HDMI_MODE   (1u << 5)
#define DPLL_CTRL2              0x6c05c
#define  DPLL_CTRL2_PLL(v, port) (((v) >> ((port) * 3 + 1)) & 0x3)
#define  DPLL_CTRL2_CLK_OFF(ddi)        (1u << ((ddi) + 15))
#define  DPLL_CTRL2_SEL_MASK(ddi)       (3u << ((ddi) * 3 + 1))
#define  DPLL_CTRL2_SEL(pll, ddi)       ((uint32_t)(pll) << ((ddi) * 3 + 1))
#define  DPLL_CTRL2_OVERRIDE(ddi)       (1u << ((ddi) * 3))
#define DPLL_STATUS             0x6c060
#define  DPLL_LOCK(pll)         (1u << ((pll) * 8))
/* DPLLs 1 to 3 (0 is the panel's, and the display's clock's) */
#define DPLL_ENABLE(pll)        ((pll) == 1 ? 0x46014 : (pll) == 2 ? 0x46040 : 0x46060)
#define  DPLL_ENABLE_BIT        (1u << 31)
#define DPLL_CFGCR1(pll)        (0x6c040 + ((pll) - 1) * 8)
#define  DPLL_CFGCR1_FREQ_ENABLE (1u << 31)
#define DPLL_CFGCR2(pll)        (0x6c044 + ((pll) - 1) * 8)

/*
 * The pipes' scalers (two on A and B, one on C), 0x100 apart: one
 * scales the whole pipe (its source, PIPESRC) to a window of the
 * transcoder's picture, its "panel fitter".  PS_WIN_SZ's write makes
 * the rest count, at the next vertical blank.
 */
#define PS_BASE(p, n)           (0x68100 + (p) * 0x800 + (n) * 0x100)
#define PS_CTRL(p, n)           (PS_BASE(p, n) + 0x80)
#define  PS_SCALER_EN           (1u << 31)      /* (plane select 0: the pipe; filter medium) */
#define PS_WIN_POS(p, n)        (PS_BASE(p, n) + 0x70)          /* x <<16 | y */
#define PS_WIN_SZ(p, n)         (PS_BASE(p, n) + 0x74)          /* width <<16 | height */
#define PS_VPHASE(p, n)         (PS_BASE(p, n) + 0x88)
#define PS_HPHASE(p, n)         (PS_BASE(p, n) + 0x94)

/* GMBUS: the PCH's I2C, HDMI's DDC (gmbus.c). */
#define GMBUS0                  0xc5100         /* the rate, the pins */
#define  GMBUS_RATE_100KHZ      (0u << 8)
#define GMBUS1                  0xc5104         /* a cycle */
#define  GMBUS_SW_CLR_INT       (1u << 31)
#define  GMBUS_SW_RDY           (1u << 30)
#define  GMBUS_CYCLE_WAIT       (1u << 25)
#define  GMBUS_CYCLE_INDEX      (2u << 25)
#define  GMBUS_CYCLE_STOP       (4u << 25)
#define  GMBUS_COUNT(n)         ((uint32_t)(n) << 16)
#define  GMBUS_INDEX(i)         ((uint32_t)(i) << 8)
#define  GMBUS_READ             1u
#define GMBUS2                  0xc5108         /* its status */
#define  GMBUS_HW_WAIT_PHASE    (1u << 14)
#define  GMBUS_HW_RDY           (1u << 11)
#define  GMBUS_SATOER           (1u << 10)      /* no acknowledgement (NAK) */
#define  GMBUS_ACTIVE           (1u << 9)
#define GMBUS3                  0xc510c         /* data, four bytes */

/* The PCH's display interrupts: their live state shows what is plugged in. */
#define SDEISR                  0xc4000
#define  SDE_PORT_HOTPLUG(ddi)  (1u << (20 + (ddi)))    /* DDI B, C, D: bits 21-23 */
#define PCH_PORT_HOTPLUG        0xc4030         /* detection on, per port */

/* The universal planes: plane 1 of each pipe is its primary. */
#define PLANE_CTL(p, n)         (0x70180 + (p) * PIPE_STRIDE + ((n) - 1) * 0x100)
#define  PLANE_CTL_ENABLE       (1u << 31)
#define  PLANE_CTL_FORMAT(v)    (((v) >> 24) & 0xf)     /* 4: 8:8:8:8 RGB */
#define  PLANE_CTL_FORMAT_MASK  (0xfu << 24)
#define  PLANE_CTL_FORMAT_8888  (4u << 24)
#define  PLANE_CTL_RGBX         (1u << 20)              /* R first (else B: XRGB8888) */
#define  PLANE_CTL_TILING(v)    (((v) >> 10) & 0x7)     /* 0 linear, 1 X, 4 Y, 5 Yf */
#define  PLANE_CTL_TILING_MASK  (0x7u << 10)
#define  PLANE_CTL_ALPHA_MASK   (0x3u << 4)             /* 0: alpha ignored */
#define PLANE_STRIDE(p, n)      (0x70188 + (p) * PIPE_STRIDE + ((n) - 1) * 0x100)
#define PLANE_POS(p, n)         (0x7018c + (p) * PIPE_STRIDE + ((n) - 1) * 0x100)
#define PLANE_SIZE(p, n)        (0x70190 + (p) * PIPE_STRIDE + ((n) - 1) * 0x100)
#define PLANE_OFFSET(p, n)      (0x701a4 + (p) * PIPE_STRIDE + ((n) - 1) * 0x100)
#define PLANE_SURF(p, n)        (0x7019c + (p) * PIPE_STRIDE + ((n) - 1) * 0x100)
#define PLANE_SURFLIVE(p, n)    (0x701ac + (p) * PIPE_STRIDE + ((n) - 1) * 0x100)
#define PLANE_SURF_ALIGN        (256u << 10)    /* a linear surface's, in the GTT */
#define PLANE_WM(p, n, l)       (0x70240 + (p) * PIPE_STRIDE + ((n) - 1) * 0x100 + (l) * 4)
#define PLANE_WM_TRANS(p, n)    (0x70268 + (p) * PIPE_STRIDE + ((n) - 1) * 0x100)
#define PLANE_BUF_CFG(p, n)     (0x7027c + (p) * PIPE_STRIDE + ((n) - 1) * 0x100)

/*
 * The cursor: CURBASE's write makes the others count, at the next
 * vertical blank (as PLANE_SURF's does a plane's).
 */
#define CURCNTR(p)              (0x70080 + (p) * PIPE_STRIDE)  /* the cursor's control */
#define  CURCNTR_MODE           0x3f
#define  CURCNTR_64_ARGB        0x27            /* 64 by 64, ARGB8888 */
#define CURBASE(p)              (0x70084 + (p) * PIPE_STRIDE)
#define CURPOS(p)               (0x70088 + (p) * PIPE_STRIDE)  /* sign and magnitude */
#define CUR_WM(p, l)            (0x70140 + (p) * PIPE_STRIDE + (l) * 4)
#define CUR_WM_TRANS(p)         (0x70168 + (p) * PIPE_STRIDE)
#define CUR_BUF_CFG(p)          (0x7017c + (p) * PIPE_STRIDE)  /* its part of the buffer */
/* A watermark, for each of levels 0 to 7 (a *_WM register's). */
#define  WM_ENABLE              (1u << 31)
#define  WM_LINES(n)            ((uint32_t)(n) << 14)
#define  WM_BLOCKS(n)           ((uint32_t)(n))
/* (A *_BUF_CFG: its last block <<16 | its first, of the display's buffer.) */

/* DisplayPort's AUX channel, each DDI's (aux.c). */
#define DP_AUX_CH_CTL(port)     (0x64010 + (port) * 0x100)
#define  AUX_SEND_BUSY          (1u << 31)      /* set: send; clear: done */
#define  AUX_DONE               (1u << 30)      /* (written 1 to clear, as the errors) */
#define  AUX_TIME_OUT_ERROR     (1u << 28)
#define  AUX_TIME_OUT_MAX       (3u << 26)      /* 1.6 ms */
#define  AUX_RECEIVE_ERROR      (1u << 25)
#define  AUX_MESSAGE_SIZE(n)    ((uint32_t)(n) << 20)
#define  AUX_MESSAGE_SIZE_GOT(v) (((v) >> 20) & 0x1f)
#define  AUX_FW_SYNC_PULSE(n)   ((uint32_t)((n) - 1) << 5)
#define  AUX_SYNC_PULSE(n)      ((uint32_t)((n) - 1))
#define DP_AUX_CH_DATA(port, i) (0x64014 + (port) * 0x100 + (i) * 4)

/* Interrupts: the master switch, and each pipe's (the vertical blank). */
#define MASTER_IRQ              0x44200
#define  MASTER_IRQ_ENABLE      (1u << 31)
#define DE_PIPE_ISR(p)          (0x44400 + (p) * 0x10)
#define DE_PIPE_IMR(p)          (0x44404 + (p) * 0x10)  /* masked: set */
#define DE_PIPE_IIR(p)          (0x44408 + (p) * 0x10)  /* what came: written to clear */
#define DE_PIPE_IER(p)          (0x4440c + (p) * 0x10)
#define  DE_PIPE_VBLANK         (1u << 0)

/* The GPU's TLBs of the global GTT, emptied after its entries change. */
#define GFX_FLSH_CNTL           0x101008

/* Power, the ports and the panel. */
#define PWR_WELL_CTL2           0x45404         /* the driver's requests, and the wells' state */
#define  PWR_WELL_REQ(w)        (1u << ((w) * 2 + 1))
#define  PWR_WELL_STATE(w)      (1u << ((w) * 2))
#define  PWR_WELL_2             15
#define  PWR_WELL_DDI(ddi)      ((ddi) < 1 ? 1 : (ddi) + 1)     /* (A's and E's are one) */
#define DDI_BUF_CTL(port)       (0x64000 + (port) * 0x100)
#define  DDI_BUF_ENABLE         (1u << 31)
#define  DDI_BUF_TRANS_SELECT(n) ((uint32_t)(n) << 24)    /* DisplayPort's entry of levels */
#define  DDI_BUF_EMP_MASK       (0xfu << 24)
#define  DDI_BUF_REVERSAL       (1u << 16)
#define  DDI_BUF_PORT_WIDTH(l)  ((uint32_t)((l) - 1) << 1)      /* DisplayPort's lanes */
#define  DDI_BUF_IDLE           (1u << 7)
#define DP_TP_CTL(ddi)          (0x64040 + (ddi) * 0x100)     /* DisplayPort's link: its pattern */
#define  DP_TP_ENABLE           (1u << 31)
#define  DP_TP_ENHANCED_FRAME   (1u << 18)
#define  DP_TP_TRAIN_MASK       (7u << 8)
#define  DP_TP_PAT1             (0u << 8)
#define  DP_TP_PAT2             (1u << 8)
#define  DP_TP_IDLE             (2u << 8)
#define  DP_TP_NORMAL           (3u << 8)
#define DP_TP_STATUS(ddi)       (0x64044 + (ddi) * 0x100)
#define  DP_TP_IDLE_DONE        (1u << 25)
#define DDI_BUF_TRANS_LO(ddi, i) (0x64e00 + (ddi) * 0x60 + (i) * 8)    /* its signal's levels */
#define DDI_BUF_TRANS_HI(ddi, i) (0x64e04 + (ddi) * 0x60 + (i) * 8)
#define DISPIO_CR_TX_BMU_CR0    0x6c00c         /* the DDIs' current boosts */
#define  BALANCE_LEG_SHIFT(ddi) (8 + 3 * (ddi))
#define  BALANCE_LEG_MASK(ddi)  (7u << BALANCE_LEG_SHIFT(ddi))
#define  BALANCE_LEG_DISABLE(ddi) (1u << (23 + (ddi)))
#define PP_STATUS               0xc7200         /* the panel's power (in the PCH) */
#define  PP_ON                  (1u << 31)
#define BLC_PWM_PCH_CTL1        0xc8250         /* the backlight's PWM (in the PCH) */
#define  BLC_PWM_PCH_ENABLE     (1u << 31)
#define BLC_PWM_PCH_CTL2        0xc8254         /* the backlight: period <<16 | duty */

/* A global GTT entry (8 bytes): the page's address, and present. */
#define GTT_PRESENT             (1ull << 0)
#define GTT_ADDR(e)             ((e) & 0x7ffffff000ull)

#endif
