/*
 * files: look through the files, in a window.
 *
 *   files [directory]
 *
 * A directory's files in a list, folders first, each with its size and
 * when it was last changed; the path above it, to type another in.
 * Enter or a double click opens a folder, or shows a file with more(1)
 * in a terminal.  The list follows the directory as files come and go.
 * See files(1) for the keys.
 */
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <inix/gui.h>
#include <inix/input.h>
#include <inix/kbd.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/ui.h>

#define WIDTH   720
#define HEIGHT  520
#define PAD     12
#define BAR_H   34              /* the buttons and the path */
#define HEAD_H  22              /* the columns' headings */
#define FOOT_H  28              /* how many, or what went wrong */
#define SIZE_W  80              /* the size column, right-aligned ... */
#define DATE_W  128             /* ... and the date's, after it */
#define ICON_W  24
#define HISTORY 32              /* Back goes this far */
#define FIND_NS 1000000000ull   /* typing finds a name, if a key follows within this */
#define WATCH_MS 1000           /* how often the directory is looked at for changes */

#define CTRL(c)  (KEY_A + ((c) - 'a'))

struct file {
	char *name;
	mode_t mode;                    /* (a link's target's, if it has one) */
	bool link;
	off_t size;
	time_t mtime;
};

static struct gui *gui;
static struct gui_window *win;
static int width = WIDTH, height = HEIGHT;

static char cwd[PATH_MAX];              /* the directory shown */
static struct stat cwd_st;              /* as it was when read, to see it change */
static struct file *files;
static int nfiles, hidden;              /* hidden: dot files not shown */
static bool show_hidden;
static char *history[HISTORY];          /* where Back goes, the last at the end */
static int nhistory;
static char status[160];                /* what went wrong; "" shows how many */
static char find[64];                   /* typed to find a name */
static uint64_t find_at;

static struct ui_list list = { .selected = -1 };
static struct ui_button back = { .label = "\xe2\x86\x90" };    /* ← */
static struct ui_button up = { .label = "\xe2\x86\x91" };      /* ↑ */
static struct ui_entry path;
static struct ui_focus ring;
static struct draw_rect heads, foot;
static struct draw_path icon;

/* ----------------------------------------------------------- the files */

static bool is_dir(const struct file *f)
{
	return S_ISDIR(f->mode);
}

/* Folders first, then by name, case aside (and then not). */
static int by_name(const void *a, const void *b)
{
	const struct file *f = a, *g = b;
	if (is_dir(f) != is_dir(g))
		return is_dir(f) ? -1 : 1;
	int c = strcasecmp(f->name, g->name);
	return c ? c : strcmp(f->name, g->name);
}

static void free_files(void)
{
	for (int i = 0; i < nfiles; i++)
		free(files[i].name);
	free(files);
	files = NULL;
	nfiles = hidden = 0;
}

/* dir/name, in buf; false if too long. */
static bool join(char *buf, const char *dir, const char *name)
{
	return snprintf(buf, PATH_MAX, "%s%s%s", dir, strcmp(dir, "/") ? "/" : "", name) <
	       PATH_MAX;
}

/* Read the directory dir; on failure, errno, and what was there stays. */
static bool read_dir(const char *dir)
{
	DIR *d = opendir(dir);
	if (!d)
		return false;
	struct file *got = NULL;
	int n = 0, cap = 0, dots = 0;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		if (e->d_name[0] == '.' && !show_hidden) {
			dots++;
			continue;
		}
		if (n == cap) {
			cap = cap ? cap * 2 : 64;
			struct file *more = realloc(got, cap * sizeof(*got));
			if (!more)
				break;
			got = more;
		}
		char full[PATH_MAX];
		struct stat st = { 0 };
		struct file *f = &got[n];
		if (!join(full, dir, e->d_name) || !(f->name = strdup(e->d_name)))
			continue;
		lstat(full, &st);
		f->link = S_ISLNK(st.st_mode);
		if (f->link)
			stat(full, &st);        /* (a link to a folder opens as one) */
		f->mode = st.st_mode;
		f->size = st.st_size;
		f->mtime = st.st_mtime;
		n++;
	}
	closedir(d);
	qsort(got, n, sizeof(*got), by_name);
	free_files();
	files = got;
	nfiles = n;
	hidden = dots;
	stat(dir, &cwd_st);
	return true;
}

/* The row of the file with this name; -1 if none. */
static int find_name(const char *name)
{
	for (int i = 0; name && i < nfiles; i++)
		if (!strcmp(files[i].name, name))
			return i;
	return -1;
}

