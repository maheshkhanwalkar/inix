/* Starting programs (Inix has spawn instead of fork + exec). */
#ifndef _INIX_SPAWN_H_
#define _INIX_SPAWN_H_

#include <stddef.h>

/* A handle for the child, which finds it by name with startup_handle(). */
struct spawn_handle {
	const char *name;
	int handle;
};

struct spawn_opts {
	const struct spawn_handle *handles;     /* copied to the child */
	int nhandles;
	unsigned flags;         /* SPAWN_* from <sys/spawn.h> */
	int priority;           /* 0: default */
	int pgid;               /* with SPAWN_SETPGID: the group (0: a new one) */
	int *pid;               /* if set, gets the child's process id */
	int boot;               /* handle for the child to announce itself on */
};

/*
 * Start the ELF executable in image[0..len) as a new process with the
 * given arguments and environment (NULL: ours).  The child inherits our
 * descriptors 0-2, the name service and the working directory.  Returns
 * a process handle, or a negative errno.  opts may be NULL.
 */
int spawn_image(const void *image, size_t len, char *const argv[],
		char *const envp[], const struct spawn_opts *opts);

/* The same for an executable file; spawnvp searches $PATH for 'file'. */
int spawnv(const char *path, char *const argv[], const struct spawn_opts *opts);
int spawnvp(const char *file, char *const argv[], const struct spawn_opts *opts);

/* A handle our parent passed us by name, or -ENOENT. */
int startup_handle(const char *name);

/*
 * Wait for a process to exit (through signals), close its handle and return
 * its status, which <sys/wait.h> takes apart.
 */
int proc_wait(int proc);

#endif
