/*
 * Starting programs: Inix's spawn (<inix/spawn.h>), which builds the
 * startup block (startup.h) a child's libc unpacks, and posix_spawn on
 * top of it.  With SPAWN_EXEC, the same block for a program that takes
 * our place: exec.
 *
 * A child is given the descriptors not marked close-on-exec (or those
 * it is told to have), as many as fit in its handles: a copy of each
 * served file's handle goes with it, which keeps the file open for as
 * long as the child has it; a memfd's memory object is shared (once it
 * has one: after ftruncate).
 */
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include "atomic.h"
#include "fd.h"
#include "lx.h"
#include "../inix/libc.h"
#include "lock.h"
#include "startup.h"

extern char **__environ;

/* Can a child have it?  An epoll instance, a process, an empty memfd, are ours alone. */
static bool passed(const struct ofile *of)
{
	return (of->type == OF_FILE || of->type == OF_KLOG || of->type == OF_MEMOBJ) && of->handle;
}

static struct spawn_fd describe(int fd, const struct ofile *of)
{
	return (struct spawn_fd){ .fd = fd, .handle = of->handle,
				  .flags = of_flags(of) & ~O_TTY_RAW, .memobj = of->type == OF_MEMOBJ,
				  .klog = of->type == OF_KLOG, .offset = of->offset };
}

int spawn_fd(int fd, struct spawn_fd *out)
{
	struct ofile *of = fd_get(fd);
	int r = -EBADF;

	if (of && passed(of)) {
		*out = describe(fd, of);
		r = 0;
	}
	of_put(of);
	return r;
}

/* Our descriptors a child inherits, as many as fit in n. */
static int inherited(struct spawn_fd *out, int n)
{
	int count = 0;
	for (int fd = 0; fd < FD_MAX && count < n; fd++)
		if (!fd_cloexec(fd) && spawn_fd(fd, &out[count]) == 0)
			count++;
	return count;
}

/* A program's process name: the last part of argv[0] (or, as given, prog's). */
static const char *proc_name(const char *prog, char *const argv[])
{
	const char *s = prog ? prog : argv[0];
	if (!s)
		return "?";
	const char *slash = strrchr(s, '/');
	return slash ? slash + 1 : s;
}

static int spawn_named(const char *name, const void *image, size_t len, char *const argv[],
		       char *const envp[], const struct spawn_opts *opts);

int spawn_image(const void *image, size_t len, char *const argv[],
		char *const envp[], const struct spawn_opts *opts)
{
	return spawn_named(proc_name(NULL, argv), image, len, argv, envp, opts);
}

static int spawn_named(const char *name, const void *image, size_t len, char *const argv[],
		       char *const envp[], const struct spawn_opts *opts)
{
	static const struct spawn_opts none;
	int handles[SPAWN_MAX_HANDLES];
	struct spawn_handle named[SPAWN_MAX_HANDLES];
	struct spawn_fd mine[SPAWN_MAX_HANDLES];
	struct startup_fd fds[SPAWN_MAX_HANDLES];
	int argc = 0, envc = 0, nfds = 0, nhandles = 0, nnamed = 0;

	if (!opts)
		opts = &none;
	if (!envp)
		envp = __environ;
	const char *cwd = opts->cwd ? opts->cwd : __cwd;
	size_t strsize = strlen(cwd) + 1;
	while (argv[argc])
		strsize += strlen(argv[argc++]) + 1;
	while (envp && envp[envc])
		strsize += strlen(envp[envc++]) + 1;

	/*
	 * The child's handles: those passed by name (the caller's, the boot
	 * handle, the name service), then the descriptors'.  The child's
	 * handle numbers start at 1, in this order.
	 */
	if (opts->nhandles < 0 || opts->nhandles > SPAWN_MAX_HANDLES - 2)
		return -EINVAL;
	for (int i = 0; i < opts->nhandles; i++)
		named[nnamed++] = opts->handles[i];
	if (opts->boot)
		named[nnamed++] = (struct spawn_handle){ "boot", opts->boot };
	/* Our namespace, or the one asked for. */
	if (opts->ns || __ns_handle)
		named[nnamed++] = (struct spawn_handle){ "ns", opts->ns ? opts->ns : __ns_handle };
	for (int i = 0; i < nnamed; i++) {
		handles[nhandles++] = named[i].handle;
		strsize += strlen(named[i].name) + 1;
	}
	const struct spawn_fd *pass = opts->fds;
	int npass = opts->nfds;
	if (!pass) {
		pass = mine;
		npass = inherited(mine, SPAWN_MAX_HANDLES - nhandles);
	}
	if (npass < 0 || npass > SPAWN_MAX_HANDLES - nhandles)
		return -EMFILE;
	for (int i = 0; i < npass; i++) {
		if (!pass[i].handle)
			continue;               /* (none: the child has no such descriptor) */
		handles[nhandles++] = pass[i].handle;
		fds[nfds++] = (struct startup_fd){
			.fd = pass[i].fd, .flags = pass[i].flags, .offset = pass[i].offset,
			.type = pass[i].klog ? OF_KLOG : pass[i].memobj ? OF_MEMOBJ : OF_FILE,
			.handle = nhandles };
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
				   .nfds = nfds, .nhandles = nnamed, .sigign = opts->sigign,
				   .sigmask = opts->sigmask };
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

	struct spawn_args a = {
		.name = name,
		.startup = block,
		.startup_len = total,
		.handles = handles,
		.nhandles = nhandles,
		.flags = opts->flags,
		.priority = opts->priority,
		.pgid = opts->pgid,
		.cred = opts->cred,
		.limits = opts->limits,
	};
	vfork_hold(block);              /* (exec: see vfork.c) */
	long r = sys_spawn(image, len, &a);
	vfork_unhold(block);
	if (r >= 0 && opts->pid)
		*opts->pid = a.pid;
	free(block);
	return r;
}

