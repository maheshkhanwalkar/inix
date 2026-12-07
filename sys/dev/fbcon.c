/*
 * Framebuffer text console for kernel messages.
 *
 * Draws the built-in 8x16 font into a linear 32bpp framebuffer.  It is
 * deliberately simple (no escape sequences); the userspace console server
 * owns the screen once it starts, after which this console is disabled
 * except to show a panic.
 */
#include <sys/cons.h>
#include <sys/systm.h>
#include <sys/bootinfo.h>
#include <lib/libkern/libkern.h>
#include <dev/wsfont/wsfont.h>

static struct {
	uint32_t *fb;
	uint32_t pitch;             /* in pixels */
	uint32_t cols, rows;
	uint32_t x, y;              /* cursor, in characters */
	uint32_t fg, bg;
} con;

static void draw_char(uint32_t cx, uint32_t cy, unsigned char c)
{
	const unsigned char *glyph = spleen8x16[c];
	uint32_t *row = con.fb + cy * FONT_HEIGHT * con.pitch + cx * FONT_WIDTH;

	for (int y = 0; y < FONT_HEIGHT; y++, row += con.pitch) {
		unsigned bits = glyph[y];
		for (int x = 0; x < FONT_WIDTH; x++)
			row[x] = (bits & (0x80 >> x)) ? con.fg : con.bg;
	}
}

static void scroll(void)
{
	size_t line = (size_t)con.pitch * FONT_HEIGHT;
	memmove(con.fb, con.fb + line, line * (con.rows - 1) * sizeof(uint32_t));
	uint32_t *last = con.fb + line * (con.rows - 1);
	for (size_t i = 0; i < line; i++)
		last[i] = con.bg;
}

static void newline(void)
{
	con.x = 0;
	if (++con.y == con.rows) {
		scroll();
		con.y = con.rows - 1;
	}
}

static void fbcon_write(struct console *c, const char *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		unsigned char ch = buf[i];
		switch (ch) {
		case '\n':
			newline();
			break;
		case '\r':
			con.x = 0;
			break;
		case '\t':
			con.x = MIN((con.x + 8) & ~7u, con.cols - 1);
			break;
		default:
			draw_char(con.x, con.y, ch);
			if (++con.x == con.cols)
				newline();
		}
	}
}

static struct console fb_console = {
	.name = "fbcon",
	.write = fbcon_write,
};

static uint32_t rgb(const struct boot_framebuffer *fb, uint8_t r, uint8_t g, uint8_t b)
{
	return (uint32_t)r << fb->red_shift | (uint32_t)g << fb->green_shift |
	       (uint32_t)b << fb->blue_shift;
}

void fbcon_init(const struct boot_framebuffer *fb, void *mapping)
{
#ifdef CONFIG_FB_CONSOLE
	if (!fb->phys || !mapping)
		return;
	con.fb = mapping;
	con.pitch = fb->pitch / 4;
	con.cols = fb->width / FONT_WIDTH;
	con.rows = fb->height / FONT_HEIGHT;
	con.fg = rgb(fb, 0xc0, 0xc0, 0xc0);
	con.bg = rgb(fb, 0, 0, 0);
	for (uint32_t y = 0; y < fb->height; y++)
		for (uint32_t x = 0; x < fb->width; x++)
			con.fb[y * con.pitch + x] = con.bg;
	console_register(&fb_console);
#endif
}

void fbcon_disable(void)
{
	fb_console.enabled = false;
}