/* After the files changed: the list, chosen the one named (or the first). */
static void show(const char *chosen)
{
	list.n = nfiles;
	int i = find_name(chosen);
	list.selected = i >= 0 ? i : nfiles ? 0 : -1;
	list.bar.pos = 0;
	ui_list_reset(&list);
	if (list.selected >= 0) {
		list.selected = -1;             /* (so that it is scrolled to) */
		ui_list_select(&list, i >= 0 ? i : 0);
	}
	gui_redraw(win);
}

/*
 * The path to, from cwd: absolute, with ".", ".." and doubled slashes
 * taken out (by name: "a/link/.." is "a").  False if too long.
 */
static bool resolve(const char *to, char *out)
{
	char buf[PATH_MAX * 2];
	snprintf(buf, sizeof(buf), "%s/%s", to[0] == '/' ? "" : cwd, to);
	size_t len = 0;
	for (char *s = buf, *part; (part = strsep(&s, "/"));) {
		if (!*part || !strcmp(part, "."))
			continue;
		if (!strcmp(part, "..")) {
			while (len > 0 && out[--len] != '/')
				;
			continue;
		}
		size_t n = strlen(part);
		if (len + 1 + n >= PATH_MAX)
			return false;
		out[len++] = '/';
		memcpy(out + len, part, n);
		len += n;
	}
	if (!len)
		out[len++] = '/';
	out[len] = '\0';
	return true;
}

/* Show the directory to (from cwd); remember where we were if back.  False if it cannot be. */
static bool go(const char *to, bool remember)
{
	char dir[PATH_MAX], child[NAME_MAX + 1] = "";
	if (!resolve(to, dir)) {
		snprintf(status, sizeof(status), "%s: %s", to, strerror(ENAMETOOLONG));
		gui_redraw(win);
		return false;
	}
	if (!read_dir(dir)) {
		snprintf(status, sizeof(status), "%s: %s", dir, strerror(errno));
		gui_redraw(win);
		return false;
	}
	if (remember && cwd[0] && strcmp(cwd, dir)) {
		if (nhistory == HISTORY) {
			free(history[0]);
			memmove(history, history + 1, (HISTORY - 1) * sizeof(*history));
			nhistory--;
		}
		history[nhistory] = strdup(cwd);
		nhistory += history[nhistory] != NULL;
	}
	/* Going up: the folder we came out of (on the way down from dir) is chosen. */
	size_t n = strlen(dir);
	if (!strncmp(cwd, dir, n) && (n == 1 || cwd[n] == '/') && cwd[n]) {
		const char *from = cwd + n + (n > 1);
		size_t len = strcspn(from, "/");
		if (len < sizeof(child))
			memcpy(child, from, len), child[len] = '\0';
	}
	strcpy(cwd, dir);
	status[0] = '\0';
	ui_entry_set(&path, cwd);
	char title[PATH_MAX + 16];
	snprintf(title, sizeof(title), "%s - Files", n == 1 ? "/" : strrchr(cwd, '/') + 1);
	gui_set_title(win, title);
	show(child[0] ? child : NULL);
	return true;
}

/* Read the directory again, the same file chosen (if it is still there). */
static void reload(void)
{
	char *chosen = list.selected >= 0 ? strdup(files[list.selected].name) : NULL;
	int pos = list.bar.pos;
	if (read_dir(cwd)) {
		show(chosen);
		if (find_name(chosen) >= 0 || !chosen)
			ui_scroll_to(&list.bar, pos);   /* (where it was, if it can be) */
	}
	free(chosen);
}

/* Open the chosen file: go into a folder; show any other in a terminal. */
static void open_chosen(void)
{
	if (list.selected < 0)
		return;
	const struct file *f = &files[list.selected];
	char full[PATH_MAX];
	if (!join(full, cwd, f->name))
		return;
	if (is_dir(f)) {
		go(full, true);
		return;
	}
	int proc = spawnv("/bin/term", (char *[]){ "term", "/bin/more", full, NULL }, NULL);
	if (proc >= 0)
		sys_handle_close(proc);         /* (gone when it exits) */
	else
		snprintf(status, sizeof(status), "cannot run term: %s", strerror(-proc));
	gui_redraw(win);
}

static void go_up(void)
{
	if (strcmp(cwd, "/"))
		go("..", true);
}

static void go_back(void)
{
	if (!nhistory)
		return;
	char *to = history[--nhistory];
	go(to, false);
	free(to);
}

/* Ctrl-C: the chosen file's path to the clipboard (the directory's if none). */
static void copy_path(void)
{
	char full[PATH_MAX];
	if (list.selected < 0 || !join(full, cwd, files[list.selected].name))
		strcpy(full, cwd);
	gui_copy(gui, full, strlen(full));
}

