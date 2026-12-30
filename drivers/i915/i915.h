/*
 * i915: what the driver (i915.c) and its report (info.c) share.
 */
#ifndef _I915_H_
#define _I915_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <inix/pci.h>
#include <drm/drm_mode.h>
#include <inix/drmsrv.h>

extern struct pci_dev i915_dev;
extern volatile uint8_t *i915_regs;     /* BAR 0: the registers, then the global GTT */
extern uint64_t i915_regs_size;
extern int i915_dma_res;                /* the function's device resource (DMA objects) */
extern uint64_t i915_gtt_size;          /* what the global GTT reaches, in bytes */

static inline uint32_t rd(uint32_t reg)
{
	return *(volatile uint32_t *)(i915_regs + reg);
}

static inline void wr(uint32_t reg, uint32_t v)
{
	*(volatile uint32_t *)(i915_regs + reg) = v;
}

/* The global GTT's entries: the second half of BAR 0. */
static inline volatile uint64_t *i915_gtt(void)
{
	return (volatile uint64_t *)(i915_regs + i915_regs_size / 2);
}

/*
 * Find the GPU and map its registers: 0, or -1 having said why (with
 * printf when 'loud', else to the log).
 */
int i915_attach(bool loud);
const char *i915_name(uint16_t id);
const char *i915_platform(uint16_t id);

/* The stolen memory's base and size; the GTT's (of entries), in bytes. */
void i915_stolen(uint32_t *base, uint64_t *size, uint64_t *gtt_size);

/* The pipe that feeds the eDP transcoder, -1 if it is off. */
int i915_edp_pipe(void);

/*
 * DisplayPort's AUX channel (aux.c), of DDI port (0: A): a request,
 * DP_AUX_NATIVE (the DPCD's) or not (I2C's, DP_AUX_I2C_MOT to keep the
 * bus), DP_AUX_READ or not; at most 16 bytes.  The bytes done, or
 * -errno (-ENXIO: refused, -ETIMEDOUT: nobody answers).
 */
#define DP_AUX_NATIVE   0x8
#define DP_AUX_I2C_MOT  0x4
#define DP_AUX_READ     0x1
int dp_aux(int port, unsigned cmd, uint32_t addr, void *buf, size_t len);
int dp_dpcd_read(int port, uint32_t addr, void *buf, size_t len);
int dp_dpcd_write(int port, uint32_t addr, const void *buf, size_t len);
/* The display's EDID (at most max bytes, of 256): its length, or -errno. */
int dp_edid(int port, uint8_t *edid, size_t max);

/*
 * HDMI's DDC, through GMBUS (gmbus.c), on the VBT's pins: len bytes
 * (at most GMBUS_MAX) of I2C device addr from register index; the
 * display's EDID (at most max bytes, 256: the first block and one
 * more).  The length, or -errno (-ENXIO: nothing answered).
 */
#define GMBUS_MAX       256
int gmbus_read(int pin, uint8_t addr, uint8_t index, void *buf, size_t len);
int hdmi_edid(int pin, uint8_t *edid, size_t max);

/* The board's wiring, from the VBT (vbt.c). */
#define VBT_MAX_PORTS   8

struct vbt_port {
	int ddi;                        /* 0: DDI A */
	bool edp, dp, hdmi;             /* what it carries */
	bool typec, lspcon;             /* a USB-C port's; HDMI 2.0 by a DP converter */
	bool lane_reversal;
	uint8_t aux;                    /* its AUX channel: 0x40 A, 0x10 B, 0x20 C, 0x30 D */
	uint8_t ddc_pin;                /* HDMI's I2C (GMBUS) pins */
	uint8_t hdmi_level_shift;       /* its signal's level, an entry of the DDI's table */
};

struct vbt_power {                      /* the panel's power sequence, in 100 us */
	uint16_t t1_t3, t8, t9, t10, t11_t12;
};

struct vbt {
	int version;
	unsigned nports;
	struct vbt_port ports[VBT_MAX_PORTS];
	int panel_type;                 /* -1: not said */
	bool have_edp_power;
	struct vbt_power edp_power;
	uint16_t pwm_hz;                /* the backlight's (0: not said) */
	uint8_t min_brightness;         /* of 255 */
	bool pwm_active_low;
};

/* The VBT pci_vbt gave: 0, or -EINVAL if it is not one. */
int vbt_parse(const void *buf, size_t len, struct vbt *v);
/* A port's description, for messages: "DDI B: DP, HDMI (AUX B, USB-C)". */
void vbt_port_string(const struct vbt_port *p, char *buf, size_t len);

/*
 * An output lit by us (modeset.c): HDMI (as DVI) on DDI ddi, from pipe
 * pipe through its transcoder, clocked by DPLL pll (1 to 3); off again.
 * The planes are the caller's.
 */
#define HDMI_MAX_KHZ    300000
int hdmi_on(int pipe, int ddi, int pll, const struct vbt_port *port,
	    const struct drm_mode_modeinfo *m);
void hdmi_off(int pipe, int ddi, int pll);
/*
 * DisplayPort (SST) likewise, the link of lanes at link_khz (its
 * port's clock: 162000, 270000, 540000) trained; what the display can
 * take (dp_caps: -errno if none answers on the AUX channel).
 */
