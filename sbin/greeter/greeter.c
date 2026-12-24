/*
 * greeter: sign in on the display.
 *
 * init starts the greeter (as nobody) while the display's login is
 * wanted.  It fills the screen with the time and a card asking for a
 * name and a password (Tab goes from one to the next, and on to Show
 * password and Sign in); authd checks them and makes the greeter the
 * user, and the greeter then starts their session: the panel, in their
 * home directory, with their environment, leading a process group of
 * its own.  When the panel exits (Log out) the rest of the session is
 * ended with it, and so is the greeter; init starts another.
 *
 * The power button, at the bottom right, opens a menu of Restart and
 * Power off; either is asked again (a card over the screen) before
 * init is asked to end the system, on a handle init gave the greeter
 * for that alone ("power"), since nobody may not otherwise.  The handle is closed before a
 * session starts: users power off as root, as on the console.
 */
#include <errno.h>
#include <math.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <inix/auth.h>
#include <inix/gui.h>
#include <inix/input.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/ui.h>
#include <sys/reboot.h>
#include <inix/sys/spawn.h>

#define CARD_W          360
#define CARD_H          320
#define FIELD_H         38
#define SESSION         "/bin/panel"

#define WALL_TOP        0xff3d4c66
#define WALL_BOTTOM     0xff171b22
#define CARD            0xf02e3440
#define POWER_SIZE      40      /* the power button, round */
#define CONFIRM_W       340
#define CONFIRM_H       172

static struct gui *gui;
static struct gui_window *win;
static int width, height;
static struct ui_entry name = { .placeholder = "Name", .focused = true };
static struct ui_entry password = { .placeholder = "Password", .secret = true };
static struct ui_check show = { .label = "Show password" };
static struct ui_button sign_in = { .label = "Sign in", .primary = true };
static struct ui_focus ring;            /* name, password, show, sign_in */
static int power = -1;                  /* init's handle for ending the system */

/* The power button, its menu, and the question before ending the system. */
static struct draw_rect power_r;
static bool power_hot;
static struct gui_window *menu_win;
static const char *const menu_items[] = { "Restart", "Power off" };
static const int menu_how[] = { RB_AUTOBOOT, RB_POWER_OFF };
static struct ui_menu menu = { .items = menu_items, .n = 2, .hot = -1 };
static int confirming = -1;             /* RB_* asked about; -1: none */
static struct ui_button cancel = { .label = "Cancel" };
static struct ui_button confirm = { .primary = true };
static const char *message;             /* why the last try failed */
static struct tm now;
static bool signed_in;

static struct draw_rect card(void)
{
	return (struct draw_rect){ (width - CARD_W) / 2, (height - CARD_H) / 2 + 40, CARD_W,
				   CARD_H };
}

static void layout(void)
{
	struct draw_rect c = card();
	int x = c.x + 32, w = c.w - 64;
	name.r = (struct draw_rect){ x, c.y + 96, w, FIELD_H };
	password.r = (struct draw_rect){ x, c.y + 96 + FIELD_H + 12, w, FIELD_H };
	show.r = (struct draw_rect){ x + 2, password.r.y + FIELD_H + 12, 150, 22 };
	sign_in.r = (struct draw_rect){ x, c.y + CARD_H - 32 - FIELD_H, w, FIELD_H };
	power_r = (struct draw_rect){ width - 16 - POWER_SIZE, height - 16 - POWER_SIZE,
				      POWER_SIZE, POWER_SIZE };
	int cx = (width - CONFIRM_W) / 2, cy = (height - CONFIRM_H) / 2;
	int bw = (CONFIRM_W - 3 * 24) / 2;
	cancel.r = (struct draw_rect){ cx + 24, cy + CONFIRM_H - 24 - 36, bw, 36 };
	confirm.r = (struct draw_rect){ cx + 48 + bw, cancel.r.y, bw, 36 };
}

