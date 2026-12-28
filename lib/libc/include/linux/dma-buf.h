/*
 * <linux/dma-buf.h>: a buffer shared as a file (a dma-buf, which a
 * graphics driver makes: PRIME), and the requests on it, with Linux's
 * numbers.  The CPU's access to the memory begins and ends with SYNC;
 * on Inix the memory is coherent, and SYNC does nothing.
 */
#ifndef _LINUX_DMA_BUF_H
#define _LINUX_DMA_BUF_H

#include <asm/ioctl.h>
#include <linux/types.h>

struct dma_buf_sync {
	__u64 flags;
};

#define DMA_BUF_SYNC_READ       (1 << 0)
#define DMA_BUF_SYNC_WRITE      (2 << 0)
#define DMA_BUF_SYNC_RW         (DMA_BUF_SYNC_READ | DMA_BUF_SYNC_WRITE)
#define DMA_BUF_SYNC_START      (0 << 2)
#define DMA_BUF_SYNC_END        (1 << 2)
#define DMA_BUF_SYNC_VALID_FLAGS_MASK (DMA_BUF_SYNC_RW | DMA_BUF_SYNC_END)

#define DMA_BUF_NAME_LEN        32

#define DMA_BUF_BASE            'b'
#define DMA_BUF_IOCTL_SYNC      _IOW(DMA_BUF_BASE, 0, struct dma_buf_sync)
#define DMA_BUF_SET_NAME        _IOW(DMA_BUF_BASE, 1, const char *)
#define DMA_BUF_SET_NAME_A      _IOW(DMA_BUF_BASE, 1, __u32)
#define DMA_BUF_SET_NAME_B      _IOW(DMA_BUF_BASE, 1, __u64)

#endif
