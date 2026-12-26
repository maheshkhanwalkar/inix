/*
 * Framebuffer text console for kernel messages.
 *
 * Draws the built-in 8x16 font into a linear 32bpp framebuffer.  It is
 * deliberately simple (no escape sequences).  It starts at the kernel's
 * first message, on the loader's mapping of the framebuffer (see
 * <sys/bootinfo.h>), and moves to the kernel's own once there is one.
 *
 * The text on the screen is kept in memory (text[]), with what has been
 * drawn of it (shown[]): a change draws only the cells that differ, and
 * the screen is never read back, which on a real graphics card is very
 * slow.  The userspace console server owns the screen once it starts;
 * this console then keeps only its text, which a panic draws again, in
 * the panic's colours, with the panic below it.
 */
#include <sys/cons.h>
#include <sys/systm.h>
#include <sys/bootinfo.h>
#include <lib/libkern/libkern.h>
#include <dev/wsfont/wsfont.h>

/* The most text kept: a 4K screen is 480x135 characters. */
#define MAX_COLS 512
#define MAX_ROWS 192

static struct {
	uint32_t *fb;               /* NULL while it may not be drawn on */
	bool drawing;               /* false once userspace owns the screen */
	uint32_t pitch;             /* in pixels */
	uint32_t cols, rows;
	uint32_t x, y;              /* cursor, in characters */
	uint32_t fg, bg;
	const struct boot_framebuffer *info;
} con;

static unsigned char text[MAX_ROWS][MAX_COLS];
static unsigned char shown[MAX_ROWS][MAX_COLS];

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

/* Draw the cells of rows [from, to) whose text is not what is shown. */
static void sync(uint32_t from, uint32_t to)
{
	if (!con.fb || !con.drawing)
		return;
	for (uint32_t y = from; y < to; y++)
		for (uint32_t x = 0; x < con.cols; x++)
			if (shown[y][x] != text[y][x]) {
				draw_char(x, y, text[y][x]);
				shown[y][x] = text[y][x];
			}
}

/* Draw it all again: on a screen someone else drew on, or in new colours. */
static void redraw(void)
{
	memset(shown, 0, sizeof(shown));        /* (text has no NULs) */
	sync(0, con.rows);
}

static void newline(void)
{
	con.x = 0;
	if (++con.y < con.rows)
		return;
	con.y = con.rows - 1;
	memmove(text[0], text[1], sizeof(text[0]) * (con.rows - 1));
	memset(text[con.rows - 1], ' ', sizeof(text[0]));
	sync(0, con.rows);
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
			text[con.y][con.x] = ch ? ch : ' ';
			sync(con.y, con.y + 1);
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

/*
 * Start, on mapping (the loader's), and show the log so far.  The parts
 * of the screen beyond the text kept stay the background's colour.
 */
void fbcon_init(const struct boot_framebuffer *fb, void *mapping)
{
	if (!fb->phys || !mapping)
		return;
	con.info = fb;
	con.fb = mapping;
	con.drawing = true;
	con.pitch = fb->pitch / 4;
	con.cols = MIN(fb->width / FONT_WIDTH, MAX_COLS);
	con.rows = MIN(fb->height / FONT_HEIGHT, MAX_ROWS);
	con.fg = rgb(fb, 0xc0, 0xc0, 0xc0);
	con.bg = rgb(fb, 0, 0, 0);
	for (uint32_t y = 0; y < fb->height; y++)
		for (uint32_t x = 0; x < fb->width; x++)
			con.fb[y * con.pitch + x] = con.bg;
	memset(text, ' ', sizeof(text));
	memset(shown, ' ', sizeof(shown));
	console_register(&fb_console);
}

/*
 * The mapping goes (the kernel changes page tables): only the text is
 * kept until fbcon_remap gives another, on which it is drawn again.
 */
void fbcon_pause(void)
{
	con.fb = NULL;
}

void fbcon_remap(void *mapping)
{
	if (!con.info || !mapping)
		return;
	con.fb = mapping;
	redraw();
}

/* Userspace has the screen: keep the text, but draw nothing. */
void fbcon_disable(void)
{
	con.drawing = false;
}

/*
 * A panic: the screen is the kernel's again, whoever drew on it.  The
 * log's last lines are drawn in the panic's colours (light on red), and
 * the panic follows them.  The other CPUs are stopped.
 */
void fbcon_panic(void)
{
	if (!con.fb)
		return;
	con.fg = rgb(con.info, 0xff, 0xff, 0xff);
	con.bg = rgb(con.info, 0x80, 0, 0);
	for (uint32_t y = 0; y < con.info->height; y++)
		for (uint32_t x = 0; x < con.info->width; x++)
			con.fb[y * con.pitch + x] = con.bg;
	con.drawing = true;
	redraw();
}