/* The power sign: a ring open at the top, and a bar down into it. */
static void power_icon(struct draw *d, float cx, float cy, float r, uint32_t color)
{
	struct draw_path p;
	draw_path_init(&p);
	for (int i = 0; i <= 40; i++) {         /* from 60 degrees right of the top round */
		float a = (float)M_PI / 3 + i * (5 * (float)M_PI / 3) / 40;
		float x = cx + sinf(a) * r, y = cy - cosf(a) * r;
		if (i)
			draw_line_to(&p, x, y);
		else
			draw_move(&p, x, y);
	}
	draw_stroke_path(d, &p, 2.2f, color);
	draw_path_free(&p);
	draw_line(d, cx, cy - r - 2, cx, cy - r * 0.15f, 2.2f, color);
}

static void draw_power(struct draw *d)
{
	float cx = power_r.x + POWER_SIZE / 2.0f, cy = power_r.y + POWER_SIZE / 2.0f;
	draw_circle(d, cx, cy, POWER_SIZE / 2.0f, menu_win ? UI_ACCENT_DARK :
				  power_hot ? UI_RAISED : UI_SURFACE);
	power_icon(d, cx, cy + 1, 8, UI_TEXT);
}

/* Over everything: are you sure? */
static void draw_confirm(struct draw *d)
{
	draw_fill(d, (struct draw_rect){ 0, 0, width, height }, 0x99000000);
	struct draw_rect c = { (width - CONFIRM_W) / 2, (height - CONFIRM_H) / 2, CONFIRM_W,
			       CONFIRM_H };
	bool off = confirming == RB_POWER_OFF;
	draw_shadow(d, (struct draw_rect){ c.x, c.y + 6, c.w, c.h }, 14, 28, 0x90000000);
	draw_round_rect(d, c, 14, draw_rgb(0x2e3440));
	ui_label(d, ui_bold(18), (struct draw_rect){ c.x, c.y + 22, c.w, 28 },
		 off ? "Power off?" : "Restart?", true, UI_TEXT);
	ui_label(d, ui_font(13), (struct draw_rect){ c.x, c.y + 54, c.w, 22 },
		 off ? "The computer will turn off." : "The computer will start again.", true,
		 UI_DIM);
	confirm.label = off ? "Power off" : "Restart";
	ui_button_draw(d, &cancel);
	ui_button_draw(d, &confirm);
}

static void draw(struct gui_window *w, struct draw *d, void *arg)
{
	(void)w, (void)arg;
	char t[64];
	static const char *const days[] = { "Sunday", "Monday", "Tuesday", "Wednesday",
					    "Thursday", "Friday", "Saturday" };
	static const char *const months[] = { "January", "February", "March", "April", "May",
					      "June", "July", "August", "September", "October",
					      "November", "December" };
	draw_gradient(d, (struct draw_rect){ 0, 0, width, height }, WALL_TOP, WALL_BOTTOM);

	/* The time, large, above the card. */
	struct draw_rect c = card();
	snprintf(t, sizeof(t), "%02d:%02d", now.tm_hour, now.tm_min);
	ui_label(d, font_named("sans", 72), (struct draw_rect){ 0, c.y - 170, width, 90 }, t,
		 true, UI_TEXT);
	snprintf(t, sizeof(t), "%s, %d %s", days[now.tm_wday], now.tm_mday, months[now.tm_mon]);
	ui_label(d, ui_font(18), (struct draw_rect){ 0, c.y - 80, width, 28 }, t, true,
		 0xffd8dee9);

	/* The card. */
	draw_shadow(d, (struct draw_rect){ c.x, c.y + 6, c.w, c.h }, 14, 28, 0x90000000);
	draw_round_rect(d, c, 14, CARD);
	draw_fill(d, (struct draw_rect){ c.x + 14, c.y, c.w - 28, 1 }, 0x20ffffff);
	ui_label(d, ui_bold(22), (struct draw_rect){ c.x, c.y + 24, c.w, 30 }, "Welcome", true,
		 UI_TEXT);
	ui_label(d, ui_font(13), (struct draw_rect){ c.x, c.y + 54, c.w, 20 },
		 message ? message : "Sign in to Inix", true, message ? UI_ERROR : UI_DIM);
	ui_entry_draw(d, &name);
	ui_entry_draw(d, &password);
	ui_check_draw(d, &show);
	ui_button_draw(d, &sign_in);
	if (power >= 0)
		draw_power(d);

	struct sys_sysinfo si;
	if (sys_sysinfo(&si) == 0) {
		snprintf(t, sizeof(t), "%s %s (%s)", si.sysname, si.release, si.machine);
		draw_text(d, ui_font(12), 16, height - 16, t, UI_DIM);
	}
	if (confirming >= 0)
		draw_confirm(d);
}

