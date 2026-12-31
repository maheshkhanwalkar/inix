/*
 * libseat: a seat, its devices, and whether this session has them now,
 * for Wayland compositors, over Inix's seat (servers/seat).
 *
 * A compositor is a session of the seat, as the console is: a program
 * that draws the whole screen, with a virtual terminal of its own
 * ($XDG_VTNR, or the first free from 5).  Opening the seat makes the
 * session and shows its terminal.  The session is a quiet one: told
 * when its terminal is shown and when not, and nothing else, as its
 * input comes from evdev's files (/dev/input), which libinput opens
 * here.  When the session ends (libseat_close_seat, or the program
 * exits), the seat shows again the terminal that was shown before.
 *
 * While its terminal is on the screen the session has the seat: its
 * graphics cards' files are their master, and its input devices' files
 * read events.  When another terminal is shown (Ctrl-Alt-Fn), the
 * compositor is told (disable_seat), and when it says it is done with
 * them (libseat_disable_seat, as seatd has it), the seat is taken from
 * it: libseat drops the cards' master, so that the console draws, and
 * revokes the input files (EVIOCREVOKE), as Linux's logind does.  (So
 * the compositor never draws without the master, thinking it has the
 * seat; and the console waits for its word.)  When its terminal is
 * shown again, the cards' master is set again and the compositor told
 * (enable_seat), which opens its input devices again.
 *
 * The seat notifies an endpoint; a thread of ours waits there and makes
 * an eventfd readable, which is libseat_get_fd's, for the compositor's
 * event loop: libseat_dispatch then fetches what the seat said.
 *
 * Making sessions is root's (SEAT_SESSION), and so is opening evdev's
 * files: a compositor run as a user has its seat from logind instead,
 * through a backend (<libseat_backend.h>) loaded for it, whose seats
 * the calls below pass on to it.
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <drm/drm.h>
#include <inix/input.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "libseat.h"
#include "libseat_backend.h"

/* (<linux/input.h>'s, whose struct input_event is not the seat's.) */
#define EVIOCREVOKE     _IOW('E', 0x91, int)

#define MAX_DEVICES     32
#define FIRST_TERMINAL  5               /* (the console has 1 to 4) */
#define MAX_TERMINAL    12
#define BIT_SEAT        1               /* the seat has something for us */
#define BIT_STOP        2               /* the thread is to end */

enum kind { FREE, CARD, INPUT, OTHER };

struct device {
	enum kind kind;
	int fd;                         /* the compositor's, which it closes */
};

struct libseat {
	const struct libseat_backend *backend;  /* NULL: ours (a backend's seat: its) */
	const struct libseat_seat_listener *listener;
	void *userdata;
	int session;                    /* our session of the seat */
	int endpoint;                   /* where the seat notifies us */
	int stop;                       /* ours, to notify it with BIT_STOP */
	int efd;                        /* readable when there may be news */
	pthread_t thread;
	int terminal;
	bool active;                    /* we have the seat */
	bool disabling;                 /* told it goes: until the compositor's word */
	struct device devices[MAX_DEVICES];
};

static libseat_log_func log_handler;
static enum libseat_log_level log_level = LIBSEAT_LOG_LEVEL_ERROR;

static void say(enum libseat_log_level level, const char *fmt, ...)
{
	va_list ap;
	if (level > log_level)
		return;
	va_start(ap, fmt);
	if (log_handler) {
		log_handler(level, fmt, ap);
	} else {
		fputs("libseat: ", stderr);
		vfprintf(stderr, fmt, ap);
		fputc('\n', stderr);
	}
	va_end(ap);
}

void libseat_set_log_handler(libseat_log_func handler)
{
	log_handler = handler;
}

void libseat_set_log_level(enum libseat_log_level level)
{
	log_level = level;
}

/*
 * The thread: each notification from the seat makes the eventfd
 * readable.  (It takes no signals: they are the program's, which may
 * have them for its own threads' signalfd, as Weston does.)
 */
static void *waiter(void *arg)
{
	struct libseat *seat = arg;
	for (;;) {
		struct ipc_msg m = { 0 };
		long r = ipc_recv(seat->endpoint, &m);
		if (r == -EINTR)
			continue;
		if (r < 0 || (m.w[0] & BIT_STOP))
			return NULL;
		uint64_t one = 1;
		write(seat->efd, &one, sizeof(one));
	}
}

/*
 * Whose seat: logind's, through its backend, for a user in a session of
 * its (or whoever asks for it); NULL for ours.  -1 (and a word said) if
 * the backend asked for is not to be had.
 */
static const struct libseat_backend *backend(void)
{
	const char *want = getenv("LIBSEAT_BACKEND");
	if (want ? strcmp(want, "logind") != 0 : getuid() == 0 || !getenv("XDG_SESSION_ID"))
		return NULL;
	void *lib = dlopen(LIBSEAT_LOGIND_LIBRARY, RTLD_NOW | RTLD_LOCAL);
	const struct libseat_backend *b = lib ? dlsym(lib, LIBSEAT_LOGIND_BACKEND) : NULL;
	if (!b || b->version != LIBSEAT_BACKEND_VERSION) {
		say(LIBSEAT_LOG_LEVEL_ERROR, "no backend for logind's seat: %s",
		    lib ? "not the version known" : dlerror());
		return (const struct libseat_backend *)-1;
	}
	return b;       /* (and the library stays, for the seats it opens) */
}

