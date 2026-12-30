/*
 * i915's render engine (RCS), the GPU's 3D and compute engine, which
 * Mesa's iris uses on Gen 9 (it has a blitter too, which iris does
 * not), run as Linux's i915 runs it: by execlists, without Intel's
 * GuC firmware.  The sequences, the context's layout and Kaby Lake's
 * workarounds are Linux's (gt/: intel_lrc.c, intel_execlists_submission.c,
 * gen8_engine_cs.c, intel_workarounds.c, intel_mocs.c; MIT).
 *
 * The GT, the engines and what they share, sleeps when idle (RC6),
 * when its registers cannot be read: forcewake keeps it awake.  We
 * hold it while the engine has requests (gt_get), and let the GT sleep
 * when it has none, as Linux parks it.
 *
 * A context is the engine's state for one client's work: a page the
 * engine writes its own status in (the per-process HWSP), then its
 * registers, saved and restored at each switch, which are a batch of
 * MI_LOAD_REGISTER_IMMs; and a ring of commands, which the engine runs
 * from its head to its tail.  It is made with "restore inhibit": the
 * engine starts it from the registers' values written there (the
 * ring's, the address space's) and its own defaults for the rest.
 *
 * Work goes to the engine by the execlist port (ELSP): two contexts'
 * descriptors (the second none here), each the context's GTT address
 * and how it is addressed.  When a request is done the engine writes
 * its number (seqno) in the engine's status page (HWSP) and
 * interrupts; and says what it did in the context status buffer (CSB).
 *
 * The GT's clock is ours to ask for too (rps_update), as Linux's i915
 * does without GuC.
 *
 * Every object here (status page, context, ring) is a DMA memory object
 * of ours in the global GTT, cached: the GT reaches the GTT through the
 * LLC (PPAT entry 0), as the CPU does its mapping.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <sys/mman.h>
#include <inix/drmsrv.h>
#include <inix/ipc.h>
#include <inix/sys.h>
#include <inix/thread.h>
#include "i915.h"
#include "i915reg.h"

/* Commands (Linux's gt/intel_gpu_commands.h). */
#define MI_INSTR(op, flags)     ((uint32_t)(op) << 23 | (flags))
#define MI_NOOP                 MI_INSTR(0, 0)
#define MI_USER_INTERRUPT       MI_INSTR(0x02, 0)
#define MI_ARB_CHECK            MI_INSTR(0x05, 0)
#define MI_ARB_ON_OFF           MI_INSTR(0x08, 0)
#define  MI_ARB_ENABLE          (1u << 0)
#define MI_BATCH_BUFFER_END     MI_INSTR(0x0a, 0)
#define MI_STORE_DWORD_IMM      MI_INSTR(0x20, 2)       /* (a 64-bit address) */
#define  MI_USE_GGTT            (1u << 22)
#define MI_LOAD_REGISTER_IMM(n) MI_INSTR(0x22, 2 * (n) - 1)
#define  MI_LRI_FORCE_POSTED    (1u << 12)
#define MI_BATCH_BUFFER_START   MI_INSTR(0x31, 1)       /* (Gen 8's: a 64-bit address) */
#define  MI_BB_PPGTT            (1u << 8)
#define PIPE_CONTROL            (3u << 29 | 3u << 27 | 2u << 24 | 4)    /* (6 dwords) */
#define  PC_GLOBAL_GTT          (1u << 24)
#define  PC_STORE_DATA_INDEX    (1u << 21)      /* (the address: in the context's HWSP) */
#define  PC_CS_STALL            (1u << 20)
#define  PC_TLB_INVALIDATE      (1u << 18)
#define  PC_QW_WRITE            (1u << 14)
#define  PC_RT_FLUSH            (1u << 12)
#define  PC_INSTR_INV           (1u << 11)
#define  PC_TEX_INV             (1u << 10)
#define  PC_FLUSH_ENABLE        (1u << 7)
#define  PC_DC_FLUSH            (1u << 5)
#define  PC_VF_INV              (1u << 4)
#define  PC_CONST_INV           (1u << 3)
#define  PC_STATE_INV           (1u << 2)
#define  PC_DEPTH_FLUSH         (1u << 0)

#define PAGE                    4096
#define CTX_PAGES               24      /* the per-process HWSP, then 22 of state, and spare */
#define RING_SIZE               (16 * 1024)

/* The engine's status page: what it writes, by dword. */
#define HWS_CSB                 0x10    /* the context status buffer, 6 entries of 2 */
#define HWS_CSB_WRITE           0x1f    /* ... and where the engine wrote last */
#define HWS_SEQNO               0x40    /* the last request done */
#define HWS_SCRATCH             0x80    /* (the first request's store) */
#define CSB_ENTRIES             6
#define CSB_ACTIVE_IDLE         (1u << 3)       /* (an entry's event: the engine went idle) */
#define PPHWSP_SCRATCH          0x34    /* a context's HWSP: what flushes write */

/* A page or more of ours, in the global GTT, mapped. */
struct gobj {
	int memobj;
	uint32_t gtt;
	uint32_t *map;
	size_t size;
};

static int gobj_new(struct gobj *o, size_t size)
{
	long h = sys_memobj_create_dma(size, i915_dma_res);
	if (h < 0)
		return h;
	long va = sys_vm_map_obj(h, 0, size, PROT_READ | PROT_WRITE);
	uint32_t gtt = va >= 0 ? gtt_map(h, size) : 0;
	if (!gtt) {
		if (va >= 0)
			sys_vm_free((void *)va, size);
		sys_handle_close(h);
		return -ENOMEM;
	}
	*o = (struct gobj){ (int)h, gtt, (uint32_t *)va, size };
	return 0;
}

