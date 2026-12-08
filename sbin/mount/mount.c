/*
 * mount: attach a file system to the name space.
 *
 *   mount                               list what is mounted
 *   mount [-r] -t type device dir       mount 'device' (a block device
 *                                       such as blk/sd0p1) at 'dir'
 *   mount -b olddir dir                 show directory 'olddir' at 'dir'
 *                                       too (a bind mount)
 *
 * The file system server is /sbin/<type> (msdosfs, ext2fs); it runs
 * until the file system is unmounted.
 */
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <inix/server.h>
#include <inix/sys.h>

static int list(void)
{
	char path[PATH_MAX], what[128];
	for (int i = 0; getmount(i, path, sizeof(path), what, sizeof(what)) == 0; i++)
		printf("%-20s %s\n", path, what);
	return 0;
}

static int usage(void)
{
	fprintf(stderr, "usage: mount [-r] -t type device dir\n"
			"       mount -b olddir dir\n");
	return 2;
}

int main(int argc, char **argv)
{
	const char *type = NULL;
	bool readonly = false;
	int i = 1;

	if (argc == 1)
		return list();
	if (strcmp(argv[1], "-b") == 0) {
		if (argc != 4)
			return usage();
		if (mount_bind(argv[3], argv[2]) < 0) {
			fprintf(stderr, "mount: %s: %s\n", argv[3], strerror(errno));
			return 1;
		}
		return 0;
	}
	for (; i < argc && argv[i][0] == '-'; i++) {
		if (strcmp(argv[i], "-r") == 0)
			readonly = true;
		else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc)
			type = argv[++i];
		else
			return usage();
	}
	if (!type || argc - i != 2 || strchr(type, '/'))
		return usage();
	const char *device = argv[i], *dir = argv[i + 1];

	struct stat st;
	if (stat(dir, &st) < 0 || !S_ISDIR(st.st_mode)) {
		fprintf(stderr, "mount: %s: not a directory\n", dir);
		return 1;
	}
	char server[64], what[128];
	snprintf(server, sizeof(server), "/sbin/%s", type);
	snprintf(what, sizeof(what), "%s %s%s", type, device, readonly ? " (read-only)" : "");

	char *args[] = { (char *)type, readonly ? "-r" : (char *)device,
			 readonly ? (char *)device : NULL, NULL };
	int fs;
	int proc = spawnv_server(server, args, NULL, &fs);
	if (proc < 0) {
		fprintf(stderr, "mount: cannot start %s: %s\n", server,
			proc == -ECHILD ? "it exited" : strerror(-proc));
		return 1;
	}
	sys_handle_close(proc);         /* it runs on its own */
	int r = mount(dir, fs, what);
	sys_handle_close(fs);
	if (r < 0) {
		fprintf(stderr, "mount: %s: %s\n", dir, strerror(errno));
		return 1;
	}
	return 0;
}
