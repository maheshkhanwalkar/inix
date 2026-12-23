/*
 * The built-in US keymap: share/keymaps/us, which it must match (kbdtest
 * checks).  The console has it from the start, before any file can be read.
 */
#include <inix/kbd.h>

static const char us_text[] =
	"name us\n"
	"grave ` ~\n"
	"1 1 !\n"
	"2 2 @\n"
	"3 3 hash\n"
	"4 4 $\n"
	"5 5 %\n"
	"6 6 ^\n"
	"7 7 &\n"
	"8 8 *\n"
	"9 9 (\n"
	"0 0 )\n"
	"minus minus _\n"
	"equal = +\n"
	"q q Q\n"
	"w w W\n"
	"e e E\n"
	"r r R\n"
	"t t T\n"
	"y y Y\n"
	"u u U\n"
	"i i I\n"
	"o o O\n"
	"p p P\n"
	"bracketleft [ {\n"
	"bracketright ] }\n"
	"backslash \\ |\n"
	"a a A\n"
	"s s S\n"
	"d d D\n"
	"f f F\n"
	"g g G\n"
	"h h H\n"
	"j j J\n"
	"k k K\n"
	"l l L\n"
	"semicolon ; :\n"
	"apostrophe ' \"\n"
	"less \\ |\n"
	"z z Z\n"
	"x x X\n"
	"c c C\n"
	"v v V\n"
	"b b B\n"
	"n n N\n"
	"m m M\n"
	"comma , <\n"
	"period . >\n"
	"slash / ?\n"
	"space space\n";

const struct kbd_map *kbd_us(void)
{
	static struct kbd_map map;
	static bool parsed;
	if (!parsed) {
		const char *why;
		kbd_parse(&map, us_text, sizeof(us_text) - 1, &why);
		parsed = true;
	}
	return &map;
}
