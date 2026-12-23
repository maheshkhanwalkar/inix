/*
 * Memory mappings (POSIX), for programs.
 *
 * mmap maps anonymous memory, or a memory object (<sys/memobj.h>) that a
 * descriptor from memfd_create names: shared memory that can be given to
 * another process (fd_handle() is the handle to send).  A memfd starts
 * empty, ftruncate gives it its size and may make it longer, never
 * shorter (the object only grows).  munmap removes a whole mapping, as
 * mmap made it.  MAP_PRIVATE of a memfd (copy on write) is not there.
 */
#ifndef _SYS_MMAN_H_
#define _SYS_MMAN_H_

#include <sys/types.h>
#include <sys/syscall.h>        /* PROT_READ, PROT_WRITE, PROT_EXEC */

#define PROT_NONE       0x0

#define MAP_SHARED      0x01
#define MAP_PRIVATE     0x02
#define MAP_FIXED       0x10
#define MAP_ANONYMOUS   0x20
#define MAP_ANON        MAP_ANONYMOUS
#define MAP_FAILED      ((void *)-1)

#define MFD_CLOEXEC     0x1
#define MFD_ALLOW_SEALING 0x2   /* (accepted; there are no seals) */

#ifndef _KERNEL
void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off);
int munmap(void *addr, size_t len);
int memfd_create(const char *name, unsigned flags);
#endif

#endif
