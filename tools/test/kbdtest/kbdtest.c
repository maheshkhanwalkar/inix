/*
 * kbdtest: keymaps and what keys type (libkbd).
 *
 * The keymaps in /share/keymaps read without error, the US one is the
 * one built in, and keys typed (as events) on the US, UK and German
 * keymaps send a terminal what they should: Shift, Caps Lock, Ctrl,
 * Alt, AltGr, dead keys, the cursor keys and the keypad.  Prints
 * "kbdtest: N failed".
 */
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <inix/kbd.h>

#define K(c) (KEY_A + (c) - 'a')        /* a letter's key */
#define D(c) (KEY_1 + (c) - '1')        /* a digit's, 1 to 9 */
#define SHIFT 0x1000                    /* in a script: with Shift held */
#define ALTGR 0x2000
#define CTRL  0x4000
#define ALT   0x8000

static int failures;

static void check(const char *what, bool ok)
{
	if (!ok) {
		printf("FAIL %s\n", what);
		failures++;
	}
}

static bool load(const char *name, struct kbd_map *m)
{
	static char text[32768];
	char path[64];
	snprintf(path, sizeof(path), "/share/keymaps/%s", name);
	int fd = open(path, O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, text, sizeof(text));
	if (fd >= 0)
		close(fd);
	const char *why = "cannot read it";
	int line = n < 0 ? -1 : kbd_parse(m, text, n, &why);
	if (line)
		printf("%s:%d: %s\n", path, line, why);
	return line == 0;
}

static void ev(struct kbd *k, uint16_t code, int value, char *out, size_t *n)
{
	struct input_event e = { 0, EV_KEY, code, value };
	struct kbd_key key;
	if (kbd_event(k, &e, &key))
		*n += kbd_tty(&key, out + *n);
}

/* Type keys (with SHIFT, ... for modifiers held) on a keymap; what a terminal gets. */
static bool types(const struct kbd_map *m, const unsigned *keys, const char *want)
{
	static const struct { unsigned flag; uint16_t code; } mods[] = {
		{ SHIFT, KEY_LEFTSHIFT }, { ALTGR, KEY_RIGHTALT }, { CTRL, KEY_LEFTCTRL },
		{ ALT, KEY_LEFTALT },
	};
	struct kbd k;
	char out[256];
	size_t n = 0;
	kbd_init(&k, m);
	for (; *keys; keys++) {
		for (size_t i = 0; i < 4; i++)
			if (*keys & mods[i].flag)
				ev(&k, mods[i].code, 1, out, &n);
		ev(&k, *keys & 0xfff, 1, out, &n);
		ev(&k, *keys & 0xfff, 0, out, &n);
		for (size_t i = 0; i < 4; i++)
			if (*keys & mods[i].flag)
				ev(&k, mods[i].code, 0, out, &n);
	}
	out[n] = '\0';
	if (strcmp(out, want) != 0) {
		printf("%s typed \"", m->name);
		for (size_t i = 0; i < n; i++)
			printf((unsigned char)out[i] < 0x20 ? "^%c" : "%c",
			       (unsigned char)out[i] < 0x20 ? out[i] + '@' : out[i]);
		printf("\"\n");
		return false;
	}
	return true;
}

