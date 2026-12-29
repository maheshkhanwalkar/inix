/*
 * i8042: the PS/2 keyboard and mouse.
 *
 * The i8042 controller has two ports, the keyboard's (IRQ 1) and the
 * mouse's (IRQ 12), and one data register for both: its status says
 * which a byte is from.  Events go to the seat (<inix/input.h>), our
 * handle "seat", a batch for each interrupt.
 *
 * The keyboard: the controller translates to scan code set 1, as PC
 * firmware leaves it; the codes become USB HID key codes.  A key that
 * comes down again without going up is the keyboard repeating it.
 *
 * The mouse: three-byte packets (buttons, x, y), or four with a wheel,
 * which an IntelliMouse (and QEMU's) turns on when asked the right way:
 * sample rates 200, 100, 80, after which it says it is one.  Without a
 * mouse there is only the keyboard.
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <inix/input.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <machine/pio.h>

#define I8042_DATA      0x60
#define I8042_STATUS    0x64    /* read */
#define I8042_CMD       0x64    /* write */
#define ST_OUTPUT       0x01    /* a byte is waiting in I8042_DATA */
#define ST_INPUT        0x02    /* controller busy, do not write */
#define MAX_DRAIN       64      /* bytes read at a time, at most */
#define ST_AUX          0x20    /* the byte is from the mouse */

#define CMD_READ_CONFIG  0x20
#define CMD_WRITE_CONFIG 0x60
#define CMD_AUX_DISABLE  0xa7
#define CMD_AUX_ENABLE   0xa8
#define CMD_KBD_DISABLE  0xad
#define CMD_KBD_ENABLE   0xae
#define CMD_TO_AUX       0xd4   /* the next data byte goes to the mouse */
#define CFG_IRQ1         0x01
#define CFG_IRQ12        0x02
#define CFG_KBD_OFF      0x10
#define CFG_AUX_OFF      0x20
#define CFG_XLATE        0x40

#define MOUSE_RATE       0xf3
#define MOUSE_ID         0xf2
#define MOUSE_ENABLE     0xf4
#define MOUSE_DEFAULTS   0xf6
#define ACK              0xfa

#define IRQ_KBD         1
#define IRQ_MOUSE       12
#define NOTIFY_KBD      0x1
#define NOTIFY_MOUSE    0x2

static int seat;

/* ---------------------------------------------------------------- events */

static struct input_event batch[128];
static size_t nbatch;

static void flush(void)
{
	if (nbatch == 0)
		return;
	struct ipc_msg m = { .tag = SEAT_EVENTS, .sbuf = batch, .slen = nbatch * sizeof(batch[0]) };
	ipc_call(seat, &m);
	nbatch = 0;
}

static void event(uint16_t type, uint16_t code, int32_t value)
{
	if (nbatch == sizeof(batch) / sizeof(batch[0]))
		flush();
	batch[nbatch++] = (struct input_event){ sys_clock(), type, code, value };
}

/* -------------------------------------------------------------- keyboard */

/* Scan code set 1, 0x01-0x58, to USB HID key codes. */
static const uint8_t set1[0x59] = {
	0, KEY_ESC, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
	KEY_MINUS, KEY_EQUAL, KEY_BACKSPACE, KEY_TAB,
	0x14, 0x1a, 0x08, 0x15, 0x17, 0x1c, 0x18, 0x0c, 0x12, 0x13,     /* q w e r t y u i o p */
	KEY_LEFTBRACE, KEY_RIGHTBRACE, KEY_ENTER, KEY_LEFTCTRL,
	0x04, 0x16, 0x07, 0x09, 0x0a, 0x0b, 0x0d, 0x0e, 0x0f,           /* a s d f g h j k l */
	KEY_SEMICOLON, KEY_APOSTROPHE, KEY_GRAVE, KEY_LEFTSHIFT, KEY_BACKSLASH,
	0x1d, 0x1b, 0x06, 0x19, 0x05, 0x11, 0x10,                       /* z x c v b n m */
	KEY_COMMA, KEY_DOT, KEY_SLASH, KEY_RIGHTSHIFT, KEY_KPASTERISK, KEY_LEFTALT,
	KEY_SPACE, KEY_CAPSLOCK,
	0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f, 0x40, 0x41, 0x42, 0x43,     /* F1-F10 */
	KEY_NUMLOCK, KEY_SCROLLLOCK,
	0x5f, 0x60, 0x61, KEY_KPMINUS, 0x5c, 0x5d, 0x5e, KEY_KPPLUS,     /* keypad 7-9, 4-6 */
	0x59, 0x5a, 0x5b, KEY_KP0, KEY_KPDOT,                           /* keypad 1-3, 0, . */
	0, 0, KEY_102ND, 0x44, 0x45,                                    /* F11, F12 */
};

