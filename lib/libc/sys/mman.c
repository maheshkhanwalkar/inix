/* Memory mappings and memory objects as descriptors (see <sys/mman.h>). */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <inix/sys.h>
#include "../gen/fd.h"

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	long r;
	if (!len || (flags & (MAP_SHARED | MAP_PRIVATE)) == 0 ||
	    (flags & (MAP_SHARED | MAP_PRIVATE)) == (MAP_SHARED | MAP_PRIVATE)) {
		errno = EINVAL;
		return MAP_FAILED;
	}
	void *at = flags & MAP_FIXED ? addr : NULL;     /* (a hint is not taken) */
	if (flags & MAP_ANONYMOUS) {
		r = sys_vm_alloc(at, len, prot);
	} else {
		struct ofile *of = __fd_get(fd);
		if (!of || of->type != OF_MEMOBJ)
			r = -(of ? ENODEV : EBADF);
		else if (!(flags & MAP_SHARED) || at)
			r = -EINVAL;    /* no copy on write, no fixed address */
		else if (!of->handle)
			r = -ENXIO;     /* empty: no ftruncate yet */
		else
			r = sys_vm_map_obj(of->handle, off, len, prot & (PROT_READ | PROT_WRITE));
	}
	if (r < 0) {
		errno = -r;
		return MAP_FAILED;
	}
	return (void *)r;
}

int munmap(void *addr, size_t len)
{
	return __seterr(sys_vm_free(addr, len));
}

int memfd_create(const char *name, unsigned flags)
{
	(void)name;
	if (flags & ~(MFD_CLOEXEC | MFD_ALLOW_SEALING))
		return __seterr(-EINVAL);
	struct ofile *of = __ofile_new(OF_MEMOBJ, 0, O_RDWR);
	if (!of)
		return __seterr(-ENOMEM);
	int fd = __fd_install(of, 0);
	if (fd < 0)
		free(of);
	return __seterr(fd);
}

/* ftruncate of a memfd: make the object, or make it longer. */
int __memfd_truncate(struct ofile *of, off_t len)
{
	if (len < 0)
		return -EINVAL;
	if (!of->handle) {
		if (len == 0)
			return 0;
		long h = sys_memobj_create(len);
		if (h < 0)
			return h;
		of->handle = h;
		return 0;
	}
	long size = sys_memobj_size(of->handle);
	if (size >= 0 && (len + 4095) / 4096 * 4096 < size)
		return -EINVAL;         /* (it never shrinks) */
	return sys_memobj_resize(of->handle, len);
}
