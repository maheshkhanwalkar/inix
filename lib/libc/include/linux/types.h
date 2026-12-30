/*
 * <linux/types.h>, for headers written for Linux's (DRM's, contrib/drm):
 * the fixed-size integer names they use, the kernel's longs and times
 * (a futex's timeout, as GLib passes it), the size of a long, and the
 * markings of a type for Linux's checker (sparse), which mean nothing
 * to a compiler.
 */
#ifndef _LINUX_TYPES_H
#define _LINUX_TYPES_H

#include <stddef.h>
#include <stdint.h>

typedef int8_t __s8;
typedef uint8_t __u8;
typedef int16_t __s16;
typedef uint16_t __u16;
typedef int32_t __s32;
typedef uint32_t __u32;
typedef int64_t __s64;
typedef uint64_t __u64;

/* Little and big endian values, as devices define them. */
typedef uint16_t __le16;
typedef uint16_t __be16;
typedef uint32_t __le32;
typedef uint32_t __be32;
typedef uint64_t __le64;
typedef uint64_t __be64;

typedef size_t __kernel_size_t;
typedef long __kernel_long_t;
typedef unsigned long __kernel_ulong_t;
typedef long __kernel_time_t;
typedef long __kernel_old_time_t;
typedef long __kernel_off_t;
typedef int __kernel_pid_t;

/* (Values of a type not to be mixed with others': ALSA's.) */
#ifndef __bitwise
#define __bitwise
#endif
#ifndef __force
#define __force
#endif

/* (<asm/bitsperlong.h>'s, on Linux, which its headers test.) */
#ifndef __BITS_PER_LONG
#define __BITS_PER_LONG (__SIZEOF_LONG__ * 8)
#endif

#endif
