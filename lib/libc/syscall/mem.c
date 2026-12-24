/*
 * Memory: mmap, munmap, mprotect, brk, mremap, madvise, memfd_create.
 *
 * Anonymous memory and memfds (memory objects, shared) map directly; a
 * private mapping of another file is a copy of its contents, which is
 * what it would be once written to anyway.  Inix maps and unmaps whole
 * regions only, and never changes their protection, so munmap must
 * name what mmap made and mprotect says it cannot.  Anonymous memory is
 * therefore always readable and writable: musl maps memory PROT_NONE
 * to make it usable later, and when mprotect fails with ENOSYS takes it
 * to be usable already (as on a machine without an MMU).  Its threads'
 * stacks just have no guard page.  There is no program break: malloc
 * maps what it needs.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <inix/sys.h>
#include "fd.h"
#include "lx.h"

#define PAGE 4096ul

long lx_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	int type = flags & MAP_TYPE;
	void *at = flags & MAP_FIXED ? addr : NULL;     /* (a hint is not taken) */
	long r;

	if (!len || (type != MAP_SHARED && type != MAP_PRIVATE && type != MAP_SHARED_VALIDATE) ||
	    off % PAGE || ((flags & MAP_FIXED) && (uintptr_t)addr % PAGE))
		return -EINVAL;
	prot &= PROT_READ | PROT_WRITE | PROT_EXEC;
	if (flags & MAP_ANONYMOUS)
		return sys_vm_alloc(at, len, prot | PROT_READ | PROT_WRITE);

	struct ofile *of = fd_get(fd);
	if (!of)
		return -EBADF;
	if (of->type == OF_MEMOBJ) {
		if (type == MAP_PRIVATE || at)
			r = -EINVAL;    /* no copy on write, no fixed address */
		else if (!of->handle)
			r = -ENXIO;     /* empty: no ftruncate yet */
		else
			r = sys_vm_map_obj(of->handle, off, len, prot & (PROT_READ | PROT_WRITE));
	} else if (of->type == OF_FILE && type == MAP_PRIVATE) {
		r = sys_vm_alloc(at, len, PROT_READ | PROT_WRITE | (prot & PROT_EXEC));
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
	return -ENOSYS;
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
		long h = sys_memobj_create(len);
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
