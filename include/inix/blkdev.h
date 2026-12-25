/*
 * Block devices, for disk drivers (Inix specific): each disk a driver
 * adds is served as blk/<name>, and each partition on it (GPT, or MBR's
 * primary partitions) as blk/<name>p1, ..., with the block protocol
 * (BLK_* in <inix/proto.h>), a badge per device.  The driver only moves
 * sectors between the disk and its DMA buffer.
 */
#ifndef _INIX_BLKDEV_H_
#define _INIX_BLKDEV_H_

#include <stdbool.h>
#include <stdint.h>
#include <inix/ipc.h>

#define BLK_BUF_SIZE IPC_MAX_BULK       /* a disk's DMA buffer, the most a request moves */

struct blk_disk {
	uint64_t sectors;
	unsigned sector_size;
	unsigned max_sectors;           /* the most one transfer may move (0: a buffer's worth) */
	char desc[64];                  /* what it is (its model), for listings */
	uint8_t *buf;                   /* its DMA buffer, BLK_BUF_SIZE bytes */
	/* Move count sectors from lba to buf (or from buf, if write); 0 or -EIO. */
	int (*transfer)(struct blk_disk *d, uint64_t lba, unsigned count, bool write);
	/* Write the disk's cache out; 0 or -EIO. */
	int (*flush)(struct blk_disk *d);
	void *ctx;                      /* the driver's */
};

/*
 * Serve a disk (which must stay) as blk/<name>, and its partitions.
 * Returns how many partitions it has, or a negative errno.
 */
int blk_add_disk(struct blk_disk *d, const char *name);

/*
 * Register the devices in the name service, announce (the disks are
 * there), and serve requests on ep, receiving into rbuf (BLK_BUF_SIZE
 * bytes): a disk's own buffer, where there is one disk, saves a copy of
 * what is written.  Returns only if there is nothing to serve, or it
 * cannot announce.
 */
int blk_serve(int ep, void *rbuf);

#endif
