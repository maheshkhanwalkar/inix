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
 *   ahci      SATA disks, registered in the name service as blk/...
 *   authd     checks passwords (for login, su and passwd)
 *   /etc/rc   a shell script for the rest (mounting disks, ...)
 *
 * and then keeps login running on the console.  Servers come from the
 * initrd directly, since there is no file system before vfs and tarfs.
 * Everything starts as root.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/thread.h>
#include "init.h"

#define BOOT_STACK_SIZE (64 * 1024)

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

static const struct spawn_opts driver = {
	.flags = SPAWN_DRIVER, .priority = SPAWN_PRIO_DRIVER,
};
static const struct spawn_opts server = { .priority = SPAWN_PRIO_SERVER };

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
	int console, vfs, root, disks;

	/* The console first, so everything after can be seen. */
	if (start("sbin/console", (char *[]){ "console", NULL }, &driver, &console) >= 0) {
		ns_add("console", 7, console);
		use_console(console);
		start("sbin/ps2kbd", (char *[]){ "ps2kbd", NULL },
		      &(struct spawn_opts){ .handles = &console, .nhandles = 1,
					    .flags = SPAWN_DRIVER, .priority = SPAWN_PRIO_DRIVER },
		      NULL);
	}

	if (start("sbin/vfs", (char *[]){ "vfs", NULL }, &server, &vfs) >= 0) {
		if (start("sbin/tarfs", (char *[]){ "tarfs", NULL }, &driver, &root) >= 0)
			mount_root(vfs, root);
		ns_add("vfs", 3, vfs);
	}

	int pipes;
	if (start("sbin/pipe", (char *[]){ "pipe", NULL }, &server, &pipes) >= 0)
		ns_add("pipe", 4, pipes);

	/* Disk drivers register their disks; they announce once that is done. */
	if (start("sbin/ahci", (char *[]){ "ahci", NULL }, &driver, &disks) >= 0)
		sys_handle_close(disks);

	int auth;
	if (start("sbin/authd", (char *[]){ "authd", NULL }, &server, &auth) >= 0)
		ns_add("auth", 4, auth);

	size_t len;
	if (initrd_find("etc/rc", &len)) {
		int rc = start("bin/sh", (char *[]){ "sh", "/etc/rc", NULL }, NULL, NULL);
		if (rc >= 0)
			proc_wait(rc);
	}

	/* Keep login on the console (it runs the user's shell). */
	for (;;) {
		int login = start("bin/login", (char *[]){ "login", NULL }, NULL, NULL);
		if (login < 0) {
			sys_sleep(5000000000ull);
			continue;
		}
		proc_wait(login);
	}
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
