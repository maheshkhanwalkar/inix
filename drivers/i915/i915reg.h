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
#define LINK_M(p)               (0x60040 + (p) * PIPE_STRIDE)   /* DisplayPort's link M/N */
#define LINK_N(p)               (0x60044 + (p) * PIPE_STRIDE)
#define PIPESRC(p)              (0x6001c + (p) * PIPE_STRIDE)   /* width-1 <<16 | height-1 */
#define TRANS_DDI_FUNC_CTL(p)   (0x60400 + (p) * PIPE_STRIDE)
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
#define  DDI_FUNC_EDP_INPUT(v)  (((v) >> 12) & 0x7)     /* 0, 4: pipe A; 5: B; 6: C */
#define  DDI_FUNC_PVSYNC        (1u << 17)      /* the syncs' polarities: positive */
#define  DDI_FUNC_PHSYNC        (1u << 16)

/* The clocks: which DPLL each DDI takes, and the DPLLs' DisplayPort link rates. */
#define DPLL_CTRL1              0x6c058
#define  DPLL_CTRL1_LINK_RATE(v, pll) (((v) >> ((pll) * 6 + 1)) & 0x7)
#define DPLL_CTRL2              0x6c05c
#define  DPLL_CTRL2_PLL(v, port) (((v) >> ((port) * 3 + 1)) & 0x3)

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
#define DDI_BUF_CTL(port)       (0x64000 + (port) * 0x100)
#define  DDI_BUF_ENABLE         (1u << 31)
#define PP_STATUS               0xc7200         /* the panel's power (in the PCH) */
#define  PP_ON                  (1u << 31)
#define BLC_PWM_PCH_CTL1        0xc8250         /* the backlight's PWM (in the PCH) */
#define  BLC_PWM_PCH_ENABLE     (1u << 31)
#define BLC_PWM_PCH_CTL2        0xc8254         /* the backlight: period <<16 | duty */

/* A global GTT entry (8 bytes): the page's address, and present. */
#define GTT_PRESENT             (1ull << 0)
#define GTT_ADDR(e)             ((e) & 0x7ffffff000ull)

#endif
