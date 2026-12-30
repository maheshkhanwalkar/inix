/*
 * DRM over IPC: how the C library carries Linux's graphics driver
 * interface (contrib/drm: <drm/drm.h>, <drm/drm_mode.h>) to a graphics
 * driver, a process (share/doc/drivers.md, 17.9).
 *
 * A program opens /dev/dri/card0, which the driver serves, and makes
 * its ioctls as on Linux, carried as <inix/ioctl.h> says: the struct,
 * and the arrays it points at (the resources' ids, a connector's modes,
 * a property's values), as lib/libc/syscall/ioctl.c's table has them.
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

#endif
