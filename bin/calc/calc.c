/*
 * calc: a calculator in a window.
 *
 * Click the keys, or type: digits and '.', + - * / and %, Enter or =
 * for the result, Backspace to take back a digit, Escape to clear.
 * Operations are done as they come, left to right, as on a pocket
 * calculator: 2 + 3 * 4 is 20.
 */
#include <stdio.h>
#include <string.h>
#include <inix/gui.h>
#include <inix/input.h>
#include <inix/ui.h>

#define WIDTH           292
#define HEIGHT          404
#define PAD             12
#define SCREEN_H        96      /* where the number shows */
#define GAP             8
#define MAX_DIGITS      15      /* a double holds this many exactly */

#define BACKSPACE       "⌫"
#define MINUS           "−"
#define TIMES           "×"
#define DIVIDE          "÷"
#define PLUS_MINUS      "±"

static const char *const labels[] = {
	"C", PLUS_MINUS, "%", DIVIDE,
	"7", "8", "9", TIMES,
	"4", "5", "6", MINUS,
	"1", "2", "3", "+",
	"0", ".", BACKSPACE, "=",
};
#define NKEYS   20

static struct gui_window *win;
static int width = WIDTH, height = HEIGHT;
static struct ui_button keys[NKEYS];

static double acc;              /* what the pending operation works on */
static const char *op;          /* the operation pending (a label), or NULL */
static char entry[MAX_DIGITS + 4];  /* the number being typed ("": none) */
static bool negative;           /* ... with a minus sign */
static double shown;            /* the number on the screen */
static bool error;              /* division by zero: until cleared */

/* What is typed as a number: its digits, a whole number, over a power of ten. */
static double entry_value(void)
{
	static const double tens[] = { 1, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10,
				       1e11, 1e12, 1e13, 1e14, 1e15, 1e16 };
	unsigned long long m = 0;
	int places = -1;
	for (const char *p = entry; *p; p++) {
		if (*p == '.') {
			places = 0;
			continue;
		}
		m = m * 10 + (*p - '0');
		if (places >= 0)
			places++;
	}
	/* (Both exact: the one division rounds the value correctly.) */
	double v = places > 0 ? m / tens[places] : (double)m;
	return negative ? -v : v;
}

static int digits(void)
{
	int n = 0;
	for (const char *p = entry; *p; p++)
		n += *p != '.';
	return n;
}

static double apply(double a, const char *o, double b)
{
	if (!strcmp(o, "+"))
		return a + b;
	if (!strcmp(o, MINUS))
		return a - b;
	if (!strcmp(o, TIMES))
		return a * b;
	if (b == 0)
		error = true;
	return error ? 0 : a / b;
}

static void clear(void)
{
	acc = shown = 0;
	op = NULL;
	entry[0] = '\0';
	negative = error = false;
}

/* Done with what was typed: the next digit begins another number. */
static void entered(void)
{
	entry[0] = '\0';
	negative = false;
}

/* What a key does: label is one of labels[]. */
static void press(const char *label)
{
	if (!strcmp(label, "C")) {
		clear();
		return;
	}
	if (error)
		return;
	size_t len = strlen(entry);
	if (label[0] >= '0' && label[0] <= '9' && !label[1]) {
		if (!strcmp(entry, "0"))
			len = 0;                /* (a lone 0 is replaced) */
		if (!len || digits() < MAX_DIGITS) {
			entry[len] = label[0];
			entry[len + 1] = '\0';
		}
		shown = entry_value();
	} else if (!strcmp(label, ".")) {
		if (!strchr(entry, '.'))
			strcpy(entry + len, len ? "." : "0.");
		shown = entry_value();
	} else if (!strcmp(label, BACKSPACE)) {
		if (len)
			entry[len - 1] = '\0';
		shown = entry_value();
	} else if (!strcmp(label, PLUS_MINUS)) {
		negative = !negative;
		shown = -shown;
	} else if (!strcmp(label, "%")) {
		shown = op ? acc * shown / 100 : shown / 100;
		entered();
	} else {                        /* + - * / = */
		if (op && (*entry || !strcmp(label, "=")))
			shown = apply(acc, op, shown);
		acc = shown;
		op = strcmp(label, "=") ? label : NULL;
		entered();
	}
}

