/*
 * Intel High Definition Audio: the controller's registers, and the
 * codecs' verbs and parameters, from Intel's "High Definition Audio
 * Specification", revision 1.0a (2010).
 */
#ifndef _HDAREG_H_
#define _HDAREG_H_

/* Controller registers (memory BAR 0). */
#define GCAP            0x00            /* 16: global capabilities */
#define  GCAP_64OK      (1u << 0)
#define  GCAP_BSS(x)    (((x) >> 3) & 0x1f)     /* bidirectional streams */
#define  GCAP_ISS(x)    (((x) >> 8) & 0xf)      /* input streams */
#define  GCAP_OSS(x)    (((x) >> 12) & 0xf)     /* output streams */
#define VMIN            0x02            /* 8 */
#define VMAJ            0x03            /* 8 */
#define GCTL            0x08            /* 32: global control */
#define  GCTL_CRST      (1u << 0)       /* out of reset (0: held in reset) */
#define  GCTL_UNSOL     (1u << 8)       /* accept unsolicited responses */
#define WAKEEN          0x0c            /* 16 */
#define STATESTS        0x0e            /* 16: codecs that asked for an address */
#define  STATESTS_MASK  0x7fff
#define INTCTL          0x20            /* 32 */
#define  INTCTL_GIE     (1u << 31)      /* global interrupt enable */
#define  INTCTL_CIE     (1u << 30)      /* controller (CORB/RIRB) interrupts */
#define INTSTS          0x24            /* 32 */

#define CORBLBASE       0x40            /* 32 */
#define CORBUBASE       0x44            /* 32 */
#define CORBWP          0x48            /* 16: last entry written */
#define CORBRP          0x4a            /* 16: last entry the controller read */
#define  CORBRP_RST     (1u << 15)
#define CORBCTL         0x4c            /* 8 */
#define  CORBCTL_RUN    (1u << 1)
#define CORBSIZE        0x4e            /* 8 */
#define RIRBLBASE       0x50            /* 32 */
#define RIRBUBASE       0x54            /* 32 */
#define RIRBWP          0x58            /* 16: last entry the controller wrote */
#define  RIRBWP_RST     (1u << 15)
#define RINTCNT         0x5a            /* 16: responses per interrupt */
#define RIRBCTL         0x5c            /* 8 */
#define  RIRBCTL_INT    (1u << 0)       /* interrupt after RINTCNT responses */
#define  RIRBCTL_DMA    (1u << 1)
#define RIRBSTS         0x5d            /* 8: cleared by writing ones */
#define  RIRBSTS_INTFL  (1u << 0)       /* RINTCNT responses came (some, QEMU's, then
					   stop until it is cleared) */
#define  RIRBSTS_OIS    (1u << 2)       /* overrun */
#define RIRBSIZE        0x5e            /* 8 */
/*
 * CORBSIZE and RIRBSIZE: the size in bits 1:0 (0: 2 entries, 1: 16,
 * 2: 256), those the controller can do in bits 7:4 (bit 4 for 2
 * entries, 5 for 16, 6 for 256).
 */
#define  RING_SIZE_256  2
#define  RING_CAP_256   (1u << 6)

/* Stream descriptors, after the controller's registers: input, output, bidirectional. */
#define SD_BASE         0x80
#define SD_SIZE         0x20
#define SD_CTL          0x00            /* 8: the low byte of SDnCTL */
#define  SDCTL_SRST     (1u << 0)       /* held in reset */
#define  SDCTL_RUN      (1u << 1)
#define  SDCTL_IOCE     (1u << 2)       /* interrupt at each BDL entry marked so */
#define SD_CTL_TAG      0x02            /* 8: SDnCTL's 23:16; the stream's tag in 7:4 */
#define SD_STS          0x03            /* 8 */
#define  SDSTS_BCIS     (1u << 2)       /* a buffer (BDL entry) done */
#define  SDSTS_FIFOE    (1u << 3)
#define  SDSTS_DESE     (1u << 4)       /* descriptor error */
#define SD_LPIB         0x04            /* 32: where the link is, in the buffer */
#define SD_CBL          0x08            /* 32: the cyclic buffer's length */
#define SD_LVI          0x0c            /* 16: the BDL's last entry */
#define SD_FMT          0x12            /* 16: as the converter's (SDFMT_*) */
#define SD_BDPL         0x18            /* 32 */
#define SD_BDPU         0x1c            /* 32 */