/* Give the keyboard to the widget with this flag. */
static void focus(bool *flag)
{
	ui_focus_set(&ring, flag);
	gui_redraw(win);
}

/* Show password: the password as typed, or dots; and the box, its focus ring and all. */
static void showing_changed(void)
{
	password.secret = !show.checked;
	gui_damage(win, password.r);
	gui_damage(win, (struct draw_rect){ show.r.x - 4, show.r.y - 4, show.r.w + 8, show.r.h + 8 });
}

/* Check the name and password; on success, the session starts when the loop ends. */
static void try(void)
{
	if (!name.len) {
		focus(&name.focused);
		return;
	}
	int r = auth_become(name.text, password.text);
	ui_entry_clear(&password);
	if (r == 0) {
		signed_in = true;
		gui_quit(gui);
		return;
	}
	message = errno == EACCES || errno == EPERM || errno == ENOENT ?
		  "Incorrect name or password" : "Cannot sign in now";
	focus(&password.focused);
}

/* Ask about restarting or powering off (RB_*), or no longer (-1). */
static void ask(int how)
{
	confirming = how;
	cancel.hot = cancel.down = confirm.hot = confirm.down = false;
	gui_redraw(win);
}

/* Restart or power off (init does not answer if it does). */
static void end_system(int how)
{
	struct ipc_msg m = { .tag = INIT_REBOOT, .w = { how } };
	if (ipc_rpc(power, &m) < 0) {
		message = "Cannot end the system";
		ask(-1);
	}
}

/* ------------------------------------------------------- the power menu */

