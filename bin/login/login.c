/*
 * login: sign a user in on the terminal.
 *
 * Asks for a name and a password until they match (authd checks them
 * and makes this process the user), then runs the user's shell as a
 * login shell in their home directory.  init starts login on the
 * console again whenever it exits.
 */
#include <errno.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <inix/auth.h>
#include <inix/spawn.h>
#include <inix/sys.h>

/* Set up the environment and directory of user pw and run their shell. */
static int session(const struct passwd *pw)
{
	const char *shell = *pw->pw_shell ? pw->pw_shell : "/bin/sh";

	if (chdir(pw->pw_dir) < 0) {
		printf("No home directory %s; using /\n", pw->pw_dir);
		chdir("/");
	}
	setenv("HOME", pw->pw_dir, 1);
	setenv("USER", pw->pw_name, 1);
	setenv("LOGNAME", pw->pw_name, 1);
	setenv("SHELL", shell, 1);
	setenv("PATH", "/bin:/sbin", 1);

	/* The shell leads a process group of its own; it takes the terminal. */
	int proc = spawnv(shell, (char *[]){ "sh", "-l", NULL },
			  &(struct spawn_opts){ .flags = SPAWN_SETPGID });
	if (proc < 0) {
		printf("login: cannot run %s: %s\n", shell, strerror(-proc));
		return 1;
	}
	proc_wait(proc);
	return 0;
}

int main(void)
{
	char name[64];
	struct sysinfo si;

	sys_sysinfo(&si);
	tcsetpgrp(0, getpgrp());        /* ^C here ends login; init starts another */
	printf("\n%s %s (%s, console)\n\n", si.sysname, si.release, si.machine);
	for (;;) {
		printf("login: ");
		fflush(stdout);
		if (!fgets(name, sizeof(name), stdin))
			return 1;
		name[strcspn(name, "\n")] = '\0';
		if (!*name)
			continue;
		char *password = getpass("Password:");
		if (!password)
			continue;
		int r = auth_become(name, password);
		explicit_bzero(password, strlen(password));
		if (r == 0)
			break;
		printf("Login incorrect\n\n");
	}
	struct passwd *pw = getpwuid(getuid());
	if (!pw) {
		printf("login: user %u has no entry in /etc/passwd\n", getuid());
		return 1;
	}
	return session(pw);
}
