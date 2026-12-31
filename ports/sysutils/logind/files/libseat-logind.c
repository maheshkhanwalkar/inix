/*
 * libseat-logind.so.1: libseat's backend for a compositor in a session
 * of logind's, run as its user (a login screen's Weston, say), which
 * the seat server would not give a session of its own (it makes them
 * for root): its devices come from logind, as on Linux, which opened
 * the session's seat when it made the session.  libseat.so.1 loads us
 * for such a compositor (<libseat_backend.h>).
 *
 * We take control of the session (TakeControl), and each device is
 * logind's to open (TakeDevice): the descriptor it opened is ours, a
 * card's the card's master while the session is shown.  When another
 * terminal is shown, logind pauses the cards (PauseDevice "pause": we
 * answer pauses, AnswerPauses says), and we tell the compositor
 * (disable_seat); its word that it is done (libseat_disable_seat) is
 * our answer (PauseDeviceComplete), on which logind takes the cards'
 * master and revokes the input, as libseat's own does.  When the
 * terminal is shown again, logind resumes the cards (ResumeDevice), and
 * we tell the compositor (enable_seat).  The session's Active says the
 * same, for the rest.
 *
 * Our descriptor, for the compositor's event loop, is an epoll set of
 * the bus's socket and an eventfd: what the bus said while we waited
 * for a reply (in TakeDevice, say) is queued already, which the socket
 * would not say, so the eventfd does.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <dbus/dbus.h>
#include <libseat_backend.h>

#define LOGIN1          "org.freedesktop.login1"
#define MANAGER_PATH    "/org/freedesktop/login1"
#define SEAT_PATH       MANAGER_PATH "/seat/seat0"
#define SESSION_IFACE   LOGIN1 ".Session"
#define MAX_DEVICES     32
#define DRM_MAJOR       226             /* (the graphics cards', as Linux numbers them) */

struct libseat {
	const struct libseat_backend *backend;  /* (first: <libseat_backend.h>) */
	const struct libseat_seat_listener *listener;
	void *userdata;
	libseat_say_func say;
	DBusConnection *bus;
	char *session;                  /* its object's path */
	int epfd, efd;                  /* our descriptor; its eventfd */
	bool active;                    /* what the compositor was told */
	bool shown;                     /* what logind says */
	bool told;                      /* told at all (the first dispatch tells) */
	struct {
		bool used;
		bool paused;            /* "pause"d: answered with the compositor's word */
		unsigned major, minor;
	} devices[MAX_DEVICES];
};

extern const struct libseat_backend libseat_logind_backend;

/* Has the bus queued what the socket will not say?  Then the eventfd says so. */
static void queued(struct libseat *seat)
{
	uint64_t one = 1;
	if (dbus_connection_get_dispatch_status(seat->bus) == DBUS_DISPATCH_DATA_REMAINS)
		write(seat->efd, &one, sizeof(one));
}

/*
 * Call logind: the reply (the caller's to unref), or NULL with errno and
 * a word said.  Arguments as dbus_message_append_args's.
 */
static DBusMessage *call(struct libseat *seat, const char *path, const char *iface,
			 const char *method, int first, ...)
{
	DBusMessage *m = dbus_message_new_method_call(LOGIN1, path, iface, method), *r = NULL;
	DBusError err;
	va_list ap;

	dbus_error_init(&err);
	va_start(ap, first);
	if (m && dbus_message_append_args_valist(m, first, ap))
		r = dbus_connection_send_with_reply_and_block(seat->bus, m, -1, &err);
	va_end(ap);
	if (m)
		dbus_message_unref(m);
	if (!r) {
		seat->say(LIBSEAT_LOG_LEVEL_ERROR, "logind: %s: %s", method,
			  dbus_error_is_set(&err) ? err.message : "no memory");
		errno = dbus_error_has_name(&err, DBUS_ERROR_ACCESS_DENIED) ? EPERM :
			dbus_error_has_name(&err, DBUS_ERROR_NO_MEMORY) ? ENOMEM : EIO;
		dbus_error_free(&err);
	}
	queued(seat);
	return r;
}

/* The session's Active, which logind's PropertiesChanged also carry. */
static bool get_active(struct libseat *seat)
{
	const char *iface = SESSION_IFACE, *prop = "Active";
	DBusMessage *r = call(seat, seat->session, DBUS_INTERFACE_PROPERTIES, "Get",
			      DBUS_TYPE_STRING, &iface, DBUS_TYPE_STRING, &prop, DBUS_TYPE_INVALID);
	DBusMessageIter it, v;
	dbus_bool_t on = FALSE;
	if (r && dbus_message_iter_init(r, &it) &&
	    dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_VARIANT) {
		dbus_message_iter_recurse(&it, &v);
		if (dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_BOOLEAN)
			dbus_message_iter_get_basic(&v, &on);
	}
	if (r)
		dbus_message_unref(r);
	return on;
}

