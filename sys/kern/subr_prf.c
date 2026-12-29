/*
 * printf: formatted kernel logging, and the kernel's consoles.
 *
 * Each line printed is a record in the kernel's message buffer
 * (subr_log.c, <sys/klog.h>), which shows it on every registered
 * console.  The buffer's lock keeps lines from different CPUs apart.
 */
#include <sys/cons.h>
#include <sys/klog.h>
#include <sys/machdep.h>
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <lib/libkern/libkern.h>
#include <lib/libc/format.h>

static struct console *consoles;

static void replay_to(void *arg, const char *buf, size_t len)
{
	struct console *con = arg;
	con->write(con, buf, len);
}

/*
 * Register a console.  It first receives what was logged so far, so a
 * console that comes up late (e.g. the framebuffer, which needs the VM
 * system) still shows the whole boot log.
 */
void console_register(struct console *con)
{
	unsigned long flags = klog_lock();
	klog_replay(replay_to, con);
	con->enabled = true;
	con->next = consoles;
	consoles = con;
	klog_unlock(flags);
}

/*
 * A server has the consoles of this name (NULL: none): from the next
 * record on, which is returned, they are its to write.  (A device two
 * writers share mixes their output character by character.)
 */
uint64_t console_release(const char *name)
{
	unsigned long flags = klog_lock();
	for (struct console *c = consoles; c; c = c->next)
		if (name && strcmp(c->name, name) == 0)
			c->released = true;
	uint64_t seq = klog_next_seq();
	klog_unlock(flags);
	return seq;
}

/* The machine stops: what the kernel says last, it writes itself. */
void console_reclaim(void)
{
	unsigned long flags = klog_lock();
	for (struct console *c = consoles; c; c = c->next)
		c->released = false;
	klog_unlock(flags);
}

/* (Under the buffer's lock.) */
void console_write(const char *buf, size_t len)
{
	for (struct console *c = consoles; c; c = c->next)
		if (c->enabled && (!c->released || panicking))
			c->write(c, buf, len);
}

static void putc_log(void *ctx, char c)
{
	(void)ctx;
	klog_putc(c);
}

void vprintf(const char *fmt, va_list ap)
{
	unsigned long flags = klog_lock();
	vformat(putc_log, NULL, fmt, ap);
	klog_unlock(flags);
}

/* As printf, at a level of syslog(3)'s (<sys/systm.h>). */
void log(int level, const char *fmt, ...)
{
	va_list ap;
	unsigned long flags = klog_lock();
	klog_line_level(level);
	va_start(ap, fmt);
	vformat(putc_log, NULL, fmt, ap);
	va_end(ap);
	klog_unlock(flags);
}

void printf(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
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
	klog_lock_reset();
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
