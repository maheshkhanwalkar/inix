/*
 * keymap: choose what the keyboard types.
 *
 *   keymap name|file
 *   keymap -l
 *
 * Reads a keymap (keymap(5)): /share/keymaps/name, or a file named by
 * a path with a slash in it.  It is checked here, so that a mistake is
 * reported with its line, and then given to the seat, for every session
 * (the console, the display).  -l lists the keymaps there are.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <inix/ipc.h>
#include <inix/kbd.h>
#include <inix/proto.h>
#include <inix/server.h>

#define KEYMAPS "/share/keymaps"

static int list(void)
{
	DIR *d = opendir(KEYMAPS);
	struct dirent *e;
	if (!d) {
		perror(KEYMAPS);
		return 1;
	}
	while ((e = readdir(d)))
		if (e->d_name[0] != '.')
			printf("%s\n", e->d_name);
	closedir(d);
	return 0;
}

int main(int argc, char **argv)
{
	static char text[32768];
	static struct kbd_map map;
	char path[256];

	if (argc == 2 && strcmp(argv[1], "-l") == 0)
		return list();
	if (argc != 2 || argv[1][0] == '-') {
		fprintf(stderr, "usage: keymap name|file\n       keymap -l\n");
		return 2;
	}
	if (strchr(argv[1], '/'))
		snprintf(path, sizeof(path), "%s", argv[1]);
	else
		snprintf(path, sizeof(path), "%s/%s", KEYMAPS, argv[1]);

	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "keymap: %s: %s\n", path, strerror(errno));
		return 1;
	}
	ssize_t n = read(fd, text, sizeof(text));
	close(fd);
	if (n < 0 || n == sizeof(text)) {
		fprintf(stderr, "keymap: %s: %s\n", path, n < 0 ? strerror(errno) : "too large");
		return 1;
	}
	const char *why;
	int line = kbd_parse(&map, text, n, &why);
	if (line) {
		fprintf(stderr, "keymap: %s:%d: %s\n", path, line, why);
		return 1;
	}

	int seat = ns_lookup("seat", false);
	struct ipc_msg m = { .tag = SEAT_KEYMAP, .sbuf = text, .slen = n };
	long r = seat < 0 ? seat : ipc_rpc(seat, &m);
	if (r < 0) {
		fprintf(stderr, "keymap: %s\n",
			r == -EPERM ? "only root may change the keymap" : strerror(-r));
		return 1;
	}
	return 0;
}