static void gobj_free(struct gobj *o)
{
	gtt_unmap(o->gtt, o->size);
	sys_vm_free(o->map, o->size);
	sys_handle_close(o->memobj);
}

static bool wait_for(uint32_t reg, uint32_t bits, uint32_t want, unsigned ms)
{
	uint64_t deadline = sys_clock() + (uint64_t)ms * 1000000;
	while ((rd(reg) & bits) != want)
		if (sys_clock() > deadline)
			return false;
	return true;
}

/* ------------------------------------------------------ waking the GT */

/* Keep a domain awake: our bit (its acknowledgement clear first), then its ack. */
static bool forcewake(uint32_t reg, uint32_t ack)
{
	wr(reg, MASKED_OFF(0xffff));
	if (!wait_for(ack, FORCEWAKE_KERNEL, 0, 50))
		return false;
	wr(reg, MASKED_ON(FORCEWAKE_KERNEL));
	return wait_for(ack, FORCEWAKE_KERNEL, FORCEWAKE_KERNEL, 50);
}

/*
 * The GT awake (unparked) while anything holds it: the engine while it
 * has requests, a register read while it is idle.  As Linux has it on
 * Gen 9 (its RC6 context may be corrupted otherwise), RC6 is off while
 * the GT is awake, and asked for at once when it parks; the registers
 * the engine and the GT were set with are kept through it.
 */
static unsigned gt_refs;
static bool rc6;                        /* RC6 is ours to ask for (rc6_init) */
static uint32_t rc_found;               /* RC_CONTROL as the firmware left it */

void gt_get(void)
{
	if (gt_refs++ > 0)
		return;
	dc_off_get();                   /* (its interrupts, as Linux's GT_IRQ domain) */
	if (!forcewake(FORCEWAKE_RENDER, FORCEWAKE_ACK_RENDER) ||
	    !forcewake(FORCEWAKE_GT, FORCEWAKE_ACK_GT))
		syslog(LOG_ERR, "card0: the GT does not wake (forcewake)");
	if (rc6)
		wr(RC_CONTROL, 0);
}

void gt_put(void)
{
	if (--gt_refs > 0)
		return;
	dc_off_put();
	if (rc6 && !rd(RC6_CTX_INFO)) {
		syslog(LOG_ERR, "card0: RC6's context is not sound: the GT stays awake");
		rc6 = false;
	}
	if (!rc6)
		return;                 /* (awake for good: forcewake kept) */
	wr(RC_CONTROL, RC_RC6_ENABLE);
	wr(RC_STATE, RC_TARGET(4));
	wr(FORCEWAKE_GT, MASKED_OFF(FORCEWAKE_KERNEL));
	wr(FORCEWAKE_RENDER, MASKED_OFF(FORCEWAKE_KERNEL));
}

/*
 * RC6's settings (Linux's gen9_rc6_enable, Kaby Lake's): how soon the
 * GT may sleep and wake, and the render and media wells' power gating.
 * The firmware may have had RC6 on with its own timers: they are off
 * (gt_get), and RC6 is asked for as the GT parks.
 */
static void rc6_init(void)
{
	rc_found = rd(RC_CONTROL);
	wr(RC_CONTROL, 0);
	wr(RC6_WAKE_RATE_LIMIT, 54 << 16);
	wr(RC_EVALUATION_INTERVAL, 125000);
	wr(RC_IDLE_HYSTERSIS, 25);
	wr(GUC_MAX_IDLE_COUNT, 0xa);
	wr(RC_SLEEP, 0);
	wr(MEDIA_PG_IDLE_HYSTERESIS, 250);
	wr(RENDER_PG_IDLE_HYSTERESIS, 250);
	wr(RC6_THRESHOLD, 37500);
	wr(PG_ENABLE, PG_RENDER | PG_MEDIA);
	rc6 = rd(RC6_CTX_INFO) != 0;
	if (!rc6)
		syslog(LOG_ERR, "card0: RC6's context is not sound: the GT stays awake");
}

/* ------------------------------------------------- the GT's settings */

/*
 * The PPGTT entries' caching, by the index their bits make (PPAT, as
 * Linux's bdw_setup_private_ppat): 0 write-back in the LLC (what a
 * buffer has), 2 for what the display shows, 3 uncached.
 */
static void ppat_init(void)
{
	uint8_t e[8] = {
		PPAT_WB | PPAT_LLC,
		PPAT_WC | PPAT_LLCELLC,
		PPAT_WB,                        /* (eLLC override: none here) */
		PPAT_UC,
		PPAT_WB | PPAT_LLCELLC | PPAT_AGE(0),
		PPAT_WB | PPAT_LLCELLC | PPAT_AGE(1),
		PPAT_WB | PPAT_LLCELLC | PPAT_AGE(2),
		PPAT_WB | PPAT_LLCELLC | PPAT_AGE(3),
	};
	wr(PRIVATE_PAT_LO, e[0] | e[1] << 8 | e[2] << 16 | (uint32_t)e[3] << 24);
	wr(PRIVATE_PAT_HI, e[4] | e[5] << 8 | e[6] << 16 | (uint32_t)e[7] << 24);
}

/*
 * The memory object control states (MOCS) that commands name by index,
 * as Linux's skl_mocs_table, which Mesa expects: 0 uncached, 1 as the
 * page's entry says (PPAT), 2 write-back in the LLC and L3, 63 for L3's
 * evictions; the others as 1.
 */
static void mocs_init(void)
{
	uint32_t le[64];
	uint16_t l3[64];
	for (int i = 0; i < 64; i++) {
		le[i] = LE_LRUM(3);             /* (1: the page's, its target too) */
		l3[i] = L3_WB;
	}
	le[0] = LE_UC | LE_TC_LLC_ELLC;
	l3[0] = L3_UC;
	le[2] = LE_WB | LE_TC_LLC_ELLC | LE_LRUM(3);
	le[63] = LE_WB | LE_TC_LLC | LE_LRUM(3);
	l3[63] = L3_UC;
	for (int i = 0; i < 64; i++)
		wr(RCS_MOCS(i), le[i]);
	for (int i = 0; i < 32; i++)
		wr(LNCFCMOCS(i), l3[2 * i] | (uint32_t)l3[2 * i + 1] << 16);
}

