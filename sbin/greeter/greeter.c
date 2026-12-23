/*
 * greeter: sign in on the display.
 *
 * init starts the greeter (as nobody) while the display's login is
 * wanted.  It fills the screen with the time and a card asking for a
 * name and a password; authd checks them and makes the greeter the
 * user, and the greeter then starts their session: the panel, in their
 * home directory, with their environment, leading a process group of
 * its own.  When the panel exits (Log out) the rest of the session is
 * ended with it, and so is the greeter; init starts another.
 *
 * Restart and Power off, at the bottom right, ask init to end the
 * system, on a handle init gave the greeter for that alone ("power"),
 * since nobody may not otherwise.  The handle is closed before a
 * session starts: users power off as root, as on the console.
 */
#include <errno.h>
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
#include <sys/spawn.h>

#define CARD_W          360
#define CARD_H          300
#define FIELD_H         38
#define SESSION         "/bin/panel"

#define WALL_TOP        0xff3d4c66
#define WALL_BOTTOM     0xff171b22
#define CARD            0xf02e3440

static struct gui *gui;
static struct gui_window *win;
static int width, height;
static struct ui_entry name = { .placeholder = "Name", .focused = true };
static struct ui_entry password = { .placeholder = "Password", .secret = true };
static struct ui_button sign_in = { .label = "Sign in", .primary = true };
static struct ui_button restart = { .label = "Restart" };
static struct ui_button power_off = { .label = "Power off" };
static int power = -1;                  /* init's handle for ending the system */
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
	sign_in.r = (struct draw_rect){ x, c.y + CARD_H - 32 - FIELD_H, w, FIELD_H };
	power_off.r = (struct draw_rect){ width - 16 - 104, height - 16 - 34, 104, 34 };
	restart.r = (struct draw_rect){ power_off.r.x - 8 - 104, power_off.r.y, 104, 34 };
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
	ui_button_draw(d, &sign_in);
	if (power >= 0) {
		ui_button_draw(d, &restart);
		ui_button_draw(d, &power_off);
	}

	struct sysinfo si;
	if (sys_sysinfo(&si) == 0) {
		snprintf(t, sizeof(t), "%s %s (%s)", si.sysname, si.release, si.machine);
		draw_text(d, ui_font(12), 16, height - 16, t, UI_DIM);
	}
}

static void focus(struct ui_entry *e)
{
	name.focused = e == &name;
	password.focused = e == &password;
	gui_redraw(win);
}

/* Check the name and password; on success, the session starts when the loop ends. */
static void try(void)
{
	if (!name.len) {
		focus(&name);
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
	focus(&password);
}

static void key(struct gui_window *w, const struct gui_key *k, void *arg)
{
	(void)w, (void)arg;
	struct ui_entry *e = name.focused ? &name : &password;
	if (k->value && k->code == KEY_TAB) {
		focus(e == &name ? &password : &name);
		return;
	}
	int r = ui_entry_key(e, k);
	if (r & UI_ACTIVATE) {
		if (e == &name)
			focus(&password);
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

/* Restart or power off (init does not answer if it does). */
static void end_system(int how)
{
	struct ipc_msg m = { .tag = INIT_REBOOT, .w = { how } };
	if (ipc_rpc(power, &m) < 0) {
		message = "Cannot end the system";
		gui_redraw(win);
	}
}

static void pointer(struct gui_window *w, const struct gui_pointer *p, void *arg)
{
	(void)w, (void)arg;
	int r = ui_button_pointer(&sign_in, p);
	if (r & UI_ACTIVATE)
		try();
	else if (r & UI_REDRAW)
		gui_damage(win, sign_in.r);
	if (power >= 0) {
		r = ui_button_pointer(&restart, p);
		if (r & UI_ACTIVATE)
			end_system(RB_AUTOBOOT);
		else if (r & UI_REDRAW)
			gui_damage(win, restart.r);
		r = ui_button_pointer(&power_off, p);
		if (r & UI_ACTIVATE)
			end_system(RB_POWEROFF);
		else if (r & UI_REDRAW)
			gui_damage(win, power_off.r);
	}
	if (p->type == GUI_BUTTON && p->down) {
		if (inside(name.r, p->x, p->y))
			focus(&name);
		else if (inside(password.r, p->x, p->y))
			focus(&password);
	}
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
	int min = now.tm_min;
	gmtime_r(&t, &now);
	if (now.tm_min != min)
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
	gmtime_r(&t, &now);
	layout();
	win = gui_window(gui, "Sign in", width, height, &handlers, NULL);
	if (!win)
		return 1;
	gui_set_fullscreen(win, true);
	gui_every_second(gui, tick, NULL);
	gui_run(gui);
	gui_close(gui);                 /* (its window goes) */
	if (power >= 0)
		sys_handle_close(power);
	return signed_in ? session() : 1;
}