/* A BDL entry: a piece of the cyclic buffer (128-byte aligned list, 2 to 256 entries). */
struct bdl_entry {
	uint64_t addr;
	uint32_t len;
	uint32_t flags;                 /* BDL_IOC: interrupt when done */
};
#define BDL_IOC         1

/* Stream formats, of the controller's streams and the converters. */
#define FMT_44K         (1u << 14)      /* base rate 44.1 kHz (else 48) */
#define FMT_MULT(m)     (((m) - 1) << 11)
#define FMT_DIV(d)      (((d) - 1) << 8)
#define FMT_BITS_16     (1u << 4)
#define FMT_BITS_20     (2u << 4)
#define FMT_BITS_24     (3u << 4)
#define FMT_BITS_32     (4u << 4)
#define FMT_CHANNELS(n) ((n) - 1)

/* PCI configuration space: Intel's. */
#define PCI_TCSEL       0x44            /* traffic class: bits 2:0 (0: TC0) */
#define PCI_CGCTL       0x48            /* clock gating (Skylake on) */
#define  CGCTL_MISCBDCGE (1u << 6)      /* backbone clock gating: off while resetting */
#define PCI_DEVC        0x78            /* 16: Intel PCH's device control */
#define  DEVC_NOSNOOP   (1u << 11)      /* DMA not snooped: memory must be uncached */
#define PCI_CAP_PM      0x01
#define PCI_PM_CSR      0x04            /* power state in bits 1:0 (0: D0) */

/*
 * A command: the codec's address, the node, and the verb with its
 * payload, as 20 bits (a 12-bit verb with 8 bits, or a 4-bit verb with
 * 16).  The verbs below are those 20 bits, the payload to be or'ed in.
 */
#define CMD(cad, nid, vp) ((uint32_t)(cad) << 28 | (uint32_t)(nid) << 20 | (vp))

#define V_GET_PARAM     0xf0000         /* | parameter */
#define V_GET_CONN_SEL  0xf0100
#define V_GET_CONN_LIST 0xf0200         /* | index of the first entry wanted */
#define V_GET_POWER     0xf0500
#define V_GET_PIN_CTL   0xf0700
#define V_GET_EAPD      0xf0c00
#define V_GET_PIN_SENSE 0xf0900         /* -> SENSE_PRESENT */
#define  SENSE_PRESENT  (1u << 31)      /* something is plugged in */
#define V_GET_CONFIG    0xf1c00         /* the pin's configuration default */
#define V_GET_SUBSYSTEM 0xf2000
#define V_GET_AMP       0xb0000         /* | AMP_GET_* | index */
#define  AMP_GET_OUT    (1u << 15)
#define  AMP_GET_LEFT   (1u << 13)

#define V_SET_FORMAT    0x20000         /* | FMT_* (a converter's) */
#define V_SET_AMP       0x30000         /* | AMP_SET_* | index << 8 | AMP_MUTED | gain */
#define  AMP_SET_OUT    (1u << 15)
#define  AMP_SET_IN     (1u << 14)
#define  AMP_SET_LEFT   (1u << 13)
#define  AMP_SET_RIGHT  (1u << 12)
#define  AMP_SET_INDEX(i) ((i) << 8)
#define  AMP_MUTED      (1u << 7)
#define V_SET_CONN_SEL  0x70100         /* | index in the connection list */
#define V_SET_POWER     0x70500         /* | D-state (0: D0) */
#define V_SET_STREAM    0x70600         /* | tag << 4 | first channel */
#define V_SET_PIN_CTL   0x70700
#define  PIN_IN_EN      (1u << 5)
#define  PIN_OUT_EN     (1u << 6)
#define  PIN_HP_EN      (1u << 7)       /* the headphone amplifier */
#define V_SET_UNSOL     0x70800         /* | UNSOL_EN | tag: say when the pin's jack changes */
#define  UNSOL_EN       (1u << 7)
#define V_SET_PIN_SENSE 0x70900         /* start sensing (pins with PC_TRIGGER) */
#define V_SET_EAPD      0x70c00
#define  EAPD_ON        (1u << 1)