/* Make a quiet session of the seat on a free terminal: its handle, or -errno. */
static int make_session(int *terminal)
{
	int service = ns_lookup("seat", false), first = FIRST_TERMINAL, last = MAX_TERMINAL;
	const char *vt = getenv("XDG_VTNR");
	long r = -ENOENT;

	if (service < 0)
		return service;
	if (vt && atoi(vt) >= 1 && atoi(vt) <= MAX_TERMINAL)
		first = last = atoi(vt);
	for (int t = first; t <= last; t++) {
		struct ipc_msg m = { .tag = SEAT_SESSION, .w = { t, 1, SEAT_QUIET } };
		r = ipc_rpc(service, &m);
		if (r >= 0 && (m.tag & IPC_TAG_HANDLE)) {
			*terminal = t;
			r = m.w[3];
			break;
		}
		if (r >= 0)
			r = -EPROTO;
		if (r != -EBUSY)
			break;
	}
	sys_handle_close(service);
	return r;
}

struct libseat *libseat_open_seat(const struct libseat_seat_listener *listener,
	void *userdata)
{
	const struct libseat_backend *b = backend();
	if (b == (const struct libseat_backend *)-1) {
		errno = ENOSYS;
		return NULL;
	}
	if (b)
		return b->open_seat(listener, userdata, say);

	struct libseat *seat = calloc(1, sizeof(*seat));
	long r;

	if (!seat || !listener || !listener->enable_seat || !listener->disable_seat) {
		free(seat);
		errno = seat ? EINVAL : ENOMEM;
		return NULL;
	}
	seat->listener = listener;
	seat->userdata = userdata;
	seat->session = seat->endpoint = seat->stop = seat->efd = -1;
	if ((r = make_session(&seat->terminal)) < 0) {
		say(LIBSEAT_LOG_LEVEL_ERROR, "no session of the seat: %s%s", strerror(-r),
			r == -EPERM ? " (root's)" : "");
		goto fail;
	}
	seat->session = r;
	if ((r = seat->endpoint = sys_endpoint_create()) < 0 ||
	    (r = seat->stop = sys_handle_dup(seat->endpoint, 1)) < 0)
		goto fail;
	int notify = sys_handle_dup(seat->endpoint, 1);
	struct ipc_msg m = { .tag = SEAT_ATTACH | IPC_TAG_HANDLE, .w = { BIT_SEAT, 0, 0, notify } };
	if (notify < 0 || (r = ipc_rpc(seat->session, &m)) < 0)
		goto fail;
	if ((seat->efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) < 0) {
		r = -errno;
		goto fail;
	}
	sigset_t all, old;
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);       /* (the thread's, from ours) */
	r = pthread_create(&seat->thread, NULL, waiter, seat);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (r != 0) {
		seat->efd = (close(seat->efd), -1);
		r = -r;
		goto fail;
	}
	m = (struct ipc_msg){ .tag = SEAT_ACTIVATE, .w = { seat->terminal } };
	ipc_rpc(seat->session, &m);
	say(LIBSEAT_LOG_LEVEL_INFO, "a session on terminal %d", seat->terminal);
	return seat;

fail:
	if (seat->efd >= 0)
		close(seat->efd);
	if (seat->stop >= 0)
		sys_handle_close(seat->stop);
	if (seat->endpoint >= 0)
		sys_handle_close(seat->endpoint);
	if (seat->session >= 0)
		sys_handle_close(seat->session);
	free(seat);
	errno = r < 0 ? -r : EIO;
	return NULL;
}

/* The session ends: the seat shows the terminal shown before. */
int libseat_close_seat(struct libseat *seat)
{
	if (!seat) {
		errno = EINVAL;
		return -1;
	}
	if (seat->backend)
		return seat->backend->close_seat(seat);
	ipc_notify(seat->stop, BIT_STOP);
	pthread_join(seat->thread, NULL);
	sys_handle_close(seat->session);
	sys_handle_close(seat->stop);
	sys_handle_close(seat->endpoint);
	close(seat->efd);
	free(seat);
	return 0;
}

/* The cards' files are their master while we have the seat, and not else. */
static void masters(struct libseat *seat, bool on)
{
	for (int i = 0; i < MAX_DEVICES; i++)
		if (seat->devices[i].kind == CARD &&
		    ioctl(seat->devices[i].fd, on ? DRM_IOCTL_SET_MASTER : DRM_IOCTL_DROP_MASTER,
			  0) < 0 && on)
			say(LIBSEAT_LOG_LEVEL_ERROR, "card not ours: %s", strerror(errno));
}

static void enable(struct libseat *seat)
{
	seat->active = true;
	seat->disabling = false;        /* (back before it said: it has it all still) */
	masters(seat, true);
	say(LIBSEAT_LOG_LEVEL_DEBUG, "the seat is ours");
	seat->listener->enable_seat(seat, seat->userdata);
}

