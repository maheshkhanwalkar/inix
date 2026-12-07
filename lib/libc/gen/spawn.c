/* Building the startup block (startup.h) and spawning processes. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include "fd.h"
#include "startup.h"

extern char **environ;

#define NSTDFDS 3

int spawn_image(const void *image, size_t len, char *const argv[],
		char *const envp[], const int *extra, int nextra, unsigned flags)
{
	int argc = 0, envc = 0;
	size_t strsize = 0;

	if (!envp)
		envp = environ;
	while (argv[argc])
		strsize += strlen(argv[argc++]) + 1;
	while (envp && envp[envc])
		strsize += strlen(envp[envc++]) + 1;

	/* Descriptors 0-2 are passed down; IPC ones carry their handles along. */
	struct startup_fd fds[NSTDFDS];
	int handles[SPAWN_MAX_HANDLES];
	int nfds = 0, nhandles = 0;

	if (nextra < 0 || nextra > SPAWN_MAX_HANDLES - NSTDFDS)
		return -EINVAL;
	for (int i = 0; i < nextra; i++)
		handles[nhandles++] = extra[i];
	for (int fd = 0; fd < NSTDFDS; fd++) {
		struct fd *f = __fd_get(fd);
		if (!f)
			continue;
		fds[nfds] = (struct startup_fd){ .fd = fd, .type = f->type, .flags = f->flags };
		if (f->type != FD_KLOG) {
			handles[nhandles++] = f->handle;
			fds[nfds].handle = nhandles;    /* slots start at 1 */
		}
		nfds++;
	}

	size_t offs_at = sizeof(struct startup_hdr) + nfds * sizeof(struct startup_fd);
	size_t str_at = offs_at + (argc + envc) * sizeof(uint32_t);
	size_t total = str_at + strsize;
	char *block = malloc(total);
	if (!block)
		return -ENOMEM;

	struct startup_hdr *h = (struct startup_hdr *)block;
	*h = (struct startup_hdr){ STARTUP_MAGIC, argc, envc, nfds };
	memcpy(h + 1, fds, nfds * sizeof(fds[0]));
	uint32_t *offs = (uint32_t *)(block + offs_at);
	size_t pos = str_at;
	for (int i = 0; i < argc + envc; i++) {
		const char *s = i < argc ? argv[i] : envp[i - argc];
		size_t n = strlen(s) + 1;
		memcpy(block + pos, s, n);
		offs[i] = pos;
		pos += n;
	}

	const char *name = strrchr(argv[0], '/');
	struct spawn_args a = {
		.name = name ? name + 1 : argv[0],
		.startup = block,
		.startup_len = total,
		.handles = handles,
		.nhandles = nhandles,
		.flags = flags,
	};
	long r = sys_spawn(image, len, &a);
	free(block);
	return r;
}
