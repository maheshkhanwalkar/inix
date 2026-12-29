/*
 * hid: USB keyboards and mice, for the seat (<inix/input.h>).
 *
 * Only HID's boot protocol, which every keyboard and mouse that a PC's
 * firmware can use speaks, so no report descriptors: a keyboard's
 * report is its modifiers (a bit each) and up to six keys down, by
 * their HID usage codes, which are the seat's key codes; a mouse's is
 * its buttons and its motion in x and y (no wheel).
 *
 * A keyboard reports only changes (SET_IDLE 0), so it does not repeat
 * keys itself, as a PS/2 keyboard does: the last key to go down
 * repeats here, after REPEAT_DELAY, every REPEAT_RATE, until it goes up.
 *
 * Each has an interrupt transfer waiting on its endpoint all the time;
 * its end (in the event thread) sends the report's events to the seat
 * and starts the next.
 */
#include <errno.h>
#include <string.h>
#include <syslog.h>
#include <inix/input.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/sys.h>
#include "usb.h"

#define MAX_HIDS        8
#define REPORT_MAX      64
#define REPEAT_DELAY    500000000ull    /* 500 ms */
#define REPEAT_RATE     33000000ull     /* 30 a second */

#define HID_SUBCLASS_BOOT 1
#define HID_KEYBOARD      1
#define HID_MOUSE         2
#define REQ_SET_IDLE      0x0a
#define REQ_SET_PROTOCOL  0x0b
#define KEY_ROLLOVER      1             /* (too many keys down) */

struct hid {
	bool used;
	struct usb_dev *dev;
	bool keyboard;
	uint8_t ep;
	unsigned len;
	uint8_t *buf;                   /* the report (DMA) */
	uint64_t phys;
	uint8_t last[8];                /* the keyboard's last report */
	uint8_t buttons;                /* the mouse's */
	uint8_t repeat;                 /* the key repeating, 0: none */
	uint64_t repeat_at;
};

static struct hid hids[MAX_HIDS];
static int seat = -1;

static struct input_event batch[64];
static unsigned nbatch;

static void flush(void)
{
	if (nbatch && seat >= 0) {
		struct ipc_msg m = { .tag = SEAT_EVENTS, .sbuf = batch,
				     .slen = nbatch * sizeof(batch[0]) };
		ipc_call(seat, &m);
	}
	nbatch = 0;
}

static void event(uint16_t type, uint16_t code, int32_t value)
{
	if (nbatch == sizeof(batch) / sizeof(batch[0]))
		flush();
	batch[nbatch++] = (struct input_event){ sys_clock(), type, code, value };
}

void hid_init(int seat_handle)
{
	seat = seat_handle;
}

bool hid_probe(struct usb_dev *dev, const struct usb_interface_desc *intf)
{
	(void)dev;
	return intf->bInterfaceClass == CLASS_HID &&
	       intf->bInterfaceSubClass == HID_SUBCLASS_BOOT &&
	       (intf->bInterfaceProtocol == HID_KEYBOARD || intf->bInterfaceProtocol == HID_MOUSE);
}

static bool in_report(const uint8_t *r, uint8_t key)
{
	for (int i = 2; i < 8; i++)
		if (r[i] == key)
			return true;
	return false;
}

static void keyboard_report(struct hid *h, const uint8_t *r)
{
	for (int i = 2; i < 8; i++)
		if (r[i] == KEY_ROLLOVER)
			return;                 /* (says nothing of which keys) */
	uint8_t changed = r[0] ^ h->last[0];
	for (int i = 0; i < 8; i++)
		if (changed & (1u << i))
			event(EV_KEY, KEY_LEFTCTRL + i, (r[0] >> i) & 1);
	for (int i = 2; i < 8; i++)
		if (h->last[i] > KEY_ROLLOVER && !in_report(r, h->last[i])) {
			event(EV_KEY, h->last[i], 0);
			if (h->last[i] == h->repeat)
				h->repeat = 0;
		}
	for (int i = 2; i < 8; i++)
		if (r[i] > KEY_ROLLOVER && !in_report(h->last, r[i])) {
			event(EV_KEY, r[i], 1);
			h->repeat = r[i];
			h->repeat_at = sys_clock() + REPEAT_DELAY;
		}
	memcpy(h->last, r, 8);
	event(EV_SYN, 0, 0);            /* (the report's keys are a packet) */
}

