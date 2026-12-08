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
 * read returns at most one line, and ^C and ^\ send SIGINT and SIGQUIT
 * to the foreground process group (which the shell sets).  In raw mode
 * bytes are passed through.
 * Readers that find no input wait: their reply is sent when it arrives.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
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
#define IRQ_RES     1       /* handles from init, resources for: IRQ_COM1, */
#define COM1_RES    2       /* the COM1 ports, */
#define FB_RES      3       /* the framebuffer, if there is one */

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
};
static struct reader readers[MAX_READERS];
static int nreaders;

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

	while (nreaders > 0) {
		size_t n = readable(readers[0].max);
		if (n == 0 && pending_eofs == 0)
			return;
		for (size_t i = 0; i < n; i++)
			buf[i] = input[(in_tail + i) % INPUT_SIZE];
		struct ipc_msg m = { .w = { n }, .sbuf = buf, .slen = n };
		if (ipc_reply(readers[0].token, &m) == 0) {
			in_tail += n;
			if (n == 0)
				pending_eofs--;
		}
		drop_reader(0);
	}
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

static void handle(struct ipc_msg *m, uint64_t *token, char *buf)
{
	switch (IPC_LABEL(m->tag)) {
	case IPC_LABEL_NOTIFY:
		if (m->w[0] & NOTIFY_SERIAL)
			serial_input();
		*token = 0;
		break;
	case CON_INPUT: {
		size_t n = m->w[0] < 24 ? m->w[0] : 24;
		char bytes[24];
		memcpy(bytes, &m->w[1], sizeof(bytes));
		for (size_t i = 0; i < n; i++)
			input_byte(bytes[i]);
		*m = (struct ipc_msg){ 0 };
		break;
	}
	case FILE_WRITE: {
		size_t n = m->rlen;
		output(buf, n);
		if (have_fb)
			vt_flush();
		*m = (struct ipc_msg){ .w = { n } };
		break;
	}
	case FILE_READ:
		if (nreaders == MAX_READERS)
			prune_readers();
		if (nreaders == MAX_READERS) {
			*m = (struct ipc_msg){ .w = { -EAGAIN } };
			break;
		}
		readers[nreaders++] = (struct reader){ *token, m->w[1] < INPUT_SIZE ? m->w[1] : INPUT_SIZE };
		*token = 0;             /* answered by serve_readers() */
		break;
	case FILE_STAT: {
		static struct stat st = { .st_mode = S_IFCHR | 0620, .st_blksize = 1024 };
		*m = (struct ipc_msg){ .sbuf = &st, .slen = sizeof(st) };
		break;
	}
	case FILE_IOCTL:
		if (m->w[0] == IOCTL_TTY_SIZE) {
			int cols = 80, rows = 25;
			if (have_fb)
				vt_size(&cols, &rows);
			*m = (struct ipc_msg){ .w = { 0, cols, rows } };
		} else if (m->w[0] == IOCTL_TTY_RAW) {
			raw = m->w[1] != 0;
			*m = (struct ipc_msg){ 0 };
		} else if (m->w[0] == IOCTL_TTY_SETPGRP) {
			fg_pgrp = m->w[1];
			*m = (struct ipc_msg){ 0 };
		} else if (m->w[0] == IOCTL_TTY_GETPGRP) {
			*m = (struct ipc_msg){ .w = { 0, fg_pgrp } };
		} else {
			*m = (struct ipc_msg){ .w = { -ENOTTY } };
		}
		break;
	case FILE_CLOSE:
	case FILE_DUP:
	case FILE_SYNC:
		*m = (struct ipc_msg){ 0 };
		break;
	default:
		if (m->tag & IPC_TAG_HANDLE)
			sys_handle_close(m->w[3]);
		*m = (struct ipc_msg){ .w = { -ENOSYS } };
		break;
	}
}

static void init_framebuffer(void)
{
	struct sys_bootinfo bi;

	if (sys_bootinfo(&bi) < 0 || !bi.fb_phys || bi.fb_pitch < bi.fb_width * 4)
		return;     /* no framebuffer (or not 32 bits per pixel): serial only */
	long va = sys_vm_map_phys(FB_RES, bi.fb_phys, bi.fb_size, MAP_WRITE_COMBINE);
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

	if (sys_ioport_enable(COM1_RES) < 0)
		return 1;
	init_framebuffer();

	/* Serial input interrupts. */
	if (sys_irq_bind(IRQ_RES, IRQ_COM1, ep, NOTIFY_SERIAL) == 0) {
		outb(COM1 + COM_MCR, inb(COM1 + COM_MCR) | MCR_OUT2);
		outb(COM1 + COM_IER, 0x01);     /* data available */
		serial_input();
	}
	server_announce(ep);

	struct ipc_msg m = { 0 };
	uint64_t token = 0;
	for (;;) {
		m.rbuf = buf;
		m.rmax = sizeof(buf);
		if (ipc_reply_recv(token, ep, &m) < 0) {
			token = 0;
			m = (struct ipc_msg){ 0 };
			continue;
		}
		token = m.token;
		handle(&m, &token, buf);
		serve_readers();
	}
}
