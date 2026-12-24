/*
 * timezone: choose the time zone, in a window.
 *
 * A list of places, each with its offset from UTC now; under it, the
 * time in the one chosen.  Set writes its rule to /etc/localtime
 * (localtime(5)), which only root may; the clocks on the screen take
 * it up at once.  The rules are tzdata's (public domain), as
 * its zoneinfo files end them in 2026.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <inix/gui.h>
#include <inix/input.h>
#include <inix/ui.h>

#define WIDTH   440
#define HEIGHT  560
#define PAD     20
#define ZONE_FILE "/etc/localtime"

/* By offset, west to east.  (Dublin keeps "winter time" at GMT: its rule says IST-1.) */
static const struct { const char *place, *rule; } zones[] = {
	{ "Pago Pago", "SST11" },
	{ "Honolulu", "HST10" },
	{ "Anchorage", "AKST9AKDT,M3.2.0,M11.1.0" },
	{ "Los Angeles, Vancouver", "PST8PDT,M3.2.0,M11.1.0" },
	{ "Denver", "MST7MDT,M3.2.0,M11.1.0" },
	{ "Phoenix", "MST7" },
	{ "Chicago, Winnipeg", "CST6CDT,M3.2.0,M11.1.0" },
	{ "Mexico City", "CST6" },
	{ "Bogota, Lima", "<-05>5" },
	{ "New York, Toronto", "EST5EDT,M3.2.0,M11.1.0" },
	{ "Halifax", "AST4ADT,M3.2.0,M11.1.0" },
	{ "Santiago", "<-04>4<-03>,M9.1.6/24,M4.1.6/24" },
	{ "St. John's", "NST3:30NDT,M3.2.0,M11.1.0" },
	{ "Buenos Aires", "<-03>3" },
	{ "Sao Paulo", "<-03>3" },
	{ "Azores", "<-01>1<+00>,M3.5.0/0,M10.5.0/1" },
	{ "UTC", "UTC0" },
	{ "Dublin", "IST-1GMT0,M10.5.0,M3.5.0/1" },
	{ "London, Lisbon", "GMT0BST,M3.5.0/1,M10.5.0" },
	{ "Lagos", "WAT-1" },
	{ "Paris, Berlin, Rome, Madrid", "CET-1CEST,M3.5.0,M10.5.0/3" },
	{ "Athens, Helsinki, Kyiv", "EET-2EEST,M3.5.0/3,M10.5.0/4" },
	{ "Cairo", "EET-2EEST,M4.5.5/0,M10.5.4/24" },
	{ "Jerusalem", "IST-2IDT,M3.4.4/26,M10.5.0" },
	{ "Johannesburg", "SAST-2" },
	{ "Istanbul", "<+03>-3" },
	{ "Moscow", "MSK-3" },
	{ "Nairobi", "EAT-3" },
	{ "Tehran", "<+0330>-3:30" },
	{ "Dubai", "<+04>-4" },
	{ "Kabul", "<+0430>-4:30" },
	{ "Karachi", "PKT-5" },
	{ "Mumbai, Delhi", "IST-5:30" },
	{ "Kathmandu", "<+0545>-5:45" },
	{ "Dhaka", "<+06>-6" },
	{ "Yangon", "<+0630>-6:30" },
	{ "Bangkok, Jakarta", "<+07>-7" },
	{ "Beijing, Shanghai", "CST-8" },
	{ "Perth", "AWST-8" },
	{ "Singapore", "<+08>-8" },
	{ "Seoul", "KST-9" },
	{ "Tokyo", "JST-9" },
	{ "Adelaide", "ACST-9:30ACDT,M10.1.0,M4.1.0/3" },
	{ "Darwin", "ACST-9:30" },
	{ "Brisbane", "AEST-10" },
	{ "Sydney, Melbourne", "AEST-10AEDT,M10.1.0,M4.1.0/3" },
	{ "Noumea", "<+11>-11" },
	{ "Auckland", "NZST-12NZDT,M9.5.0,M4.1.0/3" },
	{ "Nuku'alofa", "<+13>-13" },
	{ "Kiritimati", "<+14>-14" },
};
#define NZONES  (int)(sizeof(zones) / sizeof(zones[0]))