/* The same with the 0xe0 prefix. */
static uint8_t set1_e0(uint8_t sc)
{
	switch (sc) {
	case 0x1c: return KEY_KPENTER;
	case 0x1d: return KEY_RIGHTCTRL;
	case 0x35: return KEY_KPSLASH;
	case 0x37: return KEY_SYSRQ;
	case 0x38: return KEY_RIGHTALT;
	case 0x47: return KEY_HOME;
	case 0x48: return KEY_UP;
	case 0x49: return KEY_PAGEUP;
	case 0x4b: return KEY_LEFT;
	case 0x4d: return KEY_RIGHT;
	case 0x4f: return KEY_END;
	case 0x50: return KEY_DOWN;
	case 0x51: return KEY_PAGEDOWN;
	case 0x52: return KEY_INSERT;
	case 0x53: return KEY_DELETE;
	case 0x5b: return KEY_LEFTMETA;
	case 0x5c: return KEY_RIGHTMETA;
	case 0x5d: return KEY_MENU;
	}
	return 0;       /* (0x2a and 0x36 are fake shifts around Print Screen) */
}

static uint32_t keys_down[256 / 32];

static void key(uint8_t code, bool release)
{
	if (!code)
		return;
	bool was = keys_down[code / 32] & (1u << (code % 32));
	if (release) {
		keys_down[code / 32] &= ~(1u << (code % 32));
		event(EV_KEY, code, 0);
	} else {
		keys_down[code / 32] |= 1u << (code % 32);
		event(EV_KEY, code, was ? 2 : 1);
	}
	event(EV_SYN, 0, 0);            /* (each key is a packet of its own) */
}

static void keyboard_byte(uint8_t sc)
{
	static int prefix, skip;        /* 0xe0 seen; bytes of Pause still to come */

	if (skip) {
		skip--;
		return;
	}
	if (sc == 0xe0) {
		prefix = 1;
		return;
	}
	if (sc == 0xe1) {               /* Pause: e1 1d 45 e1 9d c5, and no release */
		skip = 5;
		key(KEY_PAUSE, false);
		key(KEY_PAUSE, true);
		return;
	}
	bool release = sc & 0x80;
	sc &= 0x7f;
	key(prefix ? set1_e0(sc) : sc < sizeof(set1) ? set1[sc] : 0, release);
	prefix = 0;
}

/* ----------------------------------------------------------------- mouse */

static bool wheel;                      /* four-byte packets */

static void mouse_byte(uint8_t b)
{
	static uint8_t packet[4], buttons;
	static unsigned n;

	if (n == 0 && !(b & 0x08))
		return;                         /* not the first byte: wait for one */
	packet[n++] = b;
	if (n < (wheel ? 4u : 3u))
		return;
	n = 0;

	uint8_t p = packet[0];
	if (p & 0xc0)
		return;                         /* overflow: the motion is wrong */
	int dx = packet[1] - (p & 0x10 ? 256 : 0);
	int dy = packet[2] - (p & 0x20 ? 256 : 0);
	int dz = wheel ? (int8_t)(packet[3] << 4) >> 4 : 0;
	if (dx)
		event(EV_REL, REL_X, dx);
	if (dy)
		event(EV_REL, REL_Y, -dy);      /* (the mouse counts up as positive) */
	if (dz)
		event(EV_REL, REL_WHEEL, -dz);
	static const uint16_t btn[3] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE };
	for (int i = 0; i < 3; i++)
		if ((p ^ buttons) & (1u << i))
			event(EV_KEY, btn[i], (p >> i) & 1);
	buttons = p & 7;
	event(EV_SYN, 0, 0);
}