static void close_seat_parts(struct libseat *seat)
{
	if (seat->bus) {
		dbus_connection_close(seat->bus);
		dbus_connection_unref(seat->bus);
	}
	if (seat->epfd >= 0)
		close(seat->epfd);
	if (seat->efd >= 0)
		close(seat->efd);
	free(seat->session);
	free(seat);
}

static struct libseat *open_seat(const struct libseat_seat_listener *listener, void *userdata,
				 libseat_say_func say)
{
	struct libseat *seat = calloc(1, sizeof(*seat));
	DBusMessage *r = NULL;
	DBusError err;
	int fd, e = EIO;

	if (!seat || !listener || !listener->enable_seat || !listener->disable_seat) {
		free(seat);
		errno = seat ? EINVAL : ENOMEM;
		return NULL;
	}
	*seat = (struct libseat){ .backend = &libseat_logind_backend, .listener = listener,
				  .userdata = userdata, .say = say, .epfd = -1, .efd = -1 };
	dbus_error_init(&err);
	/* (Private: closing it is ours, and nobody else's calls wait behind ours.) */
	if (!(seat->bus = dbus_bus_get_private(DBUS_BUS_SYSTEM, &err))) {
		say(LIBSEAT_LOG_LEVEL_ERROR, "logind: the system bus: %s", err.message);
		dbus_error_free(&err);
		goto fail;
	}
	dbus_connection_set_exit_on_disconnect(seat->bus, FALSE);

	/* Our session: $XDG_SESSION_ID's, or the one we are in. */
	const char *id = getenv("XDG_SESSION_ID"), *path;
	dbus_uint32_t pid = getpid();
	r = id ? call(seat, MANAGER_PATH, LOGIN1 ".Manager", "GetSession",
		      DBUS_TYPE_STRING, &id, DBUS_TYPE_INVALID) :
		call(seat, MANAGER_PATH, LOGIN1 ".Manager", "GetSessionByPID",
		     DBUS_TYPE_UINT32, &pid, DBUS_TYPE_INVALID);
	if (!r || !dbus_message_get_args(r, NULL, DBUS_TYPE_OBJECT_PATH, &path, DBUS_TYPE_INVALID) ||
	    !(seat->session = strdup(path)))
		goto fail_errno;
	dbus_message_unref(r);

	dbus_bool_t force = FALSE;
	if (!(r = call(seat, seat->session, SESSION_IFACE, "TakeControl",
		       DBUS_TYPE_BOOLEAN, &force, DBUS_TYPE_INVALID)))
		goto fail_errno;
	dbus_message_unref(r);
	dbus_bool_t answers = TRUE;
	if ((r = call(seat, seat->session, "org.inix.login1.Session", "AnswerPauses",
		      DBUS_TYPE_BOOLEAN, &answers, DBUS_TYPE_INVALID)))
		dbus_message_unref(r);
	r = NULL;

	/* What logind says of the session: its devices, and its Active. */
	char rule[256];
	snprintf(rule, sizeof(rule), "type='signal',sender='" LOGIN1 "',path='%s'", seat->session);
	dbus_bus_add_match(seat->bus, rule, &err);
	if (dbus_error_is_set(&err)) {
		say(LIBSEAT_LOG_LEVEL_ERROR, "logind: %s", err.message);
		dbus_error_free(&err);
		goto fail;
	}
	seat->shown = get_active(seat);

	struct epoll_event ev = { .events = EPOLLIN };
	if (!dbus_connection_get_unix_fd(seat->bus, &fd) ||
	    (seat->efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) < 0 ||
	    (seat->epfd = epoll_create1(EPOLL_CLOEXEC)) < 0 ||
	    epoll_ctl(seat->epfd, EPOLL_CTL_ADD, fd, &ev) < 0 ||
	    epoll_ctl(seat->epfd, EPOLL_CTL_ADD, seat->efd, &ev) < 0)
		goto fail_errno;
	/* (The first dispatch tells the compositor what logind said.) */
	uint64_t one = 1;
	write(seat->efd, &one, sizeof(one));
	say(LIBSEAT_LOG_LEVEL_INFO, "logind's session %s", seat->session);
	return seat;

fail_errno:
	e = errno ? errno : EIO;
fail:
	if (r)
		dbus_message_unref(r);
	close_seat_parts(seat);
	errno = e;
	return NULL;
}

