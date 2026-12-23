/* Following a keyboard, and what keys type (see <inix/kbd.h>). */
#include <stdio.h>
#include <string.h>
#include <inix/kbd.h>

/*
 * Dead keys and the Latin-1 letters they make, for every keymap (a
 * keymap's own compose lines come first): each dead key's character,
 * then the letters and what it makes of them, in step.
 */
static const struct {
	uint32_t dead;
	const char *base, *made;        /* Latin-1 */
} latin1[] = {
	{ '`', "aeiouAEIOU", "\xe0\xe8\xec\xf2\xf9\xc0\xc8\xcc\xd2\xd9" },
	{ 0xb4, "aeiouyAEIOUY", "\xe1\xe9\xed\xf3\xfa\xfd\xc1\xc9\xcd\xd3\xda\xdd" },
	{ '^', "aeiouAEIOU", "\xe2\xea\xee\xf4\xfb\xc2\xca\xce\xd4\xdb" },
	{ '~', "anoANO", "\xe3\xf1\xf5\xc3\xd1\xd5" },
	{ 0xa8, "aeiouyAEIOU", "\xe4\xeb\xef\xf6\xfc\xff\xc4\xcb\xcf\xd6\xdc" },
	{ 0xb8, "cC", "\xe7\xc7" },
};

static uint32_t compose(const struct kbd_map *m, uint32_t dead, uint32_t base)
{
	for (int i = 0; i < m->ncompose; i++)
		if (m->compose[i].dead == dead && m->compose[i].base == base)
			return m->compose[i].result;
	for (size_t i = 0; i < sizeof(latin1) / sizeof(latin1[0]); i++) {
		if ((KBD_DEAD | latin1[i].dead) != dead || base > 0x7f)
			continue;
		const char *p = strchr(latin1[i].base, (int)base);
		if (p && base)
			return (unsigned char)latin1[i].made[p - latin1[i].base];
	}
	return 0;
}

void kbd_init(struct kbd *k, const struct kbd_map *map)
{
	memset(k, 0, sizeof(*k));
	k->map = map ? map : kbd_us();
	k->num = true;
}

/* The modifier a key is, 0 if none. */
static unsigned modifier(const struct kbd *k, uint16_t code)
{
	switch (code) {
	case KEY_LEFTSHIFT: case KEY_RIGHTSHIFT: return KBD_SHIFT;
	case KEY_LEFTCTRL: case KEY_RIGHTCTRL:   return KBD_CTRL;
	case KEY_LEFTALT:                        return KBD_ALT;
	case KEY_RIGHTALT:                       return k->map->altgr ? KBD_ALTGR : KBD_ALT;
	case KEY_LEFTMETA: case KEY_RIGHTMETA:   return KBD_META;
	}
	return 0;
}

/* The keypad: digits with Num Lock, else the editing keys. */
static void keypad(const struct kbd *k, struct kbd_key *out)
{
	static const uint16_t edit[] = {
		KEY_END, KEY_DOWN, KEY_PAGEDOWN, KEY_LEFT, 0, KEY_RIGHT,
		KEY_HOME, KEY_UP, KEY_PAGEUP, KEY_INSERT,
	};
	uint16_t c = out->code;
	switch (c) {
	case KEY_KPSLASH:    out->ch = '/'; return;
	case KEY_KPASTERISK: out->ch = '*'; return;
	case KEY_KPMINUS:    out->ch = '-'; return;
	case KEY_KPPLUS:     out->ch = '+'; return;
	case KEY_KPENTER:    out->ch = '\r'; return;
	}
	int digit = c == KEY_KP0 ? 0 : c - KEY_KP1 + 1;
	if (c == KEY_KPDOT) {
		if (k->num)
			out->ch = '.';
		else
			out->code = KEY_DELETE;
	} else if (k->num) {
		out->ch = '0' + digit;
	} else {
		out->code = edit[c == KEY_KP0 ? 9 : digit - 1];
	}
}

bool kbd_event(struct kbd *k, const struct input_event *ev, struct kbd_key *out)
{
	if (ev->type != EV_KEY || ev->code >= KBD_KEYS)
		return false;
	uint16_t code = ev->code;
	unsigned mod = modifier(k, code);

	if (mod) {
		if (ev->value)
			k->held[code / 32] |= 1u << (code % 32);
		else
			k->held[code / 32] &= ~(1u << (code % 32));
		k->mods = 0;
		for (unsigned c = KEY_LEFTCTRL; c <= KEY_RIGHTMETA; c++)
			if (k->held[c / 32] & (1u << (c % 32)))
				k->mods |= modifier(k, c);
		return false;
	}
	if (ev->value == 0)
		return false;
	if (code == KEY_CAPSLOCK || code == KEY_NUMLOCK) {
		if (ev->value == 1) {
			if (code == KEY_CAPSLOCK)
				k->caps = !k->caps;
			else
				k->num = !k->num;
		}
		return false;
	}

	*out = (struct kbd_key){ .code = code, .repeat = ev->value == 2, .mods = k->mods };
	switch (code) {
	case KEY_ENTER:     out->ch = '\r'; break;
	case KEY_ESC:       out->ch = 0x1b; break;
	case KEY_BACKSPACE: out->ch = 0x7f; break;
	case KEY_TAB:       out->ch = '\t'; break;
	default:
		if (code >= KEY_KPSLASH && code <= KEY_KPDOT) {
			keypad(k, out);
		} else {
			const uint32_t *sym = k->map->sym[code];
			bool shift = (k->mods & KBD_SHIFT) != 0;
			if (k->caps && k->map->caps[code])
				shift = !shift;
			int level = (shift ? 1 : 0) + (k->mods & KBD_ALTGR ? 2 : 0);
			uint32_t s = sym[level];
			if (!s && (level & 1))
				s = sym[level - 1];     /* Shift changes nothing here */
			out->ch = s;
		}
		break;
	}

	/* Dead keys: wait for the next character. */
	if (out->ch & KBD_DEAD) {
		uint32_t dead = out->ch;
		if (k->dead == dead) {          /* twice: the character itself */
			out->ch = dead & ~KBD_DEAD;
			k->dead = 0;
			return true;
		}
		k->dead = dead;
		return false;
	}
	if (k->dead && out->ch) {
		uint32_t made = out->ch == ' ' ? k->dead & ~KBD_DEAD : compose(k->map, k->dead, out->ch);
		if (made)
			out->ch = made;
		else
			out->dead = k->dead & ~KBD_DEAD;    /* both, as they are */
	}
	k->dead = 0;
	return true;
}