static void set_bits(uint32_t reg, uint32_t clear, uint32_t set)
{
	wr(reg, (rd(reg) & ~clear) | set);
}

/*
 * Kaby Lake's workarounds of the GT and of the render engine, in their
 * registers (Linux's kbl_gt_workarounds_init, rcs_engine_wa_init); and
 * the registers a client's batch may write (FORCE_TO_NONPRIV, as
 * Linux's kbl_whitelist_build), which Mesa does.
 */
static void workarounds(void)
{
	set_bits(GAM_ECOCHK, 0, ECOCHK_DIS_TLB | HDC_INVALIDATION_OFF);
	set_bits(MMCD_MISC_CTRL, 0, MMCD_PCLA | MMCD_HOTSPOT_EN);
	set_bits(UCGCTL4, 0, EU_GAUNIT_CG_OFF);
	set_bits(GAMT_ECO_REG_RW_IA, 0, IN_PLACE_DECOMPRESS);

	wr(FF_SLICE_CS_CHICKEN1, MASKED_ON(FFSC_PERCTX_PREEMPT));
	set_bits(GARBCNTL, 0, GAPS_TSV_CREDIT_OFF);
	wr(CSFE_CHICKEN1_RCS, MASKED_ON(PREEMPT_GPGPU_SYNC_OFF));
	set_bits(SCRATCH1, EVICTION_PERF_FIX, LBS_SLA_RETRY_DEC);
	set_bits(L3SQCREG4, LQSQ_NONIA_ATOMICS, LQSC_FLUSH_COHERENT);
	set_bits(SCRATCH_LNCF1, LNCF_NONIA_ATOMICS, 0);

	static const uint32_t nonpriv[] = {
		CTX_PREEMPT_REG, CS_CHICKEN1, HDC_CHICKEN1, COMMON_SLICE_CHICKEN2, L3SQCREG4,
	};
	for (unsigned i = 0; i < NONPRIV_SLOTS; i++)
		wr(RING_NONPRIV(RCS_BASE, i), i < sizeof(nonpriv) / sizeof(nonpriv[0]) ?
		   nonpriv[i] : RING_NOPID(RCS_BASE));
}

/*
 * Kaby Lake's workarounds in a context's registers (Linux's
 * kbl_ctx_workarounds_init): masked, each a register and its value, as
 * the commands that load them (ctx_workarounds) write them.
 */
static const uint32_t ctx_was[][2] = {
	{ COMMON_SLICE_CHICKEN2, MASKED_ON(PBE_COMPRESSED_HASH | SBE_REPLAY_BUF_OPT_OFF) },
	{ HALF_SLICE_CHICKEN7, MASKED_ON(SAMPLER_HASH_COMPRESSED | YV12_BUGFIX |
					  GPGPU_PREEMPTION) },
	{ ROW_CHICKEN, MASKED_ON(FLOW_CONTROL_ENABLE | PARTIAL_SHOOTDOWN_OFF) },
	{ CACHE_MODE_1, MASKED_ON(STC_4X4_OPT_OFF | PARTIAL_RESOLVE_VC_OFF) },
	{ HALF_SLICE_CHICKEN5, MASKED_OFF(CCS_TLB_PREFETCH) },
	{ HDC_CHICKEN0, MASKED_ON(HDC_CSR_NON_COHERENT | HDC_CSR_NC_OVR_OFF |
				  HDC_FORCE_NON_COHERENT) },
	{ HALF_SLICE_CHICKEN3, MASKED_ON(SAMPLER_POWER_BYPASS_OFF) },
	{ HALF_SLICE_CHICKEN2, MASKED_ON(ST_PO_OFF) },
	{ CS_CHICKEN1, MASKED_OFF(PREEMPT_3D_OBJECT) | PREEMPT_GPGPU_MASK << 16 |
		       PREEMPT_GPGPU_COMMAND },
	{ HALF_SLICE_CHICKEN1, MASKED_ON(SBE_SS_PORT_SHARING_OFF) },
};

/* ------------------------------------------------------ the contexts */

/*
 * A Gen 9 render context's registers, as Linux's gen9_rcs_offsets:
 * bytes, each NOP(n) (n dwords skipped), LRI(n, posted) (a
 * MI_LOAD_REGISTER_IMM of n, their offsets from the engine's base
 * following: REG for one under 0x200, REG16 for one under 0x10000).
 */
#define NOP(x)          (0x80 | (x))
#define LRI(n, posted)  ((posted) << 6 | (n))
#define REG(x)          ((x) >> 2)
#define REG16(x)        (((x) >> 9) | 0x80), (((x) >> 2) & 0x7f)