int dp_on(int pipe, int ddi, int pll, int lanes, uint32_t link_khz, bool enhanced,
	  const struct drm_mode_modeinfo *m);
void dp_off(int pipe, int ddi, int pll);
int dp_caps(int ddi, int *lanes, uint32_t *link_khz, bool *enhanced);

/*
 * Memory object h (size bytes, its pages the device's) at an address of
 * the global GTT: the address, or 0 if there is no room; and taken out
 * again (i915.c).
 */
uint32_t gtt_map(int h, uint64_t size);
void gtt_unmap(uint32_t addr, uint64_t size);

/*
 * A buffer (struct drm_bo's priv): a dumb one (i915.c), or one the GPU
 * uses (gem.c), and Linux's i915 requests for those (gem.c's table).
 */
struct gem {
	uint32_t gtt;                   /* its address in the global GTT (0: none yet) */
	bool wc;                        /* write-combining: a dumb buffer */
	bool scanout;                   /* shown: the GPU writes it to memory (gem_scanout) */
	bool cpu;                       /* the client asked to map it (MMAP_OFFSET) */
	void *map;                      /* (not wc) ours, to write its lines back */
	uint32_t tiling, stride;        /* as the client said (GEM_SET_TILING) */
	uint32_t caching;               /* likewise (GEM_SET_CACHING) */
	uint32_t seqno;                 /* the last request that used it (0: none) */
	struct vma *vmas;               /* where it is in clients' VMs (vm.c) */
};

extern const struct drm_driver_ioctl i915_gem_ioctls[];
extern const unsigned i915_gem_nioctls;
uint32_t gem_gtt(struct drm_bo *bo);    /* its GTT address, given one if need be (0: no room) */
void gem_flush(struct drm_bo *bo);      /* written back to memory, for the display to read */
void gem_scanout(struct drm_bo *bo);    /* it is a framebuffer's: uncached for the GPU */
void gem_show(struct drm_bo *bo);       /* it is to be shown: in memory, if it was not */
void gem_free(struct drm_bo *bo);       /* (the buffer goes: what gem.c had of it) */

/*
 * A client's GPU address space (vm.c), its owner the client's file: a
 * new one (a reference); its top table's address, for a context; the
 * buffer put at addr in it (0 or -errno), and out of all of owner's
 * again (the client closed its handle).
 */
struct vm;
struct vma;
struct vm *vm_new(void *owner);
void vm_get(struct vm *vm);
void vm_put(struct vm *vm);
uint64_t vm_pml4(struct vm *vm);
int vm_bind(struct vm *vm, struct drm_bo *bo, uint64_t addr);
void vm_close(void *owner, struct drm_bo *bo);
void vm_remap(struct drm_bo *bo);       /* its entries again, in every VM (its caching changed) */
void vm_retired(void);

/*
 * The render engine (engine.c).  engine_init wakes the GT, sets it up,
 * and runs a first request: 0, or -errno having said why (the display
 * works without it); engine_stop idles it, for good.
 *
 * A context of the engine's, in vm (a reference: NULL if no memory, or
 * the engine is not running); a batch at batch in its VM run there,
 * holding bos until done: the request's number, or -errno; whether
 * request s is done.  engine_retire sees to what the engine has done
 * (notify calls it), as engine_irqs says interrupts come or not; and
 * engine_timer has it called by the time at.
 */
struct engine_ctx;
int engine_init(void);
void engine_stop(void);
struct engine_ctx *ctx_create(struct vm *vm);
void ctx_put(struct engine_ctx *c);
bool ctx_banned(const struct engine_ctx *c);     /* it hung the engine: no more of it */
unsigned ctx_hangs(const struct engine_ctx *c);
unsigned engine_resets(void);
long engine_exec(struct engine_ctx *c, uint64_t batch, struct drm_bo **bos, unsigned nbos);
bool engine_done(uint32_t s);
/* power.c: the display's power (power well 2, DC states, the DMC). */
void power_init(void);
void power_ready(void);
void power_stop(void);
void power_info(void);
void power_tick(void);
void pw2_get(void);                     /* power well 2 on until pw2_put */
void pw2_put(void);
void dc_off_get(void);                  /* no DC state until dc_off_put */
void dc_off_put(void);

void gt_get(void);                      /* the GT awake (its registers read) until gt_put */
void gt_put(void);
void engine_retire(void);
void engine_irqs(bool on);
void engine_timer(uint64_t at);

/*
 * Clients' contexts, batches and waits (exec.c): a client came, went,
 * or closed its handle of a buffer; requests were done (the waits for
 * them answered); and its requests.
 */
int exec_open(struct drm_file *f);
void exec_close(struct drm_file *f);
void exec_bo_close(struct drm_file *f, struct drm_bo *bo);
void exec_retired(void);
extern const struct drm_driver_ioctl i915_exec_ioctls[];
extern const unsigned i915_exec_nioctls;

/* What the GPU is and what the firmware left on the display (i915 -i). */
int i915_info(void);

#endif
