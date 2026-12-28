/*
 * mount: attach a file system to the name space.
 *
 *   mount                               list what is mounted
 *   mount [-r] -t type device dir       mount 'device' (a block device
 *                                       such as blk/sd0p1) at 'dir'
 *   mount -u dir                        make the file system mounted
 *                                       read-only at 'dir' writable
 *   mount -b olddir dir                 show directory 'olddir' at 'dir'
 *                                       too (a bind mount)
 *   mount -a olddir dir                 make 'dir' a union of what it
 *   mount -p olddir dir                 shows and 'olddir', after it
 *                                       (-a) or in front (-p)
 *
 * The file system server is /sbin/<type> (msdosfs, ext2fs); it runs
 * until the file system is unmounted.
 */
#include <err.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>

static int list(void)
{
	char path[PATH_MAX], what[128];
	for (int i = 0; vfs_getmount(i, path, sizeof(path), what, sizeof(what)) == 0; i++)
		printf("%-20s %s\n", path, what);
	return 0;
}

static int usage(void)
{
	fprintf(stderr, "usage: mount [-r] -t type device dir\n"
			"       mount -u dir\n"
			"       mount -b|-a|-p olddir dir\n");
	return 2;
}

int main(int argc, char **argv)
{
	const char *type = NULL;
	bool readonly = false;
	int i = 1;

	if (argc == 1)
		return list();
	if (!strcmp(argv[1], "-u")) {
		if (argc != 3)
			return usage();
		if (vfs_remount(argv[2]) < 0)
			err(1, "%s", argv[2]);
		return 0;
	}
	if (!strcmp(argv[1], "-b") || !strcmp(argv[1], "-a") || !strcmp(argv[1], "-p")) {
		if (argc != 4)
			return usage();
		int r = argv[1][1] == 'b' ? vfs_bind(argv[3], argv[2]) :
			vfs_union(argv[3], argv[2], argv[1][1] == 'a' ? VFS_BIND_AFTER
								  : VFS_BIND_BEFORE);
		if (r < 0)
			err(1, "%s", argv[3]);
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
	if (stat(dir, &st) < 0 || !S_ISDIR(st.st_mode))
		errx(1, "%s: not a directory", dir);
	char server[64], what[128];
	snprintf(server, sizeof(server), "/sbin/%s", type);
	snprintf(what, sizeof(what), "%s %s%s", type, device, readonly ? " (read-only)" : "");

	char *args[] = { (char *)type, readonly ? "-r" : (char *)device,
			 readonly ? (char *)device : NULL, NULL };
	int fs;
	int proc = spawnv_server(server, args, NULL, &fs);
	if (proc < 0) {
		errx(1, "cannot start %s: %s", server,
			proc == -ECHILD ? "it exited" : strerror(-proc));
	}
	sys_handle_close(proc);         /* it runs on its own */
	int r = vfs_mount(dir, fs, what);
	sys_handle_close(fs);
	if (r < 0)
		err(1, "%s", dir);
	return 0;
}
