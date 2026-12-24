/*
 * init: the first process.
 *
 * The kernel starts it from the initrd with device privileges.  Its main
 * thread is the name service; a second thread brings up the system:
 *
 *   console   the text console (and serial line), our standard I/O
 *   seat      the input devices, and which session (the console) has them
 *   display   windows on the screen, the seat's terminal 5
 *   i8042     the keyboard and mouse
 *   vfs       the file name space
 *   tarfs     the initrd as the root file system
 *   pipe      pipes
 *   local     local sockets (AF_UNIX)
 *   pty       pseudo-terminals, for terminals in windows
 *   pci       the PCI configuration space, for the drivers below
 *   ahci      SATA disks, registered in the name service as blk/...
 *   e1000     Ethernet controllers, registered as net/...
 *   inet      the Internet server (TCP/IP over those), registered as inet
 *   authd     checks passwords (for login, su and passwd)
 *   /etc/rc   a shell script for the rest (mounting disks, ...)
 *
 * and then keeps login running on each of the console's terminals, and,
 * if /etc/rc asks (INIT_GUI, from gui(8)), the display's login screen,
 * greeter.  It runs as nobody: signing in needs no privilege (authd
 * makes the greeter the user).  On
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
#define DISPLAY_VT      5       /* the display's terminal (the console has 1 to 4) */
#define GUI_ASKED       62      /* keep_logins' bits: the login screen is wanted, */
#define GUI_EXITED      63      /* or it has ended */
#define NOBODY          65534   /* the login screen's user and group */

static int vfs = -1;
static int seat = -1;                   /* the seat's service handle */
static bool have_display;
static int logins = -1;                 /* keep_logins' endpoint */
static int ns_ep = -1;                  /* the name service's (ns.c) */
static volatile bool gui_wanted;        /* the login screen on the display */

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

/* Mount the initrd file system as the root. */
static void mount_root(int vfs, int root)
{
	static const char what[] = "/\0tarfs initrd";
	struct ipc_msg m = { .tag = VFS_MOUNT | IPC_TAG_HANDLE, .w = { 0, 0, 0, root },
			     .sbuf = what, .slen = sizeof(what) - 1 };
	long r = ipc_rpc(vfs, &m);
	if (r < 0)
		printf("init: cannot mount the root file system: %s\n", strerror(-r));
}

/* Show the seat's terminal n. */
static void show_terminal(int n)
{
	struct ipc_msg m = { .tag = SEAT_ACTIVATE, .w = { n } };
	if (seat >= 0)
		ipc_rpc(seat, &m);
}

/* (The name service's thread, for INIT_GUI.) */
long login_window(bool on)
{
	if (!have_display)
		return -ENODEV;
	gui_wanted = on;
	if (on && logins >= 0)
		ipc_notify(logins, 1ull << GUI_ASKED);  /* (keep_logins starts it) */
	show_terminal(on ? DISPLAY_VT : 1);
	return 0;
}

/* Start what keep_logins keeps for bit b; returns its process handle. */
static int start_login(int b)
{
	if (b == GUI_EXITED) {
		/* The greeter may end the system: there is no one signed in to ask. */
		static const struct cred nobody = { .uid = NOBODY, .gid = NOBODY };
		struct spawn_handle power = { "power", sys_handle_dup(ns_ep, BADGE_POWER) };
		int r = start("sbin/greeter", (char *[]){ "greeter", NULL },
			      &(struct spawn_opts){ .cred = &nobody, .cwd = "/",
						    .handles = &power, .nhandles = 1 }, NULL);
		if (power.handle >= 0)
			sys_handle_close(power.handle);
		return r;
	}
	char num[4];
	snprintf(num, sizeof(num), "%d", b + 1);
	return start("bin/login", (char *[]){ "login", "-t", num, NULL },
		     &(struct spawn_opts){ .flags = SPAWN_SETPGID }, NULL);
}

/*
 * Keep login (which runs the user's shell) on each of the console's
 * terminals, and the login screen while it is wanted.  The kernel tells
 * our endpoint when one exits, with its bit, and another is started;
 * one that failed to start is tried again after five seconds.
 */
