/*
 * adduser: add a user account (root only).
 *   adduser [-c "full name"] name
 *
 * The user gets the next free user id from 1000 up, a group of their own
 * with the same name and number, a home directory /home/<name> and the
 * shell /bin/sh.  Their password is asked for at the end; until it is
 * set, the account is locked.
 */
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <inix/auth.h>

#define FIRST_ID 1000

static bool valid_name(const char *s)
{
	size_t n = strlen(s);
	if (n == 0 || n > 31 || !((*s >= 'a' && *s <= 'z') || *s == '_'))
		return false;
	for (; *s; s++)
		if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '_' || *s == '-'))
			return false;
	return true;
}

/* The lowest id from FIRST_ID up that is neither a user's nor a group's. */
static unsigned free_id(void)
{
	unsigned id = FIRST_ID;
	while (getpwuid(id) || getgrgid(id))
		id++;
	return id;
}

/* Append a line to a database file, keeping its mode. */
static int append(const char *file, const char *line)
{
	int fd = open(file, O_WRONLY | O_APPEND);
	if (fd < 0)
		return -1;
	ssize_t n = write(fd, line, strlen(line));
	close(fd);
	return n == (ssize_t)strlen(line) ? 0 : -1;
}

static void fail(const char *what)
{
	fprintf(stderr, "adduser: %s: %s\n", what, strerror(errno));
	exit(1);
}

int main(int argc, char **argv)
{
	const char *gecos = "";
	int i = 1;

	if (i + 1 < argc && strcmp(argv[i], "-c") == 0) {
		gecos = argv[i + 1];
		i += 2;
	}
	if (argc - i != 1) {
		fprintf(stderr, "usage: adduser [-c \"full name\"] name\n");
		return 2;
	}
	const char *name = argv[i];
	if (getuid() != 0) {
		fprintf(stderr, "adduser: only root may add users\n");
		return 1;
	}
	if (!valid_name(name) || strchr(gecos, ':')) {
		fprintf(stderr, "adduser: names are a-z, 0-9, _ and -, starting with a letter\n");
		return 1;
	}
	if (getpwnam(name) || getgrnam(name)) {
		fprintf(stderr, "adduser: %s exists already\n", name);
		return 1;
	}

	unsigned id = free_id();
	char line[512], home[64];
	snprintf(home, sizeof(home), "/home/%s", name);
	snprintf(line, sizeof(line), "%s:x:%u:\n", name, id);
	if (append("/etc/group", line) < 0)
		fail("/etc/group");
	snprintf(line, sizeof(line), "%s:x:%u:%u:%s:%s:/bin/sh\n", name, id, id, gecos, home);
	if (append("/etc/passwd", line) < 0)
		fail("/etc/passwd");
	snprintf(line, sizeof(line), "%s:*\n", name);
	if (append("/etc/shadow", line) < 0)
		fail("/etc/shadow");
	if ((mkdir(home, 0755) < 0 && errno != EEXIST) || chown(home, id, id) < 0)
		fail(home);
	printf("Added %s (user and group %u, home %s).\n", name, id, home);

	/* The password, through authd like any other change. */
	for (int tries = 0; tries < 3; tries++) {
		char new[128], *p = getpass("Password:");
		if (!p)
			break;
		strlcpy(new, p, sizeof(new));
		if (!(p = getpass("Retype password:")))
			break;
		bool same = strcmp(p, new) == 0;
		int r = same && *new ? auth_passwd(name, NULL, new) : -1;
		explicit_bzero(new, sizeof(new));
		explicit_bzero(p, strlen(p));
		if (r == 0)
			return 0;
		fprintf(stderr, same ? "adduser: cannot set the password\n"
				     : "adduser: the passwords differ\n");
	}
	fprintf(stderr, "adduser: %s is locked until 'passwd %s' sets a password\n", name, name);
	return 1;
}
