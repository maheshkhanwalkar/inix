/*
 * Start-up: crt0's _start calls __libc_start with the startup block
 * (startup.h) its parent passed, and main.  The arguments and
 * environment become what a Linux process finds on its stack, the
 * auxiliary vector after them, for musl's __libc_start_main; once musl
 * is ready (TLS, stdio, constructors), the descriptors and working
 * directory are set and main runs.
 *
 * A program that names the dynamic linker (libc.so) is started by it
 * instead (lib/libc/ldso): it takes the startup block the same way
 * (__inix_dl_startup), before it opens the program and its libraries,
 * and starts the program as Linux does.
 */
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <string.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include "fd.h"
#include "lx.h"
#include "startup.h"

static int (*main_fn)(int, char **, char **);
int __libc_start_main(int (*)(int, char **, char **), int, char **,
		      void (*)(void), void (*)(void), void (*)(void));
extern const Elf64_Ehdr __ehdr_start __attribute__((visibility("hidden")));  /* (the linker's) */

int __ns_handle, __boot_handle;
int __log_handle;                       /* to write to the kernel's message buffer; 0: none */

static const struct startup_hdr *block;         /* NULL: none (the first process) */
static const struct startup_handle *named;

int startup_handle(const char *name)
{
	for (uint32_t i = 0; block && i < block->nhandles; i++)
		if (strcmp((const char *)block + named[i].name, name) == 0)
			return named[i].handle;
	return -ENOENT;
}

/* The startup block's handles: our namespace, the boot and log handles. */
static void take_handles(const void *start, size_t len)
{
	const struct startup_hdr *h = start;
	if (len < sizeof(*h) || h->magic != STARTUP_MAGIC) {
		__log_handle = KLOG_HANDLE_INIT;        /* (the first process: the kernel's) */
		return;
	}
	block = h;
	named = (const void *)((const struct startup_fd *)(h + 1) + h->nfds);
	int ns = startup_handle("ns"), boot = startup_handle("boot");
	__ns_handle = ns > 0 ? ns : 0;          /* our namespace (path.c) */
	if (ns > 0)
		sys_proc_setns(ns);             /* (for /proc/N/ns) */
	__boot_handle = boot > 0 ? boot : 0;
	int log = startup_handle("log");
	__log_handle = log > 0 ? log : 0;
}

/* With musl ready: the descriptors we were given, where we are, our signals. */
static void take_rest(void)
{
	if (block) {
		const struct startup_fd *fds = (const void *)(block + 1);
		for (uint32_t i = 0; i < block->nfds; i++) {
			struct ofile *of = fds[i].type == OF_KLOG ?
					   of_new_klog(fds[i].handle, fds[i].fd) :
					   of_new(fds[i].type, fds[i].handle, fds[i].flags);
			if (of) {
				of->offset = fds[i].offset;
				fd_install_at(of, fds[i].fd, false);   /* (a bad one: gone) */
			}
		}
		if (block->cwd && strlen((const char *)block + block->cwd) < PATH_MAX)
			strcpy(__cwd, (const char *)block + block->cwd);
		/* The signals our parent ignores or blocks for us. */
		sigset_t mask;
		sigemptyset(&mask);
		for (int sig = 1; sig <= 64 && sig < _NSIG; sig++) {
			if (block->sigign & (1ull << (sig - 1)))
				signal(sig, SIG_IGN);
			if (block->sigmask & (1ull << (sig - 1)))
				sigaddset(&mask, sig);
		}
		if (block->sigmask)
			sigprocmask(SIG_SETMASK, &mask, NULL);
	} else {
		/* No startup block (the first process): log to the kernel. */
		for (int fd = 0; fd < 3; fd++) {
			int log = sys_handle_dup(KLOG_HANDLE_INIT, 0);
			if (log > 0)
				fd_install_at(of_new_klog(log, fd), fd, false);
		}
	}
}

static int start_main(int argc, char **argv, char **envp)
{
	take_rest();
	return main_fn(argc, argv, envp);
}

/* The dynamic linker's (lib/libc/ldso): all of it at once, musl being ready enough. */
__attribute__((visibility("hidden"))) void __inix_dl_startup(const void *start, size_t len);

void __inix_dl_startup(const void *start, size_t len)
{
	take_handles(start, len);
	take_rest();
}

_Noreturn void __libc_start(void *start, size_t len, int (*main)(int, char **, char **));

void __libc_start(void *start, size_t len, int (*main)(int, char **, char **))
{
	const struct startup_hdr *h = start;
	const uint32_t *offs = NULL;
	char *base = start;
	uint32_t argc = 0, envc = 0;
	struct cred cr;
	uint64_t random[2];

	main_fn = main;
	take_handles(start, len);
	if (block) {
		offs = (const void *)(named + h->nhandles);
		argc = h->argc;
		envc = h->envc;
	}
	sys_getcred(&cr);
	sys_getrandom(random, sizeof(random));

	/* What Linux puts on the stack: argv, envp, auxv, each ending in a 0. */
	size_t aux[][2] = {
		{ AT_PHDR, (size_t)&__ehdr_start + __ehdr_start.e_phoff },
		{ AT_PHENT, __ehdr_start.e_phentsize },
		{ AT_PHNUM, __ehdr_start.e_phnum },
		{ AT_PAGESZ, 4096 },
		{ AT_ENTRY, __ehdr_start.e_entry },
		{ AT_UID, cr.uid }, { AT_EUID, cr.uid },
		{ AT_GID, cr.gid }, { AT_EGID, cr.gid },
		{ AT_SECURE, 0 },
		{ AT_RANDOM, (size_t)random },
		{ AT_NULL, 0 },
	};
	size_t n = (argc ? argc : 1) + 1 + envc + 1 + 2 * (sizeof(aux) / sizeof(aux[0]));
	char *vec[n], **p = vec;

	if (argc)
		for (uint32_t i = 0; i < argc; i++)
			*p++ = base + offs[i];
	else
		*p++ = "init";
	*p++ = NULL;
	for (uint32_t i = 0; i < envc; i++)
		*p++ = base + offs[argc + i];
	*p++ = NULL;
	memcpy(p, aux, sizeof(aux));
	__libc_start_main(start_main, argc ? argc : 1, vec, NULL, NULL, NULL);
	__builtin_trap();
}
