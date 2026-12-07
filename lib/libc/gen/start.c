/*
 * C runtime startup: unpack the startup block (startup.h), set up the
 * file descriptors, run main() and exit with its result.
 */
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <inix/sys.h>
#include "fd.h"
#include "startup.h"

int main(int argc, char **argv, char **envp);

char **environ;
const char *__progname = "?";
int __ns_handle, __boot_handle;
char __cwd[PATH_MAX] = "/";

#define MAX_ARGS 256

static char *argv_buf[MAX_ARGS + 1];
static char *envp_buf[MAX_ARGS + 1];
static char *empty_env[1];

__attribute__((noreturn)) void __libc_start(void *block, size_t len);

void __libc_start(void *block, size_t len)
{
	char **argv = argv_buf, **envp = empty_env;
	int argc = 0;
	const struct startup_hdr *h = block;

	if (len >= sizeof(*h) && h->magic == STARTUP_MAGIC) {
		const struct startup_fd *fds = (const void *)(h + 1);
		const uint32_t *offs = (const void *)(fds + h->nfds);
		char *base = block;

		for (uint32_t i = 0; i < h->nfds; i++) {
			struct ofile *of = __ofile_new(fds[i].type, fds[i].handle,
						       fds[i].flags | OF_INHERITED);
			if (of) {
				of->offset = fds[i].offset;
				if (__fd_install(of, fds[i].fd) != fds[i].fd)
					free(of);   /* duplicate or out of range */
			}
		}
		argc = h->argc < MAX_ARGS ? h->argc : MAX_ARGS;
		for (int i = 0; i < argc; i++)
			argv[i] = base + offs[i];
		if (h->envc) {
			uint32_t n = h->envc < MAX_ARGS ? h->envc : MAX_ARGS;
			envp = envp_buf;
			for (uint32_t i = 0; i < n; i++)
				envp[i] = base + offs[h->argc + i];
			envp[n] = NULL;
		}
		if (h->cwd)
			strlcpy(__cwd, base + h->cwd, sizeof(__cwd));
		__ns_handle = h->ns;
		__boot_handle = h->boot;
	} else {
		/* No startup block (the first process): log to the kernel. */
		for (int fd = 0; fd < 3; fd++)
			__fd_install(__ofile_new(OF_KLOG, 0, 0), fd);
		argv[argc++] = "init";
	}
	argv[argc] = NULL;
	environ = envp;
	if (argc > 0) {
		const char *slash = strrchr(argv[0], '/');
		__progname = slash ? slash + 1 : argv[0];
	}
	exit(main(argc, argv, envp));
}
