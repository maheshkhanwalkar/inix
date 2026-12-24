/*
 * libui: a few widgets, drawn with libdraw, for programs on libgui.
 *
 * A widget is a struct the program keeps, with where it is in the
 * window; the program draws it from its draw handler and hands it the
 * pointer and the keys from its own.  Each of the input functions says
 * what came of it: UI_REDRAW if the widget looks different now (draw
 * it again), UI_CHANGE if its value changed (a box checked, a list's
 * choice moved, a scrollbar moved), UI_ACTIVATE if it was used (a
 * button pressed, Enter in an entry or a list, an item of a menu
 * chosen).  There is no layout: a program puts its widgets where it
 * wants them.
 *
 * The keyboard goes to one widget, the one whose `focused` is set; a
 * ui_focus ring of them moves it on Tab and Shift-Tab, and the program
 * hands the keys to the widget that has it.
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

enum { UI_REDRAW = 1, UI_ACTIVATE = 2, UI_CHANGE = 4 };

/* Text centred in r (vertically, and across if centre). */
void ui_label(struct draw *d, const struct font *f, struct draw_rect r, const char *text,
	      bool centre, uint32_t color);

/* A button: its label, in a rounded box, the accent's if default.  Space or Enter presses it. */
struct ui_button {
	struct draw_rect r;
	const char *label;
	bool primary;                   /* the default: in the accent's color */
	bool hot;                       /* the pointer is over it */
	bool down;                      /* pressed on, not yet let go */
	bool focused;
};

void ui_button_draw(struct draw *d, const struct ui_button *b);
int ui_button_pointer(struct ui_button *b, const struct gui_pointer *p);
int ui_button_key(struct ui_button *b, const struct gui_key *k);

/* A box to check, its label beside it; a click or Space changes it. */
struct ui_check {
	struct draw_rect r;             /* the box and the label */
	const char *label;
	bool checked;
	bool hot, down, focused;
};

void ui_check_draw(struct draw *d, const struct ui_check *c);
int ui_check_pointer(struct ui_check *c, const struct gui_pointer *p);
int ui_check_key(struct ui_check *c, const struct gui_key *k);

/*
 * A scrollbar, upright: of `total` (pixels, rows, anything), `shown`
 * can be seen, from `pos`.  Its thumb is dragged; a click above or
 * below it goes a page.  (Nothing is drawn if all is shown.)
 */
#define UI_SCROLL_W     10

struct ui_scroll {
	struct draw_rect r;
	int total, shown, pos;
	bool hot;                       /* the pointer is over the thumb */
	bool dragging;                  /* the thumb is held ... */
	int grab;                       /* ... this far down it */
};

void ui_scroll_draw(struct draw *d, const struct ui_scroll *s);
int ui_scroll_pointer(struct ui_scroll *s, const struct gui_pointer *p);
/* Set pos, kept between 0 and total - shown; UI_CHANGE if it moved. */
int ui_scroll_to(struct ui_scroll *s, int pos);

/*
 * A list to choose from: a row for each item, the chosen one marked,
 * a scrollbar if they do not all fit.  A click chooses; Up, Down, Page
 * Up, Page Down, Home and End move the choice; the wheel scrolls; Enter
 * or a double click activates.  The program sets items and n (and may
 * set selected), and calls ui_list_reset when they change.  If tab is
 * set, what follows a tab in an item starts that far in (a second
 * column).  A program may draw the rows itself instead (draw_item,
 * within r, the text's part of the row, in fg); items are then unused.
 * Only the rows that show are drawn, so a list can be long.
 */
#define UI_ROW          28

struct ui_list {
	struct draw_rect r;
	const char *const *items;
	int n;
	int selected;                   /* -1: none */
	int hot;                        /* under the pointer; -1: none */
	bool focused;
	int tab;                        /* the second column, from the text's left; 0: none */
	void (*draw_item)(struct draw *d, const struct ui_list *l, int i, struct draw_rect r,
			  uint32_t fg);
	void *arg;                      /* draw_item's */
	struct ui_scroll bar;           /* (in pixels) */
	int clicked;                    /* the row pressed last, when (for a double click) */
	uint64_t clicked_at;
};

void ui_list_reset(struct ui_list *l);
void ui_list_draw(struct draw *d, const struct ui_list *l);
int ui_list_pointer(struct ui_list *l, const struct gui_pointer *p);
int ui_list_key(struct ui_list *l, const struct gui_key *k);
/* Choose item i, scrolled to if need be. */
int ui_list_select(struct ui_list *l, int i);
/* Where row i's text goes (as draw_item is given it): for headings over columns. */
struct draw_rect ui_list_row(const struct ui_list *l, int i);

/*
 * The widgets the keyboard goes round, in Tab's order: their `focused`
 * flags.  ui_focus_key moves on Tab (back on Shift-Tab), and says
 * UI_REDRAW; it says 0 for any other key, which is the widget's.
 */
#define UI_FOCUS_MAX    16

struct ui_focus {
	bool *flags[UI_FOCUS_MAX];
	int n;
};

void ui_focus_add(struct ui_focus *f, bool *focused);
/* Give it to the widget with this flag (a click on it, say). */
void ui_focus_set(struct ui_focus *f, bool *focused);
int ui_focus_key(struct ui_focus *f, const struct gui_key *k);

/*
 * A line of text to edit: typed characters go in at the cursor (over
 * what is selected); Backspace, Delete, Left, Right, Home and End do as
 * usual, and with Shift held select; Ctrl-A selects all, Ctrl-U empties
 * it; Enter activates it.  A click puts the cursor, a drag selects.
 * Given its window (win), Ctrl-C, Ctrl-X and Ctrl-V copy, cut and paste
 * (a paste comes later, and draws the entry again itself).  A secret one
 * (a password) shows dots, is not copied, and is wiped by
 * ui_entry_clear.  Changes to the text say UI_CHANGE.
 */
#define UI_ENTRY_MAX    256

struct ui_entry {
	struct draw_rect r;
	char text[UI_ENTRY_MAX];
	size_t len, cursor;             /* bytes */
	size_t anchor;                  /* the selection is from here to the cursor */
	const char *placeholder;        /* shown, dim, while it is empty */
	bool secret;
	bool focused;                   /* has the keyboard: the cursor shows */
	bool dragging;                  /* selecting with the mouse */
	struct gui_window *win;         /* for the clipboard (NULL: none) */
};

void ui_entry_draw(struct draw *d, const struct ui_entry *e);
int ui_entry_key(struct ui_entry *e, const struct gui_key *k);
int ui_entry_pointer(struct ui_entry *e, const struct gui_pointer *p);
void ui_entry_clear(struct ui_entry *e);
/* Put text (len bytes) in place of what is selected, at the cursor; to its first line end. */
int ui_entry_insert(struct ui_entry *e, const char *text, size_t len);
void ui_entry_set(struct ui_entry *e, const char *text);       /* all of it, the cursor at its end */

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