/* A whole regular file in malloc'ed memory. */
int __read_file(const char *path, void **data, size_t *len)
{
	struct stat st;
	long fd = lx_open(path, O_RDONLY | O_CLOEXEC, 0), r = 0;

	if (fd < 0)
		return fd;
	if ((r = lx_fstat(fd, &st)) == 0 && !S_ISREG(st.st_mode))
		r = -EACCES;
	char *buf = r ? NULL : malloc(st.st_size ? st.st_size : 1);
	off_t got = 0;
	while (buf && got < st.st_size) {
		long n = lx_read(fd, buf + got, st.st_size - got);
		if (n <= 0)
			break;
		got += n;
	}
	lx_close(fd);
	if (r == 0 && (!buf || got < st.st_size)) {
		free(buf);
		r = buf ? -EIO : -ENOMEM;
	}
	if (r == 0) {
		*data = buf;
		*len = st.st_size;
	}
	return r;
}

/*
 * A program to spawn, mapped: a private, read-only mapping of the file,
 * which for a disk file is a copy of its memory object, so the kernel
 * maps the program's segments as copies of the same object, sharing
 * their pages with every process running it (kern_exec.c).  Read in if
 * it cannot be mapped (maplen 0).
 */
struct image {
	void *p;
	size_t len;
	size_t maplen;                  /* mapped (0: malloc'ed) */
};

static int image_load(const char *path, struct image *im)
{
	struct stat st;
	long fd = lx_open(path, O_RDONLY | O_CLOEXEC, 0);
	if (fd < 0)
		return fd;
	long p = lx_fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0
		 ? lx_mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0) : -1;
	lx_close(fd);
	if (p >= 0) {
		*im = (struct image){ (void *)p, st.st_size, st.st_size };
		return 0;
	}
	im->maplen = 0;
	return __read_file(path, &im->p, &im->len);
}

/* While a vfork child spawns it (vfork_hold), and after. */
static void image_hold(struct image *im)
{
	if (im->maplen)
		vfork_hold_map(im->p, im->maplen);
	else
		vfork_hold(im->p);
}

static void image_free(struct image *im)
{
	vfork_unhold(im->p);
	if (im->maplen)
		lx_munmap(im->p, im->maplen);
	else
		free(im->p);
}

static int spawn_loaded(const char *path, const void *image, size_t len, char *const argv[],
			char *const envp[], const struct spawn_opts *opts, bool script);

/*
 * A script: "#!interpreter [argument]" on its first line.  The
 * interpreter runs with the argument (if any), the script's path, and
 * the arguments after argv[0].  (An interpreter may not be a script; it
 * may be dynamically linked.)
 */
