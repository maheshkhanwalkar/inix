/*
 * console: the system console.
 *
 * Output is drawn on the framebuffer (vt.c) and copied to the first
 * serial port; input comes from keyboard drivers (CON_INPUT messages)
 * and from the serial port.  Every handle to the console is the same
 * terminal, speaking the file protocol.
 *
 * In cooked mode (the default) input is edited a line at a time: echo,
 * backspace, ^U (erase line), ^D (end of file), ^C (discard line); a
 * read returns at most one line, and ^C, ^\ and ^Z send SIGINT, SIGQUIT
 * and SIGTSTP to the foreground process group (which the shell sets).
 * In raw mode bytes are passed through.
 * Readers that find no input wait: their reply is sent when it arrives.
 * Only the foreground process group reads: others are sent SIGTTIN
 * (which stops them) and their reads wait until they are foreground.
 * For poll the console is always writable, and readable when a read
 * would not wait.
 */
#include <errno.h>
#include <sys/epoll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <inix/ipc.h>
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

#define INPUT_SIZE  4096
#define LINE_MAX    256
#define MAX_READERS 32

static bool have_fb;

/* Input that is ready to be read: a ring buffer. */
static char input[INPUT_SIZE];
static size_t in_head, in_tail;     /* read at tail, write at head */
static int pending_eofs;            /* ^D on an empty line: reads return 0 */

/* The line being edited (cooked mode). */
static char line[LINE_MAX];
static size_t line_len;
static bool raw;
static int fg_pgrp;                     /* foreground process group, 0: none */
static int esc_state;               /* swallowing an escape sequence */

struct reader {
	uint64_t token;
	size_t max;
	int pgid;                       /* the reader's process group */
};
static struct reader readers[MAX_READERS];
static int nreaders;
static struct watchers watchers;        /* pollers */

/* ---------------------------------------------------------------- output */

static void serial_putc(char c)
{
	while (!(inb(COM1 + COM_LSR) & LSR_THRE))
		;
	outb(COM1 + COM_THR, c);
}

static void output(const char *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (buf[i] == '\n')
			serial_putc('\r');
		serial_putc(buf[i]);
	}
	if (have_fb)
		vt_write(buf, len);
}

static void echo(const char *s, size_t len)
{
	output(s, len);
	if (have_fb)
		vt_flush();
}

/* ----------------------------------------------------------------- input */

static size_t input_count(void)
{
	return in_head - in_tail;
}

static void input_push(const char *s, size_t len)
{
	for (size_t i = 0; i < len && input_count() < INPUT_SIZE; i++)
		input[in_head++ % INPUT_SIZE] = s[i];
}

/* How much one read may take now: in cooked mode, up to the end of a line. */
static size_t readable(size_t max)
{
	size_t n = 0, avail = input_count();
	while (n < avail && n < max) {
		char c = input[(in_tail + n++) % INPUT_SIZE];
		if (!raw && c == '\n')
			break;
	}
	return n;
}

/* May this reader have input now? */
static bool foreground(const struct reader *r)
{
	return fg_pgrp <= 0 || r->pgid == fg_pgrp;
}

static void drop_reader(int i)
{
	memmove(readers + i, readers + i + 1, (--nreaders - i) * sizeof(readers[0]));
}

/*
 * Answer waiting readers while there is input (or an end of file).  A
 * reader may have gone away meanwhile (killed, or interrupted by a
 * signal); then the input stays for the next one.
 */
static void serve_readers(void)
{
	char buf[INPUT_SIZE];

	for (int r = 0; r < nreaders;) {
		if (!foreground(&readers[r])) {
			r++;            /* (it waits) */
			continue;
		}
		size_t n = readable(readers[r].max);
		if (n == 0 && pending_eofs == 0)
			return;
		for (size_t i = 0; i < n; i++)
			buf[i] = input[(in_tail + i) % INPUT_SIZE];
		struct ipc_msg m = { .w = { n }, .sbuf = buf, .slen = n };
		if (ipc_reply(readers[r].token, &m) == 0) {
			in_tail += n;
			if (n == 0)
				pending_eofs--;
		}
		drop_reader(r);
	}
}

/* What poll sees (once serve_readers has run). */
static unsigned ready(void)
{
	return EPOLLOUT | (input_count() || pending_eofs ? EPOLLIN : 0);
}

/* Forget readers that stopped waiting (ipc_cred knows only live callers). */
static void prune_readers(void)
{
	struct ucred cr;
	for (int i = nreaders - 1; i >= 0; i--)
		if (sys_ipc_cred(readers[i].token, &cr) < 0)
			drop_reader(i);
}

/* ^C and ^\: signal the foreground process group. */
static void interrupt(int sig, const char *echoed)
{
	echo(echoed, 3);
	line_len = 0;
	if (fg_pgrp > 0)
		sys_kill(-fg_pgrp, sig);
}

