/*
 * Claiming block devices (BLK_CLAIM, <inix/proto.h>), for whoever
 * writes a file system: file system servers, mkfs, fsck.
 */
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>

int blk_claim(int handle)
{
	struct ipc_msg m = { .tag = BLK_CLAIM };
	long r = ipc_rpc(handle, &m);
	if (r < 0)
		return r;
	return m.tag & IPC_TAG_HANDLE ? (int)m.w[3] : -EIO;
}

int blk_claim_fd(int fd)
{
	int h = fd_handle(fd), flags = fcntl(fd, F_GETFL);
	if (h < 0 || flags < 0)
		return h < 0 ? h : -errno;
	int c = blk_claim(h);
	if (c < 0)
		return c;
	int nfd = handle_open(c, flags & O_ACCMODE);
	if (nfd < 0) {
		sys_handle_close(c);
		return nfd;
	}
	int r = dup2(nfd, fd) < 0 ? -errno : 0;
	close(nfd);
	return r;
}
