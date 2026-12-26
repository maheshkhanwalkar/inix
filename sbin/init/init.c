/*
 * init: the first process.
 *
 * The kernel starts it from the initrd with device privileges.  Its main
 * thread is the name service, the files of /srv; a second thread brings
 * up the system:
 *
 *   console   the text console (and serial line), our standard I/O
 *   seat      the input devices, and which session (the console) has them
 *   i8042     the keyboard and mouse
 *   vfs       the file name space: from here on, what each process is
 *             given as its namespace (share/doc/namespaces.md), and how
 *             it reaches the name service, mounted at /srv
 *   tarfs     the initrd as the root file system
 *   devfs     /dev: null, zero, random, ...
 *   procfs    /proc: the processes, as files
 *   pipe      pipes
 *   local     local sockets (AF_UNIX)
 *   pty       pseudo-terminals
 *   pci       the PCI configuration space, for the drivers below
 *   ahci      SATA disks, registered in the name service as blk/...
 *   nvme      NVMe disks, likewise
 *   usb       USB: disks, likewise, and keyboards and mice, for the seat
 *   e1000     Ethernet controllers, registered as nic/...
 *   switch    a virtual switch on each, its port for us registered as
 *             net/... (others are jails', jail(8))
 *   inet      the Internet server (TCP/IP over those), registered as inet
 *   authd     checks passwords (for login, su and passwd)
 *   timed     the time server: the one that may set the clock
 *   /etc/rc   a shell script for the rest (mounting disks, ...)
 *
 * and then keeps login running on each of the console's terminals.  On
 * INIT_REBOOT (from shutdown, reboot or poweroff) it unmounts every file
 * system and then restarts or stops the machine.  Servers come from the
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

#define nitems(a) (sizeof(a) / sizeof((a)[0]))

#define BOOT_STACK_SIZE (64 * 1024)
#define MAX_MOUNTS      32
#define MAX_TERMS       63      /* keep_logins' bits: one for each terminal */

static int vfs = -1;                    /* the system's namespace */
static int names;                       /* the name service's endpoint (ours) */
static int seat = -1;                   /* the seat's service handle */
static int logins = -1;                 /* keep_logins' endpoint */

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
	/* (A driver that ends before announcing found nothing to drive.) */
	bool nothing = r == -ECHILD && opts && (opts->flags & SPAWN_DRIVER);
	if (r < 0 && !nothing)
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
 * Start a driver (with SPAWN_* flags) that gets the named handles
 * h[0..n), which are ours to close; a negative one means it could not
 * be made.
 */
