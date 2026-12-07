/* Directory reading on top of FILE_READDIR, which returns entries in batches. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include "fd.h"

struct __DIR {
	int fd;
	uint64_t cookie;        /* where the next batch starts */
	size_t pos, len;        /* unread part of buf */
	bool eof;
	struct dirent ent;
	char buf[4096] __attribute__((aligned(8)));
};

DIR *fdopendir(int fd)
{
	if (!__fd_get(fd)) {
		errno = EBADF;
		return NULL;
	}
	DIR *d = calloc(1, sizeof(*d));
	if (d)
		d->fd = fd;
	return d;
}

DIR *opendir(const char *path)
{
	int fd = open(path, O_RDONLY | O_DIRECTORY);
	if (fd < 0)
		return NULL;
	DIR *d = fdopendir(fd);
	if (!d)
		close(fd);
	return d;
}

static bool fill(DIR *d)
{
	struct ofile *of = __fd_get(d->fd);
	if (!of || of->type != OF_FILE) {
		errno = EBADF;
		return false;
	}
	struct ipc_msg m = { .tag = FILE_READDIR, .w = { d->cookie, sizeof(d->buf) },
			     .rbuf = d->buf, .rmax = sizeof(d->buf) };
	long r = ipc_call(of->handle, &m);
	if (r == 0)
		r = m.w[0];
	if (r >= 0 && (m.tag & IPC_TAG_TRUNCATED))
		r = -EIO;               /* the server ignored our limit */
	if (r < 0) {
		errno = -r;
		return false;
	}
	d->pos = 0;
	d->len = m.rlen;
	d->cookie = m.w[1];
	if (d->len == 0)
		d->eof = true;
	return d->len > 0;
}

struct dirent *readdir(DIR *d)
{
	if (d->pos >= d->len && (d->eof || !fill(d)))
		return NULL;
	const struct io_dirent *e = (const void *)(d->buf + d->pos);
	d->pos += e->reclen;
	d->ent.d_ino = e->ino;
	d->ent.d_type = e->type;
	memcpy(d->ent.d_name, e->name, e->namelen);
	d->ent.d_name[e->namelen] = '\0';
	return &d->ent;
}

void rewinddir(DIR *d)
{
	d->cookie = 0;
	d->pos = d->len = 0;
	d->eof = false;
}

int closedir(DIR *d)
{
	int r = close(d->fd);
	free(d);
	return r;
}

int dirfd(DIR *d)
{
	return d->fd;
}