/* An unsolicited response: its tag (the one V_SET_UNSOL gave). */
#define UNSOL_TAG(r)    ((r) >> 26)

/* Parameters (V_GET_PARAM). */
#define P_VENDOR        0x00            /* vendor in 31:16, device in 15:0 */
#define P_REVISION      0x02
#define P_NODES         0x04            /* first node in 23:16, how many in 7:0 */
#define  NODES_START(x) (((x) >> 16) & 0xff)
#define  NODES_COUNT(x) ((x) & 0xff)
#define P_FG_TYPE       0x05            /* 7:0: 1 audio, 2 modem */
#define  FG_AUDIO       1
#define P_AFG_CAPS      0x08
#define P_WIDGET_CAPS   0x09
#define P_PCM           0x0a            /* sizes and rates */
#define P_FORMATS       0x0b            /* 0: PCM, 1: float32, 2: AC3 */
#define P_PIN_CAPS      0x0c
#define P_IN_AMP        0x0d
#define P_CONN_LEN      0x0e            /* 6:0 entries; 7: long form (16-bit entries) */
#define  CONN_LONG      (1u << 7)
#define P_POWER_STATES  0x0f
#define P_GPIO          0x11
#define P_OUT_AMP       0x12

/* Widget capabilities. */
#define WC_TYPE(x)      (((x) >> 20) & 0xf)
#define  WT_DAC         0x0             /* audio output */
#define  WT_ADC         0x1             /* audio input */
#define  WT_MIXER       0x2
#define  WT_SELECTOR    0x3
#define  WT_PIN         0x4
#define  WT_POWER       0x5
#define  WT_KNOB        0x6
#define  WT_BEEP        0x7
#define  WT_VENDOR      0xf
#define WC_STEREO       (1u << 0)
#define WC_IN_AMP       (1u << 1)
#define WC_OUT_AMP      (1u << 2)
#define WC_AMP_OVERRIDE (1u << 3)       /* its own amplifier parameters, not the group's */
#define WC_FMT_OVERRIDE (1u << 4)       /* its own P_PCM and P_FORMATS */
#define WC_UNSOL        (1u << 7)
#define WC_CONN_LIST    (1u << 8)
#define WC_DIGITAL      (1u << 9)
#define WC_POWER        (1u << 10)

/* Pin capabilities. */
#define PC_TRIGGER      (1u << 1)       /* sensing must be started (V_SET_PIN_SENSE) */
#define PC_PRESENCE     (1u << 2)       /* can tell whether something is plugged in */
#define PC_HP_DRIVE     (1u << 3)
#define PC_OUT          (1u << 4)
#define PC_IN           (1u << 5)
#define PC_HDMI         (1u << 7)
#define PC_EAPD         (1u << 16)      /* has an external amplifier to switch on */
#define PC_DP           (1u << 24)

/* A pin's configuration default: how the board's maker wired it. */
#define CFG_PORT(x)     (((x) >> 30) & 0x3)     /* 0 jack, 1 none, 2 built in, 3 both */
#define  PORT_NONE      1
#define CFG_LOCATION(x) (((x) >> 24) & 0x3f)
#define CFG_DEVICE(x)   (((x) >> 20) & 0xf)
#define  DEV_LINE_OUT   0x0
#define  DEV_SPEAKER    0x1
#define  DEV_HP_OUT     0x2
#define CFG_CONN(x)     (((x) >> 16) & 0xf)     /* connector's type */
#define CFG_COLOR(x)    (((x) >> 12) & 0xf)
#define CFG_MISC(x)     (((x) >> 8) & 0xf)      /* bit 0: no presence detection */
#define CFG_ASSOC(x)    (((x) >> 4) & 0xf)
#define CFG_SEQ(x)      ((x) & 0xf)

/* Amplifier capabilities. */
#define AMP_OFFSET(x)   ((x) & 0x7f)            /* the step that is 0 dB */
#define AMP_STEPS(x)    (((x) >> 8) & 0x7f)     /* steps, less one */
#define AMP_STEP_SIZE(x) (((x) >> 16) & 0x7f)   /* in 0.25 dB, less one */
#define AMP_MUTE        (1u << 31)

#endif
