/* Building the startup block (startup.h) and spawning processes. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include "fd.h"
#include "../syscall/startup.h"

extern char **environ;

#define NSTDFDS 3

int spawn_fd(int fd, struct spawn_fd *out)
{
	struct ofile *of = fd < NSTDFDS ? __fd_get(fd) : NULL;
	if (!of || of->type == OF_EPOLL || of->type == OF_MEMOBJ || of->type == OF_PROC)
		return -EBADF;          /* (an epoll instance, a memfd, a process, are ours alone) */
	*out = (struct spawn_fd){ .fd = fd, .handle = of->type == OF_FILE ? of->handle : 0,
				  .flags = of->flags, .offset = of->offset };
	return 0;
}

/* Send FILE_DUP or FILE_CLOSE for each served descriptor passed on. */
static void file_refs(const struct spawn_fd *fds, int nfds, uint32_t label)
{
	for (int i = 0; i < nfds; i++) {
		if (fds[i].handle) {
			struct ipc_msg m = { .tag = label };
			ipc_call(fds[i].handle, &m);
		}
	}
}

int spawn_image(const void *image, size_t len, char *const argv[],
		char *const envp[], const struct spawn_opts *opts)
{
	static const struct spawn_opts none;
	int handles[SPAWN_MAX_HANDLES];
	struct spawn_handle named[SPAWN_MAX_HANDLES];
	struct spawn_fd mine[NSTDFDS];
	struct startup_fd fds[NSTDFDS];
	int argc = 0, envc = 0, nfds = 0, nhandles = 0, nnamed = 0;

	if (!opts)
		opts = &none;
	if (!envp)
		envp = environ;
	const char *cwd = opts->cwd ? opts->cwd : __cwd;
	const struct spawn_fd *pass = opts->fds;
	int npass = opts->nfds;
	if (!pass) {
		pass = mine;
		for (int fd = 0; fd < NSTDFDS; fd++)
			if (spawn_fd(fd, &mine[npass]) == 0)
				npass++;
	}
	if (npass < 0 || npass > NSTDFDS)
		return -EINVAL;
	size_t strsize = strlen(cwd) + 1;
	while (argv[argc])
		strsize += strlen(argv[argc++]) + 1;
	while (envp && envp[envc])
		strsize += strlen(envp[envc++]) + 1;

	/*
	 * The child's handles: those passed by name (the caller's, the boot
	 * handle, the name service), then the descriptors.  The child's
	 * handle numbers start at 1, in this order.
	 */
	if (opts->nhandles < 0 || opts->nhandles > SPAWN_MAX_HANDLES - NSTDFDS - 2)
		return -EINVAL;
	for (int i = 0; i < opts->nhandles; i++)
		named[nnamed++] = opts->handles[i];
	if (opts->boot)
		named[nnamed++] = (struct spawn_handle){ "boot", opts->boot };
	if (__ns_handle)
		named[nnamed++] = (struct spawn_handle){ "ns", __ns_handle };
	for (int i = 0; i < nnamed; i++) {
		handles[nhandles++] = named[i].handle;
		strsize += strlen(named[i].name) + 1;
	}
	for (int i = 0; i < npass; i++) {
		fds[nfds] = (struct startup_fd){ .fd = pass[i].fd, .flags = pass[i].flags,
						 .offset = pass[i].offset, .type = OF_KLOG };
		if (pass[i].handle) {
			handles[nhandles++] = pass[i].handle;
			fds[nfds].type = OF_FILE;
			fds[nfds].handle = nhandles;
		}
		nfds++;
	}

	size_t named_at = sizeof(struct startup_hdr) + nfds * sizeof(struct startup_fd);
	size_t offs_at = named_at + nnamed * sizeof(struct startup_handle);
	size_t str_at = offs_at + (argc + envc) * sizeof(uint32_t);
	size_t total = str_at + strsize;
	char *block = malloc(total);
	if (!block)
		return -ENOMEM;

	struct startup_hdr *h = (struct startup_hdr *)block;
	*h = (struct startup_hdr){ .magic = STARTUP_MAGIC, .argc = argc, .envc = envc,
				   .nfds = nfds, .nhandles = nnamed };
	memcpy(h + 1, fds, nfds * sizeof(fds[0]));
	struct startup_handle *sh = (struct startup_handle *)(block + named_at);
	size_t pos = str_at;
	for (int i = 0; i < nnamed; i++) {
		size_t n = strlen(named[i].name) + 1;
		memcpy(block + pos, named[i].name, n);
		sh[i] = (struct startup_handle){ .name = pos, .handle = i + 1 };
		pos += n;
	}
	uint32_t *offs = (uint32_t *)(block + offs_at);
	for (int i = 0; i <= argc + envc; i++) {
		const char *s = i < argc ? argv[i] : i < argc + envc ? envp[i - argc] : cwd;
		size_t n = strlen(s) + 1;
		memcpy(block + pos, s, n);
		if (i < argc + envc)
			offs[i] = pos;
		else
			h->cwd = pos;
		pos += n;
	}

	const char *name = strrchr(argv[0], '/');
	struct spawn_args a = {
		.name = name ? name + 1 : argv[0],
		.startup = block,
		.startup_len = total,
		.handles = handles,
		.nhandles = nhandles,
		.flags = opts->flags,
		.priority = opts->priority,
		.pgid = opts->pgid,
		.cred = opts->cred,
	};
	/* The child will close its copies: tell the servers to expect that. */
	file_refs(pass, npass, FILE_DUP);
	long r = sys_spawn(image, len, &a);
	if (r < 0)
		file_refs(pass, npass, FILE_CLOSE);
	else if (opts->pid)
		*opts->pid = a.pid;
	free(block);
	return r;
}

