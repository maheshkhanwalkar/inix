/*
 * hostname: the system's name.
 *
 *   hostname [-s] [name]
 *
 * Prints the name (uname -n), or sets it: root writes it to
 * /etc/hostname, which uname() reads, so it stays across restarts.
 * -s: the name only up to its first dot.
 */
#include <err.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/utsname.h>

static int valid(const char *s)
{
	size_t n = strlen(s);
	if (n == 0 || n > 64 || *s == '-' || *s == '.')
		return 0;
	for (; *s; s++)
		if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') ||
		      (*s >= '0' && *s <= '9') || *s == '-' || *s == '.'))
			return 0;
	return 1;
}

int main(int argc, char **argv)
{
	int c, short_name = 0;
	while ((c = getopt(argc, argv, "s")) != -1) {
		if (c != 's') {
			fprintf(stderr, "usage: hostname [-s] [name]\n");
			return 2;
		}
		short_name = 1;
	}
	if (optind == argc) {
		struct utsname u;
		uname(&u);
		if (short_name)
			u.nodename[strcspn(u.nodename, ".")] = '\0';
		puts(u.nodename);
		return 0;
	}
	const char *name = argv[optind];
	if (!valid(name))
		errx(1, "%s: names are letters, digits, - and ., up to 64", name);
	if (getuid() != 0)
		errx(1, "only root may name the system");
	FILE *f = fopen("/etc/hostname.new", "w");
	if (!f || fprintf(f, "%s\n", name) < 0 || fflush(f) || fsync(fileno(f)) || fclose(f))
		err(1, "/etc/hostname");
	if (rename("/etc/hostname.new", "/etc/hostname") < 0)
		err(1, "/etc/hostname");
	return 0;
}
