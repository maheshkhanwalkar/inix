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
 *             (and then the console's session of the seat, once it
 *             knows how many terminals it has)
 *   ahci      SATA disks, registered in the name service as blk/...
 *   nvme      NVMe disks, likewise
 *   usb       USB: disks, likewise, and keyboards and mice, for the seat
 *   e1000     Ethernet controllers, registered as nic/...
 *   virtio-gpu  the virtual machine's graphics card, mounted at /dev/dri:
 *             the console draws its terminals on it
 *   switch    a virtual switch on each, its port for us registered as
 *             net/... (others are jails', jail(8))
 *   inet      the Internet server (TCP/IP over those), registered as inet
 *   authd     checks passwords (for login, su and passwd)
 *   timed     the time server: the one that may set the clock
 *   /etc/rc   a shell script for the rest (mounting disks, ...)
 *
 * and then keeps login running on each of the console's terminals.  A
 * third thread watches the servers and drivers, and starts some of them
 * again when they die (see supervise()).  On INIT_REBOOT (from
 * shutdown, reboot or poweroff) it unmounts every file system and then
 * restarts or stops the machine.  Servers come from the initrd
 * directly, since there is no file system before vfs and tarfs.
 * Everything starts as root.
 *
 * The kernel gives us every device resource (<sys/devres.h>); each
 * driver gets the part it needs, and the PCI drivers get theirs from the
 * pci server.  It gives us a log handle too (<sys/klog.h>), and every
 * server and driver gets a copy, to log to the kernel's message buffer:
 * our standard output and error, and theirs, are that buffer.  /etc/rc
 * and login have the console's first terminal instead.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <limits.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <syslog.h>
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
#define MAX_WATCHED     64      /* supervise()'s bits: one for each process */
#define RESTART_MAX     5       /* restarts of one server ... */
#define RESTART_WINDOW  60000000000ull  /* ... in this long (ns), at most */

static int vfs = -1;                    /* the system's namespace */
static int names;                       /* the name service's endpoint (ours) */
static int seat = -1;                   /* the seat's service handle */
static int logins = -1;                 /* keep_logins' endpoint */
static int deaths = -1;                 /* supervise()'s endpoint */
static volatile bool stopping;          /* shutting down: let them die */
static struct spawn_fd console_fds[3];  /* the console, for /etc/rc and login */
static int console_nfds;

/*
 * The servers started again when they die: those that clients find by
 * name, and that need nothing but their name to be found again.  A
 * client whose handle has gone dead (EPIPE) looks the name up again
 * (ns_service_lost, <inix/server.h>).  What the dead server held is
 * lost: its pipes, sockets and terminals fail with EPIPE, and inet's
 * settings are DHCP's again.
 */
struct service {
	const char *path;               /* in the initrd */
	const char *name;               /* in /srv */
	unsigned flags;                 /* SPAWN_* */
	const char *client;             /* a service that uses it, to start again too */
};

static const struct service services[] = {
	{ .path = "sbin/pipe", .name = "pipe" },
	{ .path = "sbin/local", .name = "local" },
	{ .path = "sbin/pty", .name = "pty" },
	/* (inet's interfaces are the switch's ports, gone with it) */
	{ .path = "sbin/switch", .name = "switch", .client = "inet" },
	{ .path = "sbin/inet", .name = "inet" },
	{ .path = "sbin/authd", .name = "auth" },
	{ .path = "sbin/timed", .name = "time", .flags = SPAWN_CLOCK },
};

/* A server or driver we watch: bit i of 'deaths' is watched[i]'s. */
static struct watched {
	const char *name;               /* its program's */
	const struct service *svc;      /* how to start it again (NULL: it is not) */
	int proc;                       /* its process handle (-1: none) */
	bool stopped;                   /* by us, to start again: not news */
	uint64_t since;                 /* when its last restarts began */
	int restarts;                   /* ... how many since */
} watched[MAX_WATCHED];
static int nwatched;

/* Start a program from the initrd; returns its process handle. */
static int start(const char *path, char *const argv[], const struct spawn_opts *opts,
		 int *ep)
{
	size_t len;
	const void *image = initrd_find(path, &len);
	if (!image)
		return -ENOENT;
	struct spawn_opts o = opts ? *opts : (struct spawn_opts){ 0 };
	struct spawn_handle h[SPAWN_MAX_HANDLES];
	if (ep && o.nhandles < SPAWN_MAX_HANDLES - 2) {
		/* A server or driver logs to the kernel's message buffer. */
		for (int i = 0; i < o.nhandles; i++)
			h[i] = o.handles[i];
		h[o.nhandles++] = (struct spawn_handle){ "log", KLOG_HANDLE_INIT };
		o.handles = h;
	}
	int r = ep ? spawn_server(image, len, argv, &o, ep)
		   : spawn_image(image, len, argv, NULL, &o);
	/* (A driver that ends before announcing found nothing to drive.) */
	bool nothing = r == -ECHILD && opts && (opts->flags & SPAWN_DRIVER);
	if (r < 0 && !nothing)
		syslog(LOG_ERR, "cannot start %s: %s", path, strerror(-r));
	return r;
}

static const struct spawn_opts server = { .priority = SPAWN_PRIO_SERVER };

/*
 * Tell us when process proc (path's, from start()) dies, so supervise()
 * can say so, and start it again with svc if that is not NULL.
 */
static void watch(const char *path, const struct service *svc, int proc)
{
	int i = nwatched;
	if (proc < 0 || i == MAX_WATCHED || deaths < 0)
		return;
	watched[i] = (struct watched){ .name = strrchr(path, '/') + 1, .svc = svc, .proc = proc };
	if (sys_proc_watch(proc, deaths, 1ull << i) == 0)
		__atomic_store_n(&nwatched, i + 1, __ATOMIC_RELEASE);
}

/* Start service s, and register it; its process handle, or -errno. */
static int start_service(const struct service *s)
{
	char *argv[] = { strrchr(s->path, '/') + 1, NULL };
	struct spawn_opts o = { .priority = SPAWN_PRIO_SERVER, .flags = s->flags };
	int ep, proc = start(s->path, argv, &o, &ep);
	if (proc >= 0)
		ns_add(s->name, strlen(s->name), ep);
	return proc;
}

/* At boot: start the service called name, if it is in the initrd, and watch it. */
static void serve(const char *name)
{
	size_t len;
	for (size_t i = 0; i < nitems(services); i++) {
		const struct service *s = &services[i];
		if (strcmp(s->name, name) == 0 && initrd_find(s->path, &len))
			watch(s->path, s, start_service(s));
	}
}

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
		syslog(LOG_ERR, "cannot start %s: %s", path, strerror(-r));
	else
		r = start(path, argv, &o, ep);
	for (int i = 0; i < n; i++)
		if (h[i].handle >= 0)
			sys_handle_close(h[i].handle);
	return r;
}

