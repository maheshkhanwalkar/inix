/*
 * libui: a few widgets, drawn with libdraw, for programs on libgui.
 *
 * A widget is a struct the program keeps, with where it is in the
 * window; the program draws it from its draw handler and hands it the
 * pointer and the keys from its own.  Each of the input functions says
 * what came of it: UI_REDRAW if the widget looks different now (draw
 * it again), UI_ACTIVATE if it was used (a button clicked, Enter in an
 * entry, an item of a menu chosen).  There is no layout: a program puts
 * its widgets where it wants them.
 *
 * The colors and fonts are the system's theme, so that programs look
 * alike.
 */
#ifndef _INIX_UI_H_
#define _INIX_UI_H_

#include <stdbool.h>
#include <stddef.h>
#include <inix/draw.h>
#include <inix/gui.h>

/* The theme (opaque, 0xffRRGGBB). */
#define UI_BG           0xff2e3440      /* a window */
#define UI_SURFACE      0xff3b4252      /* things on it: fields, buttons */
#define UI_RAISED       0xff434c5e      /* ... under the pointer */
#define UI_LINE         0xff4c566a      /* edges */
#define UI_TEXT         0xffeceff4
#define UI_DIM          0xff8a93a5      /* less important text */
#define UI_ACCENT       0xff88c0d0      /* what has the keyboard, what is chosen */
#define UI_ACCENT_DARK  0xff5e81ac
#define UI_ON_ACCENT    0xff2e3440      /* text on the accent */
#define UI_ERROR        0xffbf616a

/* The theme's fonts: "sans" at size px, or bold. */
const struct font *ui_font(float px);
const struct font *ui_bold(float px);

enum { UI_REDRAW = 1, UI_ACTIVATE = 2 };

/* Text centred in r (vertically, and across if centre). */
void ui_label(struct draw *d, const struct font *f, struct draw_rect r, const char *text,
	      bool centre, uint32_t color);

/* A button: its label, in a rounded box, the accent's if default. */
struct ui_button {
	struct draw_rect r;
	const char *label;
	bool primary;                   /* the default: in the accent's color */
	bool hot;                       /* the pointer is over it */
	bool down;                      /* pressed on, not yet let go */
};

void ui_button_draw(struct draw *d, const struct ui_button *b);
int ui_button_pointer(struct ui_button *b, const struct gui_pointer *p);

/*
 * A line of text to edit: typed characters go in at the cursor;
 * Backspace, Delete, Left, Right, Home and End do as usual; Ctrl-U
 * empties it; Enter activates it.  A secret one (a password) shows
 * dots, and is wiped by ui_entry_clear.
 */
#define UI_ENTRY_MAX    128

struct ui_entry {
	struct draw_rect r;
	char text[UI_ENTRY_MAX];
	size_t len, cursor;             /* bytes */
	const char *placeholder;        /* shown, dim, while it is empty */
	bool secret;
	bool focused;                   /* has the keyboard: the cursor shows */
};

void ui_entry_draw(struct draw *d, const struct ui_entry *e);
int ui_entry_key(struct ui_entry *e, const struct gui_key *k);
void ui_entry_clear(struct ui_entry *e);

/*
 * A menu: items in a column (a NULL label is a line between them), for
 * a popup.  ui_menu_size gives the popup's size; ui_menu_pointer
 * activates on the button's release over an item, which *chosen gets.
 */
struct ui_menu {
	const char *const *items;
	int n;
	int hot;                        /* under the pointer; -1: none */
	int w, h;                       /* its size, which ui_menu_size works out */
};

void ui_menu_size(struct ui_menu *m, int *width, int *height);
void ui_menu_draw(struct draw *d, const struct ui_menu *m, int width, int height);
int ui_menu_pointer(struct ui_menu *m, const struct gui_pointer *p, int *chosen);

#endif