static void close_menu(void)
{
	if (!menu_win)
		return;
	gui_window_destroy(menu_win);
	menu_win = NULL;
	gui_damage(win, power_r);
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
		ask(menu_how[chosen]);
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

/* The menu, above the button, its right edge with the button's. */
static void open_menu(void)
{
	static const struct gui_handlers handlers = {
		.draw = menu_draw, .pointer = menu_pointer, .key = menu_key, .close = menu_close,
	};
	int w, h;
	menu.hot = -1;
	ui_menu_size(&menu, &w, &h);
	menu_win = gui_popup(win, power_r.x + power_r.w - w, power_r.y - h - 8, w, h, &handlers,
			     NULL);
	gui_damage(win, power_r);
}

/* ------------------------------------------------------------ the keys */

static void key(struct gui_window *w, const struct gui_key *k, void *arg)
{
	(void)w, (void)arg;
	if (confirming >= 0) {
		if (k->value && k->code == KEY_ESC)
			ask(-1);
		else if (k->value && (k->code == KEY_ENTER || k->code == KEY_KPENTER))
			end_system(confirming);
		return;
	}
	if (ui_focus_key(&ring, k)) {
		gui_redraw(win);
		return;
	}
	if (show.focused) {
		if (ui_check_key(&show, k) & UI_CHANGE)
			showing_changed();
		return;
	}
	if (sign_in.focused) {
		if (ui_button_key(&sign_in, k) & UI_ACTIVATE)
			try();
		return;
	}
	struct ui_entry *e = name.focused ? &name : &password;
	int r = ui_entry_key(e, k);
	if (r & UI_ACTIVATE) {
		if (e == &name)
			focus(&password.focused);
		else
			try();
	} else if (r & UI_REDRAW) {
		gui_damage(win, e->r);
	}
}

static bool inside(struct draw_rect r, int x, int y)
{
	return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}


static void pointer(struct gui_window *w, const struct gui_pointer *p, void *arg)
{
	(void)w, (void)arg;
	if (confirming >= 0) {          /* only the question's buttons */
		int c = ui_button_pointer(&cancel, p), o = ui_button_pointer(&confirm, p);
		if (c & UI_ACTIVATE)
			ask(-1);
		else if (o & UI_ACTIVATE)
			end_system(confirming);
		else if ((c | o) & UI_REDRAW)
			gui_redraw(win);
		gui_set_cursor(gui, DPY_CURSOR_ARROW);
		return;
	}
	int r = ui_button_pointer(&sign_in, p);
	if (r & UI_ACTIVATE)
		try();
	else if (r & UI_REDRAW)
		gui_damage(win, sign_in.r);
	if (ui_check_pointer(&show, p) & (UI_REDRAW | UI_CHANGE))
		showing_changed();
	if (power >= 0) {
		float dx = p->x - (power_r.x + POWER_SIZE / 2.0f);
		float dy = p->y - (power_r.y + POWER_SIZE / 2.0f);
		bool hot = p->type != GUI_LEAVE && dx * dx + dy * dy <= POWER_SIZE * POWER_SIZE / 4;
		if (hot != power_hot) {
			power_hot = hot;
			gui_damage(win, power_r);
		}
		if (hot && p->type == GUI_BUTTON && p->down && p->button == BTN_LEFT && !menu_win)
			open_menu();
	}
	if (p->type == GUI_BUTTON && p->down) {
		if (inside(name.r, p->x, p->y))
			focus(&name.focused);
		else if (inside(password.r, p->x, p->y))
			focus(&password.focused);
	}
	if (ui_entry_pointer(&name, p) & UI_REDRAW)
		gui_damage(win, name.r);
	if (ui_entry_pointer(&password, p) & UI_REDRAW)
		gui_damage(win, password.r);
	gui_set_cursor(gui, inside(name.r, p->x, p->y) || inside(password.r, p->x, p->y) ?
			    DPY_CURSOR_TEXT : DPY_CURSOR_ARROW);
}

static void resized(struct gui_window *w, int wd, int ht, void *arg)
{
	(void)w, (void)arg;
	width = wd;
	height = ht;
	layout();
}

static void tick(void *arg)
{
	(void)arg;
	time_t t = time(NULL);
	struct tm old = now;
	localtime_r(&t, &now);
	if (now.tm_min != old.tm_min || now.tm_hour != old.tm_hour || now.tm_mday != old.tm_mday)
		gui_redraw(win);
}

/* The signed-in user's session: the panel, until it exits; then the rest goes too. */
static int session(void)
{
	struct passwd *pw = getpwuid(getuid());
	if (!pw) {
		fprintf(stderr, "greeter: user %u has no entry in /etc/passwd\n", getuid());
		return 1;
	}
	const char *home = pw->pw_dir;
	if (chdir(home) < 0)
		chdir(home = "/");
	setenv("HOME", home, 1);
	setenv("USER", pw->pw_name, 1);
	setenv("LOGNAME", pw->pw_name, 1);
	setenv("SHELL", *pw->pw_shell ? pw->pw_shell : "/bin/sh", 1);
	setenv("PATH", "/bin:/sbin", 1);

	int pid;
	int proc = spawnv(SESSION, (char *[]){ "panel", NULL },
			  &(struct spawn_opts){ .flags = SPAWN_SETPGID, .pid = &pid });
	if (proc < 0) {
		fprintf(stderr, "greeter: cannot run %s: %s\n", SESSION, strerror(-proc));
		return 1;
	}
	proc_wait(proc);
	kill(-pid, SIGKILL);            /* what the session started, in its group */
	return 0;
}

int main(void)
{
	static const struct gui_handlers handlers = {
		.draw = draw, .resized = resized, .key = key, .pointer = pointer,
	};
	power = startup_handle("power");
	gui = gui_open();
	if (!gui) {
		perror("greeter: the display");
		return 1;
	}
	gui_screen_size(gui, &width, &height);
	time_t t = time(NULL);
	localtime_r(&t, &now);
	layout();
	ui_focus_add(&ring, &name.focused);
	ui_focus_add(&ring, &password.focused);
	ui_focus_add(&ring, &show.focused);
	ui_focus_add(&ring, &sign_in.focused);
	win = gui_window(gui, "Sign in", width, height, &handlers, NULL);
	if (!win)
		return 1;
	gui_set_opaque(win, true);
	gui_set_fullscreen(win, true);
	name.win = password.win = win;          /* (pasting; the password is never copied) */
	gui_every_second(gui, tick, NULL);
	gui_run(gui);
	gui_close(gui);                 /* (its window goes) */
	if (power >= 0)
		sys_handle_close(power);
	return signed_in ? session() : 1;
}