static int spawn_script(const char *path, const char *image, size_t len, char *const argv[],
			char *const envp[], const struct spawn_opts *opts)
{
	char line[256];
	size_t n = 0;
	for (size_t i = 2; i < len && image[i] != '\n' && n < sizeof(line) - 1; i++)
		line[n++] = image[i];
	line[n] = '\0';
	char *interp = line + strspn(line, " \t");
	char *end = interp + strcspn(interp, " \t");
	char *arg = NULL;
	if (*end) {
		*end++ = '\0';
		arg = end + strspn(end, " \t");
		size_t al = strlen(arg);
		while (al && (arg[al - 1] == ' ' || arg[al - 1] == '\t' || arg[al - 1] == '\r'))
			arg[--al] = '\0';
		if (!*arg)
			arg = NULL;
	}
	if (!*interp)
		return -ENOEXEC;
	int argc = 0;
	while (argv[argc])
		argc++;
	char **nargv = malloc((argc + 3) * sizeof(char *));
	if (!nargv)
		return -ENOMEM;
	int k = 0;
	nargv[k++] = interp;
	if (arg)
		nargv[k++] = arg;
	nargv[k++] = (char *)path;
	for (int i = 1; i < argc; i++)
		nargv[k++] = argv[i];
	nargv[k] = NULL;

	struct image im;
	long r = image_load(interp, &im);
	if (r == 0) {
		vfork_hold(nargv);
		image_hold(&im);
		r = spawn_loaded(interp, im.p, im.len, nargv, envp, opts, false);
		image_free(&im);
		vfork_unhold(nargv);
	}
	free(nargv);
	return r;
}

/*
 * The dynamic linker a program names (PT_INTERP), into buf; 0 if none
 * (a static program, which the kernel loads itself).
 */
static int elf_interp(const void *image, size_t len, char *buf, size_t size)
{
	Elf64_Ehdr eh;
	if (len < sizeof(eh) || memcmp(image, ELFMAG, SELFMAG) != 0)
		return 0;
	memcpy(&eh, image, sizeof(eh));
	if (eh.e_phentsize != sizeof(Elf64_Phdr) || eh.e_phoff > len ||
	    eh.e_phnum > (len - eh.e_phoff) / sizeof(Elf64_Phdr))
		return 0;
	for (int i = 0; i < eh.e_phnum; i++) {
		Elf64_Phdr ph;
		memcpy(&ph, (const char *)image + eh.e_phoff + i * sizeof(ph), sizeof(ph));
		if (ph.p_type != PT_INTERP)
			continue;
		if (ph.p_offset > len || ph.p_filesz > len - ph.p_offset ||
		    ph.p_filesz < 2 || ph.p_filesz > size)
			return -ENOEXEC;
		memcpy(buf, (const char *)image + ph.p_offset, ph.p_filesz);
		if (buf[ph.p_filesz - 1] != '\0')
			return -ENOEXEC;
		return 1;
	}
	return 0;
}

/*
 * A dynamically linked program: its dynamic linker (libc.so) runs as a
 * command, "interp --argv0 argv0 path args...", which opens the program
 * at path and starts it with argv as it was (lib/libc/ldso/dlstart.c).
 * The dynamic linker may name none itself.  The process is named for
 * the program, not the linker (ps, pgrep).
 */
static int spawn_dynamic(const char *interp, const char *path, char *const argv[],
			 char *const envp[], const struct spawn_opts *opts)
{
	int argc = 0;
	while (argv[argc])
		argc++;
	char **nargv = malloc((argc + 5) * sizeof(char *));
	if (!nargv)
		return -ENOMEM;
	int k = 0;
	nargv[k++] = (char *)interp;
	nargv[k++] = "--argv0";
	nargv[k++] = argc ? argv[0] : (char *)path;
	nargv[k++] = (char *)path;
	for (int i = 1; i < argc; i++)
		nargv[k++] = argv[i];
	nargv[k] = NULL;

	struct image im;
	long r = image_load(interp, &im);
	if (r == 0) {
		vfork_hold(nargv);
		image_hold(&im);
		/* (No room for its name: elf_interp says it has one all the same.) */
		r = elf_interp(im.p, im.len, NULL, 0) ? -ELIBBAD
			: spawn_named(proc_name(argc ? argv[0] : path, argv), im.p, im.len,
				      nargv, envp, opts);
		image_free(&im);
		vfork_unhold(nargv);
	} else if (r == -ENOENT) {
		r = -ELIBACC;           /* (the program is there; its linker is not) */
	}
	free(nargv);
	return r;
}

