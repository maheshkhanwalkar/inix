/*
 * panel: the bar along the top of the screen in a session.
 *
 * At the left, a menu of programs to start (and Log out); in the
 * middle, the date and local time, which start the calendar when
 * clicked; at the right, who is signed in.  The greeter starts the
 * panel when someone signs in, and the session lasts as long as it
 * does: Log out ends it, and with it the session.
 */
#include <pwd.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <inix/gui.h>
#include <inix/input.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/ui.h>

#define HEIGHT  32
#define MENU_W  132     /* the menu's button */

/* The menu: what each item starts (NULL: a line; "" : Log out). */
static const struct { const char *label, *path; } items[] = {
	{ "Terminal", "/bin/term" },
	{ "Files", "/bin/files" },
	{ "Calendar", "/bin/calendar" },
	{ "Calculator", "/bin/calc" },
	{ "Clock", "/bin/clock" },
	{ "Sketch", "/bin/sketch" },
	{ "Time Zone", "/bin/timezone" },
	{ NULL, NULL },
	{ "Log out", "" },
};
#define NITEMS  (int)(sizeof(items) / sizeof(items[0]))

static struct gui *gui;
static struct gui_window *bar, *popup;
static int width;
static char user[64];
static struct tm now;
static struct ui_menu menu;
static const char *labels[NITEMS];
static bool menu_hot, clock_hot;
static struct draw_rect clock_r;        /* the date and time */

static void start(const char *path)
{
	const char *name = strrchr(path, '/') + 1;
	int proc = spawnv(path, (char *[]){ (char *)name, NULL }, NULL);
	if (proc >= 0)
		sys_handle_close(proc);         /* (gone when it exits) */
	else
		fprintf(stderr, "panel: cannot run %s\n", path);
}

/* Nine dots, the menu's sign. */
static void dots(struct draw *d, int x, int y, uint32_t color)
{
	for (int i = 0; i < 9; i++)
		draw_circle(d, x + i % 3 * 5 + 1.5f, y + i / 3 * 5 + 1.5f, 1.6f, color);
}

