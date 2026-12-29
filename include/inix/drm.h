/*
 * DRM over IPC: how the C library carries Linux's graphics driver
 * interface (contrib/drm: <drm/drm.h>, <drm/drm_mode.h>) to a graphics
 * driver, a process (share/doc/drivers.md, 17.9).
 *
 * A program opens /dev/dri/card0, which the driver serves, and makes
 * its ioctls as on Linux.  Each is a FILE_IOCTL with the request in w0
 * and the argument, a struct, as bulk data (if _IOC_WRITE); the reply's
 * bulk data is the struct back (if _IOC_READ).  Many of the structs
 * point at arrays: the resources' ids, a connector's modes, a
 * property's values.  A pointer means nothing in the driver, so the
 * arrays travel too, after the struct, as the table below says for
 * each request:
 *
 *  - an array going to the driver (DRM_IPC_IN), its length taken from
 *    the struct, follows the struct in the request;
 *  - an array coming back (DRM_IPC_OUT) has its length in the struct
 *    say how much room there is.  The driver sets the length to how
 *    many it has, as Linux's does, and puts as many as there is room
 *    for, the lesser of the two, after the struct in the reply.  The
 *    library copies them to where the pointer points (not if it is 0:
 *    a program asking only how many).
 *
 * Arrays follow in the table's order, the struct before them and each
 * of them padded to 8 bytes (so that each is aligned).  The
 * pointers themselves are left as they are; the driver ignores them.
 * Everything must fit in IPC_MAX_BULK each way (else E2BIG).
 *
 * The table has the drivers' own requests too: virtio-gpu's
 * (<drm/virtgpu_drm.h>).
 *
 * mmap of a buffer (DRM_IOCTL_MODE_MAP_DUMB's offset) is FILE_MAP: the
 * driver gives the buffer's memory object.
 *
 * Inix's own, at the top of the requests Linux leaves to drivers: the
 * console's client.  The console (servers/console) draws its terminals
 * on the card while no program is the master, as Linux's fbcon does.
 * It opens card0 as root and says so (DRM_IOCTL_INIX_CONSOLE); its file
 * is then never the master, but may set modes whenever there is none.
 * It reads two events of its own, of types in the range Linux leaves
 * to drivers (which libdrm's drmHandleEvent passes over): when a master
 * comes or goes, and when the outputs change (connected, their modes).
 * And the card's PCI function (DRM_IOCTL_INIX_PCIINFO, as OpenBSD's
 * DRM_IOCTL_GET_PCIINFO), which libdrm's drmGetDevice2 asks for where
 * Linux's reads /sys: on the render node too.
 *
 * A built-in panel's backlight (DRM_IOCTL_INIX_BACKLIGHT, which Linux
 * has in /sys/class/backlight): its brightness, 0 to max (the driver's
 * steps), of a connector's display.  Anyone may ask; root and the
 * master may set it (set 1).  ENODEV: the connector has none.
 *
 * The mode a user chose for an output (DRM_IOCTL_INIX_USER_MODE, as
 * Linux's video= option, root's alone): of the connector's modes, the
 * one of that size and rate (0: the highest it has) is marked
 * DRM_MODE_TYPE_USERDEF, which the console takes before the preferred,
 * as Linux's fbcon does; a width of 0 forgets it.  It is kept while the
 * output is not connected, for when it is (EINVAL: it is, and has no
 * such mode).
 */
#ifndef _INIX_DRM_H_
#define _INIX_DRM_H_

#include <stddef.h>
#include <stdint.h>
#include <drm/drm.h>

#define DRM_IOCTL_INIX_CONSOLE  DRM_IO(DRM_COMMAND_END - 1)
#define DRM_IOCTL_INIX_PCIINFO  DRM_IOR(DRM_COMMAND_END - 2, struct drm_inix_pciinfo)
#define DRM_IOCTL_INIX_BACKLIGHT DRM_IOWR(DRM_COMMAND_END - 3, struct drm_inix_backlight)

#define DRM_IOCTL_INIX_USER_MODE DRM_IOW(DRM_COMMAND_END - 4, struct drm_inix_user_mode)

struct drm_inix_user_mode {
	__u32 connector_id;
	__u32 width, height;    /* 0: none */
	__u32 refresh;          /* in Hz (0: the highest) */
};

struct drm_inix_backlight {
	__u32 connector_id;
	__u32 set;              /* 1: make it 'level' (then as it is, back) */
	__u32 level;            /* 0 (the dimmest it goes) to max */
	__u32 max;
};

struct drm_inix_pciinfo {
	__u16 domain;
	__u8 bus, dev, func;
	__u8 revision_id;
	__u16 vendor_id, device_id;
	__u16 subvendor_id, subdevice_id;
};

#define DRM_INIX_EVENT_MASTER   0x80000001      /* struct drm_inix_event_master */
#define DRM_INIX_EVENT_HOTPLUG  0x80000002      /* struct drm_event alone */

struct drm_inix_event_master {
	struct drm_event base;
	__u32 master;           /* 1: a program is the master now, 0: none is */
	__u32 pad;
};

#define DRM_IPC_IN      0x01    /* to the driver */
#define DRM_IPC_OUT     0x02    /* back from it */
#define DRM_IPC_SIZE_T  0x04    /* the length is a size_t (else a __u32) */
#define DRM_IPC_SUM     0x08    /* the length is the sum of the __u32s of array 'count' */
#define DRM_IPC_FIXED   0x10    /* the length is 'count' itself (a pointer to one value) */

struct drm_ipc_array {
	uint16_t ptr;           /* offset of its pointer (a __u64) in the struct */
	uint16_t count;         /* offset of its length, in elements (or see SUM, FIXED) */
	uint16_t size;          /* of an element, in bytes */
	uint16_t flags;
};

#define DRM_IPC_MAX_ARRAYS 4

struct drm_ipc_ioctl {
	unsigned long request;
	unsigned narrays;
	struct drm_ipc_array a[DRM_IPC_MAX_ARRAYS];
};

/* The arrays a request carries; NULL if none. */
const struct drm_ipc_ioctl *drm_ipc_find(unsigned long request);

/*
 * How many elements array i of the struct arg has: its length, or for
 * DRM_IPC_SUM the sum of the elements of the array it names, an earlier
 * one, which is at data[count].  -1 if more than could be sent.
 */
long drm_ipc_count(const struct drm_ipc_ioctl *d, unsigned i, const void *arg,
		   const void *const data[]);

/* Set array i's length in the struct. */
void drm_ipc_set_count(const struct drm_ipc_ioctl *d, unsigned i, void *arg, size_t n);

#define DRM_IPC_ALIGN(n) (((n) + 7) & ~(size_t)7)

#endif
