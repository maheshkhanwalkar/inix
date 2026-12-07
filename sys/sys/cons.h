/*
 * Kernel consoles: sinks for printf output (serial port, framebuffer).
 * Userspace drivers take over the screen once the system is up; the
 * kernel consoles remain for diagnostics and panics.
 */
#ifndef _SYS_CONS_H_
#define _SYS_CONS_H_

#include <sys/types.h>

struct console {
	const char *name;
	void (*write)(struct console *con, const char *buf, size_t len);
	bool enabled;
	struct console *next;
};

void console_register(struct console *con);
void console_write(const char *buf, size_t len);

/* Framebuffer console (sys/dev/fbcon.c). */
struct boot_framebuffer;
void fbcon_init(const struct boot_framebuffer *fb, void *mapping);
void fbcon_disable(void);

#endif