static const uint8_t gen9_rcs_offsets[] = {
	NOP(1), LRI(14, 1),
	REG16(0x244), REG(0x34), REG(0x30), REG(0x38), REG(0x3c), REG(0x168), REG(0x140),
	REG(0x110), REG(0x11c), REG(0x114), REG(0x118), REG(0x1c0), REG(0x1c4), REG(0x1c8),
	NOP(3), LRI(9, 1),
	REG16(0x3a8), REG16(0x28c), REG16(0x288), REG16(0x284), REG16(0x280), REG16(0x27c),
	REG16(0x278), REG16(0x274), REG16(0x270),
	NOP(13), LRI(1, 0),
	REG(0xc8),
	NOP(13), LRI(44, 1),
	REG(0x28), REG(0x9c), REG(0xc0), REG(0x178), REG(0x17c), REG16(0x358), REG(0x170),
	REG(0x150), REG(0x154), REG(0x158), REG16(0x41c), REG16(0x600), REG16(0x604),
	REG16(0x608), REG16(0x60c), REG16(0x610), REG16(0x614), REG16(0x618), REG16(0x61c),
	REG16(0x620), REG16(0x624), REG16(0x628), REG16(0x62c), REG16(0x630), REG16(0x634),
	REG16(0x638), REG16(0x63c), REG16(0x640), REG16(0x644), REG16(0x648), REG16(0x64c),
	REG16(0x650), REG16(0x654), REG16(0x658), REG16(0x65c), REG16(0x660), REG16(0x664),
	REG16(0x668), REG16(0x66c), REG16(0x670), REG16(0x674), REG16(0x678), REG16(0x67c),
	REG(0x68),
	0
};

/* Where the registers' values are, in the state (after each one's offset). */
#define CTX_CONTEXT_CONTROL     (0x02 + 1)
#define CTX_RING_HEAD           (0x04 + 1)
#define CTX_RING_TAIL           (0x06 + 1)
#define CTX_RING_START          (0x08 + 1)
#define CTX_RING_CTL            (0x0a + 1)
#define CTX_PDP0_UDW            (0x30 + 1)
#define CTX_PDP0_LDW            (0x32 + 1)
#define CTX_RING_MI_MODE        (0x54 + 1)
#define CTX_BB_OFFSET           (0x64 + 1)

/* The descriptor's bits (its upper half is the context's number). */
#define CTX_VALID               (1u << 0)
#define CTX_PRIVILEGE           (1u << 8)
#define CTX_64B                 (3u << 3)       /* a 4-level (48-bit) PPGTT */

/* The commands that load the registers and their offsets, from the table. */
static void set_offsets(uint32_t *regs, const uint8_t *data)
{
	while (*data) {
		if (*data & 0x80) {
			regs += *data++ & 0x7f;
			continue;
		}
		unsigned n = *data & 0x3f, posted = *data >> 6;
		data++;
		*regs++ = MI_LOAD_REGISTER_IMM(n) | (posted ? MI_LRI_FORCE_POSTED : 0);
		while (n--) {
			uint32_t off = 0;
			uint8_t v;
			do {
				v = *data++;
				off = off << 7 | (v & 0x7f);
			} while (v & 0x80);
			regs[0] = RCS_BASE + (off << 2);
			regs += 2;
		}
	}
	*regs = MI_BATCH_BUFFER_END;
}

/*
 * A context: its register state (after the per-process HWSP page) and
 * its ring, in the global GTT; and the address space its batches run
 * in, which it holds.
 */
struct engine_ctx {
	unsigned refs;                  /* the client's, and its requests' */
	uint32_t id;                    /* (the descriptor's upper half) */
	struct vm *vm;
	struct gobj state, ring;
	uint32_t tail;                  /* where we write next in the ring */
	uint32_t head;                  /* where the engine is done reading (its last request's) */
	bool banned;                    /* it hung the engine: no more of its requests */
	unsigned hangs;                 /* (GET_RESET_STATS's batch_active) */
};

/*
 * A Gen 9 render context's image as the engine left it, having run
 * Kaby Lake's workarounds of a context's registers (Linux's "default
 * state"): each new one starts as a copy, which the engine restores.
 */
static uint32_t *golden;

static uint32_t next_ctx_id;

/*
 * A new context of vm (NULL: none, for our own), with an empty ring:
 * the golden image's copy, or (before there is one) the engine's
 * defaults (restore inhibit).
 */
static struct engine_ctx *ctx_new(struct vm *vm, uint64_t pml4)
{
	struct engine_ctx *c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;
	if (gobj_new(&c->state, CTX_PAGES * PAGE) < 0) {
		free(c);
		return NULL;
	}
	if (gobj_new(&c->ring, RING_SIZE) < 0) {
		gobj_free(&c->state);
		free(c);
		return NULL;
	}
	c->refs = 1;
	c->id = ++next_ctx_id;
	c->vm = vm;
	if (vm)
		vm_get(vm);
	uint32_t *regs = c->state.map + PAGE / 4;
	if (golden)
		memcpy(c->state.map, golden, CTX_PAGES * PAGE);
	else
		set_offsets(regs, gen9_rcs_offsets);
	regs[CTX_CONTEXT_CONTROL] = MASKED_ON(CTX_SYN_SWITCH_INHIBIT) |
				    MASKED_OFF(CTX_RESTORE_INHIBIT) |
				    (golden ? 0 : CTX_RESTORE_INHIBIT) |
				    MASKED_OFF(CTX_SAVE_INHIBIT | CTX_RS_ENABLE);
	regs[CTX_RING_START] = c->ring.gtt;
	regs[CTX_RING_HEAD] = regs[CTX_RING_TAIL] = 0;
	regs[CTX_RING_CTL] = RING_CTL_SIZE(RING_SIZE) | RING_VALID;
	regs[CTX_PDP0_UDW] = (uint32_t)(pml4 >> 32);
	regs[CTX_PDP0_LDW] = (uint32_t)pml4;
	regs[CTX_RING_MI_MODE] = MASKED_OFF(STOP_RING);
	regs[CTX_BB_OFFSET] = 0;
	return c;
}

struct engine_ctx *ctx_create(struct vm *vm)
{
	return golden ? ctx_new(vm, vm_pml4(vm)) : NULL;
}

void ctx_put(struct engine_ctx *c)
{
	if (--c->refs > 0)
		return;
	gobj_free(&c->ring);
	gobj_free(&c->state);
	if (c->vm)
		vm_put(c->vm);
	free(c);
}

/* ------------------------------------------------------ the requests */

