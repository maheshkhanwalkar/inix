/*
 * calendar: the date and time, and a month's calendar, in a window.
 *
 * The time is the local time (localtime(5)), its zone said under it.
 * The arrows beside the
 * month (or Left and Right, Page Up and Page Down) go back and on a
 * month; clicking the month's name (or Home) comes back to today's.
 */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <inix/gui.h>
#include <inix/input.h>
#include <inix/ui.h>

#define WIDTH   340
#define HEIGHT  430
#define PAD     20
#define CLOCK_H 112     /* the time and the date, at the top */
#define NAV_H   36      /* the month's name, between its arrows */
#define DAY_H   24      /* the days' names */

static const char *const months[] = {
	"January", "February", "March", "April", "May", "June", "July",
	"August", "September", "October", "November", "December",
};
static const char *const days[] = {
	"Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday",
};

static struct gui_window *win;
static int width = WIDTH, height = HEIGHT;
static struct tm now;                   /* the time last drawn */
static int year, month;                 /* the month shown (month from 0) */
static struct ui_button prev = { .label = "‹" }, next = { .label = "›" };
static struct draw_rect title;          /* the month's name */

static bool leap(int y)
{
	return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

static int month_days(int y, int m)
{
	static const int n[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	return n[m] + (m == 1 && leap(y));
}

/* The day of the week of y-m-d (m from 0), Monday 0 (Sakamoto's way). */
static int weekday(int y, int m, int d)
{
	static const int t[] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
	if (m < 2)
		y--;
	return (y + y / 4 - y / 100 + y / 400 + t[m] + d + 6) % 7;
}

static void today(void)
{
	year = now.tm_year + 1900;
	month = now.tm_mon;
}

static void go(int by)
{
	month += by;
	year += month < 0 ? -1 : month > 11 ? 1 : 0;
	month = (month + 12) % 12;
	gui_redraw(win);
}

/* The grid of days: where it is, and each cell's size. */
static void grid(int *x, int *y, int *cw, int *ch)
{
	*x = PAD;
	*y = CLOCK_H + NAV_H + DAY_H + 8;
	*cw = (width - 2 * PAD) / 7;
	*ch = (height - *y - PAD) / 6;
}

static void layout(void)
{
	int top = CLOCK_H + 4;
	prev.r = (struct draw_rect){ PAD, top, NAV_H, NAV_H - 6 };
	next.r = (struct draw_rect){ width - PAD - NAV_H, top, NAV_H, NAV_H - 6 };
	title = (struct draw_rect){ PAD + NAV_H, top, width - 2 * (PAD + NAV_H), NAV_H - 6 };
}

/* The zone: "UTC", or its name and offset, "IST  UTC+5:30". */
static const char *zone_name(char *buf, size_t size)
{
	long off = now.tm_gmtoff, a = off < 0 ? -off : off;
	if (off == 0 && strcmp(now.tm_zone, "UTC") == 0)
		return "UTC";
	int n = snprintf(buf, size, "%s  UTC%c%ld", now.tm_zone, off < 0 ? '-' : '+', a / 3600);
	if (a % 3600)
		snprintf(buf + n, size - n, ":%02ld", a / 60 % 60);
	return buf;
}

static void draw_clock(struct draw *d)
{
	char t[16], date[64], zone[32];
	draw_gradient(d, (struct draw_rect){ 0, 0, width, CLOCK_H }, draw_rgb(0x3b4252), UI_BG);
	snprintf(t, sizeof(t), "%02d:%02d:%02d", now.tm_hour, now.tm_min, now.tm_sec);
	snprintf(date, sizeof(date), "%s, %d %s %d", days[(now.tm_wday + 6) % 7], now.tm_mday,
		 months[now.tm_mon], now.tm_year + 1900);
	ui_label(d, ui_font(44), (struct draw_rect){ 0, 14, width, 52 }, t, true, UI_TEXT);
	ui_label(d, ui_font(15), (struct draw_rect){ 0, 66, width, 22 }, date, true, UI_DIM);
	ui_label(d, ui_bold(10), (struct draw_rect){ 0, 88, width, 14 }, zone_name(zone, sizeof(zone)),
		 true, UI_ACCENT);
}

static void draw(struct gui_window *w, struct draw *d, void *arg)
{
	(void)w, (void)arg;
	char name[32];
	draw_fill(d, (struct draw_rect){ 0, 0, width, height }, UI_BG);
	draw_clock(d);

	ui_button_draw(d, &prev);
	ui_button_draw(d, &next);
	snprintf(name, sizeof(name), "%s %d", months[month], year);
	ui_label(d, ui_bold(16), title, name, true, UI_TEXT);

	int gx, gy, cw, ch;
	grid(&gx, &gy, &cw, &ch);
	for (int i = 0; i < 7; i++) {
		char abbr[3] = { days[i][0], days[i][1], '\0' };
		ui_label(d, ui_bold(11), (struct draw_rect){ gx + i * cw, gy - DAY_H, cw, DAY_H },
			 abbr, true, i >= 5 ? UI_ERROR : UI_DIM);
	}
	/* Six weeks from the Monday on or before the 1st. */
	int first = weekday(year, month, 1), n = month_days(year, month);
	int pm = (month + 11) % 12, pn = month_days(month ? year : year - 1, pm);
	for (int cell = 0; cell < 42; cell++) {
		int day = cell - first + 1, shown = day;
		bool in = day >= 1 && day <= n;
		if (day < 1)
			shown = pn + day;
		else if (day > n)
			shown = day - n;
		struct draw_rect r = { gx + cell % 7 * cw, gy + cell / 7 * ch, cw, ch };
		bool is_today = in && day == now.tm_mday && month == now.tm_mon &&
				year == now.tm_year + 1900;
		float rad = (cw < ch ? cw : ch) / 2.0f - 2;
		if (is_today)
			draw_circle(d, r.x + cw / 2.0f, r.y + ch / 2.0f, rad, UI_ACCENT);
		snprintf(name, sizeof(name), "%d", shown);
		uint32_t color = is_today ? UI_ON_ACCENT : !in ? UI_LINE :
				 cell % 7 >= 5 ? 0xffd08770 : UI_TEXT;
		ui_label(d, is_today ? ui_bold(14) : ui_font(14), r, name, true, color);
	}
}

static void resized(struct gui_window *w, int wd, int ht, void *arg)
{
	(void)w, (void)arg;
	width = wd;
	height = ht;
	layout();
}

static void key(struct gui_window *w, const struct gui_key *k, void *arg)
{
	(void)w, (void)arg;
	if (!k->value)
		return;
	if (k->code == KEY_LEFT || k->code == KEY_PAGEUP)
		go(-1);
	else if (k->code == KEY_RIGHT || k->code == KEY_PAGEDOWN)
		go(1);
	else if (k->code == KEY_HOME)
		today(), gui_redraw(win);
}

static void pointer(struct gui_window *w, const struct gui_pointer *p, void *arg)
{
	(void)w, (void)arg;
	int a = ui_button_pointer(&prev, p), b = ui_button_pointer(&next, p);
	if (a & UI_ACTIVATE)
		go(-1);
	else if (b & UI_ACTIVATE)
		go(1);
	else if ((a | b) & UI_REDRAW)
		gui_redraw(win);
	if (p->type == GUI_BUTTON && !p->down && p->x >= title.x && p->x < title.x + title.w &&
	    p->y >= title.y && p->y < title.y + title.h) {
		today();
		gui_redraw(win);
	}
	if (p->type == GUI_SCROLL)
		go(p->scroll > 0 ? -1 : 1);
}

/* Every second: the time (and, at midnight, today's circle moves). */
static void tick(void *arg)
{
	(void)arg;
	time_t t = time(NULL);
	struct tm old = now;
	localtime_r(&t, &now);
	if (old.tm_mday != now.tm_mday)
		gui_redraw(win);
	else
		gui_damage(win, (struct draw_rect){ 0, 0, width, CLOCK_H });
}

int main(void)
{
	static const struct gui_handlers handlers = {
		.draw = draw, .resized = resized, .key = key, .pointer = pointer,
	};
	struct gui *g = gui_open();
	if (!g) {
		perror("calendar: the display");
		return 1;
	}
	time_t t = time(NULL);
	localtime_r(&t, &now);
	today();
	layout();
	win = gui_window(g, "Calendar", WIDTH, HEIGHT, &handlers, NULL);
	if (!win)
		return 1;
	gui_set_opaque(win, true);
	gui_set_min_size(win, 300, 380);
	gui_every_second(g, tick, NULL);
	return gui_run(g) < 0;
}
