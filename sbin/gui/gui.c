/*
 * gui: log in on the display at boot, or not.
 *
 *   gui on|off
 *
 * Asks init (INIT_GUI) to keep a login window on the display and show
 * it, or to keep it no more and show the console's terminal 1.  /etc/rc
 * says gui on to boot into the display.  Root only.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <inix/server.h>

int main(int argc, char **argv)
{
	if (argc != 2 || (strcmp(argv[1], "on") != 0 && strcmp(argv[1], "off") != 0)) {
		fprintf(stderr, "usage: gui on|off\n");
		return 2;
	}
	if (init_gui(strcmp(argv[1], "on") == 0) < 0) {
		if (errno == ENODEV)
			fprintf(stderr, "gui: there is no display\n");
		else
			perror("gui");
		return 1;
	}
	return 0;
}
