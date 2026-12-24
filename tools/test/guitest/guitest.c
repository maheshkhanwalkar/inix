/*
 * guitest: libgui and libdraw, on the display (which must be on the
 * screen, Ctrl-Alt-F5, for frames to come).  Run as root: what is on
 * the screen is looked at with DPY_SCREENSHOT.
 *
 * guitest -c text puts text on the clipboard, and keeps it there (to be
 * pasted elsewhere) for ten seconds.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inix/gui.h>
#include <inix/ipc.h>
#include <inix/server.h>
#include <inix/sys.h>

#define RED     0xc03020
#define GREEN   0x20c030
#define BLUE    0x2040c0
#define BLACK   0x000000
#define WHITE   0xffffff

static int failures;
static int service, screen_w, screen_h, shot_obj;
static uint32_t *shot;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	failures += !ok;
}

static long count(uint32_t color)
{
	int h = sys_handle_dup(shot_obj, 0);
	struct ipc_msg m = { .tag = DPY_SCREENSHOT | IPC_TAG_HANDLE, .w = { 0, 0, 0, h } };
	long r = ipc_rpc(service, &m), n = 0;
	sys_handle_close(h);
	if (r < 0)
		return -1;
	for (long i = 0; i < (long)screen_w * screen_h; i++)
		n += (shot[i] & 0xffffff) == color;
	return n;
}

/* What the window draws, as the test goes. */
static enum { FILL_RED, FILL_GREEN, SHAPES, TRUETYPE, CLEAR } mode;
static struct font *sans;
static int draws, resizes, last_w, last_h, ticks;

static void draw(struct gui_window *w, struct draw *d, void *arg)
{
	(void)arg;
	int width, height;
	gui_size(w, &width, &height);
	draws++;
	struct draw_rect all = { 0, 0, width, height };
	if (mode == CLEAR) {            /* transparent, but a red square */
		draw_clear(d, all);
		draw_fill(d, (struct draw_rect){ 0, 0, 10, 10 }, draw_rgb(RED));
		return;
	}
	if (mode == FILL_RED || mode == FILL_GREEN) {
		draw_fill(d, all, draw_rgb(mode == FILL_RED ? RED : GREEN));
		return;
	}
	draw_fill(d, all, draw_rgb(WHITE));
	if (mode == TRUETYPE) {
		draw_text(d, sans, 10, 40, "Hello", draw_rgb(BLACK));
		return;
	}
	draw_circle(d, 50, 50, 20, draw_rgb(BLUE));
	draw_text(d, font_builtin(2), 100, 40, "Hi", draw_rgb(BLACK));
}

static void resized(struct gui_window *w, int width, int height, void *arg)
{
	(void)w, (void)arg;
	resizes++;
	last_w = width;
	last_h = height;
}

static void tick(void *arg)
{
	(void)arg;
	ticks++;
}

/* What a paste brought: pasted is set once it has come. */
static bool pasted;
static char *paste_text;
static size_t paste_len;

static void got_paste(const char *text, size_t len, void *arg)
{
	(void)arg;
	pasted = true;
	free(paste_text);
	paste_text = text ? malloc(len + 1) : NULL;
	if (paste_text)
		memcpy(paste_text, text, len + 1);
	paste_len = len;
}

/* Paste, and turn the loop till it has come (or two seconds go by). */
static void paste(struct gui *g)
{
	pasted = false;
	gui_paste(g, got_paste, NULL);
	for (uint64_t end = sys_clock() + 2000000000ull; !pasted && sys_clock() < end;)
		gui_dispatch(g, 10);
}

/* Turn the loop until cond holds (or a second goes by), and a little more. */
#define UNTIL(g, cond) do {                                                  \
	for (int i_ = 0; i_ < 50 && !(cond); i_++)                           \
		gui_dispatch(g, 20);                                         \
	for (int i_ = 0; i_ < 5; i_++)                                       \
		gui_dispatch(g, 10);                                         \
} while (0)

/* guitest -c text */
static int copy_for_a_while(const char *text)
{
	struct gui *g = gui_open();
	if (!g)
		return 1;
	gui_copy(g, text, strlen(text));
	for (uint64_t end = sys_clock() + 10000000000ull; sys_clock() < end;)
		gui_dispatch(g, 100);
	gui_close(g);
	return 0;
}

