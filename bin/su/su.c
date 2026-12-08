/*
 * su: run a shell as another user (root if none is named).
 *   su [-l] [user]    -l (or -): a login shell in the user's home
 * The user's password is asked for, unless we are root.
 */
#include <errno.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <inix/auth.h>
#include <inix/spawn.h>
#include <inix/sys.h>

int main(int argc, char **argv)
{
	bool login = false;
	int i = 1;

	if (i < argc && (strcmp(argv[i], "-") == 0 || strcmp(argv[i], "-l") == 0)) {
		login = true;
		i++;
	}
	if (argc - i > 1) {
		fprintf(stderr, "usage: su [-l] [user]\n");
		return 2;
	}
	const char *user = i < argc ? argv[i] : "root";

	char *password = NULL;
	if (getuid() != 0 && !(password = getpass("Password:")))
		return 1;
	int r = auth_become(user, password);
	if (password)
		explicit_bzero(password, strlen(password));
	if (r < 0) {
		fprintf(stderr, "su: %s\n", errno == EACCES ? "Sorry" : strerror(errno));
		return 1;
	}

	struct passwd *pw = getpwnam(user);
	const char *shell = pw && *pw->pw_shell ? pw->pw_shell : "/bin/sh";
	if (pw) {
		setenv("HOME", pw->pw_dir, 1);
		setenv("USER", pw->pw_name, 1);
		setenv("LOGNAME", pw->pw_name, 1);
		setenv("SHELL", shell, 1);
		if (login && chdir(pw->pw_dir) < 0)
			fprintf(stderr, "su: no home directory %s\n", pw->pw_dir);
	}
	char *args[] = { "sh", login ? "-l" : NULL, NULL };
	int proc = spawnv(shell, args, NULL);
	if (proc < 0) {
		fprintf(stderr, "su: cannot run %s: %s\n", shell, strerror(-proc));
		return 1;
	}
	int status = proc_wait(proc);
	return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
}