/*
 * A character typed in the list: chosen, the first name from here on
 * that starts with what was typed lately.  A new letter looks from the
 * next name, more letters from this one; the same letter again goes on
 * to the next name with it (as file managers do).
 */
static int find_typed(const char *text)
{
	uint64_t now = sys_clock();
	size_t n = strlen(text), had = now - find_at < FIND_NS ? strlen(find) : 0;
	find_at = now;
	if (had + n >= sizeof(find))
		return 0;
	memcpy(find + had, text, n + 1);
	bool same = had > 0;                    /* all of it one letter, over and over? */
	for (size_t i = n; same && i < had + n; i += n)
		same = !memcmp(find + i, find, n);
	size_t len = same ? n : had + n;
	int from = list.selected + (same || !had ? 1 : 0);
	for (int k = 0; k < nfiles; k++) {
		int i = ((from < 0 ? 0 : from) + k) % nfiles;
		if (!strncasecmp(files[i].name, find, len))
			return ui_list_select(&list, i);
	}
	return 0;
}

/* ------------------------------------------------------------- drawing */

/* 1234 B, 12.3 KiB, 123 MiB, as ls -h would. */
static void size_text(off_t size, char *buf, size_t n)
{
	static const char *units[] = { "B", "KiB", "MiB", "GiB", "TiB" };
	double v = size;
	int u = 0;
	while (v >= 1024 && u < 4) {
		v /= 1024;
		u++;
	}
	if (u == 0)
		snprintf(buf, n, "%lld B", (long long)size);
	else
		snprintf(buf, n, v < 10 ? "%.1f %s" : "%.0f %s", v, units[u]);
}

/* As ls -l: the time this year (in the last six months), else the year. */
static void date_text(time_t t, char *buf, size_t n)
{
	struct tm tm;
	time_t now = time(NULL);
	localtime_r(&t, &tm);
	bool recent = t <= now + 3600 && now - t < 182 * 24 * 3600L;
	strftime(buf, n, recent ? "%e %b %H:%M" : "%e %b  %Y", &tm);
}

static void draw_icon(struct draw *d, const struct file *f, int x, int y, bool on_accent)
{
	draw_path_reset(&icon);
	if (is_dir(f)) {                /* a folder: its tab, and in front */
		uint32_t c = on_accent ? UI_ON_ACCENT : UI_ACCENT;
		draw_path_rect(&icon, x, y + 2, 7, 5, 1.5f);
		draw_fill_path(d, &icon, c);
		draw_path_reset(&icon);
		draw_path_rect(&icon, x, y + 4, 16, 11, 2);
		draw_fill_path(d, &icon, c);
	} else {                        /* a page, its corner turned */
		uint32_t c = on_accent ? UI_ON_ACCENT : UI_DIM;
		draw_move(&icon, x + 2.5f, y + 0.5f);
		draw_line_to(&icon, x + 9.5f, y + 0.5f);
		draw_line_to(&icon, x + 13.5f, y + 4.5f);
		draw_line_to(&icon, x + 13.5f, y + 15.5f);
		draw_line_to(&icon, x + 2.5f, y + 15.5f);
		draw_close(&icon);
		draw_move(&icon, x + 9.5f, y + 0.5f);
		draw_line_to(&icon, x + 9.5f, y + 4.5f);
		draw_line_to(&icon, x + 13.5f, y + 4.5f);
		draw_stroke_path(d, &icon, 1.2f, c);
	}
	if (f->link) {                  /* a link: an arrow at the corner */
		uint32_t c = on_accent ? UI_ON_ACCENT : UI_TEXT;
		draw_line(d, x + 9, y + 15, x + 15, y + 9, 1.5f, c);
		draw_line(d, x + 11, y + 9, x + 15, y + 9, 1.5f, c);
		draw_line(d, x + 15, y + 9, x + 15, y + 13, 1.5f, c);
	}
}

/* Where the columns go in a row's text r: the name to *name_w, then size and date. */
static bool columns(struct draw_rect r, int *name_w)
{
	bool dates = r.w >= ICON_W + 160 + SIZE_W + DATE_W;
	*name_w = r.w - ICON_W - SIZE_W - (dates ? DATE_W : 0) - 12;
	return dates;
}

