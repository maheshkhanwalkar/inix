/*
 * Memory: mmap, munmap, mremap, mprotect, brk, madvise, memfd_create.
 *
 * Anonymous memory and memfds (memory objects, shared) map directly,
 * and a private mapping of a memfd is the kernel's copy on write; a
 * private mapping of another file is a copy of its contents, which is
 * what it would be once written to anyway.  Where the file's server
 * gives its contents as a memory object (FILE_MAP_COPY: a disk file's),
 * the copy is the kernel's, copy on write (vm_map_copy), and the pages
 * not written are shared with everyone mapping the file: programs'
 * text, libraries.  Otherwise it is read in.  There is no program
 * break: malloc maps what it needs.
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

/*
 * MAP_FIXED replaces what is mapped at 'at' in the same system call
 * (VM_REPLACE): unmapped first with vm_free, the place would be a hole
 * that another thread's mmap (malloc's) could take before the new
 * mapping came, which would then fail; the dynamic linker, mapping a
 * library's segments into the room it reserved, would give that room
 * back, the other thread's memory with it.
 *
 * A kernel from before VM_REPLACE refuses it (EINVAL): one still
 * running after sysupgrade put this libc in, until the reboot.  Then it
 * is done the old way, unmapped first, from then on.
 */
static bool no_replace;

static int replace(void *at)
{
	return at && !no_replace ? VM_REPLACE : 0;
}

/* Was r a refusal of VM_REPLACE, perhaps?  Then 'at' is unmapped, to try again without. */
static bool refused(long r, void *at, size_t len)
{
	if (r != -EINVAL || !at || no_replace)
		return false;
	sys_vm_free(at, len);
	return true;
}

/* (... and if that worked, it was.) */
static long without(long r)
{
	if (r >= 0)
		no_replace = true;
	return r;
}

/* Anonymous memory, at 'at' if not NULL (MAP_FIXED: replacing what is there). */
static long alloc_at(void *at, size_t len, int prot)
{
	long r = sys_vm_alloc(at, len, prot | replace(at));
	if (refused(r, at, len))
		r = without(sys_vm_alloc(at, len, prot));
	return r;
}

