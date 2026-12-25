/*
 * DMA remapping: an IOMMU confines each device's DMA to the memory the
 * kernel mapped for it (see sys/dev/iommu/iommu.c).
 *
 * A device is named by its PCI segment and requester id, as
 * DEVRES_PCI resources name them:
 *
 *   segment << 16 | bus << 8 | device << 3 | function
 */
#ifndef _SYS_IOMMU_H_
#define _SYS_IOMMU_H_

#include <sys/errno.h>
#include <sys/sysinfo.h>                /* (IOMMU_*) */
#include <sys/types.h>

#define IOMMU_DEV(seg, bus, dev, fn) \
	((uint32_t)(seg) << 16 | (uint32_t)(bus) << 8 | (uint32_t)(dev) << 3 | (fn))

#ifdef CONFIG_IOMMU
/* Find the IOMMUs and turn them on: at boot, before any driver runs. */
void iommu_init(void);
/* IOMMU_*: what confines devices' DMA, if anything does. */
int iommu_kind(void);
/* Is dev's DMA confined (by an IOMMU that translates for it)? */
bool iommu_confines(uint32_t dev);
/*
 * Let dev reach [pa, pa + size) by DMA, at the same address (the
 * kernel's DMA memory): 0, -ENODEV if no IOMMU confines dev (it reaches
 * everything anyway), or -ENOMEM.
 */
int iommu_map(uint32_t dev, paddr_t pa, size_t size);
/* Take that away; once this returns, dev can no longer reach the pages. */
void iommu_unmap(uint32_t dev, paddr_t pa, size_t size);
/* Report DMA the IOMMUs blocked (from the clock, a few times a second). */
void iommu_poll(void);
#else
static inline void iommu_init(void) { }
static inline int iommu_kind(void) { return IOMMU_NONE; }
static inline bool iommu_confines(uint32_t dev) { (void)dev; return false; }
static inline int iommu_map(uint32_t dev, paddr_t pa, size_t size)
{ (void)dev, (void)pa, (void)size; return -ENODEV; }
static inline void iommu_unmap(uint32_t dev, paddr_t pa, size_t size)
{ (void)dev, (void)pa, (void)size; }
static inline void iommu_poll(void) { }
#endif

#endif
