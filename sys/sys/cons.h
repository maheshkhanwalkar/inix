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
	bool released;          /* a server has it: written only in a panic */
	struct console *next;
};

void console_register(struct console *con);
uint64_t console_release(const char *name);
void console_reclaim(void);
void console_write(const char *buf, size_t len);

/* Framebuffer console (sys/dev/fbcon.c, CONFIG_FB_CONSOLE). */
struct boot_framebuffer;
#ifdef CONFIG_FB_CONSOLE
void fbcon_init(const struct boot_framebuffer *fb, void *mapping);
void fbcon_pause(void);
void fbcon_remap(void *mapping);
void fbcon_disable(void);
void fbcon_panic(void);
#else
static inline void fbcon_init(const struct boot_framebuffer *fb, void *mapping) { }
static inline void fbcon_pause(void) { }
static inline void fbcon_remap(void *mapping) { }
static inline void fbcon_disable(void) { }
static inline void fbcon_panic(void) { }
#endif

#endif