static void keep_logins(int console)
{
	struct ipc_msg m = { .tag = CON_TERMS };
	long n = console >= 0 ? ipc_rpc(console, &m) : 1;
	n = n < 1 ? 1 : n > GUI_ASKED ? GUI_ASKED : n;
	uint64_t start_now = (1ull << n) - 1, failed = 0;
	bool window = false;                    /* (the login screen runs) */
	uint64_t window_started = 0;

	for (;;) {
		/*
		 * The window: once it is asked for, again when it ends (if
		 * still wanted); one that ends at once waits, as a failure.
		 */
		uint64_t now = sys_clock();
		if (start_now & (1ull << GUI_EXITED)) {
			window = false;
			if (now - window_started < 2000000000ull)
				failed |= 1ull << GUI_EXITED;
		}
		start_now &= ~(1ull << GUI_EXITED | 1ull << GUI_ASKED);
		if (gui_wanted && !window && !(failed & (1ull << GUI_EXITED))) {
			start_now |= 1ull << GUI_EXITED;
			window = true;
			window_started = now;
		}
		for (uint64_t b = start_now; b; b &= b - 1) {
			int t = __builtin_ctzll(b);
			int login = start_login(t);
			if (login < 0 || logins < 0 || sys_proc_watch(login, logins, 1ull << t) < 0) {
				failed |= 1ull << t;
				if (t == GUI_EXITED)
					window = false;
			}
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
			window_started = 0;     /* (no longer "at once") */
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

/* The display, with its session of the seat: terminal 5, after the console's. */
static void start_display(void)
{
	struct sys_bootinfo bi = { 0 };
	size_t len;
	int display;
	if (sys_bootinfo(&bi) < 0 || !bi.fb_phys || !initrd_find("sbin/display", &len))
		return;
	struct spawn_handle h[] = {
		{ "framebuffer", devres(DEVRES_ROOT_MEM, bi.fb_phys, bi.fb_size) },
		{ "seat", get_handle(seat, SEAT_SESSION, DISPLAY_VT, 1) },
	};
	/* (A driver, as the console is, to learn the framebuffer's shape.) */
	if (start_driver("sbin/display", SPAWN_DRIVER, h, nitems(h), &display) >= 0) {
		ns_add("display", 7, display);
		have_display = true;
	}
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
	start_display();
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
	struct spawn_handle con[] = {
		{ "irq", devres(DEVRES_ROOT_IRQ, 4, 1) },
		{ "serial", devres(DEVRES_ROOT_PORT, 0x3f8, 8) },
		{ "framebuffer", bi.fb_phys ? devres(DEVRES_ROOT_MEM, bi.fb_phys, bi.fb_size) : 0 },
	};
	if (start_driver("sbin/console", SPAWN_DRIVER, con, bi.fb_phys ? 3 : 2, &console) >= 0) {
		ns_add("console", 7, console);
		use_console(console);
	}
	start_input(console);

	if (start("sbin/vfs", (char *[]){ "vfs", NULL }, &server, &vfs) >= 0) {
		struct spawn_handle initrd = {
			"initrd", devres(DEVRES_ROOT_MEM, bi.initrd_phys, bi.initrd_size)
		};
		if (start_driver("sbin/tarfs", 0, &initrd, 1, &root) >= 0)
			mount_root(vfs, root);
		ns_add("vfs", 3, vfs);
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
	 * the configuration ports, memory and I/O space for the drivers'
	 * registers, and MSI.
	 */
	int pci = -1;
	struct spawn_handle pci_res[] = {
		{ "config", devres(DEVRES_ROOT_PORT, 0xcf8, 8) },
		{ "memory", sys_handle_dup(DEVRES_ROOT_MEM, 0) },
		{ "io", devres(DEVRES_ROOT_PORT, 0x1000, 0xf000) },
		{ "msi", devres(DEVRES_ROOT_IRQ, DEVRES_IRQ_MSI, 1) },
	};
	start_driver("sbin/pci", 0, pci_res, nitems(pci_res), &pci);

	/* Disk drivers register their disks; they announce once that is done. */
	struct spawn_handle to_pci = { "pci", sys_handle_dup(pci, 0) };
	if (start_driver("sbin/ahci", SPAWN_DRIVER, &to_pci, 1, &disks) >= 0)
		sys_handle_close(disks);
	int nics;
	if (initrd_find("sbin/e1000", &len)) {
		to_pci.handle = sys_handle_dup(pci, 0);
		if (start_driver("sbin/e1000", SPAWN_DRIVER, &to_pci, 1, &nics) >= 0)
			sys_handle_close(nics);
	}
	int inet;
	if (initrd_find("sbin/inet", &len) &&
	    start("sbin/inet", (char *[]){ "inet", NULL }, &server, &inet) >= 0)
		ns_add("inet", 4, inet);

	int auth;
	if (start("sbin/authd", (char *[]){ "authd", NULL }, &server, &auth) >= 0)
		ns_add("auth", 4, auth);

	logins = sys_endpoint_create();         /* (before /etc/rc, which may ask for a window) */
	if (initrd_find("etc/rc", &len)) {
		int rc = start("bin/sh", (char *[]){ "sh", "/etc/rc", NULL }, NULL, NULL);
		if (rc >= 0)
			proc_wait(rc);
	}

	keep_logins(console);
}

/*
 * The mount points, in mount table order, into paths; returns how many.
 * (init cannot use libc's vfs_getmount: that looks the VFS up in the name
 * service, which is us.)
 */
static int list_mounts(char paths[][PATH_MAX])
{
	int n = 0;
	for (; n < MAX_MOUNTS; n++) {
		struct ipc_msg m = { .tag = VFS_MOUNTS, .w = { n }, .rbuf = paths[n],
				     .rmax = PATH_MAX - 1 };
		if (ipc_rpc(vfs, &m) < 0)
			break;
		paths[n][m.rlen] = '\0';      /* (the path ends at its own '\0') */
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
 * forced: files still open do not stop them.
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

	int ns = ns_ep = sys_endpoint_create();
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
