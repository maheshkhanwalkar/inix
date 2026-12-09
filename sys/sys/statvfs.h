/* File system status (shared by the C library and file servers). */
#ifndef _SYS_STATVFS_H_
#define _SYS_STATVFS_H_

#include <stdint.h>

typedef uint64_t fsblkcnt_t;
typedef uint64_t fsfilcnt_t;

struct statvfs {
	unsigned long f_bsize;      /* preferred I/O size */
	unsigned long f_frsize;     /* the unit of the block counts */
	fsblkcnt_t f_blocks;        /* size */
	fsblkcnt_t f_bfree;         /* free */
	fsblkcnt_t f_bavail;        /* free for users other than root */
	fsfilcnt_t f_files;         /* file nodes (inodes); 0: no fixed number */
	fsfilcnt_t f_ffree;
	fsfilcnt_t f_favail;
	unsigned long f_fsid;
	unsigned long f_flag;       /* ST_* */
	unsigned long f_namemax;    /* the longest name */
};

#define ST_RDONLY   0x1
#define ST_NOSUID   0x2

#ifndef _KERNEL
int statvfs(const char *path, struct statvfs *buf);
#endif

#endif