static void draw(struct gui_window *w, struct draw *d, void *arg)
{
	(void)w, (void)arg;
	draw_gradient(d, (struct draw_rect){ 0, 0, width, HEIGHT }, draw_rgb(0x2b303b),
		      draw_rgb(0x20242c));
	draw_fill(d, (struct draw_rect){ 0, HEIGHT - 1, width, 1 }, draw_rgb(0x15181e));

	/* The menu's button. */
	struct draw_rect m = { 4, 4, MENU_W, HEIGHT - 8 };
	if (popup || menu_hot)
		draw_round_rect(d, m, 5, popup ? UI_ACCENT_DARK : draw_rgb(0x3b4252));
	dots(d, m.x + 10, m.y + 5, UI_ACCENT);
	ui_label(d, ui_bold(13), (struct draw_rect){ m.x + 32, m.y, m.w, m.h }, "Applications",
		 false, UI_TEXT);

	/* The date and time. */
	static const char *const wd[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
	static const char *const mo[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul",
					  "Aug", "Sep", "Oct", "Nov", "Dec" };
	char t[48];
	snprintf(t, sizeof(t), "%s %d %s   %02d:%02d", wd[now.tm_wday], now.tm_mday,
		 mo[now.tm_mon], now.tm_hour, now.tm_min);
	int tw = text_width(ui_bold(13), t) + 24;
	clock_r = (struct draw_rect){ (width - tw) / 2, 4, tw, HEIGHT - 8 };
	if (clock_hot)
		draw_round_rect(d, clock_r, 5, draw_rgb(0x3b4252));
	ui_label(d, ui_bold(13), clock_r, t, true, UI_TEXT);

	/* Who: their initial in a circle, and their name. */
	const struct font *f = ui_font(13);
	int nx = width - 12 - text_width(f, user);
	ui_label(d, f, (struct draw_rect){ nx, 0, width, HEIGHT }, user, false, UI_DIM);
	char initial[2] = { user[0] >= 'a' && user[0] <= 'z' ? user[0] - 32 : user[0], '\0' };
	draw_circle(d, nx - 16, HEIGHT / 2.0f, 10, UI_ACCENT_DARK);
	ui_label(d, ui_bold(11), (struct draw_rect){ nx - 26, 0, 20, HEIGHT }, initial, true,
		 UI_TEXT);
}

/* ------------------------------------------------------------------ the menu */

static void close_menu(void)
{
	if (!popup)
		return;
	gui_window_destroy(popup);
	popup = NULL;
	gui_redraw(bar);
}

static void menu_draw(struct gui_window *w, struct draw *d, void *arg)
{
	(void)w, (void)arg;
	ui_menu_draw(d, &menu, menu.w, menu.h);
}

static void menu_pointer(struct gui_window *w, const struct gui_pointer *p, void *arg)
{
	(void)arg;
	int chosen, r = ui_menu_pointer(&menu, p, &chosen);
	if (r & UI_ACTIVATE) {
		close_menu();
		if (!*items[chosen].path)
			gui_quit(gui);
		else
			start(items[chosen].path);
	} else if (r & UI_REDRAW) {
		gui_redraw(w);
	}
}

static void menu_key(struct gui_window *w, const struct gui_key *k, void *arg)
{
	(void)w, (void)arg;
	if (k->value && k->code == KEY_ESC)
		close_menu();
}

static void menu_close(struct gui_window *w, void *arg)
{
	(void)w, (void)arg;
	close_menu();
}

static void open_menu(void)
{
	static const struct gui_handlers handlers = {
		.draw = menu_draw, .pointer = menu_pointer, .key = menu_key, .close = menu_close,
	};
	int w, h;
	menu.hot = -1;
	ui_menu_size(&menu, &w, &h);
	popup = gui_popup(bar, 4, HEIGHT - 2, w, h, &handlers, NULL);
	gui_redraw(bar);
}

/* ------------------------------------------------------------------ the bar */

static bool inside(struct draw_rect r, int x, int y)
{
	return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

static void pointer(struct gui_window *w, const struct gui_pointer *p, void *arg)
{
	(void)w, (void)arg;
	bool mh = menu_hot, ch = clock_hot;
	menu_hot = p->type != GUI_LEAVE && p->x < MENU_W + 4;
	clock_hot = p->type != GUI_LEAVE && inside(clock_r, p->x, p->y);
	if (p->type == GUI_BUTTON && p->down && p->button == BTN_LEFT) {
		if (menu_hot && !popup)
			open_menu();
		else if (clock_hot)
			start("/bin/calendar");
	}
	if (mh != menu_hot || ch != clock_hot)
		gui_redraw(bar);
}

static void resized(struct gui_window *w, int wd, int ht, void *arg)
{
	(void)w, (void)ht, (void)arg;
	width = wd;
}

/* Every second: a new minute is drawn, or a new time zone's time. */
static void tick(void *arg)
{
	(void)arg;
	time_t t = time(NULL);
	struct tm old = now;
	localtime_r(&t, &now);
	if (old.tm_min != now.tm_min || old.tm_hour != now.tm_hour || old.tm_mday != now.tm_mday)
		gui_redraw(bar);
}

int main(void)
{
	static const struct gui_handlers handlers = {
		.draw = draw, .pointer = pointer, .resized = resized,
	};
	struct passwd *pw = getpwuid(getuid());
	snprintf(user, sizeof(user), "%s", pw ? pw->pw_name : "?");
	for (int i = 0; i < NITEMS; i++)
		labels[i] = items[i].label;
	menu = (struct ui_menu){ .items = labels, .n = NITEMS, .hot = -1 };

	gui = gui_open();
	if (!gui) {
		perror("panel: the display");
		return 1;
	}
	int h;
	gui_screen_size(gui, &width, &h);
	time_t t = time(NULL);
	localtime_r(&t, &now);
	bar = gui_panel(gui, false, HEIGHT, &handlers, NULL);
	if (!bar)
		return 1;
	gui_set_opaque(bar, true);
	gui_every_second(gui, tick, NULL);
	gui_run(gui);
	return 0;
}
