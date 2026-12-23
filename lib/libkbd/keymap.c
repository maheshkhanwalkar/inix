/*
 * Reading keymaps (keymap(5)):
 *
 *	name de                 the keymap's name
 *	altgr                   the right Alt is AltGr
 *	y  z Z                  a key and its symbols, by level
 *	compose dead_acute e é  a dead key, a character, what they make
 *
 * Keys are named by their US legends.  A symbol is one character (in
 * UTF-8), U+hex, - for none, or a name: space, hash (# starts a
 * comment), minus, dead_grave, dead_acute, dead_circumflex, dead_tilde,
 * dead_diaeresis, dead_cedilla.
 */
#include <stdlib.h>
#include <string.h>
#include <inix/kbd.h>

static const struct { const char *name; uint16_t code; } keys[] = {
	{ "grave", KEY_GRAVE }, { "minus", KEY_MINUS }, { "equal", KEY_EQUAL },
	{ "bracketleft", KEY_LEFTBRACE }, { "bracketright", KEY_RIGHTBRACE },
	{ "backslash", KEY_BACKSLASH }, { "nonus_hash", KEY_NONUS_HASH },
	{ "semicolon", KEY_SEMICOLON }, { "apostrophe", KEY_APOSTROPHE },
	{ "less", KEY_102ND }, { "comma", KEY_COMMA }, { "period", KEY_DOT },
	{ "slash", KEY_SLASH }, { "space", KEY_SPACE },
};

static const struct { const char *name; uint32_t sym; } names[] = {
	{ "space", ' ' }, { "hash", '#' }, { "minus", '-' },
	{ "dead_grave", KBD_DEAD | '`' }, { "dead_acute", KBD_DEAD | 0xb4 },
	{ "dead_circumflex", KBD_DEAD | '^' }, { "dead_tilde", KBD_DEAD | '~' },
	{ "dead_diaeresis", KBD_DEAD | 0xa8 }, { "dead_cedilla", KBD_DEAD | 0xb8 },
};

static int key_code(const char *s, size_t n)
{
	if (n == 1 && s[0] >= 'a' && s[0] <= 'z')
		return KEY_A + s[0] - 'a';
	if (n == 1 && s[0] >= '1' && s[0] <= '9')
		return KEY_1 + s[0] - '1';
	if (n == 1 && s[0] == '0')
		return KEY_0;
	for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
		if (strlen(keys[i].name) == n && memcmp(keys[i].name, s, n) == 0)
			return keys[i].code;
	return -1;
}

/* Decode one UTF-8 character that is all of s[0..n); -1 if it is not. */
static long utf8_char(const unsigned char *s, size_t n)
{
	if (n == 1)
		return s[0] < 0x80 ? s[0] : -1;
	size_t len = s[0] >= 0xf0 ? 4 : s[0] >= 0xe0 ? 3 : s[0] >= 0xc0 ? 2 : 0;
	if (len != n)
		return -1;
	uint32_t c = s[0] & (0x7f >> len);
	for (size_t i = 1; i < n; i++) {
		if ((s[i] & 0xc0) != 0x80)
			return -1;
		c = c << 6 | (s[i] & 0x3f);
	}
	return c;
}

/* A symbol: 0 for none, -1 if it is not one. */
static long symbol(const char *s, size_t n)
{
	if (n == 1 && s[0] == '-')
		return 0;
	long c = utf8_char((const unsigned char *)s, n);
	if (c > 0)
		return c;
	if (n > 2 && n <= 8 && s[0] == 'U' && s[1] == '+') {
		char hex[8], *end;
		memcpy(hex, s + 2, n - 2);
		hex[n - 2] = '\0';
		unsigned long v = strtoul(hex, &end, 16);
		return *end || v == 0 || v > 0x10ffff ? -1 : (long)v;
	}
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if (strlen(names[i].name) == n && memcmp(names[i].name, s, n) == 0)
			return names[i].sym;
	return -1;
}

/* Does Caps Lock make lower into upper (a letter and its capital)? */
static bool cased(uint32_t lower, uint32_t upper)
{
	if (lower >= 'a' && lower <= 'z')
		return upper == lower - 32;
	if (lower >= 0xe0 && lower <= 0xfe && lower != 0xf7)    /* Latin-1 */
		return upper == lower - 32;
	return false;
}

int kbd_parse(struct kbd_map *m, const char *text, size_t len, const char **why)
{
	const char *end = text + len;
	int line = 0;

	memset(m, 0, sizeof(*m));
	while (text < end) {
		const char *eol = memchr(text, '\n', end - text);
		if (!eol)
			eol = end;
		line++;

		/* The words of the line, up to a comment. */
		const char *w[8];
		size_t wn[8], n = 0;
		for (const char *p = text; p < eol;) {
			while (p < eol && (*p == ' ' || *p == '\t' || *p == '\r'))
				p++;
			if (p == eol || *p == '#')
				break;
			const char *s = p;
			while (p < eol && *p != ' ' && *p != '\t' && *p != '\r')
				p++;
			if (n == 8) {
				*why = "too many words";
				return line;
			}
			w[n] = s;
			wn[n++] = p - s;
		}
		text = eol + 1;
		if (n == 0)
			continue;

		if (wn[0] == 4 && memcmp(w[0], "name", 4) == 0) {
			if (n != 2 || wn[1] >= sizeof(m->name)) {
				*why = "name takes one word";
				return line;
			}
			memcpy(m->name, w[1], wn[1]);
			m->name[wn[1]] = '\0';
		} else if (wn[0] == 5 && memcmp(w[0], "altgr", 5) == 0) {
			m->altgr = true;
		} else if (wn[0] == 7 && memcmp(w[0], "compose", 7) == 0) {
			long d = n == 4 ? symbol(w[1], wn[1]) : -1;
			long b = n == 4 ? symbol(w[2], wn[2]) : -1;
			long r = n == 4 ? symbol(w[3], wn[3]) : -1;
			if (d <= 0 || !(d & KBD_DEAD) || b <= 0 || r <= 0 || ((b | r) & KBD_DEAD)) {
				*why = "compose takes a dead key and two characters";
				return line;
			}
			if (m->ncompose == KBD_COMPOSE_MAX) {
				*why = "too many compose lines";
				return line;
			}
			m->compose[m->ncompose++] = (struct kbd_compose){ d, b, r };
		} else {
			int code = key_code(w[0], wn[0]);
			if (code < 0) {
				*why = "no such key";
				return line;
			}
			if (n < 2 || n > 1 + KBD_LEVELS) {
				*why = "a key takes one to four symbols";
				return line;
			}
			for (size_t i = 1; i < n; i++) {
				long s = symbol(w[i], wn[i]);
				if (s < 0) {
					*why = "not a symbol";
					return line;
				}
				m->sym[code][i - 1] = s;
			}
			m->caps[code] = cased(m->sym[code][0], m->sym[code][1]);
		}
	}
	if (!m->name[0]) {
		*why = "no name";
		return line ? line : 1;
	}
	return 0;
}
