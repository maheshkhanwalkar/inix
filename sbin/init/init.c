/*
 * init: the first process.
 *
 * The kernel starts it from the initrd with device privileges.  Its main
 * thread is the name service; a second thread brings up the system:
 *
 *   console   the text console (and serial line), our standard I/O
 *   ps2kbd    keyboard input for the console
 *   vfs       the file name space
 *   tarfs     the initrd as the root file system
 *   pipe      pipes
 *   pci       the PCI configuration space, for the drivers below
 *   ahci      SATA disks, registered in the name service as blk/...
 *   e1000     Ethernet controllers, registered as net/...
 *   inet      the Internet server (TCP/IP over those), registered as inet
 *   authd     checks passwords (for login, su and passwd)
 *   /etc/rc   a shell script for the rest (mounting disks, ...)
 *
 * and then keeps login running on the console.  On INIT_REBOOT (from
 * shutdown, reboot or poweroff) it unmounts every file system and then
 * restarts or stops the machine.  Servers come from the
 * initrd directly, since there is no file system before vfs and tarfs.
 * Everything starts as root.
 *
 * The kernel gives us every device resource (<sys/devres.h>); each
 * driver gets the part it needs, and the PCI drivers get theirs from the
 * pci server.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <limits.h>
#include <sys/reboot.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/thread.h>
#include "init.h"

#define BOOT_STACK_SIZE (64 * 1024)
#define MAX_MOUNTS      32

static int vfs = -1;

/* Start a program from the initrd; returns its process handle. */
static int start(const char *path, char *const argv[], const struct spawn_opts *opts,
		 int *ep)
{
	size_t len;
	const void *image = initrd_find(path, &len);
	if (!image)
		return -ENOENT;
	int r = ep ? spawn_server(image, len, argv, opts, ep)
		   : spawn_image(image, len, argv, NULL, opts);
	if (r < 0)
		printf("init: cannot start %s: %s\n", path, strerror(-r));
	return r;
}

static const struct spawn_opts server = { .priority = SPAWN_PRIO_SERVER };

/* A device resource for part of one of ours (or -errno). */
static int devres(int root, uint64_t base, uint64_t size)
{
	return sys_devres_create(root, base, size);
}

/*
 * Start a driver (with SPAWN_* flags) that gets the handles h[0..n),
 * which are ours to close; a negative one means it could not be made.
 */
static int start_driver(const char *path, unsigned flags, int *h, int n, int *ep)
{
	char *argv[] = { strrchr(path, '/') + 1, NULL };
	struct spawn_opts o = { .handles = h, .nhandles = n, .flags = flags,
				.priority = SPAWN_PRIO_DRIVER };
	int r = 0;

	for (int i = 0; i < n; i++)
		if (h[i] < 0)
			r = h[i];
	if (r < 0)
		printf("init: cannot start %s: %s\n", path, strerror(-r));
	else
		r = start(path, argv, &o, ep);
	for (int i = 0; i < n; i++)
		if (h[i] >= 0)
			sys_handle_close(h[i]);
	return r;
}

/* Use the console for our own standard input and output. */
static void use_console(int console)
{
	for (int fd = 0; fd < 3; fd++) {
		int h = sys_handle_dup(console, 0);
		int nfd = h < 0 ? -1 : handle_open(h, O_RDWR);
		if (nfd >= 0 && nfd != fd) {
			dup2(nfd, fd);
			close(nfd);
		}
	}
}

/* Mount the initrd file system as the root. */
static void mount_root(int vfs, int root)
{
	static const char what[] = "/\0tarfs initrd";
	struct ipc_msg m = { .tag = VFS_MOUNT | IPC_TAG_HANDLE, .w = { 0, 0, 0, root },
			     .sbuf = what, .slen = sizeof(what) - 1 };
	long r = ipc_call(vfs, &m);
	if (r == 0)
		r = m.w[0];
	if (r < 0)
		printf("init: cannot mount the root file system: %s\n", strerror(-r));
}

