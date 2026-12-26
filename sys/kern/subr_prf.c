/*
 * printf: formatted kernel logging.
 *
 * Messages are kept in a ring buffer (readable by userspace for dmesg)
 * and written to every registered console.  A spinlock keeps lines from
 * different CPUs from interleaving.
 */
#include <sys/errno.h>
#include <sys/machdep.h>
#include <sys/cons.h>
#include <sys/sysproto.h>
#include <sys/systm.h>
#include <sys/spinlock.h>
#include <vm/vm_map.h>
#include <machine/frame.h>
#include <lib/libkern/libkern.h>
#include <lib/libc/format.h>

static struct console *consoles;
static spinlock_t prf_lock = SPINLOCK_INIT;

static char klog[CONFIG_KERNEL_LOG_SIZE];
static size_t klog_head;        /* total bytes ever written */

/*
 * Register a console.  It first receives everything logged so far, so a
 * console that comes up late (e.g. the framebuffer, which needs the VM
 * system) still shows the whole boot log.
 */
void console_register(struct console *con)
{
	unsigned long flags = irq_save();
	spin_lock(&prf_lock);

	size_t n = MIN(klog_head, sizeof(klog));
	size_t start = (klog_head - n) % sizeof(klog);
	size_t first = MIN(n, sizeof(klog) - start);
	con->write(con, klog + start, first);
	con->write(con, klog, n - first);

	con->enabled = true;
	con->next = consoles;
	consoles = con;
	spin_unlock(&prf_lock);
	irq_restore(flags);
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

void vprintf(const char *fmt, va_list ap)
{
	struct pbuf p = { .len = 0 };
	unsigned long flags = irq_save();

	spin_lock(&prf_lock);
	vformat(pbuf_putc, &p, fmt, ap);
	pbuf_flush(&p);
	spin_unlock(&prf_lock);
	irq_restore(flags);
}

void printf(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

/*
 * Read the kernel log: with pos NULL, its last size bytes; else from
 * *pos (a count of bytes ever written; from the oldest still kept if
 * that is gone), up to size bytes, and *pos moves past them.
 */
size_t klog_read(char *buf, size_t size, uint64_t *pos)
{
	unsigned long flags = irq_save();
	spin_lock(&prf_lock);

	size_t oldest = klog_head - MIN(klog_head, sizeof(klog));
	size_t start, n;
	if (pos) {
		start = MAX(MIN(*pos, klog_head), oldest);
		n = MIN(klog_head - start, size);
		*pos = start + n;
	} else {
		n = MIN(klog_head - oldest, size);
		start = klog_head - n;
	}
	for (size_t i = 0; i < n; i++)
		buf[i] = klog[(start + i) % sizeof(klog)];

	spin_unlock(&prf_lock);
	irq_restore(flags);
	return n;
}

volatile int panicking;

void panic(const char *fmt, ...)
{
	va_list ap;

	intr_disable();
	/* A nested panic (e.g. from inside printf) must not deadlock. */
	if (__atomic_exchange_n(&panicking, 1, __ATOMIC_SEQ_CST)) {
		arch_halt();
	}
	cpu_halt_others();
	prf_lock = (spinlock_t)SPINLOCK_INIT;
	fbcon_panic();                  /* (on the screen, whoever had it) */

	printf("\nKERNEL PANIC: ");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
	arch_backtrace();
	printf("The system has stopped: restart the machine.\n");
	arch_halt();
}

int vsnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
	return vsnformat(buf, size, fmt, ap);
}

int snprintf(char *buf, size_t size, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int n = vsnformat(buf, size, fmt, ap);
	va_end(ap);
	return n;
}

/* ---------------------------------------------------- system calls */

long sys_debug_write(struct trap_frame *f)
{
	char buf[256];
	size_t len = MIN(frame_arg(f, 1), sizeof(buf));
	if (copyin((void *)frame_arg(f, 0), buf, len))
		return -EFAULT;
	printf("%.*s", (int)len, buf);
	return len;
}

long sys_klog_read(struct trap_frame *f)
{
	static char buf[CONFIG_KERNEL_LOG_SIZE];
	uint64_t pos, *upos = (uint64_t *)frame_arg(f, 2);
	if (upos && copyin(upos, &pos, sizeof(pos)))
		return -EFAULT;
	size_t n = klog_read(buf, MIN(frame_arg(f, 1), sizeof(buf)), upos ? &pos : NULL);
	if (copyout(buf, (void *)frame_arg(f, 0), n) ||
	    (upos && copyout(&pos, upos, sizeof(pos))))
		return -EFAULT;
	return n;
}