/* ------------------------------------------------------------- the chip */

static bool wait_write(void)
{
	for (int i = 0; i < 100000; i++)
		if (!(inb(I8042_STATUS) & ST_INPUT))
			return true;
	return false;
}

/* A byte from the controller or a device, or -1 after a while. */
static int read_byte(void)
{
	for (int i = 0; i < 1000; i++) {
		if (inb(I8042_STATUS) & ST_OUTPUT)
			return inb(I8042_DATA);
		sys_sleep(100000);      /* 0.1 ms */
	}
	return -1;
}

static void command(uint8_t c)
{
	wait_write();
	outb(I8042_CMD, c);
}

/* Send the mouse a byte; true if it acknowledged. */
static bool mouse_send(uint8_t b)
{
	command(CMD_TO_AUX);
	wait_write();
	outb(I8042_DATA, b);
	return read_byte() == ACK;
}

static bool mouse_init(void)
{
	command(CMD_AUX_ENABLE);
	if (!mouse_send(MOUSE_DEFAULTS))
		return false;
	/* The IntelliMouse knock: a wheel, if it then says it is one (3). */
	static const uint8_t knock[] = { 200, 100, 80 };
	for (size_t i = 0; i < sizeof(knock); i++)
		if (!mouse_send(MOUSE_RATE) || !mouse_send(knock[i]))
			return false;
	if (mouse_send(MOUSE_ID))
		wheel = read_byte() == 3;
	return mouse_send(MOUSE_ENABLE);
}

static bool controller_init(void)
{
	command(CMD_KBD_DISABLE);
	command(CMD_AUX_DISABLE);
	/* (Bounded: a controller that is not there reads as all ones.) */
	for (int i = 0; i < MAX_DRAIN && (inb(I8042_STATUS) & ST_OUTPUT); i++)
		inb(I8042_DATA);                /* stale bytes */
	command(CMD_READ_CONFIG);
	int cfg = read_byte();
	if (cfg < 0)
		cfg = CFG_XLATE;
	cfg &= ~(CFG_IRQ1 | CFG_IRQ12);         /* no interrupts while we talk */
	command(CMD_WRITE_CONFIG);
	wait_write();
	outb(I8042_DATA, cfg);

	bool mouse = mouse_init();
	cfg = (cfg | CFG_IRQ1 | CFG_XLATE) & ~CFG_KBD_OFF;
	if (mouse)
		cfg = (cfg | CFG_IRQ12) & ~CFG_AUX_OFF;
	else
		command(CMD_AUX_DISABLE);
	command(CMD_WRITE_CONFIG);
	wait_write();
	outb(I8042_DATA, cfg);
	command(CMD_KBD_ENABLE);
	return mouse;
}

int main(void)
{
	int ep = sys_endpoint_create();
	/* From init: the seat, and device resources for our ports and IRQs. */
	seat = startup_handle("seat");
	if (ep < 0 || seat < 0 || sys_ioport_enable(startup_handle("data")) < 0 ||
	    sys_ioport_enable(startup_handle("command")) < 0)
		return 1;
	/*
	 * No controller (machines with only USB have none): its status
	 * port reads as all ones, and there is nothing for us to do.
	 */
	if (inb(I8042_STATUS) == 0xff)
		return 0;
	bool mouse = controller_init();
	if (sys_irq_bind(startup_handle("irq"), IRQ_KBD, ep, NOTIFY_KBD) < 0)
		return 1;
	if (mouse)
		sys_irq_bind(startup_handle("irq12"), IRQ_MOUSE, ep, NOTIFY_MOUSE);

	for (;;) {
		struct ipc_msg m = { 0 };
		if (ipc_recv(ep, &m) < 0)
			continue;
		uint8_t status;
		for (int i = 0; i < MAX_DRAIN && ((status = inb(I8042_STATUS)) & ST_OUTPUT); i++) {
			uint8_t b = inb(I8042_DATA);
			if (status & ST_AUX)
				mouse_byte(b);
			else
				keyboard_byte(b);
		}
		flush();
	}
}
