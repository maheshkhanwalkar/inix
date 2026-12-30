/*
 * ioctls over IPC (Inix specific): how the C library carries Linux's
 * device interfaces (DRM's, evdev's, ALSA's) to the drivers serving
 * them, processes, and how a driver takes them apart.
 *
 * A request is a FILE_IOCTL with the request in w0.  Its argument, a
 * struct of _IOC_SIZE bytes, goes as bulk data if _IOC_WRITE, and comes
 * back as the reply's if _IOC_READ.  A request without one (_IO) sends
 * the argument itself, in w1.  Some structs point at arrays, which mean
 * nothing in the driver, so the arrays travel too, after the struct,
 * as the table (lib/libc/syscall/ioctl.c) says for each request:
 *
 *  - an array going to the driver (IOC_IN), its length taken from the
 *    struct, follows the struct in the request;
 *  - an array coming back (IOC_OUT) has its length in the struct say
 *    how much room there is.  The driver sets the length to how many it
 *    has, as Linux's do, and puts as many as there is room for, the
 *    lesser of the two, after the struct in the reply.  The library
 *    copies them to where the pointer points (not if it is 0: a
 *    program asking only how many);
 *  - an array may be the struct's own tail rather than pointed at
 *    (IOC_TAIL: a flexible array member), in the program's memory
 *    right after the struct;
 *  - an element may be a frame of audio (IOC_UNIT), whose size the
 *    driver said when the format was set (an entry with IOCD_UNIT:
 *    the reply's w2), and the file keeps.
 *
 * Arrays follow in the table's order, the struct before them and each
 * of them padded to 8 bytes (so that each is aligned).  The pointers
 * themselves are left as they are; the driver ignores them.  Everything
 * must fit in IPC_MAX_BULK each way (else E2BIG), but for frames: as
 * many go as fit, the rest left for the program to send again, as
 * ALSA's transfers may be done in part.
 *
 * A request that may wait (an ALSA write with no room yet) has
 * IO_NOWAIT in w2 if the file is O_NONBLOCK, and then fails with
 * EAGAIN instead.
 *
 * Linux's direction bits are not always the truth: some _IOR requests
 * read the struct too, and some _IOW ones write it back.  Their entries
 * say so (IOCD_SEND, IOCD_RETURN).
 */
#ifndef _INIX_IOCTL_H_
#define _INIX_IOCTL_H_

#include <stddef.h>
#include <stdint.h>

struct ipc_msg;

/* An array's flags. */
#define IOC_IN          0x01    /* to the driver */
#define IOC_OUT         0x02    /* back from it */
#define IOC_SIZE_T      0x04    /* the length is a size_t (else a __u32) */
#define IOC_SUM         0x08    /* the length is the sum of the __u32s of array 'count' */
#define IOC_FIXED       0x10    /* the length is 'count' itself (a pointer to one value) */
#define IOC_TAIL        0x20    /* not pointed at: right after the struct ('ptr' unused) */
#define IOC_UNIT        0x40    /* an element is the file's unit (an audio frame): 'size' unused */

struct ioc_array {
	uint16_t ptr;           /* offset of its pointer (a __u64) in the struct */
	uint16_t count;         /* offset of its length, in elements (or see SUM, FIXED) */
	uint16_t size;          /* of an element, in bytes */
	uint16_t flags;
};

/* A request's flags. */
#define IOCD_SEND       0x1     /* the struct goes to the driver, _IOR or not */
#define IOCD_RETURN     0x2     /* ... and comes back, _IOW or not */
#define IOCD_UNIT       0x4     /* the reply's w2 is the file's unit from now on */

#define IOC_MAX_ARRAYS  4

struct ioc_desc {
	unsigned long request;
	uint8_t narrays;
	uint8_t flags;
	struct ioc_array a[IOC_MAX_ARRAYS];
};

/* What a request carries beyond _IOC's own: its arrays; NULL if nothing. */
const struct ioc_desc *ioc_find(unsigned long request);

/* Whether a request goes to the driver as bulk, and comes back. */
int ioc_sends(unsigned long request, const struct ioc_desc *d);
int ioc_returns(unsigned long request, const struct ioc_desc *d);

/*
 * How many elements array i of the struct arg has: its length, or for
 * IOC_SUM the sum of the elements of the array it names, an earlier
 * one, which is at data[count].  -1 if more than could be sent.
 */
long ioc_count(const struct ioc_desc *d, unsigned i, const void *arg,
	       const void *const data[], size_t unit);

/* Set array i's length in the struct. */
void ioc_set_count(const struct ioc_desc *d, unsigned i, void *arg, size_t n);

/* An element's size: its own, or the file's unit. */
static inline size_t ioc_elem_size(const struct ioc_desc *d, unsigned i, size_t unit)
{
	return d->a[i].flags & IOC_UNIT ? unit : d->a[i].size;
}

#define IOC_ALIGN(n) (((n) + 7) & ~(size_t)7)

/*
 * The driver's side.  A request taken apart: the struct (arg, room for
 * IOC_ARG_MAX bytes), the arrays given (in[i], len[i] elements), and
 * room for those given back (out[i], len[i] elements; see ioc_put).
 */
#define IOC_ARG_MAX 2048            /* (ALSA's snd_ctl_elem_value: 1224 bytes) */

struct ioc_req {
	unsigned long request;
	size_t size;                    /* _IOC_SIZE */
	size_t unit;                    /* the file's (IOC_UNIT), as the driver said */
	const struct ioc_desc *d;
	const void *in[IOC_MAX_ARRAYS];
	void *out[IOC_MAX_ARRAYS];
	long len[IOC_MAX_ARRAYS];
	char *outbuf;                   /* the reply's bulk, where out[] point */
	size_t outmax;
	_Alignas(8) char arg[IOC_ARG_MAX];
};

/*
 * Take FILE_IOCTL req (its bulk data buf) apart into io, the arrays
 * coming back to be put in outbuf (outmax bytes), with the driver's
 * unit for the file: 0, or -errno (EINVAL: too short; E2BIG: too
 * large; ENOTTY: a struct larger than IOC_ARG_MAX).
 */
long ioc_unpack(struct ioc_req *io, const struct ipc_msg *req, const void *buf,
		size_t unit, char *outbuf, size_t outmax);

/* Give array i back: n elements, as many as there is room for, and the length n. */
void ioc_put(struct ioc_req *io, unsigned i, const void *elems, size_t n);

/* The reply's bulk data, in outbuf: the struct, then the arrays given back; its length. */
size_t ioc_pack(struct ioc_req *io);

#endif