static void layout(void)
{
	int kw = (width - 2 * PAD - 3 * GAP) / 4;
	int kh = (height - SCREEN_H - 2 * PAD - 4 * GAP) / 5;
	for (int i = 0; i < NKEYS; i++) {
		keys[i].r = (struct draw_rect){ PAD + i % 4 * (kw + GAP),
						SCREEN_H + PAD + i / 4 * (kh + GAP), kw, kh };
		keys[i].label = labels[i];
		keys[i].primary = i == NKEYS - 1;
	}
}

/* The number on the screen, as text that fits. */
static void number_text(char *buf, size_t size, const struct font *f, int room)
{
	if (error) {
		snprintf(buf, size, "Cannot divide by zero");
		return;
	}
	if (*entry) {                   /* as typed, trailing '.' and zeros too */
		snprintf(buf, size, "%s%s", negative ? "-" : "", entry);
		return;
	}
	for (int prec = 12; prec >= 4; prec--) {
		snprintf(buf, size, "%.*g", prec, shown == 0 ? 0 : shown);  /* (no -0) */
		if (text_width(f, buf) <= room)
			return;
	}
}

static void draw(struct gui_window *w, struct draw *d, void *arg)
{
	(void)w, (void)arg;
	char buf[64];
	draw_fill(d, (struct draw_rect){ 0, 0, width, height }, UI_BG);
	struct draw_rect scr = { PAD, PAD, width - 2 * PAD, SCREEN_H - PAD };
	draw_round_rect(d, scr, 8, draw_rgb(0x262b34));

	/* What is pending, small, above the number. */
	if (op && !error) {
		snprintf(buf, sizeof(buf), "%.10g %s", acc, op);
		const struct font *f = ui_font(14);
		draw_text(d, f, scr.x + scr.w - PAD - text_width(f, buf), scr.y + 24, buf, UI_DIM);
	}
	const struct font *f = error ? ui_font(18) : ui_font(36);
	number_text(buf, sizeof(buf), f, scr.w - 2 * PAD);
	draw_text(d, f, scr.x + scr.w - PAD - text_width(f, buf), scr.y + scr.h - 16, buf,
		  error ? UI_ERROR : UI_TEXT);

	for (int i = 0; i < NKEYS; i++)
		ui_button_draw(d, &keys[i]);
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
	bool redraw = false;
	for (int i = 0; i < NKEYS; i++) {
		int r = ui_button_pointer(&keys[i], p);
		if (r & UI_ACTIVATE)
			press(labels[i]);
		redraw |= r != 0;
	}
	if (redraw)
		gui_redraw(win);
}

static void key(struct gui_window *w, const struct gui_key *k, void *arg)
{
	(void)w, (void)arg;
	if (!k->value)
		return;
	const char *label = NULL;
	switch (k->code) {
	case KEY_ENTER:
	case KEY_KPENTER:
		label = "=";
		break;
	case KEY_BACKSPACE:
		label = BACKSPACE;
		break;
	case KEY_ESC:
	case KEY_DELETE:
		label = "C";
		break;
	}
	static const struct { char c; const char *label; } typed[] = {
		{ '+', "+" }, { '-', MINUS }, { '*', TIMES }, { 'x', TIMES }, { '/', DIVIDE },
		{ '=', "=" }, { '%', "%" }, { '.', "." }, { ',', "." },
	};
	for (size_t i = 0; !label && k->text[0] && !k->text[1] && i < sizeof(typed) /
							sizeof(typed[0]); i++)
		if (k->text[0] == typed[i].c)
			label = typed[i].label;
	static char digit[2];
	if (!label && k->text[0] >= '0' && k->text[0] <= '9' && !k->text[1]) {
		digit[0] = k->text[0];
		label = digit;
	}
	if (label) {
		press(label);
		gui_redraw(win);
	}
}

int main(void)
{
	static const struct gui_handlers handlers = {
		.draw = draw, .resized = resized, .key = key, .pointer = pointer,
	};
	struct gui *g = gui_open();
	if (!g) {
		perror("calc: the display");
		return 1;
	}
	layout();
	win = gui_window(g, "Calculator", WIDTH, HEIGHT, &handlers, NULL);
	if (!win)
		return 1;
	gui_set_opaque(win, true);
	gui_set_min_size(win, 240, 320);
	return gui_run(g) < 0;
}