int main(int argc, char **argv)
{
	static const struct gui_handlers handlers = { .draw = draw, .resized = resized };
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc == 3 && strcmp(argv[1], "-c") == 0)
		return copy_for_a_while(argv[2]);
	service = ns_lookup("display", false);
	struct gui *g = gui_open();
	check("opens the display", service > 0 && g);
	if (!g)
		return 1;
	gui_screen_size(g, &screen_w, &screen_h);
	size_t size = ((size_t)screen_w * screen_h * 4 + 4095) & ~4095ul;
	shot_obj = sys_memobj_create(size);
	shot = (uint32_t *)sys_vm_map_obj(shot_obj, 0, size, PROT_READ);

	struct gui_window *w = gui_window(g, "guitest", 200, 150, &handlers, NULL);
	UNTIL(g, draws >= 1);
	check("a window is drawn", draws == 1 && count(RED) == 200 * 150);

	mode = FILL_GREEN;
	gui_damage(w, (struct draw_rect){ 10, 10, 20, 20 });
	UNTIL(g, draws >= 2);
	check("a part drawn again, the rest kept",
	      draws == 2 && count(GREEN) == 400 && count(RED) == 200 * 150 - 400);

	mode = SHAPES;
	gui_redraw(w);
	UNTIL(g, draws >= 3);
	long blue = count(BLUE), black = count(BLACK);
	check("a circle, its edge smoothed", blue > 3.14 * 19 * 19 && blue < 3.15 * 20 * 20);
	check("text", black > 20 && black < 2 * 16 * 32);

	struct face *face = face_open("DejaVuSans");
	sans = font_new(face, 24);
	check("a TrueType font", face && sans && sans->height == 29 && sans->ascent == 23);
	if (sans) {
		mode = TRUETYPE;
		gui_redraw(w);
		UNTIL(g, draws >= 4);
		black = count(BLACK);
		int width = text_width(sans, "Hello");
		check("drawn, smoothed", width > 55 && width < 75 && black > 30 && black < 400);
		font_free(sans);
	}
	face_close(face);
	check("a font by name, or the built-in one", font_named("mono", 14) != font_builtin(1) &&
						      font_named("no-such", 16) == font_builtin(1));

	int id = gui_timer(g, 30, true, tick, NULL);
	UNTIL(g, ticks >= 3);
	gui_timer_cancel(g, id);
	check("a timer, again and again", ticks >= 3);

	mode = FILL_RED;
	gui_set_maximized(w, true);
	int before = draws;
	UNTIL(g, resizes >= 1 && draws > before);
	check("maximized: told the size", resizes == 1 && last_w == screen_w - 8 &&
					  last_h == screen_h - 36 &&
					  (gui_state(w) & DPY_CF_MAXIMIZED));
	check("and drawn at it", count(RED) == (long)last_w * last_h);
	gui_set_maximized(w, false);
	UNTIL(g, resizes >= 2);
	check("and back", last_w == 200 && last_h == 150);

	/* Transparent pixels show what is below, unless the window is opaque. */
	mode = CLEAR;
	before = draws;
	gui_redraw(w);
	UNTIL(g, draws > before);
	long dark = count(BLACK);
	check("cleared: what is below shows", count(RED) == 100);
	before = draws;
	gui_set_opaque(w, true);
	UNTIL(g, draws > before);
	check("opaque: alpha is not looked at (cleared is black)",
	      count(RED) == 100 && count(BLACK) >= dark + 200 * 150 - 100);
	mode = FILL_RED;
	before = draws;
	gui_set_opaque(w, false);
	UNTIL(g, draws > before);

	mode = FILL_GREEN;
	gui_popup(w, 20, 20, 60, 40, &handlers, NULL);
	UNTIL(g, count(GREEN) == 60 * 40);
	check("a popup", count(GREEN) == 60 * 40);
	gui_window_destroy(w);
	UNTIL(g, count(RED) == 0);
	check("destroying the window takes its popup", count(RED) == 0 && count(GREEN) == 0);

	/* The clipboard: copied and pasted here, through the display and a pipe. */
	gui_copy(g, "héllo", strlen("héllo"));
	paste(g);
	check("copy, then paste", pasted && paste_text && strcmp(paste_text, "héllo") == 0);
	size_t big = 300000;                    /* (more than a pipe holds) */
	char *text = malloc(big);
	for (size_t i = 0; i < big; i++)
		text[i] = 'a' + i % 26;
	gui_copy(g, text, big);
	paste(g);
	check("a big paste, all of it", pasted && paste_len == big && paste_text &&
					memcmp(paste_text, text, big) == 0);
	free(text);
	struct gui *g2 = gui_open();
	if (g2) {
		gui_copy(g2, "other", 5);
		gui_dispatch(g2, 0);
		/* (g pastes, g2 must answer: turn both) */
		pasted = false;
		gui_paste(g, got_paste, NULL);
		for (int i = 0; i < 100 && !pasted; i++) {
			gui_dispatch(g2, 5);
			gui_dispatch(g, 5);
		}
		check("another program's copy, pasted", pasted && paste_text &&
							strcmp(paste_text, "other") == 0);
		gui_close(g2);
	}
	UNTIL(g, false);
	paste(g);
	check("its program gone, nothing to paste", pasted && !paste_text);
	gui_close(g);
	printf("guitest: %d failed\n", failures);
	return failures != 0;
}