static int start_driver(const char *path, unsigned flags, const struct spawn_handle *h,
			int n, int *ep)
{
	char *argv[] = { strrchr(path, '/') + 1, NULL };
	struct spawn_opts o = { .handles = h, .nhandles = n, .flags = flags,
				.priority = SPAWN_PRIO_DRIVER };
	int r = 0;

	for (int i = 0; i < n; i++)
		if (h[i].handle < 0)
			r = h[i].handle;
	if (r < 0)
		printf("init: cannot start %s: %s\n", path, strerror(-r));
	else
		r = start(path, argv, &o, ep);
	for (int i = 0; i < n; i++)
		if (h[i].handle >= 0)
			sys_handle_close(h[i].handle);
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

/* Mount file system fs ("path\0description", len bytes) in the system's namespace. */
static void mount_fs(const char *what, size_t len, int fs)
{
	struct ipc_msg m = { .tag = VFS_MOUNT | IPC_TAG_HANDLE, .w = { 0, 0, 0, fs },
			     .sbuf = what, .slen = len };
	long r = fs < 0 ? fs : ipc_rpc(vfs, &m);
	if (r < 0)
		printf("init: cannot mount %s: %s\n", what, strerror(-r));
	if (fs >= 0)
		sys_handle_close(fs);
}

/* Start login on terminal t + 1; returns its process handle. */
static int start_login(int t)
{
	char num[4];
	snprintf(num, sizeof(num), "%d", t + 1);
	return start("bin/login", (char *[]){ "login", "-t", num, NULL },
		     &(struct spawn_opts){ .flags = SPAWN_SETPGID }, NULL);
}

/*
 * Keep login (which runs the user's shell) on each of the console's
 * terminals.  The kernel tells our endpoint when one exits, with its
 * bit, and another is started; one that failed to start is tried again
 * after five seconds.
 */
static void keep_logins(int console)
{
	struct ipc_msg m = { .tag = CON_TERMS };
	long n = console >= 0 ? ipc_rpc(console, &m) : 1;
	n = n < 1 ? 1 : n > MAX_TERMS ? MAX_TERMS : n;
	uint64_t start_now = (1ull << n) - 1, failed = 0;

	for (;;) {
		for (uint64_t b = start_now; b; b &= b - 1) {
			int t = __builtin_ctzll(b);
			int login = start_login(t);
			if (login < 0 || logins < 0 || sys_proc_watch(login, logins, 1ull << t) < 0)
				failed |= 1ull << t;
			if (login >= 0)
				sys_handle_close(login);
		}
		start_now = 0;
		long r = logins < 0 ? -ETIMEDOUT
		     : failed ? ipc_recv_until(logins, sys_clock() + 5000000000ull, &m)
			      : ipc_recv(logins, &m);
		if (r == 0 && IPC_LABEL(m.tag) == IPC_LABEL_NOTIFY) {
			start_now = m.w[0];
		} else if (r == -ETIMEDOUT) {
			if (logins < 0)
				sys_sleep(5000000000ull);
			start_now = failed;
			failed = 0;
		}
	}
}

/* A handle the server ep gives for request m (with w0, w1), or -errno. */
static int get_handle(int ep, uint64_t label, uint64_t w0, uint64_t w1)
{
	struct ipc_msg m = { .tag = label, .w = { w0, w1 } };
	long r = ipc_rpc(ep, &m);
	return r < 0 ? (int)r : !(m.tag & IPC_TAG_HANDLE) ? -EPROTO : (int)m.w[3];
}

/*
 * The seat, the console's session of it (its terminals 1 to n), and the
 * keyboard and mouse driver.
 */
static void start_input(int console)
{
	int r;
	if (start("sbin/seat", (char *[]){ "seat", NULL }, &server, &seat) < 0)
		return;
	ns_add("seat", 4, seat);
	if (console >= 0) {
		struct ipc_msg m = { .tag = CON_TERMS };
		long n = ipc_rpc(console, &m);
		int session = n > 0 ? get_handle(seat, SEAT_SESSION, 1, n) : (int)n;
		m = (struct ipc_msg){ .tag = CON_SEAT | IPC_TAG_HANDLE, .w = { 0, 0, 0, session } };
		if (session < 0 || (r = ipc_rpc(console, &m)) < 0)
			printf("init: the console has no keyboard: %s\n",
			       strerror(session < 0 ? -session : -r));
		if (session >= 0)
			sys_handle_close(session);
	}
	size_t len;
	if (!initrd_find("sbin/i8042", &len))
		return;
	struct spawn_handle dev[] = {
		{ "seat", get_handle(seat, SEAT_DRIVER, 0, 0) },
		{ "irq", devres(DEVRES_ROOT_IRQ, 1, 1) },
		{ "irq12", devres(DEVRES_ROOT_IRQ, 12, 1) },
		{ "data", devres(DEVRES_ROOT_PORT, 0x60, 1) },
		{ "command", devres(DEVRES_ROOT_PORT, 0x64, 1) },
	};
	start_driver("sbin/i8042", 0, dev, nitems(dev), NULL);
}

static void boot(void *arg)
{
	int console = -1, root, disks;

	/* The console first, so everything after can be seen. */
	struct sys_bootinfo bi = { 0 };
	sys_bootinfo(&bi);
	/* (Its serial port and the framebuffer, of those the machine has.) */
	struct spawn_handle con[3];
	int ncon = 0;
	if (bi.serial_type != SERIAL_NONE) {
		con[ncon++] = (struct spawn_handle){ "irq", devres(DEVRES_ROOT_IRQ,
								  bi.serial_irq, 1) };
		con[ncon++] = (struct spawn_handle){ "serial", bi.serial_type == SERIAL_PL011 ?
			devres(DEVRES_ROOT_MEM, bi.serial_base, 4096) :
			devres(DEVRES_ROOT_PORT, bi.serial_base, 8) };
	}
	if (bi.fb_phys)
		con[ncon++] = (struct spawn_handle){ "framebuffer",
			devres(DEVRES_ROOT_MEM, bi.fb_phys, bi.fb_size) };
	if (start_driver("sbin/console", SPAWN_DRIVER, con, ncon, &console) >= 0) {
		ns_add("console", 7, console);
		use_console(console);
	}
	start_input(console);

	if (start("sbin/vfs", (char *[]){ "vfs", NULL }, &server, &vfs) >= 0) {
		struct spawn_handle initrd = {
			"initrd", devres(DEVRES_ROOT_MEM, bi.initrd_phys, bi.initrd_size)
		};
		if (start_driver("sbin/tarfs", 0, &initrd, 1, &root) >= 0)
			mount_fs("/\0tarfs initrd", 15, root);
		mount_fs("/srv\0init names", 15, sys_handle_dup(names, BADGE_MOUNT));
		ns_add("init", 4, sys_handle_dup(names, BADGE_CONTROL));
		/* Everything from now on is in the system's namespace, names too. */
		ns_set(sys_handle_dup(vfs, 0));
		int dev, proc;
		if (start("sbin/devfs", (char *[]){ "devfs", NULL }, &server, &dev) >= 0)
			mount_fs("/dev\0devfs", 10, dev);
		if (start("sbin/procfs", (char *[]){ "procfs", NULL }, &server, &proc) >= 0)
			mount_fs("/proc\0procfs", 12, proc);
	}

	size_t len;
	int pipes;
	if (start("sbin/pipe", (char *[]){ "pipe", NULL }, &server, &pipes) >= 0)
		ns_add("pipe", 4, pipes);
	int locals;
	if (initrd_find("sbin/local", &len) &&
	    start("sbin/local", (char *[]){ "local", NULL }, &server, &locals) >= 0)
		ns_add("local", 5, locals);
	int ptys;
	if (initrd_find("sbin/pty", &len) &&
	    start("sbin/pty", (char *[]){ "pty", NULL }, &server, &ptys) >= 0)
		ns_add("pty", 3, ptys);

	/*
	 * The pci server needs no device privileges, only its resources:
	 * configuration space (memory mapped, or the ports), memory and I/O
	 * space for the drivers' registers, MSI, and the PCI functions, for
	 * drivers' DMA memory.
	 */
	int pci = -1;
	struct spawn_handle pci_res[] = {
		{ "config", bi.pci_ecam ? devres(DEVRES_ROOT_MEM, bi.pci_ecam,
						 (uint64_t)bi.pci_buses << 20) :
					  devres(DEVRES_ROOT_PORT, 0xcf8, 8) },
		{ "memory", sys_handle_dup(DEVRES_ROOT_MEM, 0) },
		{ "io", devres(DEVRES_ROOT_PORT, 0x1000, 0xf000) },
		{ "msi", devres(DEVRES_ROOT_IRQ, DEVRES_IRQ_MSI, 1) },
		{ "devices", devres(DEVRES_ROOT_PCI, 0, 0x10000) },
	};
	start_driver("sbin/pci", 0, pci_res, nitems(pci_res), &pci);

	/* Disk drivers register their disks; they announce once that is done. */
	struct spawn_handle to_pci = { "pci", -1 };
	static const char *const disk_drivers[] = { "sbin/ahci", "sbin/nvme" };
	for (size_t i = 0; i < nitems(disk_drivers); i++) {
		if (!initrd_find(disk_drivers[i], &len))
			continue;
		to_pci.handle = sys_handle_dup(pci, 0);
		if (start_driver(disk_drivers[i], SPAWN_DRIVER, &to_pci, 1, &disks) >= 0)
			sys_handle_close(disks);
	}
	if (initrd_find("sbin/usb", &len)) {
		struct spawn_handle usb[] = {
			{ "pci", sys_handle_dup(pci, 0) },
			{ "seat", seat >= 0 ? get_handle(seat, SEAT_DRIVER, 0, 0) : -EBADF },
		};
		if (start_driver("sbin/usb", SPAWN_DRIVER, usb, nitems(usb), &disks) >= 0)
			sys_handle_close(disks);
	}
	int nics;
	if (initrd_find("sbin/e1000", &len)) {
		to_pci.handle = sys_handle_dup(pci, 0);
		if (start_driver("sbin/e1000", SPAWN_DRIVER, &to_pci, 1, &nics) >= 0)
			sys_handle_close(nics);
	}
	if (initrd_find("sbin/iwm", &len)) {
		to_pci.handle = sys_handle_dup(pci, 0);
		if (start_driver("sbin/iwm", SPAWN_DRIVER, &to_pci, 1, &nics) >= 0)
			sys_handle_close(nics);
	}
	int sw;
	if (initrd_find("sbin/switch", &len) &&
	    start("sbin/switch", (char *[]){ "switch", NULL }, &server, &sw) >= 0)
		ns_add("switch", 6, sw);
	int inet;
	if (initrd_find("sbin/inet", &len) &&
	    start("sbin/inet", (char *[]){ "inet", NULL }, &server, &inet) >= 0)
		ns_add("inet", 4, inet);

	int auth;
	if (start("sbin/authd", (char *[]){ "authd", NULL }, &server, &auth) >= 0)
		ns_add("auth", 4, auth);
	int timed;
	static const struct spawn_opts clock = { .priority = SPAWN_PRIO_SERVER,
						 .flags = SPAWN_CLOCK };
	if (start("sbin/timed", (char *[]){ "timed", NULL }, &clock, &timed) >= 0)
		ns_add("time", 4, timed);

	logins = sys_endpoint_create();
	if (initrd_find("etc/rc", &len)) {
		int rc = start("bin/sh", (char *[]){ "sh", "/etc/rc", NULL }, NULL, NULL);
		if (rc >= 0)
			proc_wait(rc);
	}

	keep_logins(console);
}

/* The mount points, in mount table order, into paths; returns how many. */
static int list_mounts(char paths[][PATH_MAX])
{
	int n = 0;
	for (; n < MAX_MOUNTS; n++) {
		struct ipc_msg m = { .tag = VFS_MOUNTS, .w = { n } };
		if (ipc_rpc_str(vfs, &m, paths[n], PATH_MAX) < 0)
			break;                  /* (the path ends at its own '\0') */
	}
	return n;
}

static long force_unmount(const char *path)
{
	struct ipc_msg m = { .tag = VFS_UNMOUNT, .w = { 1 }, .sbuf = path, .slen = strlen(path) };
	return ipc_rpc(vfs, &m);
}

/*
 * Unmount everything but the root, so that each file system writes its
 * data back and is left clean, then restart or stop.  Binds come after
 * what they show in the mount table, so going backwards takes them
 * first; passes go on while they free something.  The unmounts are
 * forced: files still open do not stop them.  /srv is ours, and we are
 * busy here: it stays, with nothing to write back.  The root stays too,
 * but writes everything back (fsync of it: not VFS_SYNC, which would ask
 * /srv too, which we, here, cannot answer).
 */
long shutdown_system(unsigned how)
{
	static char paths[MAX_MOUNTS][PATH_MAX];
	bool progress = true;
	int n;

	if (how != RB_AUTOBOOT && how != RB_HALT_SYSTEM && how != RB_POWER_OFF)
		return -EINVAL;
	printf("\ninit: %s; unmounting file systems\n", how == RB_AUTOBOOT ? "restarting" :
	       how == RB_HALT_SYSTEM ? "halting" : "powering off");
	while (vfs >= 0 && progress) {
		progress = false;
		n = list_mounts(paths);
		for (int i = n - 1; i >= 0; i--)
			if (strcmp(paths[i], "/") != 0 && strcmp(paths[i], "/srv") != 0 &&
			    force_unmount(paths[i]) == 0)
				progress = true;
	}
	int fd = open("/", O_RDONLY);
	if (fd >= 0) {
		fsync(fd);
		close(fd);
	}
	n = vfs >= 0 ? list_mounts(paths) : 0;
	for (int i = 0; i < n; i++)
		if (strcmp(paths[i], "/") != 0 && strcmp(paths[i], "/srv") != 0)
			printf("init: %s is still mounted\n", paths[i]);
	return sys_reboot(how);
}

int main(int argc, char **argv)
{
	initrd_init();

	names = sys_endpoint_create();
	if (names < 0) {
		printf("init: cannot create the name service endpoint\n");
		return 1;
	}
	/*
	 * Until there is a VFS, children get a badged handle to us (unbadged
	 * ones can mint badges) for their namespace.
	 */
	ns_init(names);
	ns_set(sys_handle_dup(names, BADGE_SERVICE));
	setenv("PATH", "/bin:/sbin", 1);
	setenv("HOME", "/", 1);

	if (thread_create(boot, NULL, BOOT_STACK_SIZE) < 0) {
		printf("init: cannot create the boot thread\n");
		return 1;
	}
	ns_serve();
}
