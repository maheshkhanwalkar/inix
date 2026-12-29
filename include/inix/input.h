/*
 * Input events: what input drivers send the seat (servers/seat), and
 * the seat its sessions (the console, and monitors).
 *
 * An event is a key or button going down or up, motion, or a turn of
 * the wheel.  Events that belong together (a mouse's motion in x and y
 * and its buttons, from one packet; a USB keyboard's report) are
 * followed by an EV_SYN, which says they are complete; so is a key on
 * its own.  (Linux's programs wait for it: servers/evdev.)
 *
 * Keys are named by where they are, not by what they type: the codes
 * are the USB HID usage codes of the keyboard page (KEY_A is the key
 * that types "a" on a US keyboard, and "q" on a French one).  What a
 * key types is up to a keymap (<inix/kbd.h>).
 */
#ifndef _INIX_INPUT_H_
#define _INIX_INPUT_H_

#include <stdint.h>

struct input_event {
	uint64_t time;          /* sys_clock() when it happened */
	uint16_t type;          /* EV_* */
	uint16_t code;          /* KEY_*, BTN_*, REL_*, SEAT_* */
	int32_t value;          /* keys: 1 down, 0 up, 2 repeated; motion: the change */
};

/* Types. */
#define EV_SYN          0       /* the events before it belong together */
#define EV_KEY          1       /* a key or button */
#define EV_REL          2       /* relative motion */
#define EV_SEAT         3       /* from the seat to a session (below) */

/* Relative motion: x right, y down, the wheel away from the user. */
#define REL_X           0
#define REL_Y           1
#define REL_WHEEL       2

/*
 * EV_SEAT: the session's terminal 'value' is on the screen now; none of
 * its are; the keymap changed (SEAT_GET_KEYMAP has it); events were lost
 * before this one (the session's queue was full).
 */
#define SEAT_ACTIVE     0
#define SEAT_INACTIVE   1
#define SEAT_KEYMAP_CHANGED 2
#define SEAT_DROPPED    3

/* Keys (USB HID usage page 7). */
#define KEY_A           0x04    /* to KEY_Z, 0x1d */
#define KEY_Z           0x1d
#define KEY_1           0x1e    /* to KEY_9, 0x26 */
#define KEY_0           0x27
#define KEY_ENTER       0x28
#define KEY_ESC         0x29
#define KEY_BACKSPACE   0x2a
#define KEY_TAB         0x2b
#define KEY_SPACE       0x2c
#define KEY_MINUS       0x2d
#define KEY_EQUAL       0x2e
#define KEY_LEFTBRACE   0x2f
#define KEY_RIGHTBRACE  0x30
#define KEY_BACKSLASH   0x31    /* (also the key left of Enter on ISO keyboards) */
#define KEY_NONUS_HASH  0x32
#define KEY_SEMICOLON   0x33
#define KEY_APOSTROPHE  0x34
#define KEY_GRAVE       0x35
#define KEY_COMMA       0x36
#define KEY_DOT         0x37
#define KEY_SLASH       0x38
#define KEY_CAPSLOCK    0x39
#define KEY_F1          0x3a    /* to KEY_F12, 0x45 */
#define KEY_F12         0x45
#define KEY_SYSRQ       0x46
#define KEY_SCROLLLOCK  0x47
#define KEY_PAUSE       0x48
#define KEY_INSERT      0x49
#define KEY_HOME        0x4a
#define KEY_PAGEUP      0x4b
#define KEY_DELETE      0x4c
#define KEY_END         0x4d
#define KEY_PAGEDOWN    0x4e
#define KEY_RIGHT       0x4f
#define KEY_LEFT        0x50
#define KEY_DOWN        0x51
#define KEY_UP          0x52
#define KEY_NUMLOCK     0x53
#define KEY_KPSLASH     0x54
#define KEY_KPASTERISK  0x55
#define KEY_KPMINUS     0x56
#define KEY_KPPLUS      0x57
#define KEY_KPENTER     0x58
#define KEY_KP1         0x59    /* to KEY_KP9, 0x61 */
#define KEY_KP9         0x61
#define KEY_KP0         0x62
#define KEY_KPDOT       0x63
#define KEY_102ND       0x64    /* left of Z on ISO keyboards */
#define KEY_MENU        0x65
#define KEY_LEFTCTRL    0xe0
#define KEY_LEFTSHIFT   0xe1
#define KEY_LEFTALT     0xe2
#define KEY_LEFTMETA    0xe3
#define KEY_RIGHTCTRL   0xe4
#define KEY_RIGHTSHIFT  0xe5
#define KEY_RIGHTALT    0xe6
#define KEY_RIGHTMETA   0xe7

/* Mouse buttons, after the keys. */
#define BTN_LEFT        0x100
#define BTN_RIGHT       0x101
#define BTN_MIDDLE      0x102
#define BTN_SIDE        0x103
#define BTN_EXTRA       0x104

#define KEY_MAX         0x10f   /* codes are below this and above 0 */

#endif
