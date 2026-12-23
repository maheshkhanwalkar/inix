/*
 * console: the system console's terminals.
 *
 * With a framebuffer there are NTERMS terminals, each a screen of its
 * own (vt.c), one shown at a time.  They are the seat's virtual
 * terminals 1 to NTERMS (servers/seat): the seat says which is shown,
 * and sends the keyboard's events while one is, which a keymap
 * (libkbd) makes into what a terminal sends.  Alt-F1 to Alt-F4 (and the
 * seat's own Ctrl-Alt-F1...) switch.  When the seat shows another
 * session's terminal (the display's), the console leaves the screen
 * alone.  Terminal 0 is also copied to the first serial port, and takes
 * its input; without a framebuffer it is the only one.  A handle's badge
 * says which terminal it is (CON_OPEN gives one); each speaks the file
 * protocol.
 *
 * Who may do what goes by badge.  The service handle is in the name
 * service, for anyone to find, so it is root's: we answer nobody else on
 * it.  Root opens terminals with it (login, for the user it then
 * becomes), and init and the servers write on it, as terminal 0.  Init
 * gives us our session of the seat (CON_SEAT), which also has the keymap.
 * Input comes only from the seat, so that nobody
 * can type into another's shell.  A terminal's handle is a file and no
 * more.
 *
 * Each terminal has the line discipline (libtty, <inix/ldisc.h>): cooked
 * and raw modes, ^C and the foreground process group, waiting readers.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <inix/input.h>
#include <inix/ipc.h>
#include <inix/kbd.h>
#include <inix/ldisc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <machine/pio.h>
#include "vt.h"

/* The serial port (COM1); the kernel has set its speed. */
#define COM1        0x3f8
#define COM_RBR     0       /* receive buffer */
#define COM_THR     0       /* transmit holding */
#define COM_IER     1       /* interrupt enable */
#define COM_MCR     4       /* modem control */
#define COM_LSR     5       /* line status */
#define LSR_DR      0x01    /* data ready */
#define LSR_THRE    0x20    /* transmitter empty */
#define MCR_OUT2    0x08    /* routes the UART interrupt to the PIC/IOAPIC */
#define IRQ_COM1    4

#define NOTIFY_SERIAL 0x1
#define NOTIFY_SEAT   0x2

#define NTERMS      4
#define BADGE_SEAT  2       /* the seat's, to notify us */
#define BADGE_TERM  3       /* + terminal number */

struct term {
	struct vt *vt;                  /* its screen; NULL: none (serial only) */
	struct ldisc ld;
};

static struct term terms[NTERMS];
static int nterms = 1;                  /* (NTERMS with a framebuffer) */
static int shown;                       /* the terminal on the screen, -1: none of ours */
static int endpoint;
static int seat = -1;                   /* our session of the seat */
static struct kbd kbd;                  /* the keyboard */
static struct kbd_map keymap;           /* the seat's (SEAT_GET_KEYMAP) */

/* ---------------------------------------------------------------- output */

static void serial_putc(char c)
{
	while (!(inb(COM1 + COM_LSR) & LSR_THRE))
		;
	outb(COM1 + COM_THR, c);
}

static void output(struct term *t, const char *buf, size_t len)
{
	if (t == &terms[0]) {
		for (size_t i = 0; i < len; i++) {
			if (buf[i] == '\n')
				serial_putc('\r');
			serial_putc(buf[i]);
		}
	}
	if (t->vt)
		vt_write(t->vt, buf, len);
}

static void flush(struct term *t)
{
	if (t->vt)
		vt_flush(t->vt);
}

/* The line discipline's echo. */
static void echo(struct ldisc *ld, const char *s, size_t len)
{
	struct term *t = ld->arg;
	output(t, s, len);
	flush(t);
}

static void serial_input(void)
{
	while (inb(COM1 + COM_LSR) & LSR_DR)
	{
		char c = inb(COM1 + COM_RBR);
		ldisc_input(&terms[0].ld, &c, 1);
	}
}

/* ------------------------------------------------------------- requests */

