/* Files as memory objects, to copy (filemap.c), for fs.c. */
#ifndef _LIBFS_FILEMAP_H_
#define _LIBFS_FILEMAP_H_

#include <stdint.h>
#include <inix/fs.h>
#include <inix/ipc.h>

/*
 * FILE_MAP with FILE_MAP_COPY on a node: a read-only handle to the
 * object of its contents in the reply, and where off is in it.
 * Returns 0, or -errno (-ENOSYS: the caller copies the file instead).
 */
long fs_map_copy(const struct fs_ops *ops, struct fs_node *node, uint64_t off,
		 struct ipc_msg *reply);

/* The node was written or truncated: its object, if any, is not given again. */
void fs_map_retire(const struct fs_ops *ops, struct fs_node *node);

#endif