static void boot(void *arg)
{
	int console, root, disks;

	/* The console first, so everything after can be seen. */
	struct sys_bootinfo bi = { 0 };
	sys_bootinfo(&bi);
	int con_res[] = {
		devres(DEVRES_ROOT_IRQ, 4, 1), devres(DEVRES_ROOT_PORT, 0x3f8, 8),
		bi.fb_phys ? devres(DEVRES_ROOT_MEM, bi.fb_phys, bi.fb_size) : 0,
	};
	if (start_driver("sbin/console", SPAWN_DRIVER, con_res, bi.fb_phys ? 3 : 2,
			 &console) >= 0) {
		ns_add("console", 7, console);
		use_console(console);
		int h[] = {
			sys_handle_dup(console, 0), devres(DEVRES_ROOT_IRQ, 1, 1),
			devres(DEVRES_ROOT_PORT, 0x60, 1), devres(DEVRES_ROOT_PORT, 0x64, 1),
		};
		start_driver("sbin/ps2kbd", 0, h, 4, NULL);
	}

	if (start("sbin/vfs", (char *[]){ "vfs", NULL }, &server, &vfs) >= 0) {
		int initrd = devres(DEVRES_ROOT_MEM, bi.initrd_phys, bi.initrd_size);
		if (start_driver("sbin/tarfs", 0, &initrd, 1, &root) >= 0)
			mount_root(vfs, root);
		ns_add("vfs", 3, vfs);
	}

	size_t len;
	int pipes;
	if (start("sbin/pipe", (char *[]){ "pipe", NULL }, &server, &pipes) >= 0)
		ns_add("pipe", 4, pipes);

	/*
	 * The pci server needs no device privileges, only its resources:
	 * the configuration ports, memory and I/O space for the drivers'
	 * registers, and MSI.
	 */
	int pci = -1;
	int pci_res[] = {
		devres(DEVRES_ROOT_PORT, 0xcf8, 8), sys_handle_dup(DEVRES_ROOT_MEM, 0),
		devres(DEVRES_ROOT_PORT, 0x1000, 0xf000),
		devres(DEVRES_ROOT_IRQ, DEVRES_IRQ_MSI, 1),
	};
	start_driver("sbin/pci", 0, pci_res, 4, &pci);

	/* Disk drivers register their disks; they announce once that is done. */
	if (start_driver("sbin/ahci", SPAWN_DRIVER, (int[]){ sys_handle_dup(pci, 0) }, 1, &disks) >= 0)
		sys_handle_close(disks);
	int nics;
	if (initrd_find("sbin/e1000", &len) &&
	    start_driver("sbin/e1000", SPAWN_DRIVER, (int[]){ sys_handle_dup(pci, 0) }, 1, &nics) >= 0)
		sys_handle_close(nics);
	int inet;
	if (initrd_find("sbin/inet", &len) &&
	    start("sbin/inet", (char *[]){ "inet", NULL }, &server, &inet) >= 0)
		ns_add("inet", 4, inet);

	int auth;
	if (start("sbin/authd", (char *[]){ "authd", NULL }, &server, &auth) >= 0)
		ns_add("auth", 4, auth);

	if (initrd_find("etc/rc", &len)) {
		int rc = start("bin/sh", (char *[]){ "sh", "/etc/rc", NULL }, NULL, NULL);
		if (rc >= 0)
			proc_wait(rc);
	}

	/* Keep login on the console (it runs the user's shell). */
	for (;;) {
		int login = start("bin/login", (char *[]){ "login", NULL },
				  &(struct spawn_opts){ .flags = SPAWN_SETPGID }, NULL);
		if (login < 0) {
			sys_sleep(5000000000ull);
			continue;
		}
		proc_wait(login);
	}
}

/*
 * The mount points, in mount table order, into paths; returns how many.
 * (init cannot use libc's getmount: that looks the VFS up in the name
 * service, which is us.)
 */
static int list_mounts(char paths[][PATH_MAX])
{
	int n = 0;
	for (; n < MAX_MOUNTS; n++) {
		struct ipc_msg m = { .tag = VFS_MOUNTS, .w = { n }, .rbuf = paths[n],
				     .rmax = PATH_MAX - 1 };
		if (ipc_call(vfs, &m) < 0 || (long)m.w[0] < 0)
			break;
		paths[n][m.rlen] = '\0';      /* (the path ends at its own '\0') */
	}
	return n;
}

static long force_unmount(const char *path)
{
	struct ipc_msg m = { .tag = VFS_UNMOUNT, .w = { 1 }, .sbuf = path, .slen = strlen(path) };
	long r = ipc_call(vfs, &m);
	return r < 0 ? r : (long)m.w[0];
}

/*
 * Unmount everything but the root, so that each file system writes its
 * data back and is left clean, then restart or stop.  Binds come after
 * what they show in the mount table, so going backwards takes them
 * first; passes go on while they free something.  The unmounts are
 * forced: files still open do not stop them.
 */
long shutdown_system(int how)
{
	static char paths[MAX_MOUNTS][PATH_MAX];
	bool progress = true;
	int n;

	if (how != RB_AUTOBOOT && how != RB_HALT && how != RB_POWEROFF)
		return -EINVAL;
	printf("\ninit: %s; unmounting file systems\n",
	       how == RB_AUTOBOOT ? "restarting" : how == RB_HALT ? "halting" : "powering off");
	while (vfs >= 0 && progress) {
		progress = false;
		n = list_mounts(paths);
		for (int i = n - 1; i >= 0; i--)
			if (strcmp(paths[i], "/") != 0 && force_unmount(paths[i]) == 0)
				progress = true;
	}
	n = vfs >= 0 ? list_mounts(paths) : 0;
	for (int i = 0; i < n; i++)
		if (strcmp(paths[i], "/") != 0)
			printf("init: %s is still mounted\n", paths[i]);
	return sys_reboot(how);
}

int main(int argc, char **argv)
{
	initrd_init();

	int ns = sys_endpoint_create();
	if (ns < 0) {
		printf("init: cannot create the name service endpoint\n");
		return 1;
	}
	/* Children get a badged handle to us (unbadged ones can mint badges). */
	ns_set_handle(sys_handle_dup(ns, BADGE_SERVICE));
	setenv("PATH", "/bin:/sbin", 1);
	setenv("HOME", "/", 1);

	if (thread_create(boot, NULL, BOOT_STACK_SIZE) < 0) {
		printf("init: cannot create the boot thread\n");
		return 1;
	}
	ns_serve(ns);
}