static struct gui_window *win;
static int width = WIDTH, height = HEIGHT;
static int order[NZONES];               /* the list's rows: zones by their offset now */
static long offsets[NZONES];            /* seconds east of UTC, now */
static char labels[NZONES][64];         /* "UTC+05:30\tMumbai, Delhi" */
static const char *items[NZONES];
static struct ui_list list = { .items = items, .n = NZONES, .tab = 96 };
static struct ui_button set = { .label = "Set", .primary = true };
static struct ui_button close_b = { .label = "Close" };
static struct ui_focus ring;
static int current = -1;                /* the row of the zone /etc/localtime has, if listed */
static const char *message;             /* after Set */
static bool failed;
static struct draw_rect there;          /* the time in the chosen zone */

/*
 * The time now in the zone with this rule, as strftime's fmt says (to
 * buf), and its offset.  (Formatted before the zone goes back, which
 * tm_zone would not outlive.)
 */
static long time_in(const char *rule, const char *fmt, char *buf, size_t size)
{
	time_t t = time(NULL);
	struct tm tm;
	setenv("TZ", rule, 1);
	tzset();
	localtime_r(&t, &tm);
	if (buf)
		strftime(buf, size, fmt, &tm);
	unsetenv("TZ");
	tzset();
	return tm.tm_gmtoff;
}

static int by_offset(const void *a, const void *b)
{
	int i = *(const int *)a, j = *(const int *)b;
	if (offsets[i] != offsets[j])
		return offsets[i] < offsets[j] ? -1 : 1;
	return i - j;
}

/* The rows, west to east as the clocks are now, each "UTC−05:00\tNew York". */
static void make_rows(void)
{
	for (int i = 0; i < NZONES; i++) {
		offsets[i] = time_in(zones[i].rule, NULL, NULL, 0);
		order[i] = i;
	}
	qsort(order, NZONES, sizeof(order[0]), by_offset);
	for (int row = 0; row < NZONES; row++) {
		int i = order[row];
		long off = offsets[i], a = off < 0 ? -off : off;
		snprintf(labels[row], sizeof(labels[row]), "UTC%s%02ld:%02ld\t%s",
			 off < 0 ? "\xe2\x88\x92" : "+", a / 3600, a / 60 % 60, zones[i].place);
		items[row] = labels[row];
	}
}

/* The zone of a row. */
static int zone_of(int row)
{
	return row >= 0 ? order[row] : -1;
}

/* Which row /etc/localtime's zone is, by its rule; -1 if none. */
static int find_current(void)
{
	char rule[64] = "";
	FILE *f = fopen(ZONE_FILE, "r");
	if (f) {
		if (fgets(rule, sizeof(rule), f))
			rule[strcspn(rule, "\n")] = '\0';
		fclose(f);
	}
	for (int row = 0; row < NZONES; row++)
		if (strcmp(rule, zones[order[row]].rule) == 0)
			return row;
	return -1;
}

static void layout(void)
{
	int bw = 100, bh = 34, by = height - PAD - bh;
	list.r = (struct draw_rect){ PAD, 76, width - 2 * PAD, by - 76 - 56 };
	there = (struct draw_rect){ PAD, list.r.y + list.r.h + 10, width - 2 * PAD, 40 };
	set.r = (struct draw_rect){ width - PAD - bw, by, bw, bh };
	close_b.r = (struct draw_rect){ set.r.x - 12 - bw, by, bw, bh };
	ui_list_reset(&list);
}

static void draw_there(struct draw *d)
{
	draw_fill(d, there, UI_BG);
	if (list.selected < 0)
		return;
	char line[96], when[48];
	time_in(zones[zone_of(list.selected)].rule, "%a %e %b  %H:%M:%S  %Z", when, sizeof(when));
	snprintf(line, sizeof(line), "%s%s", list.selected == current ? "Now: " : "There: ", when);
	ui_label(d, ui_font(15), (struct draw_rect){ there.x, there.y, there.w, 22 }, line, false,
		 UI_TEXT);
	if (message)
		ui_label(d, ui_font(12), (struct draw_rect){ there.x, there.y + 22, there.w, 18 },
			 message, false, failed ? UI_ERROR : UI_DIM);
}