/*
 * A request: commands in a context's ring, up to tail, which end by
 * writing its number (seqno) in the engine's status page.  Requests run
 * in the order made, each context's in turn (one in the execlist at a
 * time: the next is submitted once those before are done), so a number
 * done says that every one before it is too.  A request holds its
 * context and the buffers its batch uses until it is done (retire).
 */
struct request {
	struct request *next;
	struct engine_ctx *ctx;
	uint32_t seqno, tail;
	uint64_t at;                    /* when submitted (0: not yet) */
	bool skip;                      /* its context was banned: not run, done in its turn */
	unsigned nbos;
	struct drm_bo *bos[];
};

static struct gobj hws;                 /* the engine's status page */
static uint32_t seqno;                  /* the last request's number */
static struct request *queue;           /* not done, oldest first */
static struct request **queue_end = &queue;
static struct request *unsubmitted;     /* the first of queue not submitted (NULL: none) */
static unsigned csb_head;               /* the CSB's entry we read last */
/*
 * The context the engine ran last, which it holds (a reference) until
 * it runs another's request: the engine keeps a context loaded after
 * its requests are done, idle, and writes its image back only as it
 * switches to the next.  Freed before then, the image's pages could be
 * a new context's (the same address: the engine takes it for the one it
 * has), or written over.
 */
static struct engine_ctx *loaded;
static bool irqs;                       /* the engine's interrupts come (engine_irqs) */
static unsigned resets;                 /* (GET_RESET_STATS's reset_count) */

#define HANG_NS         5000000000ull   /* a request running this long has hung */

/* ------------------------------------------------- the GT's frequency */

/*
 * The frequency the GT runs at is the one we ask for (RPNSWREQ), from
 * RPn, the least it runs at, to RP0, the most (RP_STATE_CAP's): the
 * firmware leaves what it booted with, on the laptop 100 MHz, where a
 * frame of kmscube takes 25 ms (2.3 ms at RP0's 1150 MHz).
 *
 * Each window (RPS_WINDOW_NS) we see how much of it the engine was busy
 * (had requests), and ask for the frequency that would have made it
 * busy RPS_TARGET of it, as Linux's schedutil governor does for a CPU:
 * a busy GPU rises at once, an idle one falls to RPn.  It is looked at
 * as requests come and go (no timer: an idle GT stays where it was, and
 * falls with the next request).
 */
#define RPS_WINDOW_NS   16000000ull
#define RPS_TARGET      75              /* percent */

static uint32_t rps_min, rps_max, rps_cur;      /* (in 50/3 MHz) */
static uint64_t window_at;              /* when the window began */
static uint64_t busy_ns, busy_since;    /* busy in it, and since when (0: idle) */

static void rps_set(uint32_t f)
{
	f = f < rps_min ? rps_min : f > rps_max ? rps_max : f;
	if (f != rps_cur) {
		rps_cur = f;
		wr(RPNSWREQ, RPNSWREQ_FREQ(f));
	}
}

static void rps_update(uint64_t now)
{
	if (now - window_at < RPS_WINDOW_NS)
		return;
	uint64_t busy = busy_ns + (queue ? now - busy_since : 0);
	rps_set(rps_cur * busy * 100 / (RPS_TARGET * (now - window_at)));
	window_at = now;
	busy_ns = 0;
	busy_since = queue ? now : 0;
}

/* RP_STATE_CAP's are in 50 MHz, a request in 50/3 MHz (Gen 9's Core GPUs'); from RP1. */
static void rps_init(void)
{
	uint32_t cap = rd(RP_STATE_CAP);
	rps_max = (cap & 0xff) * 3;
	rps_min = (cap >> 16 & 0xff) * 3;
	rps_set((cap >> 8 & 0xff) * 3);
	window_at = sys_clock();
	syslog(LOG_INFO, "card0: GT clock: %u to %u MHz", rps_min * 50 / 3, rps_max * 50 / 3);
}

/* Write commands into c's ring (at its tail), which has room (ring_room). */
static void emit(struct engine_ctx *c, const uint32_t *cmds, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		c->ring.map[c->tail / 4] = cmds[i];
		c->tail = (c->tail + 4) % RING_SIZE;
	}
}

static uint32_t hws_seqno(void)
{
	return __atomic_load_n(&hws.map[HWS_SEQNO], __ATOMIC_ACQUIRE);
}

bool engine_done(uint32_t s)
{
	return (int32_t)(hws_seqno() - s) >= 0;
}

/* What the context status buffer said since we last read it: its events' bits, ORed. */
static uint32_t csb_read(void)
{
	uint32_t events = 0;
	unsigned w = __atomic_load_n(&hws.map[HWS_CSB_WRITE], __ATOMIC_ACQUIRE);
	if (w >= CSB_ENTRIES)
		return 0;
	while (csb_head != w) {
		csb_head = (csb_head + 1) % CSB_ENTRIES;
		events |= hws.map[HWS_CSB + 2 * csb_head];
	}
	wr(RING_CSB_PTR(RCS_BASE), MASKED_FIELD(7u << 8, csb_head << 8));
	return events;
}