/* A request on one of the terminals (an open file). */
static long term_request(struct term *t, struct ipc_msg *req, const char *buf,
			 struct ipc_msg *reply)
{
	switch (IPC_LABEL(req->tag)) {
	case FILE_WRITE:
		output(t, buf, req->rlen);
		flush(t);
		return req->rlen;
	case FILE_CLOSE:
	case FILE_DUP:
	case FILE_SYNC:
		return 0;
	default:
		return ldisc_request(&t->ld, req, reply);
	}
}

/* Is the caller root?  (Notifications have no caller.) */
static bool from_root(const struct ipc_msg *req)
{
	struct ucred cr;
	return req->token && sys_ipc_cred(req->token, &cr) >= 0 && cr.uid == 0;
}

/* Show terminal n (or none of ours: the seat shows another session's). */
static void show(int n)
{
	shown = n;
	vt_show(n >= 0 ? terms[n].vt : NULL);
}

/* A key from the seat: Alt-Fn switches, the others type on the terminal shown. */
static void key_event(const struct input_event *e)
{
	struct kbd_key k;
	if (!kbd_event(&kbd, e, &k))
		return;
	if (k.code >= KEY_F1 && k.code <= KEY_F12 && (k.mods & KBD_ALT) && !(k.mods & KBD_CTRL)) {
		struct ipc_msg m = { .tag = SEAT_ACTIVATE, .w = { k.code - KEY_F1 + 1 } };
		ipc_call(seat, &m);
		return;
	}
	char bytes[KBD_TTY_MAX];
	size_t n = kbd_tty(&k, bytes);
	if (shown >= 0)
		ldisc_input(&terms[shown].ld, bytes, n);
}

/* The seat's keymap (none set: the built-in one). */
static void get_keymap(void)
{
	static char text[32768];
	static struct kbd_map m;
	const char *why;
	struct ipc_msg req = { .tag = SEAT_GET_KEYMAP, .rbuf = text, .rmax = sizeof(text) };
	if (ipc_rpc(seat, &req) < 0)
		return;
	if (req.rlen == 0) {
		kbd.map = kbd_us();
	} else if (kbd_parse(&m, text, req.rlen, &why) == 0) {
		keymap = m;
		kbd.map = &keymap;
	}
}

/* The seat has events for us: take them all. */
static void seat_input(void)
{
	static struct input_event ev[256];
	long n;
	do {
		struct ipc_msg m = { .tag = SEAT_FETCH, .rbuf = ev, .rmax = sizeof(ev) };
		if ((n = ipc_rpc(seat, &m)) <= 0)
			return;
		for (long i = 0; i < n; i++) {
			const struct input_event *e = &ev[i];
			if (e->type == EV_SEAT && e->code == SEAT_ACTIVE && e->value >= 1 &&
			    e->value <= nterms)
				show(e->value - 1);
			else if (e->type == EV_SEAT && e->code == SEAT_INACTIVE)
				show(-1);
			else if (e->type == EV_SEAT && e->code == SEAT_KEYMAP_CHANGED)
				get_keymap();
			else if (e->type == EV_KEY)
				key_event(e);
		}
	} while (n == (long)(sizeof(ev) / sizeof(ev[0])));
}

/* Our session of the seat, from init: terminals 1 to nterms. */
static int attach_seat(struct ipc_msg *req)
{
	int h = server_take_handle(req);
	if (h < 0)
		return h;
	int notify = sys_handle_dup(endpoint, BADGE_SEAT);
	struct ipc_msg m = { .tag = SEAT_ATTACH | IPC_TAG_HANDLE, .w = { NOTIFY_SEAT, 0, 0, notify } };
	long r = notify < 0 ? notify : ipc_rpc(h, &m);
	if (notify >= 0)
		sys_handle_close(notify);
	if (r < 0) {
		sys_handle_close(h);
		return r;
	}
	if (seat >= 0)
		sys_handle_close(seat);
	seat = h;
	get_keymap();
	return 0;
}