/*
 * The console's first terminal, as standard input and output for
 * /etc/rc and login.  (Ours, and the servers' and drivers', which
 * inherit them, are the kernel's message buffer.)
 */
static void open_console(int console)
{
	for (int fd = 0; fd < 3; fd++) {
		int h = sys_handle_dup(console, 0);
		int nfd = h < 0 ? -1 : handle_open(h, O_RDWR);
		if (nfd < 0 || spawn_fd(nfd, &console_fds[fd]) < 0)
			return;
		fcntl(nfd, F_SETFD, FD_CLOEXEC);        /* (for those alone) */
		console_fds[fd].fd = fd;
	}
	console_nfds = 3;
}

/* Mount file system fs ("path\0description", len bytes) in the system's namespace. */
static void mount_fs(const char *what, size_t len, int fs)
{
	struct ipc_msg m = { .tag = VFS_MOUNT | IPC_TAG_HANDLE, .w = { 0, 0, 0, fs },
			     .sbuf = what, .slen = len };
	long r = fs < 0 ? fs : ipc_rpc(vfs, &m);
	if (r < 0)
		syslog(LOG_ERR, "cannot mount %s: %s", what, strerror(-r));
	if (fs >= 0)
		sys_handle_close(fs);
}

/* Start login on terminal t + 1; returns its process handle. */
static int start_login(int t)
{
	char num[4];
	snprintf(num, sizeof(num), "%d", t + 1);
	return start("bin/login", (char *[]){ "login", "-t", num, NULL },
		     &(struct spawn_opts){ .flags = SPAWN_SETPGID,
					   .fds = console_nfds ? console_fds : NULL,
					   .nfds = console_nfds }, NULL);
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
 * The console's session of the seat: its terminals 1 to n.  (After the
 * graphics card: with a screen of the card's, it has more of them.)
 */
static void console_session(int console)
{
	int r;
	if (console < 0 || seat < 0)
		return;
	struct ipc_msg m = { .tag = CON_TERMS };
	long n = ipc_rpc(console, &m);
	int session = n > 0 ? get_handle(seat, SEAT_SESSION, 1, n) : (int)n;
	m = (struct ipc_msg){ .tag = CON_SEAT | IPC_TAG_HANDLE, .w = { 0, 0, 0, session } };
	if (session < 0 || (r = ipc_rpc(console, &m)) < 0)
		syslog(LOG_WARNING, "the console has no keyboard: %s",
		       strerror(session < 0 ? -session : -r));
	if (session >= 0)
		sys_handle_close(session);
}

/* Give the console the graphics card (an open card0), to draw its terminals on. */
static void console_display(int console)
{
	int fd = console >= 0 ? open("/dev/dri/card0", O_RDWR | O_CLOEXEC) : -1;
	int h = fd >= 0 ? sys_handle_dup(fd_handle(fd), 0) : -1;
	if (h >= 0) {
		struct ipc_msg m = { .tag = CON_DISPLAY | IPC_TAG_HANDLE, .w = { 0, 0, 0, h } };
		long r = ipc_rpc(console, &m);
		if (r < 0)
			syslog(LOG_WARNING, "the console cannot use the graphics card: %s",
			       strerror(-r));
	}
	if (fd >= 0)
		close(fd);
}

/* The seat and the keyboard and mouse driver. */
static void start_input(void)
{
	int proc;
	if ((proc = start("sbin/seat", (char *[]){ "seat", NULL }, &server, &seat)) < 0)
		return;
	watch("sbin/seat", NULL, proc);
	ns_add("seat", 4, seat);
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
	watch("sbin/i8042", NULL, start_driver("sbin/i8042", 0, dev, nitems(dev), NULL));
}

static void boot(void *arg)
{
	int console = -1, root, disks, proc;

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
	if ((proc = start_driver("sbin/console", SPAWN_DRIVER, con, ncon, &console)) >= 0) {
		watch("sbin/console", NULL, proc);
		ns_add("console", 7, console);
		open_console(console);
	}
	start_input();

	if ((proc = start("sbin/vfs", (char *[]){ "vfs", NULL }, &server, &vfs)) >= 0) {
		watch("sbin/vfs", NULL, proc);
		struct spawn_handle initrd = {
			"initrd", devres(DEVRES_ROOT_MEM, bi.initrd_phys, bi.initrd_size)
		};
		if ((proc = start_driver("sbin/tarfs", 0, &initrd, 1, &root)) >= 0) {
			watch("sbin/tarfs", NULL, proc);
			mount_fs("/\0tarfs initrd", 15, root);
		}
		mount_fs("/srv\0init names", 15, sys_handle_dup(names, BADGE_MOUNT));
		ns_add("init", 4, sys_handle_dup(names, BADGE_CONTROL));
		/* Everything from now on is in the system's namespace, names too. */
		ns_set(sys_handle_dup(vfs, 0));
		int dev, procs;
		if ((proc = start("sbin/devfs", (char *[]){ "devfs", NULL }, &server, &dev)) >= 0) {
			watch("sbin/devfs", NULL, proc);
			mount_fs("/dev\0devfs", 10, dev);
		}
		if ((proc = start("sbin/procfs", (char *[]){ "procfs", NULL }, &server,
				  &procs)) >= 0) {
			watch("sbin/procfs", NULL, proc);
			mount_fs("/proc\0procfs", 12, procs);
		}
	}

	size_t len;
	serve("pipe");
	serve("local");
	serve("pty");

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
	watch("sbin/pci", NULL, start_driver("sbin/pci", 0, pci_res, nitems(pci_res), &pci));

	/* Disk drivers register their disks; they announce once that is done. */
	struct spawn_handle to_pci = { "pci", -1 };
	static const char *const disk_drivers[] = { "sbin/ahci", "sbin/nvme" };
	for (size_t i = 0; i < nitems(disk_drivers); i++) {
		if (!initrd_find(disk_drivers[i], &len))
			continue;
		to_pci.handle = sys_handle_dup(pci, 0);
		if ((proc = start_driver(disk_drivers[i], SPAWN_DRIVER, &to_pci, 1, &disks)) >= 0) {
			watch(disk_drivers[i], NULL, proc);
			sys_handle_close(disks);
		}
	}
	if (initrd_find("sbin/usb", &len)) {
		struct spawn_handle usb[] = {
			{ "pci", sys_handle_dup(pci, 0) },
			{ "seat", seat >= 0 ? get_handle(seat, SEAT_DRIVER, 0, 0) : -EBADF },
		};
		if ((proc = start_driver("sbin/usb", SPAWN_DRIVER, usb, nitems(usb), &disks)) >= 0) {
			watch("sbin/usb", NULL, proc);
			sys_handle_close(disks);
		}
	}
	int nics;
	static const char *const nic_drivers[] = { "sbin/e1000", "sbin/iwm" };
	for (size_t i = 0; i < nitems(nic_drivers); i++) {
		if (!initrd_find(nic_drivers[i], &len))
			continue;
		to_pci.handle = sys_handle_dup(pci, 0);
		if ((proc = start_driver(nic_drivers[i], SPAWN_DRIVER, &to_pci, 1, &nics)) >= 0) {
			watch(nic_drivers[i], NULL, proc);
			sys_handle_close(nics);
		}
	}
	/* The graphics driver serves its devices as a file system, at /dev/dri. */
	if (initrd_find("sbin/virtio-gpu", &len)) {
		int gpu;
		to_pci.handle = sys_handle_dup(pci, 0);
		if ((proc = start_driver("sbin/virtio-gpu", SPAWN_DRIVER, &to_pci, 1, &gpu)) >= 0) {
			watch("sbin/virtio-gpu", NULL, proc);
			mount_fs("/dev/dri\0virtio-gpu", 19, gpu);
			console_display(console);
		}
	}
	console_session(console);
	serve("switch");
	serve("inet");
	serve("auth");
	serve("time");

	logins = sys_endpoint_create();
	if (initrd_find("etc/rc", &len)) {
		int rc = start("bin/sh", (char *[]){ "sh", "/etc/rc", NULL },
			       &(struct spawn_opts){ .fds = console_nfds ? console_fds : NULL,
						      .nfds = console_nfds },
			       NULL);
		if (rc >= 0)
			proc_wait(rc);
	}

	keep_logins(console);
}

/* Start w's service again, and its client, which used the dead one. */
static void restart(struct watched *w)
{
	uint64_t now = sys_clock();
	if (now - w->since > RESTART_WINDOW) {
		w->since = now;
		w->restarts = 0;
	}
	if (++w->restarts > RESTART_MAX) {
		syslog(LOG_ERR, "%s died %d times within a minute: it is left dead", w->name,
			RESTART_MAX);
		return;
	}
	int i = w - watched;
	if ((w->proc = start_service(w->svc)) < 0 ||
	    sys_proc_watch(w->proc, deaths, 1ull << i) < 0) {
		syslog(LOG_ERR, "%s cannot be started again: it is left dead", w->name);
		return;
	}
	int n = __atomic_load_n(&nwatched, __ATOMIC_ACQUIRE);
	for (int c = 0; c < n && w->svc->client; c++) {
		struct watched *cw = &watched[c];
		if (cw->svc && strcmp(cw->svc->name, w->svc->client) == 0 && cw->proc >= 0) {
			syslog(LOG_NOTICE, "starting %s again too, for the new %s", cw->name,
				w->name);
			cw->stopped = true;
			sys_proc_kill(cw->proc);
		}
	}
}

/*
 * The third thread: told when a watched server or driver dies, log it
 * (to the kernel's message buffer, which keeps it until syslogd has
 * it), and start it again if it is one of services[].  The others are only
 * reported: the VFS and file systems are mounted, not looked up, and the
 * console, the seat and the drivers hold hardware, and handles other
 * servers would need again.  A service that dies more than RESTART_MAX
 * times in RESTART_WINDOW, or cannot be started, is left dead.
 */
static void supervise(void *arg)
{
	(void)arg;
	for (;;) {
		struct ipc_msg m = { 0 };
		long r = ipc_recv(deaths, &m);
		if (r < 0 || IPC_LABEL(m.tag) != IPC_LABEL_NOTIFY)
			continue;
		for (uint64_t b = m.w[0]; b; b &= b - 1) {
			struct watched *w = &watched[__builtin_ctzll(b)];
			int status = proc_wait(w->proc);
			w->proc = -1;
			if (stopping)
				continue;
			char how[32];
			if (WIFSIGNALED(status))
				snprintf(how, sizeof(how), "was killed by signal %d", WTERMSIG(status));
			else
				snprintf(how, sizeof(how), "exited with status %d", WEXITSTATUS(status));
			if (!w->stopped)
				syslog(w->svc ? LOG_WARNING : LOG_ERR, "%s %s; %s", w->name, how,
					w->svc ? "starting it again" : "it is not restarted");
			w->stopped = false;
			if (w->svc)
				restart(w);
		}
	}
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
	stopping = true;
	syslog(LOG_NOTICE, "%s; unmounting file systems", how == RB_AUTOBOOT ? "restarting" :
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
			syslog(LOG_WARNING, "%s is still mounted", paths[i]);
	return sys_reboot(how);
}

int main(int argc, char **argv)
{
	openlog("init", 0, LOG_DAEMON);
	initrd_init();

	names = sys_endpoint_create();
	if (names < 0) {
		syslog(LOG_ERR, "cannot create the name service endpoint");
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

	if ((deaths = sys_endpoint_create()) < 0 ||
	    thread_create(supervise, NULL, BOOT_STACK_SIZE) < 0)
		syslog(LOG_ERR, "servers that die will not be started again");
	if (thread_create(boot, NULL, BOOT_STACK_SIZE) < 0) {
		syslog(LOG_ERR, "cannot create the boot thread");
		return 1;
	}
	ns_serve();
}
