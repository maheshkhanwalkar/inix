/*
 * Memory: mmap, munmap, mprotect, brk, mremap, madvise, memfd_create.
 *
 * Anonymous memory and memfds (memory objects, shared) map directly; a
 * private mapping of another file is a copy of its contents, which is
 * what it would be once written to anyway.  There is no program break:
 * malloc maps what it needs.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/sys.h>
#include "fd.h"
#include "lx.h"

#define PAGE 4096ul

/* Anonymous memory, at 'at' if not NULL (MAP_FIXED: replacing what is there). */
static long alloc_at(void *at, size_t len, int prot)
{
	if (at)
		sys_vm_free(at, len);
	return sys_vm_alloc(at, len, prot);
}

/* Map [off, off + len) of a served file, if its server keeps it in memory (FILE_MAP). */
static long file_map(struct ofile *of, off_t off, size_t len, int prot)
{
	struct ipc_msg m = { .tag = FILE_MAP, .w = { off, len, prot & (PROT_READ | PROT_WRITE) } };
	long r = ipc_rpc(of->handle, &m);
	if (r < 0)
		return r;
	if (!(m.tag & IPC_TAG_HANDLE))
		return -EIO;
	r = sys_vm_map_obj(m.w[3], m.w[1], len, prot & (PROT_READ | PROT_WRITE));
	sys_handle_close(m.w[3]);       /* (the mapping keeps it) */
	return r;
}

long lx_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	int type = flags & MAP_TYPE;
	void *at = flags & MAP_FIXED ? addr : NULL;     /* (a hint is not taken) */
	long r;

	if (!len || (type != MAP_SHARED && type != MAP_PRIVATE && type != MAP_SHARED_VALIDATE) ||
	    off % PAGE || ((flags & MAP_FIXED) && (uintptr_t)addr % PAGE))
		return -EINVAL;
	prot &= PROT_READ | PROT_WRITE | PROT_EXEC;
	if ((flags & MAP_ANONYMOUS) && type != MAP_PRIVATE && !at) {
		/* Shared with the children we fork: a memory object of its own. */
		long h = sys_memobj_create((len + PAGE - 1) / PAGE * PAGE, 0);
		if (h < 0)
			return h;
		r = sys_vm_map_obj(h, 0, len, prot & (PROT_READ | PROT_WRITE));
		sys_handle_close(h);    /* (the mapping keeps it) */
		return r;
	}
	if (flags & MAP_ANONYMOUS)
		return alloc_at(at, len, prot);         /* (shared at a fixed place: not) */

	struct ofile *of = fd_get(fd);
	if (!of)
		return -EBADF;
	if (of->type == OF_FILE && type != MAP_PRIVATE && !at &&
	    (r = file_map(of, off, len, prot)) != -ENOSYS) {
		/* (memory the file's server keeps: a device's) */
	} else if (of->type == OF_MEMOBJ) {
		if (type == MAP_PRIVATE || at)
			r = -EINVAL;    /* no copy on write, no fixed address */
		else if (!of->handle)
			r = -ENXIO;     /* empty: no ftruncate yet */
		else
			r = sys_vm_map_obj(of->handle, off, len, prot & (PROT_READ | PROT_WRITE));
	} else if (of->type == OF_FILE && (type == MAP_PRIVATE || !(prot & PROT_WRITE))) {
		/*
		 * A copy of the file: private, or shared but read only, where
		 * it differs only in not seeing later changes (musl maps time
		 * zone files so).
		 */
		r = alloc_at(at, len, PROT_READ | PROT_WRITE | (prot & PROT_EXEC));
		for (size_t done = 0; r >= 0 && done < len; ) {
			long n = lx_pread64(fd, (char *)r + done, len - done, off + done);
			if (n < 0) {
				sys_vm_free((void *)r, len);
				r = n;
			}
			if (n <= 0)
				break;  /* (past the end: zeroes) */
			done += n;
		}
		if (r >= 0 && (prot & (PROT_READ | PROT_WRITE)) != (PROT_READ | PROT_WRITE))
			sys_vm_protect((void *)r, len, prot);
	} else {
		r = -ENODEV;
	}
	of_put(of);
	return r;
}

long lx_munmap(void *addr, size_t len)
{
	if ((uintptr_t)addr % PAGE || !len)
		return -EINVAL;
	return sys_vm_free(addr, (len + PAGE - 1) & ~(PAGE - 1));
}

long lx_mprotect(void *addr, size_t len, int prot)
{
	if ((uintptr_t)addr % PAGE)
		return -EINVAL;
	return sys_vm_protect(addr, len, prot & (PROT_READ | PROT_WRITE | PROT_EXEC));
}

long lx_brk(void *end)
{
	return 0;       /* "the break is at 0, and stays there" */
}

long lx_madvise(void *addr, size_t len, int advice)
{
	return 0;       /* advice taken, and ignored */
}

long lx_memfd_create(const char *name, unsigned flags)
{
	if (flags & ~(MFD_CLOEXEC | MFD_ALLOW_SEALING))
		return -EINVAL;
	return fd_install(of_new(OF_MEMOBJ, 0, O_RDWR), 0, flags & MFD_CLOEXEC);
}

/* ftruncate of a memfd: make the object, or make it longer. */
long memfd_truncate(struct ofile *of, off_t len)
{
	if (!of->handle) {
		if (len == 0)
			return 0;
		long h = sys_memobj_create(len, 0);
		if (h < 0)
			return h;
		of->handle = h;
		return 0;
	}
	long size = sys_memobj_size(of->handle);
	if (size >= 0 && (len + PAGE - 1) / PAGE * PAGE < (unsigned long)size)
		return -EINVAL;         /* (it never shrinks) */
	return sys_memobj_resize(of->handle, len);
}