static void draw_file(struct draw *d, const struct ui_list *l, int i, struct draw_rect r,
		      uint32_t fg)
{
	(void)l;
	const struct file *f = &files[i];
	const struct font *font = ui_font(14);
	bool on_accent = fg == UI_ON_ACCENT;
	int name_w, y = r.y + (r.h + font->ascent - (font->height - font->ascent)) / 2;
	bool dates = columns(r, &name_w);
	draw_icon(d, f, r.x, r.y + (r.h - 16) / 2, on_accent);

	struct draw_rect name = { r.x + ICON_W, r.y, name_w, r.h };
	struct draw_rect old = draw_clip(d, name);
	draw_text(d, font, name.x, y, f->name, fg);
	draw_unclip(d, old);

	uint32_t dim = on_accent ? UI_ON_ACCENT : UI_DIM;
	char buf[32];
	int size_right = r.x + r.w - (dates ? DATE_W : 0);
	if (!is_dir(f)) {
		size_text(f->size, buf, sizeof(buf));
		draw_text(d, font, size_right - text_width(font, buf), y, buf, dim);
	}
	if (dates) {
		date_text(f->mtime, buf, sizeof(buf));
		draw_text(d, font, r.x + r.w - DATE_W + 16, y, buf, dim);
	}
}

static void draw_heads(struct draw *d)
{
	const struct font *f = ui_font(12);
	draw_fill(d, heads, UI_BG);
	struct draw_rect r = ui_list_row(&list, 0);
	int name_w, y = heads.y + heads.h - 6;
	bool dates = columns(r, &name_w);
	draw_text(d, f, r.x + ICON_W, y, "Name", UI_DIM);
	int size_right = r.x + r.w - (dates ? DATE_W : 0);
	draw_text(d, f, size_right - text_width(f, "Size"), y, "Size", UI_DIM);
	if (dates)
		draw_text(d, f, r.x + r.w - DATE_W + 16, y, "Modified", UI_DIM);
}

static void draw_foot(struct draw *d)
{
	draw_fill(d, foot, UI_BG);
	char buf[160];
	const char *text = status;
	if (!status[0]) {
		int dirs = 0;
		for (int i = 0; i < nfiles; i++)
			dirs += is_dir(&files[i]);
		int n = snprintf(buf, sizeof(buf), "%d folder%s, %d file%s", dirs, dirs == 1 ? "" : "s",
				 nfiles - dirs, nfiles - dirs == 1 ? "" : "s");
		if (hidden)
			snprintf(buf + n, sizeof(buf) - n, " (%d hidden)", hidden);
		text = buf;
	}
	ui_label(d, ui_font(12), foot, text, false, status[0] ? UI_ERROR : UI_DIM);
}

static void draw(struct gui_window *w, struct draw *d, void *arg)
{
	(void)w, (void)arg;
	draw_fill(d, (struct draw_rect){ 0, 0, width, height }, UI_BG);
	ui_button_draw(d, &back);
	ui_button_draw(d, &up);
	ui_entry_draw(d, &path);
	draw_heads(d);
	ui_list_draw(d, &list);
	if (!nfiles)
		ui_label(d, ui_font(14), (struct draw_rect){ list.r.x, list.r.y, list.r.w, 80 },
			 hidden ? "Only hidden files here (Ctrl-H shows them)" : "Nothing here",
			 true, UI_DIM);
	draw_foot(d);
}

static void layout(void)
{
	back.r = (struct draw_rect){ PAD, PAD, BAR_H, BAR_H };
	up.r = (struct draw_rect){ PAD + BAR_H + 6, PAD, BAR_H, BAR_H };
	int px = up.r.x + BAR_H + 10;
	path.r = (struct draw_rect){ px, PAD, width - PAD - px, BAR_H };
	heads = (struct draw_rect){ PAD, PAD + BAR_H + 6, width - 2 * PAD, HEAD_H };
	int ly = heads.y + HEAD_H;
	list.r = (struct draw_rect){ PAD, ly, width - 2 * PAD, height - ly - FOOT_H - 4 };
	foot = (struct draw_rect){ PAD + 4, height - FOOT_H - 2, width - 2 * PAD - 8, FOOT_H };
	ui_list_reset(&list);
}

/* -------------------------------------------------------------- events */

static void resized(struct gui_window *w, int wd, int ht, void *arg)
{
	(void)w, (void)arg;
	width = wd;
	height = ht;
	layout();
}

