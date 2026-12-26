/*
 * login: sign a user in on a terminal.
 *
 *   login [-t terminal]
 *
 * Asks for a name and a password until they match (authd checks them
 * and makes this process the user), then runs the user's shell as a
 * login shell in their home directory.  -t takes the console's terminal
 * (1 for Alt-F1, ...) as standard input and output; without it, login
 * uses those it was given (a pty, say).  init
 * keeps a login on each terminal, starting another whenever one exits.
 */
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <inix/auth.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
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
	/* The console's terminal type (terminfo's inix, from devel/ncurses). */
	setenv("TERM", "inix", 0);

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

/* Make the console's terminal t (from 0) our standard input and output. */
static int use_terminal(int t)
{
	int console = ns_lookup("console", false);
	struct ipc_msg m = { .tag = CON_OPEN, .w = { t } };
	long r = console < 0 ? console : ipc_rpc(console, &m);
	if (console >= 0)
		sys_handle_close(console);
	if (r < 0 || !(m.tag & IPC_TAG_HANDLE))
		return r < 0 ? r : -EPROTO;
	int fd = handle_open(m.w[3], O_RDWR);
	if (fd < 0)
		return fd;
	for (int i = 0; i < 3; i++)
		if (fd != i)
			dup2(fd, i);
	if (fd > 2)
		close(fd);
	return 0;
}

int main(int argc, char **argv)
{
	char name[64];
	struct sys_sysinfo si;
	int term = 0;

	if (argc == 3 && strcmp(argv[1], "-t") == 0) {
		term = atoi(argv[2]);
		if (term < 1 || use_terminal(term - 1) < 0)
			return 2;
	} else if (argc != 1) {
		fprintf(stderr, "usage: login [-t terminal]\n");
		return 2;
	}
	sys_sysinfo(&si);
	tcsetpgrp(0, getpgrp());        /* ^C here ends login; init starts another */
	if (term)
		printf("\n%s %s (%s, terminal %d)\n\n", si.sysname, si.release, si.machine, term);
	else
		printf("\n%s %s (%s)\n\n", si.sysname, si.release, si.machine);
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
	auth_session();
	struct passwd *pw = getpwuid(getuid());
	if (!pw) {
		printf("login: user %u has no entry in /etc/passwd\n", getuid());
		return 1;
	}
	return session(pw);
}
