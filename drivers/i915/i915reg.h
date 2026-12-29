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
#define VTOTAL(p)               (0x6000c + (p) * PIPE_STRIDE)
#define PIPESRC(p)              (0x6001c + (p) * PIPE_STRIDE)   /* width-1 <<16 | height-1 */
#define TRANS_DDI_FUNC_CTL(p)   (0x60400 + (p) * PIPE_STRIDE)
#define PIPECONF(p)             (0x70008 + (p) * PIPE_STRIDE)
#define  PIPECONF_ENABLE        (1u << 31)
#define  PIPECONF_STATE         (1u << 30)      /* it is running */

/* The eDP transcoder: the built-in panel's, fed from one of the pipes. */
#define HTOTAL_EDP              0x6f000
#define VTOTAL_EDP              0x6f00c
#define TRANS_DDI_FUNC_CTL_EDP  0x6f400
#define PIPECONF_EDP            0x7f008
#define  DDI_FUNC_ENABLE        (1u << 31)
#define  DDI_FUNC_PORT(v)       (((v) >> 28) & 0x7)     /* DDI A, B, ... */
#define  DDI_FUNC_MODE(v)       (((v) >> 24) & 0x7)     /* 0 HDMI, 1 DVI, 2 DP, 3 DP MST */
#define  DDI_FUNC_EDP_INPUT(v)  (((v) >> 12) & 0x7)     /* 0, 4: pipe A; 5: B; 6: C */

/* The universal planes: plane 1 of each pipe is its primary. */
#define PLANE_CTL(p, n)         (0x70180 + (p) * PIPE_STRIDE + ((n) - 1) * 0x100)
#define  PLANE_CTL_ENABLE       (1u << 31)
#define  PLANE_CTL_FORMAT(v)    (((v) >> 24) & 0xf)     /* 4: 8:8:8:8 RGB */
#define  PLANE_CTL_RGBX         (1u << 20)              /* R first (else B: XRGB8888) */
#define  PLANE_CTL_TILING(v)    (((v) >> 10) & 0x7)     /* 0 linear, 1 X, 4 Y, 5 Yf */
#define PLANE_STRIDE(p, n)      (0x70188 + (p) * PIPE_STRIDE + ((n) - 1) * 0x100)
#define PLANE_POS(p, n)         (0x7018c + (p) * PIPE_STRIDE + ((n) - 1) * 0x100)
#define PLANE_SIZE(p, n)        (0x70190 + (p) * PIPE_STRIDE + ((n) - 1) * 0x100)
#define PLANE_SURF(p, n)        (0x7019c + (p) * PIPE_STRIDE + ((n) - 1) * 0x100)
#define CURCNTR(p)              (0x70080 + (p) * PIPE_STRIDE)  /* the cursor's control */

/* Power, the ports and the panel. */
#define PWR_WELL_CTL2           0x45404         /* the driver's requests, and the wells' state */
#define DDI_BUF_CTL(port)       (0x64000 + (port) * 0x100)
#define  DDI_BUF_ENABLE         (1u << 31)
#define PP_STATUS               0xc7200         /* the panel's power (in the PCH) */
#define  PP_ON                  (1u << 31)
#define BLC_PWM_PCH_CTL2        0xc8254         /* the backlight: period <<16 | duty */

/* A global GTT entry (8 bytes): the page's address, and present. */
#define GTT_PRESENT             (1ull << 0)
#define GTT_ADDR(e)             ((e) & 0x7ffffff000ull)

#endif