/* Another terminal is shown: the compositor is told, and says when it is done. */
static void disable(struct libseat *seat)
{
	seat->active = false;
	seat->disabling = true;
	say(LIBSEAT_LOG_LEVEL_DEBUG, "the seat goes");
	seat->listener->disable_seat(seat, seat->userdata);
}

/*
 * The compositor's word that it is done with the seat's devices: the
 * seat is taken from us, the console draws, and our input reads nothing
 * more.
 */
int libseat_disable_seat(struct libseat *seat)
{
	if (seat && seat->backend)
		return seat->backend->disable_seat(seat);
	if (!seat) {
		errno = EINVAL;
		return -1;
	}
	if (!seat->disabling)
		return 0;
	seat->disabling = false;
	masters(seat, false);
	for (int i = 0; i < MAX_DEVICES; i++)
		if (seat->devices[i].kind == INPUT)
			ioctl(seat->devices[i].fd, EVIOCREVOKE, 0);
	say(LIBSEAT_LOG_LEVEL_DEBUG, "the seat is taken");
	return 0;
}

/*
 * Wait up to timeout ms (-1: for ever) for news, and tell the
 * compositor what came: how many things, or -1 and errno.
 */
int libseat_dispatch(struct libseat *seat, int timeout)
{
	static struct input_event ev[32];
	struct pollfd p = { seat ? seat->efd : -1, POLLIN, 0 };
	uint64_t n;
	int told = 0;
	long k;

	if (!seat) {
		errno = EINVAL;
		return -1;
	}
	if (seat->backend)
		return seat->backend->dispatch(seat, timeout);
	if (timeout != 0 && poll(&p, 1, timeout) < 0)
		return -1;
	read(seat->efd, &n, sizeof(n));         /* (what it said is fetched now) */
	do {
		struct ipc_msg m = { .tag = SEAT_FETCH, .rbuf = ev, .rmax = sizeof(ev) };
		if ((k = ipc_rpc(seat->session, &m)) < 0) {
			errno = -k;
			return -1;
		}
		for (long i = 0; i < k; i++) {
			if (ev[i].type != EV_SEAT)
				continue;
			if (ev[i].code == SEAT_ACTIVE && !seat->active)
				enable(seat), told++;
			else if (ev[i].code == SEAT_INACTIVE && seat->active)
				disable(seat), told++;
		}
	} while (k == (long)(sizeof(ev) / sizeof(ev[0])));
	return told;
}

int libseat_get_fd(struct libseat *seat)
{
	if (seat && seat->backend)
		return seat->backend->get_fd(seat);
	return seat ? seat->efd : (errno = EINVAL, -1);
}

const char *libseat_seat_name(struct libseat *seat)
{
	return "seat0";
}

/* Show terminal 'session' (a compositor's Ctrl-Alt-Fn, which the seat takes first). */
int libseat_switch_session(struct libseat *seat, int session)
{
	if (seat && seat->backend)
		return seat->backend->switch_session(seat, session);
	struct ipc_msg m = { .tag = SEAT_ACTIVATE, .w = { session } };
	long r = seat ? ipc_rpc(seat->session, &m) : -EINVAL;
	return r < 0 ? (errno = -r, -1) : 0;
}

/*
 * Open a device of the seat's (a card, an input device): its id, with
 * the file in *fd, which the caller closes after libseat_close_device;
 * or -1 and errno.  Only while we have the seat.
 */
int libseat_open_device(struct libseat *seat, const char *path, int *fd)
{
	int i = 0;

	if (!seat || !path || !fd) {
		errno = EINVAL;
		return -1;
	}
	if (seat->backend)
		return seat->backend->open_device(seat, path, fd);
	if (!seat->active) {
		errno = EPERM;
		return -1;
	}
	while (i < MAX_DEVICES && seat->devices[i].kind != FREE)
		i++;
	if (i == MAX_DEVICES) {
		errno = EMFILE;
		return -1;
	}
	int f = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	if (f < 0) {
		say(LIBSEAT_LOG_LEVEL_ERROR, "%s: %s", path, strerror(errno));
		return -1;
	}
	seat->devices[i].fd = f;
	seat->devices[i].kind = strncmp(path, "/dev/dri/card", 13) == 0 ? CARD :
		strncmp(path, "/dev/input/", 11) == 0 ? INPUT : OTHER;
	if (seat->devices[i].kind == CARD && ioctl(f, DRM_IOCTL_SET_MASTER, 0) < 0)
		say(LIBSEAT_LOG_LEVEL_ERROR, "%s: not its master: %s", path, strerror(errno));
	say(LIBSEAT_LOG_LEVEL_DEBUG, "%s: device %d", path, i);
	*fd = f;
	return i;
}

int libseat_close_device(struct libseat *seat, int device_id)
{
	if (seat && seat->backend)
		return seat->backend->close_device(seat, device_id);
	if (!seat || device_id < 0 || device_id >= MAX_DEVICES ||
	    seat->devices[device_id].kind == FREE) {
		errno = EINVAL;
		return -1;
	}
	seat->devices[device_id].kind = FREE;
	return 0;
}