static bool within(struct draw_rect r, int x, int y)
{
	return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static void pointer(struct gui_window *w, const struct gui_pointer *p, void *arg)
{
	(void)w, (void)arg;
	int l = ui_list_pointer(&list, p), e = ui_entry_pointer(&path, p);
	int b = ui_button_pointer(&back, p), u = ui_button_pointer(&up, p);
	if (p->type == GUI_BUTTON && p->down && p->button == BTN_LEFT) {   /* the keyboard follows */
		if (within(path.r, p->x, p->y))
			ui_focus_set(&ring, &path.focused);
		else if (within(list.r, p->x, p->y))
			ui_focus_set(&ring, &list.focused);
	}
	if (p->type == GUI_BUTTON && p->down && p->button == BTN_SIDE)
		go_back();
	if (l & UI_ACTIVATE)
		open_chosen();
	else if (b & UI_ACTIVATE)
		go_back();
	else if (u & UI_ACTIVATE)
		go_up();
	else if ((l | e | b | u) & UI_REDRAW)
		gui_redraw(win);
}

static void key(struct gui_window *w, const struct gui_key *k, void *arg)
{
	(void)w, (void)arg;
	if (!k->value)
		return;
	bool ctrl = k->mods & KBD_CTRL, alt = k->mods & KBD_ALT;
	/* Anywhere. */
	if (ctrl && k->code == CTRL('w')) {
		gui_window_destroy(win);
		return;
	}
	if ((ctrl && k->code == CTRL('l')) || (k->code == KEY_F1 + 5)) {
		ui_focus_set(&ring, &path.focused);
		path.anchor = 0;
		path.cursor = path.len;
		gui_redraw(win);
		return;
	}
	if (ctrl && k->code == CTRL('h')) {
		show_hidden = !show_hidden;
		reload();
		return;
	}
	if (k->code == KEY_F1 + 4 || (ctrl && k->code == CTRL('r'))) {
		reload();
		return;
	}
	if (alt && k->code == KEY_UP) {
		go_up();
		return;
	}
	if (alt && k->code == KEY_LEFT) {
		go_back();
		return;
	}
	if (ui_focus_key(&ring, k)) {
		gui_redraw(win);
		return;
	}

	int r = 0;
	if (path.focused) {
		if (k->code == KEY_ESC) {       /* (what was typed goes) */
			ui_entry_set(&path, cwd);
			ui_focus_set(&ring, &list.focused);
			gui_redraw(win);
			return;
		}
		r = ui_entry_key(&path, k);
		if ((r & UI_ACTIVATE) && go(path.text, true))
			ui_focus_set(&ring, &list.focused);
	} else if (list.focused) {
		if (k->code == KEY_BACKSPACE) {
			go_up();
			return;
		}
		if (ctrl && k->code == CTRL('c')) {
			copy_path();
			return;
		}
		r = ui_list_key(&list, k);
		if (r & UI_ACTIVATE)
			open_chosen();
		else if (!r && !ctrl && !alt && (unsigned char)k->text[0] > ' ')
			r = find_typed(k->text);
	} else if (back.focused && (ui_button_key(&back, k) & UI_ACTIVATE)) {
		go_back();
	} else if (up.focused && (ui_button_key(&up, k) & UI_ACTIVATE)) {
		go_up();
	}
	if (r & UI_REDRAW)
		gui_redraw(win);
}

/* Every so often: has the directory changed (a file come, gone, or renamed)? */
static void watch(void *arg)
{
	(void)arg;
	struct stat st;
	if (stat(cwd, &st) == 0 && (st.st_mtime != cwd_st.st_mtime || st.st_ino != cwd_st.st_ino ||
				    st.st_size != cwd_st.st_size))
		reload();
}

int main(int argc, char **argv)
{
	static const struct gui_handlers handlers = {
		.draw = draw, .resized = resized, .key = key, .pointer = pointer,
	};
	if (argc > 2) {
		fprintf(stderr, "usage: files [directory]\n");
		return 2;
	}
	if (!(gui = gui_open())) {
		perror("files: the display");
		return 1;
	}
	if (!getcwd(cwd, sizeof(cwd)))
		strcpy(cwd, "/");
	const char *home = getenv("HOME");
	const char *start = argc == 2 ? argv[1] : home && *home ? home : "/";

	draw_path_init(&icon);
	list.draw_item = draw_file;
	ui_focus_add(&ring, &back.focused);
	ui_focus_add(&ring, &up.focused);
	ui_focus_add(&ring, &path.focused);
	ui_focus_add(&ring, &list.focused);
	list.focused = true;
	win = gui_window(gui, "Files", WIDTH, HEIGHT, &handlers, NULL);
	if (!win)
		return 1;
	path.win = win;
	gui_set_opaque(win, true);
	gui_set_min_size(win, 360, 240);
	layout();
	if (!go(start, false) && !go("/", false)) {
		fprintf(stderr, "files: %s\n", status);
		return 1;
	}
	gui_timer(gui, WATCH_MS, true, watch, NULL);
	return gui_run(gui) < 0;
}