/* Where the engine is, for the log. */
static void engine_state(const char *what)
{
	syslog(LOG_ERR, "card0: render engine: %s: head %#x tail %#x acthd %#x ipehr %#x "
	       "eir %#x esr %#x execlist %#x csb %#x mi_mode %#x seqno %u (of %u)", what,
	       rd(RING_HEAD(RCS_BASE)), rd(RING_TAIL(RCS_BASE)), rd(RING_ACTHD(RCS_BASE)),
	       rd(RING_IPEHR(RCS_BASE)), rd(RING_EIR(RCS_BASE)), rd(RING_ESR(RCS_BASE)),
	       rd(RING_EXECLIST_STATUS(RCS_BASE)), rd(RING_CSB_PTR(RCS_BASE)),
	       rd(RING_MI_MODE(RCS_BASE)), hws_seqno(), seqno);
	syslog(LOG_ERR, "card0: render engine: batch %#x%08x instdone %#x sc %#x sampler %#x "
	       "row %#x fault %#x (page %#x%08x) error %#x",
	       rd(RING_BBADDR_UDW(RCS_BASE)), rd(RING_BBADDR(RCS_BASE)),
	       rd(RING_INSTDONE(RCS_BASE)), rd(SC_INSTDONE), rd(SAMPLER_INSTDONE),
	       rd(ROW_INSTDONE), rd(RING_FAULT_REG), rd(FAULT_TLB_DATA1),
	       rd(FAULT_TLB_DATA0) << 12, rd(ERROR_GEN6));
}

/*
 * The next requests to the engine, if it has none: the first not
 * submitted, and those after it of the same context (its ring's tail
 * the last one's), by the execlist's first port.
 */
static void submit(void)
{
	struct request *r = unsubmitted;
	if (!r || queue != r)
		return;                 /* (nothing to run, or the engine is busy) */
	uint64_t now = sys_clock();
	r->at = now;
	while (r->next && r->next->ctx == r->ctx) {
		r = r->next;
		r->at = now;
	}
	unsubmitted = r->next;
	struct engine_ctx *c = r->ctx;
	c->state.map[PAGE / 4 + CTX_RING_TAIL] = r->tail;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	uint64_t desc = (uint64_t)c->id << 32 | c->state.gtt | CTX_VALID | CTX_PRIVILEGE |
			CTX_64B;
	/* Port 1 (none), then 0: each its upper half, then its lower. */
	wr(RING_ELSP(RCS_BASE), 0);
	wr(RING_ELSP(RCS_BASE), 0);
	wr(RING_ELSP(RCS_BASE), (uint32_t)(desc >> 32));
	wr(RING_ELSP(RCS_BASE), (uint32_t)desc);
}

/* The free bytes in c's ring (one qword kept: head == tail is empty). */
static uint32_t ring_room(struct engine_ctx *c)
{
	return (c->head - c->tail - 8) % RING_SIZE;
}

/*
 * Make c's ring have room for n bytes: wait for its requests to be
 * done, as Linux does.  0, or -EIO if the engine is not doing them.
 */
static int ring_wait(struct engine_ctx *c, uint32_t n)
{
	uint64_t deadline = sys_clock() + HANG_NS;
	while (ring_room(c) < n) {
		engine_retire();
		if (ring_room(c) >= n)
			break;
		if (sys_clock() > deadline) {
			engine_state("a ring stays full");
			return -EIO;
		}
		usleep(100);
	}
	return 0;
}

/*
 * The end of a request (Linux's gen8 fini breadcrumb for the render
 * engine): flush the render caches and the TLBs, then write its number
 * in the status page, and interrupt.  Two dwords more, after the tail,
 * for when the engine finds that tail again (Linux's WaIdleLiteRestore).
 */
#define FINI_BYTES      (16 * 4)

static long request_add(struct engine_ctx *c, struct drm_bo **bos, unsigned nbos)
{
	struct request *r = malloc(sizeof(*r) + nbos * sizeof(r->bos[0]));
	if (!r)
		return -ENOMEM;
	uint32_t s = seqno + 1;
	const uint32_t fini[] = {
		PIPE_CONTROL, PC_CS_STALL | PC_TLB_INVALIDATE | PC_RT_FLUSH | PC_DEPTH_FLUSH |
			      PC_DC_FLUSH, 0, 0, 0, 0,
		PIPE_CONTROL, PC_FLUSH_ENABLE | PC_CS_STALL | PC_QW_WRITE | PC_GLOBAL_GTT,
		hws.gtt + HWS_SEQNO * 4, 0, s, 0,
		MI_USER_INTERRUPT,
		MI_ARB_ON_OFF | MI_ARB_ENABLE,
	};
	emit(c, fini, sizeof(fini) / 4);
	*r = (struct request){ .ctx = c, .seqno = s, .tail = c->tail, .nbos = nbos };
	emit(c, (const uint32_t[]){ MI_ARB_CHECK, MI_NOOP }, 2);
	seqno = s;
	c->refs++;
	for (unsigned i = 0; i < nbos; i++) {
		r->bos[i] = bos[i];
		bos[i]->refs++;
	}
	uint64_t now = sys_clock();
	if (!queue) {
		busy_since = now;
		gt_get();
	}
	*queue_end = r;
	queue_end = &r->next;
	if (!unsubmitted)
		unsubmitted = r;
	submit();
	rps_update(now);
	if (!irqs)
		engine_timer(now + 1000000);
	return s;
}

/* The commands to run a batch, with a request's end: up to this many bytes. */
#define EXEC_BYTES      (18 * 4 + FINI_BYTES)

long engine_exec(struct engine_ctx *c, uint64_t batch, struct drm_bo **bos, unsigned nbos)
{
	int err = ring_wait(c, EXEC_BYTES);
	if (err)
		return err;
	const uint32_t cmds[] = {
		/*
		 * Invalidate the caches and TLBs the batch reads through (an
		 * empty PIPE_CONTROL first, for Gen 9's VF cache: Linux's
		 * gen8_emit_flush_rcs), writing to the context's scratch.
		 */
		PIPE_CONTROL, 0, 0, 0, 0, 0,
		PIPE_CONTROL, PC_CS_STALL | PC_TLB_INVALIDATE | PC_INSTR_INV | PC_TEX_INV |
			      PC_VF_INV | PC_CONST_INV | PC_STATE_INV | PC_QW_WRITE |
			      PC_STORE_DATA_INDEX,
		PPHWSP_SCRATCH * 4, 0, 0, 0,
		/* The batch, in the context's address space (not privileged). */
		MI_ARB_ON_OFF | MI_ARB_ENABLE,
		MI_BATCH_BUFFER_START | MI_BB_PPGTT, (uint32_t)batch, (uint32_t)(batch >> 32),
		MI_ARB_ON_OFF,
		MI_NOOP,
	};
	emit(c, cmds, sizeof(cmds) / 4);
	return request_add(c, bos, nbos);
}

