/*
 * printk: formatted kernel logging.
 *
 * Messages are kept in a ring buffer (readable by userspace for dmesg)
 * and written to every registered console.  A spinlock keeps lines from
 * different CPUs from interleaving.
 */
#include <kernel/arch.h>
#include <kernel/console.h>
#include <kernel/printk.h>
#include <kernel/spinlock.h>
#include <string.h>
#include "../../lib/format.h"

static struct console *consoles;
static spinlock_t printk_lock = SPINLOCK_INIT;

static char klog[CONFIG_KERNEL_LOG_SIZE];
static size_t klog_head;        /* total bytes ever written */

void console_register(struct console *con)
{
	con->enabled = true;
	con->next = consoles;
	consoles = con;
}

void console_write(const char *buf, size_t len)
{
	for (struct console *c = consoles; c; c = c->next)
		if (c->enabled)
			c->write(c, buf, len);
}

/* Batch characters so consoles see whole chunks instead of single bytes. */
struct pbuf {
	char buf[128];
	size_t len;
};

static void pbuf_flush(struct pbuf *p)
{
	console_write(p->buf, p->len);
	p->len = 0;
}

static void pbuf_putc(void *ctx, char c)
{
	struct pbuf *p = ctx;
	klog[klog_head++ % sizeof(klog)] = c;
	p->buf[p->len++] = c;
	if (p->len == sizeof(p->buf) || c == '\n')
		pbuf_flush(p);
}

void vprintk(const char *fmt, va_list ap)
{
	struct pbuf p = { .len = 0 };
	unsigned long flags = irq_save();

	spin_lock(&printk_lock);
	vformat(pbuf_putc, &p, fmt, ap);
	pbuf_flush(&p);
	spin_unlock(&printk_lock);
	irq_restore(flags);
}

void printk(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vprintk(fmt, ap);
	va_end(ap);
}

size_t klog_read(char *buf, size_t size)
{
	unsigned long flags = irq_save();
	spin_lock(&printk_lock);

	size_t avail = MIN(klog_head, sizeof(klog));
	size_t n = MIN(avail, size);
	size_t start = klog_head - n;
	for (size_t i = 0; i < n; i++)
		buf[i] = klog[(start + i) % sizeof(klog)];

	spin_unlock(&printk_lock);
	irq_restore(flags);
	return n;
}

static volatile int panicking;

void panic(const char *fmt, ...)
{
	va_list ap;

	cli();
	/* A nested panic (e.g. from inside printk) must not deadlock. */
	if (__atomic_exchange_n(&panicking, 1, __ATOMIC_SEQ_CST)) {
		arch_halt();
	}
	printk_lock = (spinlock_t)SPINLOCK_INIT;

	printk("\nKERNEL PANIC: ");
	va_start(ap, fmt);
	vprintk(fmt, ap);
	va_end(ap);
	printk("\n");
	arch_backtrace();
	arch_halt();
}
