/* Starting programs (Inix has spawn instead of fork + exec). */
#ifndef _INIX_SPAWN_H_
#define _INIX_SPAWN_H_

#include <stddef.h>
#include <inix/sys/ucred.h>

/* A handle for the child, which finds it by name with startup_handle(). */
struct spawn_handle {
	const char *name;
	int handle;
};

/*
 * An open descriptor as a child is given it: by default our own 0-2,
 * but a server starting a program for a client (authd, for sudo) passes
 * the client's, which spawn_fd() described and the client sent it.
 */
struct spawn_fd {
	int fd;                 /* 0-2 */
	int handle;             /* the file's handle (0: none, the child has no such fd) */
	unsigned flags;         /* O_* */
	unsigned memobj;        /* the handle is a memory object's (a memfd) */
	unsigned klog;          /* ... a log handle (a kernel log file) */
	long long offset;
};

struct spawn_opts {
	const struct spawn_handle *handles;     /* copied to the child */
	int nhandles;
	unsigned flags;         /* SPAWN_* from <sys/spawn.h> */
	int priority;           /* 0: default */
	int pgid;               /* with SPAWN_SETPGID: the group (0: a new one) */
	int *pid;               /* if set, gets the child's process id */
	int boot;               /* handle for the child to announce itself on */
	const struct cred *cred;        /* the child's credentials (root only); NULL: ours */
	const char *cwd;                /* its working directory; NULL: ours */
	const struct spawn_fd *fds;     /* with nfds, its descriptors instead of our 0-2 */
	int nfds;
	int ns;                         /* its namespace (a VFS handle); 0: ours */
	const struct domain_limits *limits;     /* SPAWN_ISOLATE: the new domain's; NULL: none */
	unsigned long long sigign;      /* signals it starts ignoring (bit sig - 1); 0: none */
	unsigned long long sigmask;     /* and blocking */
};

/*
 * Start the ELF executable in image[0..len) as a new process with the
 * given arguments and environment (NULL: ours).  The child inherits our
 * descriptors 0-2, our namespace (or opts->ns) and the working directory.  Returns
 * a process handle, or a negative errno.  opts may be NULL.
 */
int spawn_image(const void *image, size_t len, char *const argv[],
		char *const envp[], const struct spawn_opts *opts);

/*
 * The same for an executable file, with our environment unless spawnve
 * is given one; spawnvp searches $PATH for 'file'.
 */
int spawnv(const char *path, char *const argv[], const struct spawn_opts *opts);
int spawnve(const char *path, char *const argv[], char *const envp[],
	    const struct spawn_opts *opts);
int spawnvp(const char *file, char *const argv[], const struct spawn_opts *opts);

/* Describe our descriptor fd (0-2) for a server to pass on; 0 or -EBADF. */
int spawn_fd(int fd, struct spawn_fd *out);

/* A handle our parent passed us by name, or -ENOENT. */
int startup_handle(const char *name);

/*
 * A descriptor for a process (whose handle it takes): epoll finds it
 * readable once the process has exited, and a read then gives its
 * status (an int; a read before waits).  It is ours alone: children
 * are not given it.
 */
int proc_fd(int proc);

/*
 * Wait for a process to exit (through signals), close its handle and return
 * its status, which <sys/wait.h> takes apart.
 */
int proc_wait(int proc);

#endif