/*
 * The GT's and the engine's settings, and the engine started without a
 * context: as we start, and again after a reset.
 */
static void engine_setup(void)
{
	ppat_init();
	mocs_init();
	workarounds();
	wr(RING_HWSTAM(RCS_BASE), ~0u);         /* (no interrupt writes the status page) */
	wr(RING_MAX_IDLE(RCS_BASE), 10);        /* (RC6's: Linux's gen9_rc6_enable) */
	wr(RING_MODE(RCS_BASE), MASKED_ON(RUN_LIST_ENABLE));
	wr(RING_MI_MODE(RCS_BASE), MASKED_OFF(STOP_RING));
	wr(RING_HWS_PGA(RCS_BASE), hws.gtt);
	(void)rd(RING_HWS_PGA(RCS_BASE));
	/* The CSB as Linux resets it: the engine writes entry 0 next. */
	wr(RING_CSB_PTR(RCS_BASE), 0xffffu << 16 | (CSB_ENTRIES - 1) << 8 | (CSB_ENTRIES - 1));
	csb_head = CSB_ENTRIES - 1;
	hws.map[HWS_CSB_WRITE] = CSB_ENTRIES - 1;
	/* Its user interrupt (MI_USER_INTERRUPT), to the GT's first bank. */
	wr(RING_IMR(RCS_BASE), ~GT_RENDER_USER);
	wr(GT_IMR(0), ~GT_RENDER_USER);
	wr(GT_IER(0), GT_RENDER_USER);
	wr(GT_IIR(0), ~0u);
	wr(GT_IIR(0), ~0u);
}

/*
 * The engine hung (its first request has run for HANG_NS): reset, as
 * Linux's i915 resets one engine on Gen 8 and 9.  Stopped, and asked to
 * be ready for it (if it will not be, it is reset anyway, as Linux does
 * when asking again fails); its domain reset (twice, as Linux does
 * before Gen 12.7), and set up again.  The context whose request hung
 * is banned (its client is told, GET_RESET_STATS, and makes another, as
 * iris does): its requests are skipped, and the others run.
 */
static void engine_reset(void)
{
	struct engine_ctx *guilty = queue->ctx;
	engine_state("hung: reset");
	resets++;
	wr(RING_MI_MODE(RCS_BASE), MASKED_ON(STOP_RING));
	wait_for(RING_MI_MODE(RCS_BASE), MODE_IDLE, MODE_IDLE, 1);
	uint32_t ctl = rd(RING_RESET_CTL(RCS_BASE));
	if (ctl & RESET_CTL_CAT_ERROR) {
		wr(RING_RESET_CTL(RCS_BASE), MASKED_ON(RESET_CTL_CAT_ERROR));
		wait_for(RING_RESET_CTL(RCS_BASE), RESET_CTL_CAT_ERROR, 0, 1);
	} else if (!(ctl & RESET_CTL_READY)) {
		wr(RING_RESET_CTL(RCS_BASE), MASKED_ON(RESET_CTL_REQUEST));
		wait_for(RING_RESET_CTL(RCS_BASE), RESET_CTL_READY, RESET_CTL_READY, 1);
	}
	for (int i = 0; i < 2; i++) {
		wr(GDRST, GDRST_RENDER);
		if (!wait_for(GDRST, GDRST_RENDER, 0, 2)) {
			syslog(LOG_ERR, "card0: render engine: its reset is not done");
			break;
		}
	}
	usleep(50);
	wr(RING_RESET_CTL(RCS_BASE), MASKED_OFF(RESET_CTL_REQUEST));
	engine_setup();

	/*
	 * The engine holds no context now (nothing is written back), and
	 * runs the others' requests from the first; the banned context's
	 * are skipped, each done (its number written, by us) when those
	 * before it are, as numbers done must be in order.
	 */
	guilty->banned = true;
	guilty->hangs++;
	if (loaded)
		ctx_put(loaded);
	loaded = NULL;
	for (struct request *r = queue; r; r = r->next) {
		r->at = 0;
		r->skip = r->ctx->banned;
	}
	unsubmitted = queue;
}

unsigned engine_resets(void)
{
	return resets;
}

/* (c NULL: a context that has run nothing yet.) */
bool ctx_banned(const struct engine_ctx *c)
{
	return c && c->banned;
}

unsigned ctx_hangs(const struct engine_ctx *c)
{
	return c ? c->hangs : 0;
}

void engine_retire(void)
{
	uint64_t now = sys_clock();
	csb_read();
	vm_retired();                   /* (before the buffers its requests held go) */
	while (queue && (engine_done(queue->seqno) || queue->skip)) {
		struct request *r = queue;
		queue = r->next;
		if (!queue)
			queue_end = &queue;
		if (r->skip) {
			/* (None after it was submitted: the engine writes no number meanwhile.) */
			__atomic_store_n(&hws.map[HWS_SEQNO], r->seqno, __ATOMIC_RELEASE);
			if (unsubmitted == r)
				unsubmitted = queue;
		}
		r->ctx->head = r->tail;
		for (unsigned i = 0; i < r->nbos; i++)
			drm_bo_put(r->bos[i]);
		if (r->ctx != loaded) {
			/* (r's reference, now the engine's: the one before is written back.) */
			if (loaded)
				ctx_put(loaded);
			loaded = r->ctx;
		} else {
			ctx_put(r->ctx);
		}
		free(r);
	}
	if (!queue && busy_since) {
		busy_ns += now - busy_since;
		busy_since = 0;
		gt_put();               /* (the last is done: the GT may sleep) */
	}
	submit();
	rps_update(now);
	if (queue && queue->at && now > queue->at + HANG_NS) {
		engine_reset();
		engine_retire();        /* (the skipped, and the next submitted) */
		return;
	}
	if (queue)
		engine_timer(now + (irqs ? HANG_NS / 5 : 1000000));
	exec_retired();
}

