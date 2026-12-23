/*
 * sudo: run a command as another user (root if none is named).
 *   sudo [-u user] command [arg ...]
 *   sudo [-u user] -s | -i [command [arg ...]]
 *
 *   -u user   run as user instead of root
 *   -s        run the user's shell (with -c and the command, if any)
 *   -i        the same, as a login shell in the user's home
 *
 * Unlike su, it asks for the caller's own password, and only members of
 * the group wheel may use it.  authd checks both (see servers/authd);
 * this program is not trusted with anything.  Root is not asked.
 */
#include <err.h>
#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <inix/auth.h>
#include <inix/spawn.h>
#include <inix/sys.h>

#define TRIES 3
#define CMD_MAX 1024

static void usage(void)
{
	fprintf(stderr, "usage: sudo [-u user] command [arg ...]\n"
			"       sudo [-u user] -s | -i [command [arg ...]]\n");
	exit(2);
}

/* Is the user in wheel?  (authd decides; this is to fail before asking.) */
static bool in_wheel(const struct passwd *pw)
{
	struct group *gr = getgrnam("wheel");
	if (!gr)
		return false;
	if (gr->gr_gid == pw->pw_gid)
		return true;
	for (char **m = gr->gr_mem; *m; m++)
		if (strcmp(*m, pw->pw_name) == 0)
			return true;
	return false;
}

/* Become user, asking for our own password up to TRIES times. */
static void become(const char *user)
{
	if (getuid() == 0) {
		if (auth_sudo(user, NULL) < 0)
			errx(1, "%s: %s", user, errno == EACCES ? "unknown user" : strerror(errno));
		return;
	}

	struct passwd *me = getpwuid(getuid());
	if (!me)
		errx(1, "you do not exist");
	if (!in_wheel(me))
		errx(1, "%s is not in the group wheel", me->pw_name);
	char prompt[96];
	snprintf(prompt, sizeof(prompt), "[sudo] password for %s: ", me->pw_name);

	for (int i = 0; i < TRIES; i++) {
		char *password = getpass(prompt);
		if (!password)
			exit(1);
		int r = auth_sudo(user, password);
		explicit_bzero(password, strlen(password));
		if (r == 0)
			return;
		if (errno == EPERM)
			errx(1, "%s is not in the group wheel", me->pw_name);
		if (errno != EACCES)
			errx(1, "%s", strerror(errno));
		if (i + 1 < TRIES)
			fprintf(stderr, "Sorry, try again.\n");
	}
	errx(1, "%d incorrect password attempts", TRIES);
}

/* Join the words with spaces, for SUDO_COMMAND and the shell's -c. */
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
		if (strcmp(argv[i], "-u") == 0 && i + 1 < argc)
			user = argv[++i];
		else if (strcmp(argv[i], "-s") == 0)
			shell = true;
		else if (strcmp(argv[i], "-i") == 0)
			shell = login = true;
		else
			usage();
	}
	char **command = argv + i;
	if (!*command && !shell)
		usage();

	/* Who we were, for the command to know (as other sudos say it). */
	char uid[16], gid[16], name[64] = "";
	struct passwd *me = getpwuid(getuid());
	if (me)
		strlcpy(name, me->pw_name, sizeof(name));
	snprintf(uid, sizeof(uid), "%u", (unsigned)getuid());
	snprintf(gid, sizeof(gid), "%u", (unsigned)getgid());

	become(user);

	struct passwd *pw = getpwnam(user);
	const char *sh = pw && *pw->pw_shell ? pw->pw_shell : "/bin/sh";
	if (pw) {
		setenv("HOME", pw->pw_dir, 1);
		setenv("USER", pw->pw_name, 1);
		setenv("LOGNAME", pw->pw_name, 1);
		setenv("SHELL", sh, 1);
		if (login && chdir(pw->pw_dir) < 0)
			warnx("no home directory %s", pw->pw_dir);
	}
	setenv("SUDO_USER", name, 1);
	setenv("SUDO_UID", uid, 1);
	setenv("SUDO_GID", gid, 1);
	setenv("SUDO_COMMAND", *command ? join(command) : sh, 1);

	int proc;
	if (shell) {
		/* (Our sh takes -l or -c, not both; -i has done the cd.) */
		char *args[] = { "sh", *command ? "-c" : login ? "-l" : NULL,
				 *command ? join(command) : NULL, NULL };
		proc = spawnv(sh, args, NULL);
		if (proc < 0)
			errx(1, "cannot run %s: %s", sh, strerror(-proc));
	} else {
		proc = spawnvp(command[0], command, NULL);
		if (proc < 0)
			errx(proc == -ENOENT ? 127 : 126, "%s: %s", command[0],
			     proc == -ENOENT ? "command not found" : strerror(-proc));
	}
	int status = proc_wait(proc);
	return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
}