/* A request on the service handle, from root. */
static long service_request(struct ipc_msg *req, const char *buf, struct ipc_msg *reply)
{
	uint64_t n = req->w[0];
	int h;

	switch (IPC_LABEL(req->tag)) {
	case CON_TERMS:
		return nterms;
	case CON_OPEN:
		if (n >= (uint64_t)nterms)
			return -ENXIO;
		h = sys_handle_dup(endpoint, BADGE_TERM + n);
		break;
	case CON_SEAT:
		return attach_seat(req);
	default:
		return term_request(&terms[0], req, buf, reply);
	}
	if (h < 0)
		return h;
	reply->tag = IPC_TAG_HANDLE;
	reply->w[3] = h;
	return 0;
}

static long console_request(struct ipc_msg *req, const char *buf, struct ipc_msg *reply)
{
	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY) {
		if (req->w[0] & NOTIFY_SERIAL)
			serial_input();
		if ((req->w[0] & NOTIFY_SEAT) && seat >= 0)
			seat_input();
		return 0;
	}
	if (req->badge == BADGE_SEAT)
		return -EPERM;          /* (for notifications only) */
	if (req->badge == BADGE_SERVICE)
		return from_root(req) ? service_request(req, buf, reply) : -EPERM;
	uint64_t t = req->badge - BADGE_TERM;
	if (req->badge < BADGE_TERM || t >= (uint64_t)nterms)
		return -EBADF;
	return term_request(&terms[t], req, buf, reply);
}

/* Each message may have brought input that waiting readers (or pollers) can have. */
static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	long r = console_request(req, buf, reply);
	for (int i = 0; i < nterms; i++)
		ldisc_serve(&terms[i].ld);
	return r;
}

/* With a framebuffer, NTERMS terminals on it; terminal 0 shows what the kernel has said. */
static void init_framebuffer(void)
{
	struct sys_bootinfo bi;

	if (sys_bootinfo(&bi) < 0 || !bi.fb_phys || bi.fb_pitch < bi.fb_width * 4)
		return;     /* no framebuffer (or not 32 bits per pixel): serial only */
	long va = sys_vm_map_phys(startup_handle("framebuffer"), bi.fb_phys, bi.fb_size,
				  MAP_WRITE_COMBINE);
	if (va < 0)
		return;
	struct fb fb = {
		.base = (uint8_t *)va, .width = bi.fb_width, .height = bi.fb_height,
		.pitch = bi.fb_pitch, .red_shift = bi.fb_red_shift,
		.green_shift = bi.fb_green_shift, .blue_shift = bi.fb_blue_shift,
	};
	if (vt_init(&fb) < 0)
		return;
	for (int i = 0; i < NTERMS; i++)
		if (!(terms[i].vt = vt_new()))
			break;
	if (!terms[0].vt)
		return;
	nterms = terms[NTERMS - 1].vt ? NTERMS : 1;
	int cols, rows;
	vt_size(&cols, &rows);
	for (int i = 0; i < NTERMS; i++)
		terms[i].ld.cols = cols, terms[i].ld.rows = rows;
	sys_console_release();      /* the kernel stops drawing */

	/* Start with what the kernel has said so far. */
	static char klog[32768];
	long n = sys_klog_read(klog, sizeof(klog));
	if (n > 0)
		vt_write(terms[0].vt, klog, n);
	vt_show(terms[0].vt);
}

int main(void)
{
	static char buf[IPC_MAX_BULK];
	endpoint = sys_endpoint_create();
	kbd_init(&kbd, NULL);
	for (int i = 0; i < NTERMS; i++)
		ldisc_init(&terms[i].ld, echo, &terms[i], i, 80, 25);

	/* init gives us device resources: "serial", "irq" and "framebuffer". */
	if (sys_ioport_enable(startup_handle("serial")) < 0)
		return 1;
	init_framebuffer();

	/* Serial input interrupts. */
	if (sys_irq_bind(startup_handle("irq"), IRQ_COM1, endpoint, NOTIFY_SERIAL) == 0) {
		outb(COM1 + COM_MCR, inb(COM1 + COM_MCR) | MCR_OUT2);
		outb(COM1 + COM_IER, 0x01);     /* data available */
		serial_input();
	}
	server_announce(endpoint);
	server_run(endpoint, buf, sizeof(buf), request);
}