/* ------------------------------------------------------ the timer */

/*
 * A thread that sleeps until the soonest time something waits for (a
 * wait's timeout, the watchdog, or the next look at the status page
 * without interrupts), and has notify called then.
 */
static int timer_ep = -1;
static uint64_t timer_at;               /* (0: none; atomic) */

static void timer(void *arg)
{
	(void)arg;
	for (;;) {
		uint64_t at = __atomic_load_n(&timer_at, __ATOMIC_ACQUIRE);
		struct ipc_msg m = { 0 };
		long r = at ? ipc_recv_until(timer_ep, at, &m) : ipc_recv(timer_ep, &m);
		if (r == -ETIMEDOUT &&
		    __atomic_compare_exchange_n(&timer_at, &at, 0, false, __ATOMIC_ACQ_REL,
						__ATOMIC_ACQUIRE))
			drm_notify();
	}
}

void engine_timer(uint64_t at)
{
	uint64_t now = __atomic_load_n(&timer_at, __ATOMIC_ACQUIRE);
	if (timer_ep < 0 || (now && now <= at))
		return;
	__atomic_store_n(&timer_at, at, __ATOMIC_RELEASE);
	ipc_notify(timer_ep, 1);
}

void engine_irqs(bool on)
{
	irqs = on;
}

/* ----------------------------------------------------- starting it */

/*
 * The first request, in a context of our own with the engine's
 * defaults: it loads Kaby Lake's workarounds of a context's registers,
 * and stores a number in the status page.  The context the engine
 * saves then is the golden one.  0, or -EIO having said why.
 */
static int first_request(void)
{
	struct engine_ctx *c = ctx_new(NULL, 0);
	if (!c) {
		syslog(LOG_ERR, "card0: render engine: no memory for a context");
		return -ENOMEM;
	}
	unsigned n = sizeof(ctx_was) / sizeof(ctx_was[0]);
	uint32_t lri[2 + 2 * sizeof(ctx_was) / sizeof(ctx_was[0])];
	lri[0] = MI_LOAD_REGISTER_IMM(n);
	for (unsigned i = 0; i < n; i++) {
		lri[1 + 2 * i] = ctx_was[i][0];
		lri[2 + 2 * i] = ctx_was[i][1];
	}
	lri[1 + 2 * n] = MI_NOOP;
	emit(c, lri, 2 + 2 * n);
	const uint32_t store[] = {
		MI_STORE_DWORD_IMM | MI_USE_GGTT, hws.gtt + HWS_SCRATCH * 4, 0, 0xc0ffee,
	};
	emit(c, store, 4);
	long s = request_add(c, NULL, 0);
	if (s < 0)
		return s;
	/* Done, and the engine idle (the context saved: its CSB event). */
	uint64_t deadline = sys_clock() + 1000000000ull;
	uint32_t events = 0;
	while (!(engine_done(s) && (events |= csb_read()) & CSB_ACTIVE_IDLE) &&
	       sys_clock() < deadline)
		usleep(1000);
	if (!engine_done(s) || hws.map[HWS_SCRATCH] != 0xc0ffee || !(events & CSB_ACTIVE_IDLE)) {
		engine_state("the first request is not done");
		return -EIO;            /* (the context is left: the engine may have it) */
	}
	engine_retire();
	if ((golden = malloc(CTX_PAGES * PAGE)))
		memcpy(golden, c->state.map, CTX_PAGES * PAGE);
	ctx_put(c);
	return golden ? 0 : -ENOMEM;
}

int engine_init(void)
{
	if (!forcewake(FORCEWAKE_RENDER, FORCEWAKE_ACK_RENDER) ||
	    !forcewake(FORCEWAKE_GT, FORCEWAKE_ACK_GT)) {
		syslog(LOG_ERR, "card0: the GT does not wake (forcewake)");
		return -EIO;
	}
	gt_refs = 1;                    /* (ours, until it is set up) */
	dc_off_get();
	int err = gobj_new(&hws, PAGE);
	if (err)
		return err;
	engine_setup();

	if ((timer_ep = sys_endpoint_create()) < 0 || thread_create(timer, NULL, 16384) < 0) {
		syslog(LOG_ERR, "card0: render engine: no thread for its timer");
		timer_ep = -1;
		return -ENOMEM;
	}
	rps_init();
	if ((err = first_request()) < 0)
		return err;
	rc6_init();
	gt_put();
	syslog(LOG_INFO, "card0: render engine: runs (execlists)%s", rc6 ? ", RC6" : "");
	return 0;
}

void engine_stop(void)
{
	if (!hws.map)
		return;
	wr(RING_MI_MODE(RCS_BASE), MASKED_ON(STOP_RING));
	wait_for(RING_MI_MODE(RCS_BASE), MODE_IDLE, MODE_IDLE, 100);
	gt_get();
	wr(RING_HWS_PGA(RCS_BASE), 0);
	rps_set(rps_min);
	wr(RC_CONTROL, rc_found);       /* (the firmware's own timers again) */
	wr(FORCEWAKE_GT, MASKED_OFF(FORCEWAKE_KERNEL));
	wr(FORCEWAKE_RENDER, MASKED_OFF(FORCEWAKE_KERNEL));
}