static int close_seat(struct libseat *seat)
{
	DBusMessage *r = call(seat, seat->session, SESSION_IFACE, "ReleaseControl",
			      DBUS_TYPE_INVALID);
	if (r)
		dbus_message_unref(r);
	close_seat_parts(seat);
	return 0;
}

/* The compositor is done with the devices: our answer to the pauses, and the seat goes. */
static int disable_seat(struct libseat *seat)
{
	for (int i = 0; i < MAX_DEVICES; i++) {
		if (!seat->devices[i].used || !seat->devices[i].paused)
			continue;
		dbus_uint32_t major = seat->devices[i].major, minor = seat->devices[i].minor;
		seat->devices[i].paused = false;
		DBusMessage *r = call(seat, seat->session, SESSION_IFACE, "PauseDeviceComplete",
				      DBUS_TYPE_UINT32, &major, DBUS_TYPE_UINT32, &minor,
				      DBUS_TYPE_INVALID);
		if (r)
			dbus_message_unref(r);
	}
	return 0;
}

/* What logind said: its Active, and the devices it passed on to us. */
static void heard(struct libseat *seat, DBusMessage *m)
{
	if (dbus_message_is_signal(m, DBUS_INTERFACE_PROPERTIES, "PropertiesChanged")) {
		DBusMessageIter it, dict, entry, v;
		const char *iface, *name;
		if (!dbus_message_iter_init(m, &it) ||
		    dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRING)
			return;
		dbus_message_iter_get_basic(&it, &iface);
		if (strcmp(iface, SESSION_IFACE) != 0 || !dbus_message_iter_next(&it) ||
		    dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY)
			return;
		for (dbus_message_iter_recurse(&it, &dict);
		     dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_DICT_ENTRY;
		     dbus_message_iter_next(&dict)) {
			dbus_bool_t on;
			dbus_message_iter_recurse(&dict, &entry);
			dbus_message_iter_get_basic(&entry, &name);
			dbus_message_iter_next(&entry);
			dbus_message_iter_recurse(&entry, &v);
			if (strcmp(name, "Active") == 0 &&
			    dbus_message_iter_get_arg_type(&v) == DBUS_TYPE_BOOLEAN) {
				dbus_message_iter_get_basic(&v, &on);
				seat->shown = on;
				seat->say(LIBSEAT_LOG_LEVEL_DEBUG, "logind: the session is %s",
					  on ? "shown" : "not shown");
			}
		}
	} else if (dbus_message_is_signal(m, SESSION_IFACE, "PauseDevice")) {
		/*
		 * A card paused: the seat goes, once the compositor is told
		 * and done ("pause", answered in disable_seat), or now
		 * ("force", taken already).
		 */
		dbus_uint32_t major, minor;
		const char *type;
		if (!dbus_message_get_args(m, NULL, DBUS_TYPE_UINT32, &major, DBUS_TYPE_UINT32,
					   &minor, DBUS_TYPE_STRING, &type, DBUS_TYPE_INVALID))
			return;
		if (major == DRM_MAJOR)
			seat->shown = false;
		if (strcmp(type, "pause") != 0)
			return;
		for (int i = 0; i < MAX_DEVICES; i++)
			if (seat->devices[i].used && seat->devices[i].major == major &&
			    seat->devices[i].minor == minor)
				seat->devices[i].paused = true;
		if (!seat->active)
			disable_seat(seat);     /* (told already: nothing to wait for) */
	} else if (dbus_message_is_signal(m, SESSION_IFACE, "ResumeDevice")) {
		/*
		 * A card resumed: the seat is back.  The descriptor is the
		 * compositor's again: a card's is the one it has; an input
		 * device's, revoked, it closed, and takes again when told
		 * (libinput does).  So not wanted.
		 */
		dbus_uint32_t major, minor;
		int fd;
		if (!dbus_message_get_args(m, NULL, DBUS_TYPE_UINT32, &major, DBUS_TYPE_UINT32,
					   &minor, DBUS_TYPE_UNIX_FD, &fd, DBUS_TYPE_INVALID))
			return;
		close(fd);
		if (major == DRM_MAJOR) {
			seat->shown = true;
			for (int i = 0; i < MAX_DEVICES; i++)
				seat->devices[i].paused = false;
		}
	}
}

/*
 * Wait up to timeout ms (-1: for ever) for news, and tell the
 * compositor what came: how many things, or -1 and errno.
 */