/* One byte of keyboard or serial input. */
static void input_byte(char c)
{
	if (raw) {
		input_push(&c, 1);
		return;
	}
	/* Cooked mode does not edit with cursor keys: drop escape sequences. */
	if (esc_state) {
		if (esc_state == 1)
			esc_state = c == '[' ? 2 : 0;
		else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '~')
			esc_state = 0;
		return;
	}
	switch (c) {
	case '\033':
		esc_state = 1;
		break;
	case '\r':
	case '\n':
		line[line_len++] = '\n';
		echo("\n", 1);
		input_push(line, line_len);
		line_len = 0;
		break;
	case '\b':
	case 0x7f:
		if (line_len > 0) {
			line_len--;
			echo("\b \b", 3);
		}
		break;
	case 0x15:                      /* ^U */
		while (line_len > 0) {
			line_len--;
			echo("\b \b", 3);
		}
		break;
	case 0x04:                      /* ^D */
		if (line_len == 0)
			pending_eofs++;
		input_push(line, line_len);
		line_len = 0;
		break;
	case 0x03:                      /* ^C */
		interrupt(SIGINT, "^C\n");
		break;
	case 0x1c:                      /* ^\ */
		interrupt(SIGQUIT, "^\\\n");
		break;
	case 0x1a:                      /* ^Z */
		interrupt(SIGTSTP, "^Z\n");
		break;
	default:
		if ((unsigned char)c >= 0x20 && line_len < LINE_MAX - 1) {
			line[line_len++] = c;
			echo(&c, 1);
		}
		break;
	}
}

static void serial_input(void)
{
	while (inb(COM1 + COM_LSR) & LSR_DR)
		input_byte(inb(COM1 + COM_RBR));
}

/* ------------------------------------------------------------- requests */

static long console_request(struct ipc_msg *req, const char *buf, struct ipc_msg *reply)
{
	switch (IPC_LABEL(req->tag)) {
	case IPC_LABEL_NOTIFY:
		if (req->w[0] & NOTIFY_SERIAL)
			serial_input();
		return 0;
	case CON_INPUT: {
		size_t n = req->w[0] < 24 ? req->w[0] : 24;
		char bytes[24];
		memcpy(bytes, &req->w[1], sizeof(bytes));
		for (size_t i = 0; i < n; i++)
			input_byte(bytes[i]);
		return 0;
	}
	case FILE_WRITE:
		output(buf, req->rlen);
		if (have_fb)
			vt_flush();
		return req->rlen;
	case FILE_READ: {
		struct ucred cr;
		int pid = sys_ipc_cred(req->token, &cr);
		if (pid < 0)
			return SERVER_DEFER;    /* gone already */
		if (nreaders == MAX_READERS)
			prune_readers();
		if (nreaders == MAX_READERS)
			return -EAGAIN;
		struct reader r = { req->token, req->w[1] < INPUT_SIZE ? req->w[1] : INPUT_SIZE,
				    sys_getpgid(pid) };
		if (!foreground(&r))
			sys_kill(-r.pgid, SIGTTIN);     /* a background job: stop it */
		readers[nreaders++] = r;
		return SERVER_DEFER;    /* answered by serve_readers() */
	}
	case FILE_POLL:
		return server_poll(&watchers, req, ready());
	case FILE_STAT: {
		static struct stat st = { .st_mode = S_IFCHR | 0620, .st_blksize = 1024 };
		reply->sbuf = &st;
		reply->slen = sizeof(st);
		return 0;
	}
	case FILE_IOCTL:
		switch (req->w[0]) {
		case IOCTL_TTY_SIZE: {
			int cols = 80, rows = 25;
			if (have_fb)
				vt_size(&cols, &rows);
			reply->w[1] = cols;
			reply->w[2] = rows;
			return 0;
		}
		case IOCTL_TTY_RAW:
			raw = req->w[1] != 0;
			return 0;
		case IOCTL_TTY_SETPGRP:
			fg_pgrp = req->w[1];
			return 0;
		case IOCTL_TTY_GETPGRP:
			reply->w[1] = fg_pgrp;
			return 0;
		default:
			return -ENOTTY;
		}
	case FILE_CLOSE:
	case FILE_DUP:
	case FILE_SYNC:
		return 0;
	default:
		return -ENOSYS;
	}
}

/* Each message may have brought input that waiting readers (or pollers) can have. */
static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	long r = console_request(req, buf, reply);
	serve_readers();
	if (watchers.first && (ready() & EPOLLIN))
		server_wake(&watchers, ready());
	return r;
}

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
	have_fb = true;
	sys_console_release();      /* the kernel stops drawing */

	/* Start with what the kernel has said so far. */
	static char klog[32768];
	long n = sys_klog_read(klog, sizeof(klog));
	if (n > 0)
		vt_write(klog, n);
	vt_flush();
}

int main(void)
{
	static char buf[IPC_MAX_BULK];
	int ep = sys_endpoint_create();

	/* init gives us device resources: "serial", "irq" and "framebuffer". */
	if (sys_ioport_enable(startup_handle("serial")) < 0)
		return 1;
	init_framebuffer();

	/* Serial input interrupts. */
	if (sys_irq_bind(startup_handle("irq"), IRQ_COM1, ep, NOTIFY_SERIAL) == 0) {
		outb(COM1 + COM_MCR, inb(COM1 + COM_MCR) | MCR_OUT2);
		outb(COM1 + COM_IER, 0x01);     /* data available */
		serial_input();
	}
	server_announce(ep);
	server_run(ep, buf, sizeof(buf), request);
}
