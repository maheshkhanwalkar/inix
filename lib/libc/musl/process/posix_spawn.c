/*
 * posix_spawn: Inix spawns a process from an executable file, and has
 * no fork and exec to build it from (see lib/libc/syscall/spawn.c).
 */
#include <spawn.h>
#include <stdbool.h>

int __inix_posix_spawn(pid_t *res, const char *path, const posix_spawn_file_actions_t *fa,
		       const posix_spawnattr_t *attr, char *const argv[], char *const envp[],
		       bool search);

int posix_spawn(pid_t *restrict res, const char *restrict path,
		const posix_spawn_file_actions_t *fa, const posix_spawnattr_t *restrict attr,
		char *const argv[restrict], char *const envp[restrict])
{
	return __inix_posix_spawn(res, path, fa, attr, argv, envp, false);
}