size_t kbd_utf8(uint32_t c, char *buf)
{
	if (c < 0x80) {
		buf[0] = c;
		return 1;
	}
	if (c < 0x800) {
		buf[0] = 0xc0 | c >> 6;
		buf[1] = 0x80 | (c & 0x3f);
		return 2;
	}
	if (c < 0x10000) {
		buf[0] = 0xe0 | c >> 12;
		buf[1] = 0x80 | (c >> 6 & 0x3f);
		buf[2] = 0x80 | (c & 0x3f);
		return 3;
	}
	buf[0] = 0xf0 | c >> 18;
	buf[1] = 0x80 | (c >> 12 & 0x3f);
	buf[2] = 0x80 | (c >> 6 & 0x3f);
	buf[3] = 0x80 | (c & 0x3f);
	return 4;
}

size_t kbd_tty(const struct kbd_key *key, char *buf)
{
	unsigned mods = key->mods;
	/* xterm's modifier parameter: 1 + Shift 1, Alt 2, Ctrl 4. */
	int param = 1 + (mods & KBD_SHIFT ? 1 : 0) + (mods & KBD_ALT ? 2 : 0) +
		    (mods & KBD_CTRL ? 4 : 0);
	size_t n = 0;

	if (key->ch) {
		uint32_t c = key->ch;
		if (c == '\t' && (mods & KBD_SHIFT))
			return (size_t)snprintf(buf, KBD_TTY_MAX, "\033[Z");
		if (mods & KBD_CTRL) {
			if ((c >= '@' && c <= '_') || (c >= 'a' && c <= 'z'))
				c &= 0x1f;
			else if (c == ' ')
				c = 0;
			else if (c == '/')
				c = 0x1f;
		}
		if (mods & KBD_ALT)
			buf[n++] = '\033';      /* Meta */
		if (key->dead)
			n += kbd_utf8(key->dead, buf + n);
		return n + kbd_utf8(c, buf + n);
	}

	static const struct { uint16_t code; char final; } cursor[] = {
		{ KEY_UP, 'A' }, { KEY_DOWN, 'B' }, { KEY_RIGHT, 'C' }, { KEY_LEFT, 'D' },
		{ KEY_HOME, 'H' }, { KEY_END, 'F' },
	};
	static const struct { uint16_t code; int num; } tilde[] = {
		{ KEY_INSERT, 2 }, { KEY_DELETE, 3 }, { KEY_PAGEUP, 5 }, { KEY_PAGEDOWN, 6 },
		{ KEY_F1 + 4, 15 }, { KEY_F1 + 5, 17 }, { KEY_F1 + 6, 18 }, { KEY_F1 + 7, 19 },
		{ KEY_F1 + 8, 20 }, { KEY_F1 + 9, 21 }, { KEY_F1 + 10, 23 }, { KEY_F1 + 11, 24 },
	};
	for (size_t i = 0; i < sizeof(cursor) / sizeof(cursor[0]); i++) {
		if (cursor[i].code != key->code)
			continue;
		if (param > 1)
			return (size_t)snprintf(buf, KBD_TTY_MAX, "\033[1;%d%c", param, cursor[i].final);
		return (size_t)snprintf(buf, KBD_TTY_MAX, "\033[%c", cursor[i].final);
	}
	if (key->code >= KEY_F1 && key->code < KEY_F1 + 4) {
		char f = 'P' + key->code - KEY_F1;
		if (param > 1)
			return (size_t)snprintf(buf, KBD_TTY_MAX, "\033[1;%d%c", param, f);
		return (size_t)snprintf(buf, KBD_TTY_MAX, "\033O%c", f);
	}
	for (size_t i = 0; i < sizeof(tilde) / sizeof(tilde[0]); i++) {
		if (tilde[i].code != key->code)
			continue;
		if (param > 1)
			return (size_t)snprintf(buf, KBD_TTY_MAX, "\033[%d;%d~", tilde[i].num, param);
		return (size_t)snprintf(buf, KBD_TTY_MAX, "\033[%d~", tilde[i].num);
	}
	return 0;
}
