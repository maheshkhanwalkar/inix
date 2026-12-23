/*
 * Linux's key codes (evdev, <linux/input-event-codes.h>) for ours (USB
 * HID): what Wayland and X clients are given, X's being these plus 8.
 * The table is the one Linux keeps for USB keyboards (hid-input.c).
 */
#include <inix/input.h>
#include <inix/kbd.h>

static const unsigned char evdev[0xe8] = {
	/* 0x04: a to z */
	[0x04] = 30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50, 49, 24, 25,
		 16, 19, 31, 20, 22, 47, 17, 45, 21, 44,
	/* 0x1e: 1 to 9, 0 */
	[0x1e] = 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
	/* 0x28: Enter, Esc, Backspace, Tab, space, - = [ ] \ #(ISO) ; ' ` , . / Caps Lock */
	[0x28] = 28, 1, 14, 15, 57, 12, 13, 26, 27, 43, 43, 39, 40, 41, 51, 52, 53, 58,
	/* 0x3a: F1 to F12 */
	[0x3a] = 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 87, 88,
	/* 0x46: Print Screen, Scroll Lock, Pause, Insert, Home, Page Up, Delete, End,
	   Page Down, Right, Left, Down, Up */
	[0x46] = 99, 70, 119, 110, 102, 104, 111, 107, 109, 106, 105, 108, 103,
	/* 0x53: Num Lock, keypad / * - + Enter 1 to 9, 0 . */
	[0x53] = 69, 98, 55, 74, 78, 96, 79, 80, 81, 75, 76, 77, 71, 72, 73, 82, 83,
	/* 0x64: the ISO key left of Z, Menu (Compose), Power, keypad = */
	[0x64] = 86, 127, 116, 117,
	/* 0x68: F13 to F24 */
	[0x68] = 183, 184, 185, 186, 187, 188, 189, 190, 191, 192, 193, 194,
	/* 0x74: Open, Help, Props, Front, Stop, Again, Undo, Cut, Copy, Paste, Find,
	   Mute, Volume Up, Volume Down */
	[0x74] = 134, 138, 130, 132, 128, 129, 131, 137, 133, 135, 136, 113, 115, 114,
	[0x85] = 121,                   /* keypad , */
	[0x87] = 89, 93, 124, 92, 94, 95,       /* Japanese keys */
	[0x90] = 122, 123, 90, 91, 85,          /* Korean, Japanese */
	/* 0xe0: Ctrl, Shift, Alt, Meta, left then right */
	[0xe0] = 29, 42, 56, 125, 97, 54, 100, 126,
};

unsigned kbd_evdev(unsigned code)
{
	switch (code) {
	case BTN_LEFT:
		return 0x110;
	case BTN_RIGHT:
		return 0x111;
	case BTN_MIDDLE:
		return 0x112;
	}
	return code < sizeof(evdev) ? evdev[code] : 0;
}
