/*
 * ps2kbd: the PS/2 keyboard driver.
 *
 * Takes IRQ 1, reads scan codes from the i8042 controller and turns them
 * into the bytes a terminal would send (ASCII, control characters, and
 * ESC [ sequences for cursor keys), which go to the console, our handle 1.
 * The controller translates to scan code set 1, as PC firmware leaves it.
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/sys.h>
#include <machine/pio.h>

#define KBD_DATA    0x60
#define KBD_STATUS  0x64        /* read */
#define KBD_CMD     0x64        /* write */
#define ST_OUTPUT   0x01        /* a byte is waiting in KBD_DATA */
#define ST_INPUT    0x02        /* controller busy, do not write */
#define ST_AUX      0x20        /* the byte is from the mouse */
#define CMD_READ_CONFIG  0x20
#define CMD_WRITE_CONFIG 0x60
#define CFG_IRQ1    0x01
#define CFG_XLATE   0x40

#define IRQ_KBD     1
#define CONSOLE     1           /* handles given to us by init */
#define IRQ_RES     2           /* resources: IRQ_KBD, */
#define DATA_RES    3           /* KBD_DATA, */
#define CMD_RES     4           /* KBD_STATUS and KBD_CMD */

/* Scan code set 1, make codes 0x00-0x58: unshifted and shifted. */
static const char keymap[0x59] = {
	0, 0x1b, '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', 0x7f,
	'\t', 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\r',
	0, 'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`',
	0, '\\', 'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', 0,
	'*', 0, ' ',
};
static const char keymap_shift[0x59] = {
	0, 0x1b, '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', 0x7f,
	'\t', 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\r',
	0, 'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~',
	0, '|', 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '<', '>', '?', 0,
	'*', 0, ' ',
};

#define SC_LCTRL    0x1d
#define SC_LSHIFT   0x2a
#define SC_RSHIFT   0x36
#define SC_LALT     0x38
#define SC_CAPS     0x3a
#define SC_RELEASE  0x80
#define SC_EXTENDED 0xe0

static bool shift, ctrl, caps, extended;

/* Bytes for the console, sent in batches. */
static char out[24];
static size_t nout;

static void flush(void)
{
	if (nout == 0)
		return;
	struct ipc_msg m = { .tag = CON_INPUT, .w = { nout } };
	memcpy(&m.w[1], out, nout);
	ipc_call(CONSOLE, &m);
	nout = 0;
}

static void emit(const char *s, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (nout == sizeof(out))
			flush();
		out[nout++] = s[i];
	}
}

/* Extended (0xe0 prefixed) keys: the cursor block. */
static void extended_key(uint8_t sc)
{
	static const struct { uint8_t sc; const char *seq; } keys[] = {
		{ 0x48, "\033[A" }, { 0x50, "\033[B" }, { 0x4d, "\033[C" }, { 0x4b, "\033[D" },
		{ 0x47, "\033[H" }, { 0x4f, "\033[F" }, { 0x53, "\033[3~" },
		{ 0x49, "\033[5~" }, { 0x51, "\033[6~" }, { 0x1c, "\r" }, { 0x35, "/" },
	};
	if (sc == SC_LCTRL)
		ctrl = true;
	for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
		if (keys[i].sc == sc)
			emit(keys[i].seq, strlen(keys[i].seq));
}

static void scancode(uint8_t sc)
{
	if (sc == SC_EXTENDED) {
		extended = true;
		return;
	}
	bool release = sc & SC_RELEASE;
	sc &= ~SC_RELEASE;

	if (extended) {
		extended = false;
		if (release) {
			if (sc == SC_LCTRL)
				ctrl = false;
		} else {
			extended_key(sc);
		}
		return;
	}
	switch (sc) {
	case SC_LSHIFT:
	case SC_RSHIFT:
		shift = !release;
		return;
	case SC_LCTRL:
		ctrl = !release;
		return;
	case SC_LALT:
		return;
	case SC_CAPS:
		if (!release)
			caps = !caps;
		return;
	}
	if (release || sc >= sizeof(keymap))
		return;

	char c = shift ? keymap_shift[sc] : keymap[sc];
	if (caps && c >= 'a' && c <= 'z')
		c -= 'a' - 'A';
	else if (caps && c >= 'A' && c <= 'Z')
		c += 'a' - 'A';
	/* Control characters: ^A to ^Z, and ^@ ^[ ^\ ^] ^^ ^_ (^\ is SIGQUIT). */
	if (ctrl && ((c >= '@' && c <= '_') || (c >= 'a' && c <= 'z')))
		c &= 0x1f;
	if (c)
		emit(&c, 1);
}

static void wait_input_clear(void)
{
	for (int i = 0; i < 100000 && (inb(KBD_STATUS) & ST_INPUT); i++)
		;
}

static void controller_init(void)
{
	while (inb(KBD_STATUS) & ST_OUTPUT)
		inb(KBD_DATA);          /* discard stale bytes */
	wait_input_clear();
	outb(KBD_CMD, CMD_READ_CONFIG);
	for (int i = 0; i < 100000 && !(inb(KBD_STATUS) & ST_OUTPUT); i++)
		;
	uint8_t cfg = inb(KBD_DATA);
	wait_input_clear();
	outb(KBD_CMD, CMD_WRITE_CONFIG);
	wait_input_clear();
	outb(KBD_DATA, cfg | CFG_IRQ1 | CFG_XLATE);
}

int main(void)
{
	int ep = sys_endpoint_create();
	if (ep < 0 || sys_ioport_enable(DATA_RES) < 0 || sys_ioport_enable(CMD_RES) < 0 ||
	    sys_irq_bind(IRQ_RES, IRQ_KBD, ep, 1) < 0)
		return 1;
	controller_init();

	for (;;) {
		struct ipc_msg m = { 0 };
		if (ipc_recv(ep, &m) < 0)
			continue;
		while (inb(KBD_STATUS) & ST_OUTPUT) {
			uint8_t status = inb(KBD_STATUS);
			uint8_t sc = inb(KBD_DATA);
			if (!(status & ST_AUX))
				scancode(sc);
		}
		flush();
	}
}