/* A program read from path: a script, a dynamically linked program, or a static one. */
static int spawn_loaded(const char *path, const void *image, size_t len, char *const argv[],
			char *const envp[], const struct spawn_opts *opts, bool script)
{
	char interp[PATH_MAX];
	int r;

	if (len >= 2 && memcmp(image, "#!", 2) == 0)
		return script ? spawn_script(path, image, len, argv, envp, opts) : -ENOEXEC;
	if ((r = elf_interp(image, len, interp, sizeof(interp))) > 0)
		return spawn_dynamic(interp, path, argv, envp, opts);
	return r ? r : spawn_image(image, len, argv, envp, opts);
}

int spawnve(const char *path, char *const argv[], char *const envp[],
	    const struct spawn_opts *opts)
{
	struct image im;
	long r = lx_faccessat(AT_FDCWD, path, X_OK, 0);
	if (r == 0)
		r = image_load(path, &im);
	if (r < 0)
		return r;
	image_hold(&im);
	r = spawn_loaded(path, im.p, im.len, argv, envp, opts, true);
	image_free(&im);
	return r;
}

int spawnv(const char *path, char *const argv[], const struct spawn_opts *opts)
{
	return spawnve(path, argv, NULL, opts);
}

/* Each directory of $PATH in turn, until one has 'file'. */
static int spawn_search(const char *file, char *const argv[], char *const envp[],
			const struct spawn_opts *opts)
{
	if (strchr(file, '/'))
		return spawnve(file, argv, envp, opts);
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
			r = spawnve(buf, argv, envp, opts);
			if (r != -ENOENT && r != -ENOTDIR)
				return r;
		}
		path += n;
		if (*path == ':')
			path++;
	}
	return r;
}

int spawnvp(const char *file, char *const argv[], const struct spawn_opts *opts)
{
	return spawn_search(file, argv, NULL, opts);
}

int proc_fd(int proc)
{
	return fd_install(of_new(OF_PROC, proc, O_RDONLY), 0, true);
}

int proc_wait(int proc)
{
	long r;
	while ((r = sys_wait(proc, 0)) == -EINTR)
		;                       /* a signal came: keep waiting */
	sys_handle_close(proc);
	return r;
}

int handle_open(int handle, int flags)
{
	return __seterr(fd_install(of_new(OF_FILE, handle, flags), 0, false));
}

/* (The handle stays the descriptor's: good until it is closed.) */
int fd_handle(int fd)
{
	struct ofile *of = fd_get(fd);
	int h = of && (of->type == OF_FILE || of->type == OF_MEMOBJ) && of->handle ? of->handle
										  : -EBADF;
	if (of)
		of_put(of);
	return h;
}

/* ------------------------------------------------------- posix_spawn */

#include "process/fdop.h"         /* (musl's file actions) */
#undef malloc
#undef calloc
#undef realloc
#undef free

/* path, from the directory dir (absolute), made absolute and canonical. */
static long path_from(const char *dir, const char *path, char *out)
{
	char tmp[PATH_MAX];
	size_t n = strlen(dir);

	if (path[0] == '/')
		return abspath(AT_FDCWD, path, out);
	if (n + 1 + strlen(path) >= sizeof(tmp))
		return -ENAMETOOLONG;
	memcpy(tmp, dir, n);
	tmp[n] = '/';
	strcpy(tmp + n + 1, path);
	return abspath(AT_FDCWD, tmp, out);
}

/* posix_spawn's signals for the child: see below. */
static void spawn_signals(const posix_spawnattr_t *attr, struct spawn_opts *opts)
{
	sigset_t mask;
	if (attr && (attr->__flags & POSIX_SPAWN_SETSIGMASK))
		mask = attr->__mask;
	else
		pthread_sigmask(SIG_BLOCK, NULL, &mask);
	for (int sig = 1; sig <= 64 && sig < _NSIG; sig++) {
		struct sigaction sa;
		uint64_t bit = 1ull << (sig - 1);
		if (sigismember(&mask, sig) == 1)
			opts->sigmask |= bit;
		if (attr && (attr->__flags & POSIX_SPAWN_SETSIGDEF) && sigismember(&attr->__def, sig) == 1)
			continue;
		if (sigaction(sig, NULL, &sa) == 0 && sa.sa_handler == SIG_IGN)
			opts->sigign |= bit;
	}
}

/*
 * execve: the kernel's exec (SPAWN_EXEC), the program in our place,
 * given what exec passes on: the descriptors not close-on-exec, the
 * directory, the signals ignored and blocked.  Only failing returns.
 */
long lx_execve(const char *path, char *const argv[], char *const envp[])
{
	struct spawn_opts opts = { .flags = SPAWN_EXEC };
	spawn_signals(NULL, &opts);
	return spawnve(path, argv, envp, &opts);
}

