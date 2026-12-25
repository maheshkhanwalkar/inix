/*
 * ARM's PL011 UART, the firmware's serial console (from ACPI's SPCR, by
 * way of the loader), used as a polled kernel console.  The loader maps
 * it at the direct map's address for it, and so does pmap_bootstrap,
 * so it works from the first instruction on.
 */
#include <sys/boot.h>
#include <sys/cons.h>
#include <vm/vm.h>

#define UART_DR   0x00
#define UART_FR   0x18
#define  FR_TXFF  (1u << 5)             /* transmit FIFO full */

static volatile uint8_t *uart;

static void serial_putc(char c)
{
	for (int spins = 0; spins < 100000; spins++)
		if (!(*(volatile uint32_t *)(uart + UART_FR) & FR_TXFF))
			break;
	*(volatile uint32_t *)(uart + UART_DR) = (uint8_t)c;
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

void serial_init(void)
{
#ifdef CONFIG_SERIAL_CONSOLE
	if (boot_info.serial.type != BOOT_SERIAL_PL011)
		return;
	uart = phys_to_virt(boot_info.serial.base);    /* (the firmware set it up) */
	console_register(&serial_console);
#endif
}
