/*
 * mount: attach a file system to the name space.
 *
 *   mount                               list what is mounted
 *   mount -a                            mount what /etc/fstab lists,
 *                                       but what is mounted already
 *                                       and what it says noauto for
 *   mount [-r] [-t type] device dir     mount 'device' (a block device
 *                                       such as blk/sd0p1, LABEL=name
 *                                       or UUID=id) at 'dir'
 *   mount [-r] -t 9p tag dir            mount the host's directory
 *                                       shared with this virtual
 *                                       machine as 'tag' at 'dir'
 *   mount [-r] dir|device               as /etc/fstab says
 *   mount -u dir                        make the file system mounted
 *                                       read-only at 'dir' writable
 *   mount -b olddir dir                 show directory 'olddir' at 'dir'
 *                                       too (a bind mount)
 *   mount -a olddir dir                 make 'dir' a union of what it
 *   mount -p olddir dir                 shows and 'olddir', after it
 *                                       (-a) or in front (-p)
 *
 * The file system server is /sbin/<type> (msdosfs, ext2fs, 9p), the type
 * the superblock says if none is given; it runs until the file system
 * is unmounted.  A file system with errors noted on it (by a check
 * that left some, or by its server) is mounted read-only.
 */
#include <err.h>
#include <errno.h>
#include <fstab.h>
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

/* Is something mounted at dir (a file system, a bind or a union)? */
static bool mounted(const char *dir)
{
	char path[PATH_MAX], what[128];
	for (int i = 0; vfs_getmount(i, path, sizeof(path), what, sizeof(what)) == 0; i++)
		if (strcmp(path, dir) == 0)
			return true;
	return false;
}

/* Is opt among the options (by commas)? */
static bool has_opt(const char *opts, const char *opt)
{
	size_t n = strlen(opt);
	for (const char *p = opts; p; p = strchr(p, ',')) {
		if (*p == ',')
			p++;
		if (strncmp(p, opt, n) == 0 && (p[n] == ',' || p[n] == '\0'))
			return true;
	}
	return false;
}

/* Mount the file system on device spec at dir; 0, or -1 having said why. */
static int mount_device(const char *spec, const char *dir, const char *type, bool readonly)
{
	char dev[64], server[64], what[128];
	struct blk_fs fs;
	struct stat st;
	bool known = false;

	/* A 9P share is named by its tag, which its server finds; the rest are on disks. */
	if (type && strcmp(type, "9p") == 0) {
		snprintf(dev, sizeof(dev), "%s", spec);
	} else if (blk_find(spec, dev, sizeof(dev)) < 0) {
		warnx("%s: no such device", spec);
		return -1;
	} else {
		known = blk_probe(dev, &fs) == 0;
	}
	if (!type || strcmp(type, "auto") == 0) {
		if (!known) {
			warnx("%s: no file system it knows (give its type: -t)", dev);
			return -1;
		}
		type = fs.type;
	}
	if (strchr(type, '/')) {
		warnx("%s: not a file system type", type);
		return -1;
	}
	if (stat(dir, &st) < 0 || !S_ISDIR(st.st_mode)) {
		warnx("%s: not a directory", dir);
		return -1;
	}
	if (known && fs.errors && !readonly && strcmp(fs.type, type) == 0) {
		warnx("%s has errors noted on it: it is mounted read-only; "
		      "to repair it, as root: fsck -y %s", dir, dev);
		readonly = true;
	}
	snprintf(server, sizeof(server), "/sbin/%s", type);
	snprintf(what, sizeof(what), "%s %s%s", type, dev, readonly ? " (read-only)" : "");

	char *args[] = { (char *)type, readonly ? "-r" : dev, readonly ? dev : NULL, NULL };
	int fsh, proc = spawnv_server(server, args, NULL, &fsh);
	if (proc < 0) {
		warnx("cannot start %s: %s", server,
		      proc == -ECHILD ? "it exited" : strerror(-proc));
		return -1;
	}
	sys_handle_close(proc);         /* it runs on its own */
	int r = vfs_mount(dir, fsh, what);
	sys_handle_close(fsh);
	if (r < 0) {
		warn("%s", dir);
		return -1;
	}
	return 0;
}

/* Mount what an /etc/fstab line says; 0, or -1 having said why. */
static int mount_entry(const struct fstab *e, bool readonly)
{
	int r = 0;
	if (strcmp(e->fs_vfstype, "bind") == 0)
		r = vfs_bind(e->fs_file, e->fs_spec);
	else if (strcmp(e->fs_vfstype, "union") == 0)
		r = vfs_union(e->fs_file, e->fs_spec, has_opt(e->fs_mntops, "before") ?
			      VFS_BIND_BEFORE : VFS_BIND_AFTER);
	else
		return mount_device(e->fs_spec, e->fs_file, e->fs_vfstype,
				    readonly || has_opt(e->fs_mntops, "ro"));
	if (r < 0) {
		warn("%s", e->fs_file);
		return -1;
	}
	return 0;
}

/* Is what an entry mounts there (a device, or a directory to show)? */
static bool present(const struct fstab *e)
{
	char dev[64];
	if (strcmp(e->fs_vfstype, "bind") == 0 || strcmp(e->fs_vfstype, "union") == 0)
		return access(e->fs_spec, F_OK) == 0;
	return blk_find(e->fs_spec, dev, sizeof(dev)) == 0;
}

/*
 * mount -a: each line of /etc/fstab in turn, but those that say noauto
 * and those mounted already (the root, at boot).  One that says nofail
 * is skipped if its device or directory is not there, and failing does
 * not fail the whole.
 */
static int mount_all(void)
{
	struct fstab *e;
	int status = 0;

	if (!setfsent())
		err(1, "%s", _PATH_FSTAB);
	while ((e = getfsent())) {
		if (strcmp(e->fs_type, FSTAB_XX) == 0 || mounted(e->fs_file))
			continue;
		bool nofail = has_opt(e->fs_mntops, "nofail");
		if (nofail && !present(e))
			continue;
		if (mount_entry(e, false) < 0 && !nofail)
			status = 1;
	}
	endfsent();
	return status;
}

static int usage(void)
{
	fprintf(stderr, "usage: mount [-a]\n"
			"       mount [-r] [-t type] device dir\n"
			"       mount [-r] dir|device\n"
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
	if (argc == 2 && strcmp(argv[1], "-a") == 0)
		return mount_all();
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
	if (argc - i == 2)
		return mount_device(argv[i], argv[i + 1], type, readonly) < 0;
	if (argc - i != 1 || type)
		return usage();

	/* One argument: its line in /etc/fstab, by mount point or device. */
	struct fstab *e = getfsfile(argv[i]);
	if (!e)
		e = getfsspec(argv[i]);
	if (!e)
		errx(1, "%s: not in %s", argv[i], _PATH_FSTAB);
	int r = mount_entry(e, readonly);
	endfsent();
	return r < 0;
}
