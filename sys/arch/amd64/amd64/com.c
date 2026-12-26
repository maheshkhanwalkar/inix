/* 16550 UART on COM1, used as a polled kernel console. */
#include <sys/cons.h>
#include <machine/cpufunc.h>

#define COM1 0x3f8

enum { THR = 0, IER = 1, FCR = 2, LCR = 3, MCR = 4, LSR = 5, SCR = 7 };
#define LSR_THR_EMPTY 0x20

static void serial_putc(char c)
{
	for (int spins = 0; spins < 100000; spins++)
		if (inb(COM1 + LSR) & LSR_THR_EMPTY)
			break;
	outb(COM1 + THR, c);
}

static void serial_write(struct console *con, const char *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (buf[i] == '\n')
			serial_putc('\r');
		serial_putc(buf[i]);
	}
}

static struct console serial_console = {
	.name = "serial",
	.write = serial_write,
};

/* Is there a UART on COM1?  (Many machines now have none.) */
bool com_present;

void serial_init(void)
{
	/* Probe: the scratch register reads back what we wrote if a UART exists. */
	outb(COM1 + SCR, 0x5a);
	com_present = inb(COM1 + SCR) == 0x5a;
#ifdef CONFIG_SERIAL_CONSOLE
	if (!com_present)
		return;

	outb(COM1 + IER, 0x00);         /* no interrupts */
	outb(COM1 + LCR, 0x80);         /* DLAB on: set divisor */
	outb(COM1 + THR, 1);            /* 115200 baud */
	outb(COM1 + IER, 0);
	outb(COM1 + LCR, 0x03);         /* 8 data bits, no parity, 1 stop bit */
	outb(COM1 + FCR, 0xc7);         /* enable and clear FIFOs */
	outb(COM1 + MCR, 0x03);         /* DTR, RTS */
	console_register(&serial_console);
#endif
}
