/*
 * sudo: run a command as another user (root if none is named).
 *   sudo [-u user] command [arg ...]
 *   sudo [-u user] -s | -i [command [arg ...]]
 *   sudo -l
 *
 *   -u user   run as user instead of root
 *   -s        run the user's shell (with -c and the command, if any)
 *   -i        the same, in the user's home (a login shell, if no command)
 *   -l        list what we may run
 *
 * /etc/sudoers says who may run what (see servers/authd/sudoers.c);
 * the password asked for is the caller's own.  authd checks both and
 * starts the command itself, so this program is trusted with nothing:
 * it finds the command, passes on the password and waits.
 */
#include <err.h>
#include <errno.h>
#include <limits.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <inix/auth.h>
#include <inix/spawn.h>

#define TRIES   3
#define CMD_MAX 1024

static void usage(void)
{
	fprintf(stderr, "usage: sudo [-u user] command [arg ...]\n"
			"       sudo [-u user] -s | -i [command [arg ...]]\n"
			"       sudo -l\n");
	exit(2);
}

/* Join the words with spaces, for the shell's -c. */
static char *join(char **words)
{
	static char buf[CMD_MAX];
	size_t len = 0;

	buf[0] = '\0';
	for (; *words; words++) {
		size_t n = strlen(*words);
		if (len + n + 2 > sizeof(buf))
			errx(1, "command too long");
		if (len)
			buf[len++] = ' ';
		memcpy(buf + len, *words, n + 1);
		len += n;
	}
	return buf;
}

static bool is_program(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111);
}

/*
 * The absolute path of a command name, which the rules are matched
 * against: found in $PATH, or made absolute and without "." and "..".
 */
static const char *find(const char *name)
{
	static char path[PATH_MAX];

	if (!strchr(name, '/')) {
		const char *dirs = getenv("PATH");
		for (dirs = dirs ? dirs : "/bin:/sbin"; *dirs; ) {
			size_t n = strcspn(dirs, ":");
			if (n > 0 && dirs[0] == '/' &&
			    snprintf(path, sizeof(path), "%.*s/%s", (int)n, dirs, name) <
			    (int)sizeof(path) && is_program(path))
				return path;
			dirs += n + (dirs[n] == ':');
		}
		return NULL;
	}

	char in[PATH_MAX];
	if (name[0] == '/')
		strlcpy(in, name, sizeof(in));
	else if (!getcwd(in, sizeof(in)) || strlcat(in, "/", sizeof(in)) >= sizeof(in) ||
		 strlcat(in, name, sizeof(in)) >= sizeof(in))
		return NULL;
	size_t len = 0;
	for (char *c = strtok(in, "/"); c; c = strtok(NULL, "/")) {
		if (strcmp(c, ".") == 0)
			continue;
		if (strcmp(c, "..") == 0) {
			while (len > 0 && path[--len] != '/')
				;
			continue;
		}
		len += snprintf(path + len, sizeof(path) - len, "/%s", c);
		if (len >= sizeof(path))
			return NULL;
	}
	if (len == 0)
		strcpy(path, "/");
	path[len ? len : 1] = '\0';
	return is_program(path) ? path : NULL;
}

static void list(void)
{
	static char buf[4096];
	struct passwd *me = getpwuid(getuid());

	if (auth_sudo_list(buf, sizeof(buf)) < 0)
		err(1, "cannot list the rules");
	if (!*buf) {
		printf("%s may not run sudo.\n", me ? me->pw_name : "You");
		return;
	}
	printf("%s may run as:\n%s", me ? me->pw_name : "You", buf);
}

int main(int argc, char **argv)
{
	const char *user = "root";
	bool shell = false, login = false;
	int i;

	for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
		if (strcmp(argv[i], "--") == 0) {
			i++;
			break;
		}
		if (strcmp(argv[i], "-u") == 0 && i + 1 < argc) {
			user = argv[++i];
		} else if (strcmp(argv[i], "-s") == 0) {
			shell = true;
		} else if (strcmp(argv[i], "-i") == 0) {
			shell = login = true;
		} else if (strcmp(argv[i], "-l") == 0 && argc == 2) {
			list();
			return 0;
		} else {
			usage();
		}
	}
	char **command = argv + i;
	if (!*command && !shell)
		usage();

	struct passwd *pw = getpwnam(user);
	if (!pw)
		errx(1, "unknown user %s", user);
	char home[PATH_MAX], sh[PATH_MAX];
	strlcpy(home, pw->pw_dir, sizeof(home));
	strlcpy(sh, *pw->pw_shell ? pw->pw_shell : "/bin/sh", sizeof(sh));

	/* What to run: the user's shell, or the command. */
	const char *path;
	char *shell_args[] = { "sh", *command ? "-c" : login ? "-l" : NULL,
			       *command ? join(command) : NULL, NULL };
	if (shell) {
		/* (Our sh takes -l or -c, not both: -i's cd is done anyway.) */
		path = sh;
		command = shell_args;
	} else if (!(path = find(command[0]))) {
		errx(127, "%s: command not found", command[0]);
	}

	/* Without a password first: the rule may not want one. */
	struct passwd *me = getpwuid(getuid());
	char prompt[96];
	snprintf(prompt, sizeof(prompt), "[sudo] password for %s: ", me ? me->pw_name : "?");
	int proc, tries = 0;
	char *password = NULL;
	while ((proc = auth_sudo(user, password, login ? home : NULL, path, command, NULL)) < 0) {
		if (password)
			explicit_bzero(password, strlen(password));
		if (errno == EACCES && tries < TRIES)
			fprintf(stderr, "Sorry, try again.\n");
		else if (errno == EACCES)
			errx(1, "%d incorrect password attempts", TRIES);
		else if (errno == EPERM)
			errx(1, "%s may not run %s as %s", me ? me->pw_name : "you", path, user);
		else if (errno != EAGAIN)
			errx(1, "%s: %s", path, strerror(errno));
		tries++;
		if (!(password = getpass(prompt)))
			return 1;
	}
	if (password)
		explicit_bzero(password, strlen(password));

	int status = proc_wait(proc);
	return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
}
