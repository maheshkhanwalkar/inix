/*
 * struct stat and struct statvfs as the file protocol carries them
 * (struct io_stat and io_statvfs, <inix/proto.h>), for servers.
 */
#ifndef _INIX_IOSTAT_H_
#define _INIX_IOSTAT_H_

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <inix/proto.h>

static inline struct io_stat io_stat_of(const struct stat *st)
{
	return (struct io_stat){
		.dev = st->st_dev, .ino = st->st_ino, .mode = st->st_mode,
		.nlink = st->st_nlink, .uid = st->st_uid, .gid = st->st_gid,
		.rdev = st->st_rdev, .size = st->st_size, .blksize = st->st_blksize,
		.blocks = st->st_blocks, .atime = st->st_atime, .mtime = st->st_mtime,
		.ctime = st->st_ctime,
	};
}

static inline struct io_statvfs io_statvfs_of(const struct statvfs *sv)
{
	return (struct io_statvfs){
		.bsize = sv->f_bsize, .frsize = sv->f_frsize, .blocks = sv->f_blocks,
		.bfree = sv->f_bfree, .bavail = sv->f_bavail, .files = sv->f_files,
		.ffree = sv->f_ffree, .favail = sv->f_favail, .fsid = sv->f_fsid,
		.flag = sv->f_flag, .namemax = sv->f_namemax,
	};
}

#endif
