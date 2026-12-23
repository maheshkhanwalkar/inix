/*
 * Keymaps: what keys type (libkbd).
 *
 * A keymap gives each key (<inix/input.h>) up to four symbols, by
 * level: plain, with Shift, with AltGr, with Shift and AltGr.  A symbol
 * is a Unicode character or a dead key, which types nothing itself but
 * changes the next character (´ then e: é), as the keymap's compose
 * table says.  Keymaps are text (keymap(5)); the US one is built in.
 *
 * A struct kbd follows a keyboard: the modifiers held, the locks, a
 * dead key pending.  kbd_event takes the keyboard's events and says
 * what each key typed; kbd_tty turns that into what a terminal sends.
 */
#ifndef _INIX_KBD_H_
#define _INIX_KBD_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <inix/input.h>

#define KBD_KEYS        0x100           /* keys a keymap may give symbols */
#define KBD_LEVELS      4
#define KBD_COMPOSE_MAX 256

/* A dead key's symbol: the flag and the character it types on its own (´). */
#define KBD_DEAD        0x80000000u

struct kbd_compose {
	uint32_t dead, base, result;    /* dead key, then base: result */
};

struct kbd_map {
	char name[32];
	bool altgr;                     /* the right Alt is AltGr (else Alt) */
	uint32_t sym[KBD_KEYS][KBD_LEVELS];     /* 0: none */
	uint8_t caps[KBD_KEYS];         /* Caps Lock acts as Shift (letters) */
	struct kbd_compose compose[KBD_COMPOSE_MAX];
	int ncompose;
};

/* Modifiers. */
#define KBD_SHIFT       0x01
#define KBD_CTRL        0x02
#define KBD_ALT         0x04
#define KBD_ALTGR       0x08
#define KBD_META        0x10

struct kbd {
	const struct kbd_map *map;
	unsigned held[KBD_KEYS / 32];   /* modifier keys down, by code */
	unsigned mods;                  /* KBD_*, from those */
	bool caps, num;                 /* the locks */
	uint32_t dead;                  /* a dead key pending, 0: none */
};

/* What a key did. */
struct kbd_key {
	uint16_t code;                  /* KEY_* */
	bool repeat;
	unsigned mods;                  /* KBD_* held */
	uint32_t ch;                    /* the character typed, 0: none (see code) */
	uint32_t dead;                  /* a dead key's character, to type first (the
					   dead key made nothing of ch) */
};

/* The built-in US keymap. */
const struct kbd_map *kbd_us(void);

/*
 * Read a keymap from text (len bytes, NUL not needed).  Returns 0, or
 * the line of the first error (and *why says what it is).
 */
int kbd_parse(struct kbd_map *m, const char *text, size_t len, const char **why);

/* Start following a keyboard (Num Lock on), with map (NULL: US). */
void kbd_init(struct kbd *k, const struct kbd_map *map);

/*
 * Take one event.  Returns true for a key that went down (or repeated)
 * and is not only a modifier or lock, with *out saying what it typed.
 */
bool kbd_event(struct kbd *k, const struct input_event *ev, struct kbd_key *out);

/*
 * What a terminal sends for a key (as xterm does): the character in
 * UTF-8 (Ctrl makes control characters, Alt sends ESC first), or an
 * escape sequence for the cursor, editing and function keys.  Returns
 * the length (at most KBD_TTY_MAX), 0 for nothing.
 */
#define KBD_TTY_MAX     16
size_t kbd_tty(const struct kbd_key *key, char *buf);

/* Encode a character in UTF-8 (1 to 4 bytes); returns the length. */
size_t kbd_utf8(uint32_t c, char *buf);

/*
 * Linux's code (evdev) for a key or button, as Wayland gives clients (X
 * adds 8); 0 for none.
 */
unsigned kbd_evdev(unsigned code);

#endif