static void mouse_report(struct hid *h, const uint8_t *r, int len)
{
	static const uint16_t btn[] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE };
	int8_t dx = len > 1 ? (int8_t)r[1] : 0, dy = len > 2 ? (int8_t)r[2] : 0;
	if (dx)
		event(EV_REL, REL_X, dx);
	if (dy)
		event(EV_REL, REL_Y, dy);       /* (down is positive, as the seat's) */
	for (int i = 0; i < 3; i++)
		if ((r[0] ^ h->buttons) & (1u << i))
			event(EV_KEY, btn[i], (r[0] >> i) & 1);
	h->buttons = r[0];
	event(EV_SYN, 0, 0);
}

/* A report came (in the event thread): its events, and wait for the next. */
static void report(struct usb_dev *dev, void *ctx, int result)
{
	struct hid *h = ctx;
	if (!h->used || h->dev != dev || dev->gone)
		return;
	if (result < 0) {
		syslog(LOG_WARNING, "%s: the %s stopped answering", dev->name,
		       h->keyboard ? "keyboard" : "mouse");
		return;
	}
	if (h->keyboard && result >= 8)
		keyboard_report(h, h->buf);
	else if (!h->keyboard && result >= 3)
		mouse_report(h, h->buf, result);
	flush();
	usb_intr(dev, h->ep, h->phys, h->len, report, h);
}

int hid_attach(struct usb_dev *dev, const struct usb_interface_desc *intf,
	       const struct usb_endpoint_desc *in)
{
	struct hid *h = NULL;
	for (int i = 0; i < MAX_HIDS && !h; i++)
		if (!hids[i].used)
			h = &hids[i];
	if (!h)
		return -ENOMEM;
	if (!h->buf && !(h->buf = xhci_dma(dev->hc, REPORT_MAX, &h->phys)))
		return -ENOMEM;
	h->dev = dev;
	h->keyboard = intf->bInterfaceProtocol == HID_KEYBOARD;
	h->ep = in->bEndpointAddress;
	h->len = in->wMaxPacketSize & 0x7ff;
	if (h->len > REPORT_MAX)
		h->len = REPORT_MAX;
	memset(h->last, 0, sizeof(h->last));
	h->buttons = h->repeat = 0;

	/* The boot protocol, and (keyboards) reports only on changes. */
	uint16_t i = intf->bInterfaceNumber;
	usb_control(dev, RT_CLASS | RT_INTERFACE, REQ_SET_PROTOCOL, 0, i, NULL, 0);
	if (h->keyboard)
		usb_control(dev, RT_CLASS | RT_INTERFACE, REQ_SET_IDLE, 0, i, NULL, 0);
	h->used = true;
	if (usb_intr(dev, h->ep, h->phys, h->len, report, h) < 0) {
		h->used = false;
		return -EIO;
	}
	syslog(LOG_INFO, "%s: %s", dev->name, h->keyboard ? "keyboard" : "mouse");
	return 0;
}

/* The device is gone: what it held down goes up. */
void hid_detach(struct usb_dev *dev)
{
	for (int i = 0; i < MAX_HIDS; i++) {
		struct hid *h = &hids[i];
		if (!h->used || h->dev != dev)
			continue;
		uint8_t none[8] = { 0 };
		if (h->keyboard)
			keyboard_report(h, none);
		else
			mouse_report(h, none, 3);
		flush();
		h->used = false;
	}
}

uint64_t hid_tick(uint64_t now)
{
	uint64_t next = UINT64_MAX;
	for (int i = 0; i < MAX_HIDS; i++) {
		struct hid *h = &hids[i];
		if (!h->used || !h->repeat)
			continue;
		if (now >= h->repeat_at) {
			event(EV_KEY, h->repeat, 2);
			event(EV_SYN, 0, 0);
			h->repeat_at = now + REPEAT_RATE;
		}
		if (h->repeat_at < next)
			next = h->repeat_at;
	}
	flush();
	return next;
}
