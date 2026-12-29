/*
 * i915: what the driver (i915.c) and its report (info.c) share.
 */
#ifndef _I915_H_
#define _I915_H_

#include <stdbool.h>
#include <stdint.h>
#include <inix/pci.h>

extern struct pci_dev i915_dev;
extern volatile uint8_t *i915_regs;     /* BAR 0: the registers, then the global GTT */
extern uint64_t i915_regs_size;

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

/* What the GPU is and what the firmware left on the display (i915 -i). */
int i915_info(void);

#endif