/* Read a whole regular file into malloc'ed memory; returns -errno on failure. */
int __read_file(const char *path, void **data, size_t *len)
{
	struct stat st;
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
		close(fd);
		return -EACCES;
	}
	char *buf = malloc(st.st_size ? st.st_size : 1);
	ssize_t got = 0;
	while (buf && got < st.st_size) {
		ssize_t n = read(fd, buf + got, st.st_size - got);
		if (n <= 0)
			break;
		got += n;
	}
	close(fd);
	if (!buf || got < st.st_size) {
		free(buf);
		return buf ? -EIO : -ENOMEM;
	}
	*data = buf;
	*len = st.st_size;
	return 0;
}

int spawnve(const char *path, char *const argv[], char *const envp[],
	    const struct spawn_opts *opts)
{
	void *image;
	size_t len;
	int r = access(path, X_OK) < 0 ? -errno : __read_file(path, &image, &len);
	if (r < 0)
		return r;
	r = spawn_image(image, len, argv, envp, opts);
	free(image);
	return r;
}

int spawnv(const char *path, char *const argv[], const struct spawn_opts *opts)
{
	return spawnve(path, argv, NULL, opts);
}

int spawnvp(const char *file, char *const argv[], const struct spawn_opts *opts)
{
	if (strchr(file, '/'))
		return spawnv(file, argv, opts);

	const char *path = getenv("PATH");
	if (!path)
		path = "/bin:/sbin";
	int r = -ENOENT;
	while (*path) {
		char buf[PATH_MAX];
		size_t n = strcspn(path, ":");
		if (n + 1 + strlen(file) < sizeof(buf)) {
			memcpy(buf, path, n);
			buf[n] = '/';
			strcpy(buf + n + 1, file);
			r = spawnv(buf, argv, opts);
			if (r != -ENOENT)
				return r;
		}
		path += n;
		if (*path == ':')
			path++;
	}
	return r;
}

int handle_open(int handle, int flags)
{
	struct ofile *of = __ofile_new(OF_FILE, handle, flags);
	int fd = __fd_install(of, 0);
	if (fd < 0) {
		free(of);
		errno = -fd;
		return -1;
	}
	return fd;
}

int fd_handle(int fd)
{
	struct ofile *of = __fd_get(fd);
	if (!of || (of->type != OF_FILE && of->type != OF_MEMOBJ) || !of->handle)
		return -EBADF;
	return of->handle;
}

int proc_fd(int proc)
{
	struct ofile *of = __ofile_new(OF_PROC, proc, O_RDONLY);
	int fd = of ? __fd_install(of, 0) : -ENOMEM;
	if (fd < 0) {
		free(of);
		return __seterr(fd);
	}
	return fd;
}

int proc_wait(int proc)
{
	long r;
	while ((r = sys_wait(proc, 0)) == -EINTR)
		;                       /* a signal came: keep waiting */
	sys_handle_close(proc);
	return r;
}