static void draw(struct gui_window *w, struct draw *d, void *arg)
{
	(void)w, (void)arg;
	draw_fill(d, (struct draw_rect){ 0, 0, width, height }, UI_BG);
	ui_label(d, ui_font(12), (struct draw_rect){ PAD, 16, width, 18 }, "The time zone is",
		 false, UI_DIM);
	ui_label(d, ui_bold(17), (struct draw_rect){ PAD, 36, width, 26 },
		 current >= 0 ? zones[zone_of(current)].place : "not one of these", false, UI_TEXT);
	ui_list_draw(d, &list);
	draw_there(d);
	ui_button_draw(d, &close_b);
	ui_button_draw(d, &set);
}

/*
 * Write the chosen zone's rule to /etc/localtime: a new file, renamed
 * over the old, so that programs running see it is another (localtime(5)).
 */
static void set_zone(void)
{
	if (list.selected < 0)
		return;
	const char *rule = zones[zone_of(list.selected)].rule;
	int fd = open(ZONE_FILE ".new", O_WRONLY | O_CREAT | O_TRUNC, 0644);
	bool ok = fd >= 0 && write(fd, rule, strlen(rule)) == (ssize_t)strlen(rule) &&
		  write(fd, "\n", 1) == 1;
	if (fd >= 0)
		close(fd);
	ok = ok && rename(ZONE_FILE ".new", ZONE_FILE) == 0;
	int err = errno;
	if (!ok && fd >= 0)
		unlink(ZONE_FILE ".new");
	failed = !ok;
	if (ok) {
		current = list.selected;
		message = "Set.";
	} else {
		message = err == EACCES || err == EPERM ? "Only root may set the time zone." :
							 strerror(err);
	}
	gui_redraw(win);
}

static void quit(void)
{
	gui_window_destroy(win);
}

static void resized(struct gui_window *w, int wd, int ht, void *arg)
{
	(void)w, (void)arg;
	width = wd;
	height = ht;
	layout();
}

static void pointer(struct gui_window *w, const struct gui_pointer *p, void *arg)
{
	(void)w, (void)arg;
	int l = ui_list_pointer(&list, p), s = ui_button_pointer(&set, p);
	int c = ui_button_pointer(&close_b, p);
	if (p->type == GUI_BUTTON && p->down && (l & UI_CHANGE))
		ui_focus_set(&ring, &list.focused);
	if (l & UI_CHANGE)
		message = NULL;
	if (s & UI_ACTIVATE)
		set_zone();
	else if (c & UI_ACTIVATE)
		quit();
	else if ((l | s | c) & UI_REDRAW)
		gui_redraw(win);
}

static void key(struct gui_window *w, const struct gui_key *k, void *arg)
{
	(void)w, (void)arg;
	if (k->value && k->code == KEY_ESC) {
		quit();
		return;
	}
	if (ui_focus_key(&ring, k)) {
		gui_redraw(win);
		return;
	}
	int r = 0;
	if (list.focused) {
		r = ui_list_key(&list, k);
		if (r & UI_CHANGE)
			message = NULL;
		if (r & UI_ACTIVATE)
			set_zone();
	} else if (set.focused && (ui_button_key(&set, k) & UI_ACTIVATE)) {
		set_zone();
	} else if (close_b.focused && (ui_button_key(&close_b, k) & UI_ACTIVATE)) {
		quit();
		return;
	}
	if (r & UI_REDRAW)
		gui_redraw(win);
}

/* Every second: the time there. */
static void tick(void *arg)
{
	(void)arg;
	gui_damage(win, there);
}

int main(void)
{
	static const struct gui_handlers handlers = {
		.draw = draw, .resized = resized, .key = key, .pointer = pointer,
	};
	struct gui *g = gui_open();
	if (!g) {
		perror("timezone: the display");
		return 1;
	}
	make_rows();
	current = find_current();
	list.selected = current;
	ui_focus_add(&ring, &list.focused);
	ui_focus_add(&ring, &close_b.focused);
	ui_focus_add(&ring, &set.focused);
	list.focused = true;
	layout();
	if (current >= 0)
		ui_list_select(&list, current);
	win = gui_window(g, "Time Zone", WIDTH, HEIGHT, &handlers, NULL);
	if (!win)
		return 1;
	gui_set_opaque(win, true);
	gui_set_min_size(win, 360, 360);
	gui_every_second(g, tick, NULL);
	return gui_run(g) < 0;
}