static int dispatch(struct libseat *seat, int timeout)
{
	struct pollfd p = { seat->epfd, POLLIN, 0 };
	DBusMessage *m;
	uint64_t n;
	int told = 0;

	if (timeout != 0 && poll(&p, 1, timeout) < 0)
		return -1;
	read(seat->efd, &n, sizeof(n));
	if (!dbus_connection_read_write(seat->bus, 0)) {
		seat->say(LIBSEAT_LOG_LEVEL_ERROR, "logind: the system bus is gone");
		errno = ECONNRESET;
		return -1;
	}
	while ((m = dbus_connection_pop_message(seat->bus))) {
		heard(seat, m);
		dbus_message_unref(m);
	}
	if (!seat->told || seat->shown != seat->active) {
		bool was = seat->told && seat->active;
		seat->told = true;
		seat->active = seat->shown;
		if (seat->active && !was)
			seat->listener->enable_seat(seat, seat->userdata), told++;
		else if (!seat->active && was)
			seat->listener->disable_seat(seat, seat->userdata), told++;
	}
	queued(seat);
	return told;
}

static int get_fd(struct libseat *seat)
{
	return seat->epfd;
}

static int switch_session(struct libseat *seat, int session)
{
	dbus_uint32_t vt = session;
	DBusMessage *r = call(seat, SEAT_PATH, LOGIN1 ".Seat", "SwitchTo",
			      DBUS_TYPE_UINT32, &vt, DBUS_TYPE_INVALID);
	if (!r)
		return -1;
	dbus_message_unref(r);
	return 0;
}

/*
 * Open a device of the seat's, through logind: its id, with the file in
 * *fd, which the caller closes after close_device; or -1 and errno.
 * Only while the session is shown (logind says EBUSY else).
 */
static int open_device(struct libseat *seat, const char *path, int *fd)
{
	struct stat st;
	int i = 0, f;

	if (stat(path, &st) < 0)
		st.st_mode = 0;         /* (errno says why) */
	else if (!S_ISCHR(st.st_mode))
		errno = ENODEV;
	if (!S_ISCHR(st.st_mode)) {
		seat->say(LIBSEAT_LOG_LEVEL_ERROR, "%s: %s", path, strerror(errno));
		return -1;
	}
	while (i < MAX_DEVICES && seat->devices[i].used)
		i++;
	if (i == MAX_DEVICES) {
		errno = EMFILE;
		return -1;
	}
	dbus_uint32_t major = major(st.st_rdev), minor = minor(st.st_rdev);
	dbus_bool_t paused;
	DBusMessage *r = call(seat, seat->session, SESSION_IFACE, "TakeDevice",
			      DBUS_TYPE_UINT32, &major, DBUS_TYPE_UINT32, &minor, DBUS_TYPE_INVALID);
	if (!r)
		return -1;
	if (!dbus_message_get_args(r, NULL, DBUS_TYPE_UNIX_FD, &f, DBUS_TYPE_BOOLEAN, &paused,
				   DBUS_TYPE_INVALID)) {
		dbus_message_unref(r);
		errno = EPROTO;
		return -1;
	}
	dbus_message_unref(r);
	fcntl(f, F_SETFL, fcntl(f, F_GETFL) | O_NONBLOCK);      /* (as libseat's own opens) */
	seat->devices[i].used = true;
	seat->devices[i].major = major;
	seat->devices[i].minor = minor;
	seat->say(LIBSEAT_LOG_LEVEL_DEBUG, "%s: device %d, logind's", path, i);
	*fd = f;
	return i;
}

static int close_device(struct libseat *seat, int id)
{
	if (id < 0 || id >= MAX_DEVICES || !seat->devices[id].used) {
		errno = EINVAL;
		return -1;
	}
	dbus_uint32_t major = seat->devices[id].major, minor = seat->devices[id].minor;
	seat->devices[id].used = false;
	DBusMessage *r = call(seat, seat->session, SESSION_IFACE, "ReleaseDevice",
			      DBUS_TYPE_UINT32, &major, DBUS_TYPE_UINT32, &minor, DBUS_TYPE_INVALID);
	if (r)
		dbus_message_unref(r);
	return 0;
}

__attribute__((visibility("default")))
const struct libseat_backend libseat_logind_backend = {
	.version = LIBSEAT_BACKEND_VERSION,
	.open_seat = open_seat,
	.close_seat = close_seat,
	.disable_seat = disable_seat,
	.open_device = open_device,
	.close_device = close_device,
	.switch_session = switch_session,
	.get_fd = get_fd,
	.dispatch = dispatch,
};
