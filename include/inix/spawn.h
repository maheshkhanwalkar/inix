/* Starting programs (Inix has spawn instead of fork + exec). */
#ifndef _INIX_SPAWN_H_
#define _INIX_SPAWN_H_

#include <stddef.h>

/*
 * Start the ELF executable in image[0..len) as a new process with the
 * given arguments and environment (NULL: ours).  The child inherits our
 * standard descriptors 0-2.  Returns a process handle for sys_wait() and
 * sys_kill(), or a negative errno.
 */
int spawn_image(const void *image, size_t len, char *const argv[],
		char *const envp[], unsigned flags);

#endif