/* A copy of [off, off + len) of object h, copy on write, at 'at' if not NULL (as alloc_at). */
static long copy_at(int h, off_t off, size_t len, int prot, void *at)
{
	long r = sys_vm_map_copy(h, off, len, prot | replace(at), at);
	if (refused(r, at, len))
		r = without(sys_vm_map_copy(h, off, len, prot, at));
	return r;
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

/*
 * A copy of [off, off + len) of a file, copy on write, at 'at' if not
 * NULL: if the file's server gives its contents as an object (else
 * -ENOSYS, or another error: it is read in instead).
 */
static long file_copy(struct ofile *of, void *at, off_t off, size_t len, int prot)
{
	struct ipc_msg m = { .tag = FILE_MAP, .w = { off, len, PROT_READ | FILE_MAP_COPY } };
	long r = ipc_rpc(of->handle, &m);
	if (r < 0)
		return r;
	if (!(m.tag & IPC_TAG_HANDLE))
		return -EIO;
	r = copy_at(m.w[3], m.w[1], len, prot, at);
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
		if (!of->handle)
			r = -ENXIO;     /* empty: no ftruncate yet */
		else if (type == MAP_PRIVATE)
			r = copy_at(of->handle, off, len, prot, at);
		else if (at)
			r = -EINVAL;    /* (shared, no fixed address) */
		else if ((prot & PROT_WRITE) && (of_flags(of) & O_ACCMODE) == O_RDONLY)
			r = -EACCES;
		else
			r = sys_vm_map_obj(of->handle, off, len, prot & (PROT_READ | PROT_WRITE));
	} else if (of->type == OF_FILE && (type == MAP_PRIVATE || !(prot & PROT_WRITE)) &&
		   (r = file_copy(of, at, off, len, prot)) >= 0) {
		/*
		 * A copy of the file: private, or shared but read only, where
		 * it differs only in not seeing later changes (musl maps time
		 * zone files so).  The kernel's, of the object the server gave.
		 */
	} else if (of->type == OF_FILE && (type == MAP_PRIVATE || !(prot & PROT_WRITE))) {
		/* The same, read in (a server with no object to give). */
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

/*
 * mremap: shorter, or longer by moving (MREMAP_MAYMOVE), which only a
 * shared mapping of a memfd may (Wayland's pools); anything else fails
 * to grow (ENOMEM), and the caller copies (musl's realloc does).  Where
 * nothing is mapped it fails with EFAULT, as on Linux, growing in place
 * too: musl's pthread_getattr_np finds the bottom of the main thread's
 * stack so, a page at a time, until it does (SpiderMonkey asks).
 */
long lx_mremap(void *old, size_t oldlen, size_t newlen, int flags, void *new)
{
	if (flags & ~MREMAP_MAYMOVE)
		return -EINVAL;         /* (MREMAP_FIXED, MREMAP_DONTUNMAP: not) */
	if (newlen > oldlen && !(flags & MREMAP_MAYMOVE)) {
		long r = sys_vm_remap(old, oldlen, oldlen);     /* (mapped?) */
		return r < 0 ? r : -ENOMEM;                     /* (in place: not) */
	}
	return sys_vm_remap(old, oldlen, newlen);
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

/*
 * MADV_DONTNEED frees the pages, which read as zeroes when next touched
 * (a memfd's, shared, stay: they are the memfd's), as on Linux,
 * where allocators (jemalloc's) count on it; MADV_FREE, which may do
 * either, does the same.  The rest is advice, taken and ignored.  (A
 * private mapping of a file that is not a memfd is a copy, and reads
 * as zeroes after, where Linux would read the file again.)
 */
long lx_madvise(void *addr, size_t len, int advice)
{
	if ((uintptr_t)addr % PAGE)
		return -EINVAL;
	if (advice == MADV_DONTNEED || advice == MADV_FREE)
		return len ? sys_vm_discard(addr, len) : 0;
	return 0;
}

/*
 * A memfd is a memory object, made at its first ftruncate (or write),
 * whose size is a whole number of pages.  It grows, never shrinks: so
 * F_SEAL_SHRINK is always in force, and F_GET_SEALS says so.  The other
 * seals are the open file's, which dup and fork share but which do not
 * go with the object when it is passed on: F_SEAL_GROW and F_SEAL_SEAL
 * hold here.  F_SEAL_WRITE and F_SEAL_FUTURE_WRITE cannot: the kernel
 * cannot take back writable mappings (EINVAL).  Passing a read-only
 * handle (an O_RDONLY open file's) is how to give one out that cannot
 * write.
 */
long lx_memfd_create(const char *name, unsigned flags)
{
	if (flags & ~(MFD_CLOEXEC | MFD_ALLOW_SEALING))
		return -EINVAL;
	struct ofile *of = of_new(OF_MEMOBJ, 0, O_RDWR);
	if (of && !(flags & MFD_ALLOW_SEALING))
		of->seals = F_SEAL_SEAL;        /* (none may be added) */
	return fd_install(of, 0, flags & MFD_CLOEXEC);
}

/* The memfd's size (0: empty, no object yet), or -errno. */
static long memfd_size(struct ofile *of)
{
	return of->handle ? sys_memobj_size(of->handle) : 0;
}

/* Make the memfd hold len bytes at least, its object made if need be. */
static long memfd_grow(struct ofile *of, off_t len)
{
	long size = memfd_size(of);
	if (size < 0 || len <= size)
		return size < 0 ? size : 0;
	if (__atomic_load_n(&of->seals, __ATOMIC_RELAXED) & F_SEAL_GROW)
		return -EPERM;
	if (of->handle)
		return sys_memobj_resize(of->handle, len);
	long h = sys_memobj_create(len, 0);
	if (h < 0)
		return h;
	/* (Two threads at once: one object kept, the other's dropped.) */
	if (!__atomic_compare_exchange_n(&of->handle, &(int){ 0 }, (int)h, false,
					 __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
		sys_handle_close(h);
		return memfd_grow(of, len);
	}
	return 0;
}

/* ftruncate of a memfd: make the object, or make it longer. */
long memfd_truncate(struct ofile *of, off_t len)
{
	long size = memfd_size(of);
	if (size >= 0 && (len + PAGE - 1) / PAGE * PAGE < (unsigned long)size)
		return -EINVAL;         /* (it never shrinks) */
	return memfd_grow(of, len);
}

/* fallocate of a memfd: as ftruncate to make it longer, else nothing. */
long memfd_allocate(struct ofile *of, int mode, off_t off, off_t len)
{
	if (mode & FALLOC_FL_KEEP_SIZE)
		return 0;       /* (its memory is all there anyway) */
	return memfd_grow(of, off + len);
}

/*
 * read or write (and pread, pwrite) of a memfd, at *off; a write with
 * *off < 0 at the end (O_APPEND), which *off becomes.  Writing past the
 * end makes it longer.
 */
long memfd_rw(struct ofile *of, void *buf, size_t n, off_t *offp, bool writing)
{
	long r, size = memfd_size(of);
	off_t off = *offp;
	if (size < 0)
		return size;
	if (writing) {
		if ((of_flags(of) & O_ACCMODE) == O_RDONLY)
			return -EBADF;
		if (off < 0)
			*offp = off = size;
		if (!n)
			return 0;
		if ((r = memfd_grow(of, off + n)) < 0 ||
		    (r = sys_memobj_write(of->handle, off, buf, n, 0)) < 0)
			return r;
		return n;
	}
	if ((of_flags(of) & O_ACCMODE) == O_WRONLY)
		return -EBADF;
	if (size <= off)
		return 0;       /* (at the end) */
	if (n > (size_t)(size - off))
		n = size - off;
	if (!n)
		return 0;
	r = sys_memobj_read(of->handle, off, buf, n);
	return r < 0 ? r : (long)n;
}

/* fcntl's F_ADD_SEALS and F_GET_SEALS: -EINVAL if not a memfd. */
long memfd_seals(struct ofile *of, int cmd, unsigned seals)
{
	if (of->type != OF_MEMOBJ)
		return -EINVAL;
	unsigned have = __atomic_load_n(&of->seals, __ATOMIC_RELAXED);
	if (cmd == F_GET_SEALS)
		return have | F_SEAL_SHRINK;
	if (seals & ~(F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW))
		return -EINVAL;         /* (F_SEAL_WRITE: see above) */
	if ((of_flags(of) & O_ACCMODE) == O_RDONLY)
		return -EPERM;
	while (!(have & F_SEAL_SEAL)) {
		if (__atomic_compare_exchange_n(&of->seals, &have, have | seals, false,
						__ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
			return 0;
	}
	return -EPERM;
}
