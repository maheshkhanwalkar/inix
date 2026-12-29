/*
 * evdev's two halves: the seat's side (seat.c), which speaks the seat's
 * protocol and codes (<inix/input.h>, USB HID usages), and Linux's
 * (evdev.c, <linux/input.h>).  The two headers name the same things
 * differently, so neither file sees the other's: what passes between
 * them is this.
 */
#ifndef _EVDEV_H_
#define _EVDEV_H_

#include <stdbool.h>
#include <stdint.h>

enum seat_kind {
	SK_SYN,                 /* the events before it are complete */
	SK_KEY,                 /* a key: code, its USB HID usage (keyboard page) */
	SK_BUTTON,              /* a mouse button: code 0 left, 1 right, 2 middle, 3, 4 */
	SK_MOTION,              /* code 0: x (right), 1: y (down), by value */
	SK_WHEEL,               /* away from the user, by value */
	SK_DROPPED,             /* events were lost before this one */
};

struct seat_ev {
	uint64_t time;          /* sys_clock() when it happened */
	enum seat_kind kind;
	unsigned code;
	int32_t value;          /* keys and buttons: 1 down, 0 up, 2 repeated */
};

/* Our monitor session of the seat, which init gave us: false if none. */
bool seat_attach(void);
/* Events the seat has for us (none: 0), at most max; once seat_attach has notify called. */
int seat_fetch(struct seat_ev *ev, int max);

#endif
