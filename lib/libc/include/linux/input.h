/*
 * <linux/input.h>: Linux's input event interface (evdev), with Linux's
 * numbers and layouts.  A device is a file, /dev/input/eventN, that
 * reads struct input_event, and its requests (EVIOC*) say what it is
 * and has.  On Inix the evdev server (servers/evdev) serves them; see
 * evdev(4).  Force feedback is not here: no device of ours has it.
 */
#ifndef _LINUX_INPUT_H
#define _LINUX_INPUT_H

#include <sys/time.h>
#include <asm/ioctl.h>
#include <linux/types.h>
#include <linux/input-event-codes.h>

struct input_event {
	struct timeval time;    /* when it happened, by the clock EVIOCSCLOCKID chose */
#define input_event_sec time.tv_sec
#define input_event_usec time.tv_usec
	__u16 type;             /* EV_* */
	__u16 code;
	__s32 value;            /* keys: 1 down, 0 up, 2 repeated; EV_REL: the change */
};

#define EV_VERSION              0x010001

struct input_id {
	__u16 bustype;          /* BUS_* */
	__u16 vendor;
	__u16 product;
	__u16 version;
};

struct input_absinfo {
	__s32 value;
	__s32 minimum;
	__s32 maximum;
	__s32 fuzz;
	__s32 flat;
	__s32 resolution;       /* units per millimetre */
};

struct input_keymap_entry {
#define INPUT_KEYMAP_BY_INDEX   (1 << 0)
	__u8 flags;
	__u8 len;
	__u16 index;
	__u32 keycode;
	__u8 scancode[32];
};

struct input_mask {
	__u32 type;
	__u32 codes_size;
	__u64 codes_ptr;
};

/* Requests.  Those with a length (len) give back that many bytes at most. */
#define EVIOCGVERSION           _IOR('E', 0x01, int)
#define EVIOCGID                _IOR('E', 0x02, struct input_id)
#define EVIOCGREP               _IOR('E', 0x03, unsigned int[2])
#define EVIOCSREP               _IOW('E', 0x03, unsigned int[2])
#define EVIOCGKEYCODE           _IOR('E', 0x04, unsigned int[2])
#define EVIOCGKEYCODE_V2        _IOR('E', 0x04, struct input_keymap_entry)
#define EVIOCSKEYCODE           _IOW('E', 0x04, unsigned int[2])
#define EVIOCSKEYCODE_V2        _IOW('E', 0x04, struct input_keymap_entry)
#define EVIOCGNAME(len)         _IOC(_IOC_READ, 'E', 0x06, len)
#define EVIOCGPHYS(len)         _IOC(_IOC_READ, 'E', 0x07, len)
#define EVIOCGUNIQ(len)         _IOC(_IOC_READ, 'E', 0x08, len)
#define EVIOCGPROP(len)         _IOC(_IOC_READ, 'E', 0x09, len)
#define EVIOCGMTSLOTS(len)      _IOC(_IOC_READ, 'E', 0x0a, len)
#define EVIOCGKEY(len)          _IOC(_IOC_READ, 'E', 0x18, len)        /* keys down */
#define EVIOCGLED(len)          _IOC(_IOC_READ, 'E', 0x19, len)
#define EVIOCGSND(len)          _IOC(_IOC_READ, 'E', 0x1a, len)
#define EVIOCGSW(len)           _IOC(_IOC_READ, 'E', 0x1b, len)
#define EVIOCGBIT(ev, len)      _IOC(_IOC_READ, 'E', 0x20 + (ev), len) /* (ev 0: the types) */
#define EVIOCGABS(abs)          _IOR('E', 0x40 + (abs), struct input_absinfo)
#define EVIOCSABS(abs)          _IOW('E', 0xc0 + (abs), struct input_absinfo)
#define EVIOCRMFF               _IOW('E', 0x81, int)
#define EVIOCGEFFECTS           _IOR('E', 0x84, int)
#define EVIOCGRAB               _IOW('E', 0x90, int)   /* (the int itself, not a pointer) */
#define EVIOCREVOKE             _IOW('E', 0x91, int)   /* (likewise: 0) */
#define EVIOCGMASK              _IOR('E', 0x92, struct input_mask)
#define EVIOCSMASK              _IOW('E', 0x93, struct input_mask)
#define EVIOCSCLOCKID           _IOW('E', 0xa0, int)

/* Buses (struct input_id). */
#define BUS_PCI                 0x01
#define BUS_ISAPNP              0x02
#define BUS_USB                 0x03
#define BUS_HIL                 0x04
#define BUS_BLUETOOTH           0x05
#define BUS_VIRTUAL             0x06
#define BUS_ISA                 0x10
#define BUS_I8042               0x11
#define BUS_RS232               0x13
#define BUS_HOST                0x19
#define BUS_I2C                 0x18

/* Multi-touch tool types. */
#define MT_TOOL_FINGER          0x00
#define MT_TOOL_PEN             0x01
#define MT_TOOL_PALM            0x02
#define MT_TOOL_MAX             0x0f

#define FF_MAX                  0x7f
#define FF_CNT                  (FF_MAX + 1)

#endif