/*
 * posix_spawn: the file actions are done on a copy of our descriptor
 * table, which becomes the child's, less the descriptors then marked
 * close-on-exec; those it opens are opened here.
 * Of the attributes, the process group and the signals are kept: the
 * child ignores what we ignore, less POSIX_SPAWN_SETSIGDEF's, and blocks
 * what we block, or POSIX_SPAWN_SETSIGMASK's (exec's rules).
 */
int __inix_posix_spawn(pid_t *res, const char *path, const posix_spawn_file_actions_t *fa,
		       const posix_spawnattr_t *attr, char *const argv[], char *const envp[],
		       bool search)
{
	static struct ofile *slots[FD_MAX];     /* the child's table (one posix_spawn at a time) */
	static bool cloexec[FD_MAX];
	static volatile int lock[1];
	struct spawn_fd pass[SPAWN_MAX_HANDLES];
	char cwd[PATH_MAX];
	int npass = 0, pid = 0;
	long r = 0;

	LOCK(lock);
	strcpy(cwd, __cwd);
	for (int fd = 0; fd < FD_MAX; fd++) {
		slots[fd] = fd_get(fd);
		cloexec[fd] = fd_cloexec(fd);
	}
	struct fdop *op = fa ? fa->__actions : NULL;
	while (op && op->next)
		op = op->next;
	for (; op && r == 0; op = op->prev) {
		if (op->fd < 0 || op->fd >= FD_MAX) {
			r = -EBADF;
			break;
		}
		struct ofile **s = &slots[op->fd];
		switch (op->cmd) {
		case FDOP_CLOSE:
			of_put(*s);
			*s = NULL;
			break;
		case FDOP_DUP2:
			if (op->srcfd < 0 || op->srcfd >= FD_MAX || !slots[op->srcfd]) {
				r = -EBADF;
				break;
			}
			if (op->srcfd != op->fd) {
				a_inc(&slots[op->srcfd]->refs);
				of_put(*s);
				*s = slots[op->srcfd];
			}
			cloexec[op->fd] = false;        /* (even when it is srcfd) */
			break;
		case FDOP_OPEN: {
			char abs[PATH_MAX];
			if ((r = path_from(cwd, op->path, abs)) < 0)
				break;
			long fd = lx_open(abs, op->oflag | O_CLOEXEC, op->mode);
			if (fd < 0) {
				r = fd;
				break;
			}
			of_put(*s);
			*s = fd_get(fd);
			cloexec[op->fd] = op->oflag & O_CLOEXEC;
			lx_close(fd);
			break;
		}
		case FDOP_CHDIR:
		case FDOP_FCHDIR: {
			char abs[PATH_MAX];
			struct stat st;
			if (op->cmd == FDOP_FCHDIR) {
				if (!*s || !(*s)->path) {
					r = *s ? -ENOTDIR : -EBADF;
					break;
				}
				strcpy(abs, (*s)->path);
			} else if ((r = path_from(cwd, op->path, abs)) < 0) {
				break;
			}
			if ((r = lx_stat(abs, &st)) == 0 && !S_ISDIR(st.st_mode))
				r = -ENOTDIR;
			if (r == 0)
				strcpy(cwd, abs);
			break;
		}
		}
	}
	for (int fd = 0; fd < FD_MAX; fd++) {
		struct ofile *of = cloexec[fd] ? NULL : slots[fd];
		if (r == 0 && of && passed(of)) {
			if (npass == SPAWN_MAX_HANDLES - 2)
				r = -EMFILE;
			else
				pass[npass++] = describe(fd, of);
		}
	}
	if (r == 0) {
		struct spawn_opts opts = { .pid = &pid, .cwd = cwd, .fds = pass, .nfds = npass };
		if (attr && (attr->__flags & POSIX_SPAWN_SETPGROUP)) {
			opts.flags |= SPAWN_SETPGID;
			opts.pgid = attr->__pgrp;
		}
		spawn_signals(attr, &opts);
		r = search ? spawn_search(path, argv, envp, &opts) : spawnve(path, argv, envp, &opts);
	}
	/* (The files are not needed any more once the child has its handles.) */
	for (int fd = 0; fd < FD_MAX; fd++)
		of_put(slots[fd]);
	UNLOCK(lock);
	if (r < 0)
		return -r;
	child_add(pid, r);
	if (res)
		*res = pid;
	return 0;
}