int main(void)
{
	static struct kbd_map us, uk, de, any;
	DIR *d = opendir("/share/keymaps");
	struct dirent *e;
	int nmaps = 0;
	bool all = d != NULL;
	while (d && (e = readdir(d)))
		if (e->d_name[0] != '.' && ++nmaps)
			all &= load(e->d_name, &any);
	if (d)
		closedir(d);
	check("every keymap reads", all && nmaps >= 3);
	check("us, uk and de", load("us", &us) && load("uk", &uk) && load("de", &de));
	check("the US keymap is the one built in", memcmp(&us, kbd_us(), sizeof(us)) == 0);

	const char *why;
	check("a key that is not one", kbd_parse(&any, "name x\nfoo a\n", 13, &why) == 2);
	check("a symbol that is not one", kbd_parse(&any, "name x\na ab\n", 12, &why) == 2);

	check("US: letters, Shift, digits",
	      types(&us, (unsigned[]){ K('h'), K('i') | SHIFT, KEY_1 | SHIFT, KEY_SPACE | SHIFT, 0 },
		    "hI! "));
	check("US, UK, DE: - and _",
	      types(&us, (unsigned[]){ KEY_MINUS, KEY_MINUS | SHIFT, 0 }, "-_") &&
	      types(&uk, (unsigned[]){ KEY_MINUS, KEY_MINUS | SHIFT, 0 }, "-_") &&
	      types(&de, (unsigned[]){ KEY_SLASH, KEY_SLASH | SHIFT, 0 }, "-_"));
	check("US: Caps Lock is Shift for letters only",
	      types(&us, (unsigned[]){ KEY_CAPSLOCK, K('a'), KEY_1, K('b') | SHIFT, 0 }, "A1b"));
	check("US: Ctrl and Alt",
	      types(&us, (unsigned[]){ K('c') | CTRL, K('x') | ALT, KEY_BACKSPACE | ALT, 0 },
		    "\003\033x\033\177"));
	check("US: cursor and editing keys, plain and with Ctrl",
	      types(&us, (unsigned[]){ KEY_UP, KEY_LEFT | CTRL, KEY_HOME, KEY_DELETE,
				       KEY_PAGEUP | SHIFT, KEY_F1, KEY_F1 + 4, KEY_TAB | SHIFT, 0 },
		    "\033[A\033[1;5D\033[H\033[3~\033[5;2~\033OP\033[15~\033[Z"));
	check("US: the keypad, with Num Lock and without",
	      types(&us, (unsigned[]){ KEY_KP1, KEY_KPDOT, KEY_KPENTER, KEY_NUMLOCK, KEY_KP1,
				       KEY_KP0 + 0, 0 }, "1.\r\033[F\033[2~"));
	check("UK: \" £ @ # \\",
	      types(&uk, (unsigned[]){ D('2') | SHIFT, D('3') | SHIFT,
				       KEY_APOSTROPHE | SHIFT, KEY_BACKSLASH, KEY_102ND,
				       D('4') | ALTGR, 0 }, "\"\xc2\xa3@#\\\xe2\x82\xac"));
	check("DE: QWERTZ and its letters",
	      types(&de, (unsigned[]){ K('y'), K('z'), KEY_MINUS, KEY_SEMICOLON,
				       KEY_SEMICOLON | SHIFT, 0 }, "zy\xc3\x9f\xc3\xb6\xc3\x96"));
	check("DE: AltGr",
	      types(&de, (unsigned[]){ K('q') | ALTGR, K('e') | ALTGR, D('7') | ALTGR,
				       KEY_102ND | ALTGR, 0 }, "@\xe2\x82\xac{|"));
	check("DE: dead keys",
	      types(&de, (unsigned[]){ KEY_EQUAL, K('e'), KEY_EQUAL | SHIFT, K('a') | SHIFT,
				       KEY_GRAVE, K('o'), KEY_GRAVE, KEY_SPACE, KEY_GRAVE,
				       KEY_GRAVE, 0 },
		    "\xc3\xa9\xc3\x80\xc3\xb4^^"));
	check("DE: a dead key and a letter it does not go with: both",
	      types(&de, (unsigned[]){ KEY_EQUAL, K('x'), 0 }, "\xc2\xb4x"));
	check("DE: Caps Lock and umlauts",
	      types(&de, (unsigned[]){ KEY_CAPSLOCK, KEY_APOSTROPHE, KEY_LEFTBRACE, 0 },
		    "\xc3\x84\xc3\x9c"));

	/* Linux's codes, for Wayland and X clients. */
	check("evdev: a, z, 1, 0, Enter, Esc", kbd_evdev(KEY_A) == 30 && kbd_evdev(KEY_Z) == 44 &&
	      kbd_evdev(KEY_1) == 2 && kbd_evdev(KEY_0) == 11 && kbd_evdev(KEY_ENTER) == 28 &&
	      kbd_evdev(KEY_ESC) == 1);
	check("evdev: F1, F12, Up, keypad 0, the modifiers",
	      kbd_evdev(KEY_F1) == 59 && kbd_evdev(KEY_F12) == 88 && kbd_evdev(KEY_UP) == 103 &&
	      kbd_evdev(KEY_KP0) == 82 && kbd_evdev(KEY_LEFTCTRL) == 29 &&
	      kbd_evdev(KEY_RIGHTMETA) == 126 && kbd_evdev(KEY_102ND) == 86);
	check("evdev: buttons, and nothing for nothing",
	      kbd_evdev(BTN_LEFT) == 0x110 && kbd_evdev(0) == 0 && kbd_evdev(0xe8) == 0);
	printf("kbdtest: %d failed\n", failures);
	return failures != 0;
}
