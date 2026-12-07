/*
 * Basic types, shared by the kernel and user space (as in BSD, this file
 * is the user's <sys/types.h> as well).
 */
#ifndef _SYS_TYPES_H_
#define _SYS_TYPES_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/cdefs.h>

typedef uint64_t paddr_t;   /* physical address */
typedef uintptr_t vaddr_t;  /* virtual address */

/* POSIX types. */
typedef int64_t  ssize_t;
typedef int64_t  off_t;
typedef int32_t  pid_t;
typedef uint32_t uid_t;
typedef uint32_t gid_t;
typedef uint32_t mode_t;
typedef uint64_t ino_t;
typedef uint64_t dev_t;
typedef uint32_t nlink_t;
typedef int64_t  blksize_t;
typedef int64_t  blkcnt_t;
typedef int64_t  time_t;
typedef int64_t  suseconds_t;
typedef uint32_t useconds_t;

#endif
