/*
 * <linux/sync_file.h>: a GPU fence as a file (a sync file), and the
 * requests on it, with Linux's numbers.  Inix's graphics drivers make
 * none (their buffers' fences are waited for in the driver), so there
 * is no file to make these requests of; programs that may use them
 * (Xwayland's explicit synchronization) find out, and do without.
 */
#ifndef _LINUX_SYNC_FILE_H
#define _LINUX_SYNC_FILE_H

#include <asm/ioctl.h>
#include <linux/types.h>

/* Merge fd2's fences with this file's into a new file, fence. */
struct sync_merge_data {
	char name[32];
	__s32 fd2;
	__s32 fence;
	__u32 flags;
	__u32 pad;
};

struct sync_fence_info {
	char obj_name[32];
	char driver_name[32];
	__s32 status;           /* 1 signalled, 0 not yet, < 0 an error */
	__u32 flags;
	__u64 timestamp_ns;
};

struct sync_file_info {
	char name[32];
	__s32 status;
	__u32 flags;
	__u32 num_fences;
	__u32 pad;
	__u64 sync_fence_info;  /* a user pointer to num_fences of them */
};

struct sync_set_deadline {
	__u64 deadline_ns;
	__u64 pad;
};

#define SYNC_IOC_MAGIC          '>'
#define SYNC_IOC_MERGE          _IOWR(SYNC_IOC_MAGIC, 3, struct sync_merge_data)
#define SYNC_IOC_FILE_INFO      _IOWR(SYNC_IOC_MAGIC, 4, struct sync_file_info)
#define SYNC_IOC_SET_DEADLINE   _IOW(SYNC_IOC_MAGIC, 5, struct sync_set_deadline)

#endif
