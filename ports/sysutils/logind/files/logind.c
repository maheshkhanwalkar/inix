/*
 * logind: org.freedesktop.login1, the sessions systemd's logind keeps,
 * for desktops written against it (Muffin, Cinnamon), over Inix's seat
 * (libseat).
 *
 * A session is made by CreateSession, as Linux's PAM module asks for one
 * at a login: logind-run asks, for the program it runs.  A graphical one
 * (type wayland or x11) is a session of the seat, made here through
 * libseat, on a virtual terminal of its own (the first free from 5), and
 * shown.  It lasts until the pipe end CreateSession gave closes, that
 * is until its program, and whatever it started, have all exited.
 *
 * Its compositor takes control of it (TakeControl), and is given its
 * devices (TakeDevice): logind opens them through libseat, which makes
 * the files of the graphics cards their master, and hands over the
 * descriptors.  When another terminal is shown, libseat takes the seat
 * (the cards' master dropped, the input files revoked) and the
 * controller is told as Linux's logind tells it: PauseDevice for each
 * device ("force"), and the session's Active false.  When its terminal
 * comes back: ResumeDevice (the input devices opened again) and Active.
 *
 * A controller that answers a pause, as libseat's compositors do (our
 * org.inix.login1.Session's AnswerPauses), is told of the cards first
 * ("pause"), and the seat goes when it has answered them all
 * (PauseDeviceComplete), or a second has gone by: so it never draws
 * without the master, thinking the seat is its.  (Linux's logind takes
 * the master first; Muffin, which never answers, copes.)
 *
 * A session that ends shown keeps its terminal a little longer
 * (parting): one made meanwhile is shown in its place, as greetd makes
 * the user's when its greeter's ends, and the console, which the seat
 * would show again between them, is not.
 *
 * What sd-login (the port's libsystemd) reads is kept in files, as
 * systemd keeps them, in /var/run/systemd: sessions/<id>, users/<uid>
 * and seats/seat0.
 *
 * One seat, seat0.  Only root makes sessions; anyone may look.  Run as
 * root, with the system bus running (dbus-daemon --system).
 */
#define _GNU_SOURCE             /* (pipe2) */
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <glib-unix.h>
#include <libseat.h>

#define BUS_NAME        "org.freedesktop.login1"
#define ROOT_PATH       "/org/freedesktop/login1"
#define SEAT_PATH       ROOT_PATH "/seat/seat0"
#define STATE_DIR       "/var/run/systemd"
#define USER_RUN_DIR    "/var/run/user"
#define MAX_SESSIONS    8
#define MAX_DEVICES     32
#define FIRST_TERMINAL  5               /* (the console has 1 to 4) */
#define LAST_TERMINAL   12
#define PAUSE_MS        1000            /* the longest a controller's answer is waited for */
#define PART_MS         3000            /* how long an ended session's terminal is kept */

static const char introspection[] =
	"<node>"
	" <interface name='org.freedesktop.login1.Manager'>"
	"  <method name='GetSession'><arg type='s' direction='in'/><arg type='o' direction='out'/></method>"
	"  <method name='GetSessionByPID'><arg type='u' direction='in'/><arg type='o' direction='out'/></method>"
	"  <method name='GetSeat'><arg type='s' direction='in'/><arg type='o' direction='out'/></method>"
	"  <method name='ListSessions'><arg type='a(susso)' direction='out'/></method>"
	"  <method name='ListSeats'><arg type='a(so)' direction='out'/></method>"
	"  <method name='CreateSession'>"
	"   <arg type='u' direction='in'/><arg type='u' direction='in'/><arg type='s' direction='in'/>"
	"   <arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/>"
	"   <arg type='s' direction='in'/><arg type='u' direction='in'/><arg type='s' direction='in'/>"
	"   <arg type='s' direction='in'/><arg type='b' direction='in'/><arg type='s' direction='in'/>"
	"   <arg type='s' direction='in'/><arg type='a(sv)' direction='in'/>"
	"   <arg type='s' direction='out'/><arg type='o' direction='out'/><arg type='s' direction='out'/>"
	"   <arg type='h' direction='out'/><arg type='u' direction='out'/><arg type='s' direction='out'/>"
	"   <arg type='u' direction='out'/><arg type='b' direction='out'/>"
	"  </method>"
	"  <method name='ActivateSession'><arg type='s' direction='in'/></method>"
	"  <method name='Inhibit'>"
	"   <arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='s' direction='in'/>"
	"   <arg type='s' direction='in'/><arg type='h' direction='out'/>"
	"  </method>"
	"  <signal name='SessionNew'><arg type='s'/><arg type='o'/></signal>"
	"  <signal name='SessionRemoved'><arg type='s'/><arg type='o'/></signal>"
	"  <signal name='PrepareForSleep'><arg type='b'/></signal>"
	"  <signal name='PrepareForShutdown'><arg type='b'/></signal>"
	" </interface>"
	" <interface name='org.freedesktop.login1.Seat'>"
	"  <method name='SwitchTo'><arg type='u' direction='in'/></method>"
	"  <method name='ActivateSession'><arg type='s' direction='in'/></method>"
	"  <property name='Id' type='s' access='read'/>"
	"  <property name='ActiveSession' type='(so)' access='read'/>"
	"  <property name='CanGraphical' type='b' access='read'/>"
	"  <property name='CanTTY' type='b' access='read'/>"
	"  <property name='Sessions' type='a(so)' access='read'/>"
	" </interface>"
	" <interface name='org.freedesktop.login1.Session'>"
	"  <method name='TakeControl'><arg type='b' direction='in'/></method>"
	"  <method name='ReleaseControl'/>"
	"  <method name='TakeDevice'>"
	"   <arg type='u' direction='in'/><arg type='u' direction='in'/>"
	"   <arg type='h' direction='out'/><arg type='b' direction='out'/>"
	"  </method>"
	"  <method name='ReleaseDevice'><arg type='u' direction='in'/><arg type='u' direction='in'/></method>"
	"  <method name='PauseDeviceComplete'><arg type='u' direction='in'/><arg type='u' direction='in'/></method>"
	"  <method name='Activate'/>"
	"  <method name='SetIdleHint'><arg type='b' direction='in'/></method>"
	"  <method name='SetType'><arg type='s' direction='in'/></method>"
	"  <signal name='PauseDevice'><arg type='u'/><arg type='u'/><arg type='s'/></signal>"
	"  <signal name='ResumeDevice'><arg type='u'/><arg type='u'/><arg type='h'/></signal>"
	"  <signal name='Lock'/>"
	"  <signal name='Unlock'/>"
	"  <property name='Id' type='s' access='read'/>"
	"  <property name='User' type='(uo)' access='read'/>"
	"  <property name='Name' type='s' access='read'/>"
	"  <property name='Seat' type='(so)' access='read'/>"
	"  <property name='VTNr' type='u' access='read'/>"
	"  <property name='Type' type='s' access='read'/>"
	"  <property name='Class' type='s' access='read'/>"
	"  <property name='Service' type='s' access='read'/>"
	"  <property name='Desktop' type='s' access='read'/>"
	"  <property name='Leader' type='u' access='read'/>"
	"  <property name='Remote' type='b' access='read'/>"
	"  <property name='Active' type='b' access='read'/>"
	"  <property name='State' type='s' access='read'/>"
	"  <property name='IdleHint' type='b' access='read'/>"
	" </interface>"
	" <interface name='org.inix.login1.Session'>"
	"  <method name='AnswerPauses'><arg type='b' direction='in'/></method>"
	" </interface>"
	"</node>";

/* A device a session's controller took. */
struct device {
	bool used;
	unsigned major, minor;
	char path[64];
	int id;                         /* libseat's, -1: not open (while the seat is away) */
	int fd;                         /* ours: the controller has a copy */
	bool pausing;                   /* told "pause": its answer awaited */
};

struct session {
	bool used;
	char id[16];
	char path[64];                  /* its object */
	uid_t uid;
	char user[32];
	pid_t leader;
	char type[16], class[16], service[32], desktop[32];
	int vtnr;                       /* 0: none (not graphical) */
	int fifo;                       /* our end of the pipe: its hangup ends the session */
	guint fifo_watch;
	guint object, inix_object;      /* its registrations: logind's interface, ours */
	bool idle;
	struct libseat *seat;           /* (graphical sessions') */
	guint seat_watch;
	bool active;                    /* its terminal is shown: it has the seat */
	char *controller;               /* the unique bus name of its controller, or NULL */
	guint controller_watch;
	bool answers;                   /* it answers a pause (AnswerPauses) */
	bool cards_paused;              /* the seat going: its cards were "pause"d */
	guint pause_timer;              /* waiting for its answers */
	struct device devices[MAX_DEVICES];
};

static GDBusConnection *bus;
static GDBusNodeInfo *info;
static struct session sessions[MAX_SESSIONS];
static unsigned next_session = 1;

/* The seat of a session that ended shown, kept until the next is (parting). */
static struct libseat *parting;
static guint parting_watch, parting_timer;

static void session_end(struct session *s);

/* ------------------------------------------------------------- state files */

/* Write path atomically: through a temporary file renamed over it. */
static void write_file(const char *path, const char *text)
{
	char tmp[256];
	snprintf(tmp, sizeof(tmp), "%s.new", path);
	if (!g_file_set_contents(tmp, text, -1, NULL) || rename(tmp, path) < 0)
		g_warning("%s: %s", path, g_strerror(errno));
}

/* The seat's session that is shown, if one of ours is. */
static struct session *active_session(void)
{
	for (int i = 0; i < MAX_SESSIONS; i++)
		if (sessions[i].used && sessions[i].active)
			return &sessions[i];
	return NULL;
}

/* What sd-login reads of the seat, and of each user with sessions. */
static void write_seat_and_users(void)
{
	struct session *a = active_session();
	GString *ids = g_string_new(NULL), *uids = g_string_new(NULL);
	for (int i = 0; i < MAX_SESSIONS; i++) {
		if (!sessions[i].used)
			continue;
		g_string_append_printf(ids, "%s%s", ids->len ? " " : "", sessions[i].id);
		g_string_append_printf(uids, "%s%u", uids->len ? " " : "", (unsigned)sessions[i].uid);
	}
	char auid[16] = "";
	if (a)
		snprintf(auid, sizeof(auid), "%u", (unsigned)a->uid);
	char *text = g_strdup_printf("IS_SEAT0=1\nCAN_MULTI_SESSION=1\nCAN_TTY=1\nCAN_GRAPHICAL=1\n"
				     "ACTIVE=%s\nACTIVE_UID=%s\nSESSIONS=%s\nUIDS=%s\n",
				     a ? a->id : "", auid, ids->str, uids->str);
	write_file(STATE_DIR "/seats/seat0", text);
	g_free(text);
	g_string_free(ids, TRUE);
	g_string_free(uids, TRUE);

	/* Each user's: their sessions, the graphical one first. */
	for (int i = 0; i < MAX_SESSIONS; i++) {
		if (!sessions[i].used)
			continue;
		uid_t uid = sessions[i].uid;
		GString *all = g_string_new(NULL), *on = g_string_new(NULL);
		const char *display = "";
		for (int j = 0; j < MAX_SESSIONS; j++) {
			if (!sessions[j].used || sessions[j].uid != uid)
				continue;
			g_string_append_printf(all, "%s%s", all->len ? " " : "", sessions[j].id);
			if (sessions[j].active)
				g_string_append_printf(on, "%s%s", on->len ? " " : "", sessions[j].id);
			if (!*display && sessions[j].vtnr)
				display = sessions[j].id;
		}
		char path[128];
		snprintf(path, sizeof(path), STATE_DIR "/users/%u", (unsigned)uid);
		text = g_strdup_printf("NAME=%s\nSTATE=%s\nRUNTIME=" USER_RUN_DIR "/%u\nSESSIONS=%s\n"
				       "ACTIVE_SESSIONS=%s\nONLINE_SESSIONS=%s\nDISPLAY=%s\n",
				       sessions[i].user, on->len ? "active" : "online", (unsigned)uid,
				       all->str, on->str, all->str, display);
		write_file(path, text);
		g_free(text);
		g_string_free(all, TRUE);
		g_string_free(on, TRUE);
	}
}

static void write_session(struct session *s)
{
	char path[128];
	snprintf(path, sizeof(path), STATE_DIR "/sessions/%s", s->id);
	char *text = g_strdup_printf("UID=%u\nUSER=%s\nACTIVE=%d\nIS_DISPLAY=%d\nSTATE=%s\n"
				     "REMOTE=0\nTYPE=%s\nCLASS=%s\nSERVICE=%s\nDESKTOP=%s\n"
				     "SEAT=%s\nVTNR=%d\nLEADER=%d\nIDLE_HINT=%d\n",
				     (unsigned)s->uid, s->user, s->active, s->vtnr != 0,
				     s->active ? "active" : "online", s->type, s->class,
				     s->service, s->desktop, s->vtnr ? "seat0" : "", s->vtnr,
				     (int)s->leader, s->idle);
	write_file(path, text);
	g_free(text);
	write_seat_and_users();
}

/* ---------------------------------------------------------------- helpers */

static struct session *find_session(const char *id)
{
	for (int i = 0; i < MAX_SESSIONS; i++)
		if (sessions[i].used && strcmp(sessions[i].id, id) == 0)
			return &sessions[i];
	return NULL;
}

/* The session pid is in: its own, or that of the nearest parent leading one. */
static struct session *session_of_pid(pid_t pid)
{
	for (int depth = 0; pid > 1 && depth < 64; depth++) {
		for (int i = 0; i < MAX_SESSIONS; i++)
			if (sessions[i].used && sessions[i].leader == pid)
				return &sessions[i];
		char path[64], *text = NULL;
		snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
		if (!g_file_get_contents(path, &text, NULL, NULL))
			return NULL;
		char *p = strstr(text, "\nppid ");
		pid = p ? (pid_t)atoi(p + 6) : 0;
		g_free(text);
	}
	return NULL;
}

/* The bus's word on the sender: its uid, or -1. */
static long sender_uid(const char *sender)
{
	GVariant *r = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
		"org.freedesktop.DBus", "GetConnectionUnixUser", g_variant_new("(s)", sender),
		G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);
	guint32 uid;
	if (!r)
		return -1;
	g_variant_get(r, "(u)", &uid);
	g_variant_unref(r);
	return uid;
}

static void emit(const char *path, const char *iface, const char *name, GVariant *args)
{
	g_dbus_connection_emit_signal(bus, NULL, path, iface, name, args, NULL);
}

static void changed(const char *path, const char *iface, const char *prop, GVariant *value)
{
	GVariantBuilder b;
	g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
	g_variant_builder_add(&b, "{sv}", prop, value);
	emit(path, "org.freedesktop.DBus.Properties", "PropertiesChanged",
	     g_variant_new("(sa{sv}as)", iface, &b, NULL));
}

/* The path of the device numbered major:minor, from the directories its kind is in. */
static bool device_path(unsigned major, unsigned minor, char *path, size_t len)
{
	const char *dir = major == 226 ? "/dev/dri" : major == 13 ? "/dev/input" : NULL;
	GDir *d = dir ? g_dir_open(dir, 0, NULL) : NULL;
	const char *name;
	bool found = false;
	while (d && !found && (name = g_dir_read_name(d))) {
		struct stat st;
		snprintf(path, len, "%s/%s", dir, name);
		found = stat(path, &st) == 0 && S_ISCHR(st.st_mode) &&
			major(st.st_rdev) == major && minor(st.st_rdev) == minor;
	}
	if (d)
		g_dir_close(d);
	return found;
}

/* ------------------------------------------------------------ the seat */

static void device_close(struct session *s, struct device *d)
{
	if (d->id >= 0)
		libseat_close_device(s->seat, d->id);
	if (d->fd >= 0)
		close(d->fd);
	*d = (struct device){ .id = -1, .fd = -1 };
}

static void set_active(struct session *s, bool on)
{
	if (s->active == on)
		return;
	s->active = on;
	write_session(s);
	changed(s->path, "org.freedesktop.login1.Session", "Active", g_variant_new_boolean(on));
	changed(SEAT_PATH, "org.freedesktop.login1.Seat", "ActiveSession",
		on ? g_variant_new("(so)", s->id, s->path) : g_variant_new("(so)", "", "/"));
}

/* Its terminal is shown again: its devices back to its controller. */
static void enable_seat(struct libseat *seat, void *data)
{
	struct session *s = data;
	if (seat != s->seat)
		return;         /* (parting: its session has gone) */
	if (s->pause_timer) {
		/* (Back before the seat went: the cards were paused, and resume.) */
		g_source_remove(s->pause_timer);
		s->pause_timer = 0;
	}
	for (int i = 0; i < MAX_DEVICES; i++) {
		struct device *d = &s->devices[i];
		if (!d->used)
			continue;
		if (d->id < 0) {
			/* (An input device, revoked: a new file.) */
			if (d->fd >= 0)
				close(d->fd);
			d->id = libseat_open_device(s->seat, d->path, &d->fd);
			if (d->id < 0) {
				d->fd = -1;
				continue;
			}
		}
		if (!s->controller)
			continue;
		/* (A signal with a descriptor: a message of our own making.) */
		GUnixFDList *fds = g_unix_fd_list_new();
		g_unix_fd_list_append(fds, d->fd, NULL);
		GDBusMessage *m = g_dbus_message_new_signal(s->path, "org.freedesktop.login1.Session",
							    "ResumeDevice");
		g_dbus_message_set_destination(m, s->controller);
		g_dbus_message_set_body(m, g_variant_new("(uuh)", d->major, d->minor, 0));
		g_dbus_message_set_unix_fd_list(m, fds);
		g_dbus_connection_send_message(bus, m, G_DBUS_SEND_MESSAGE_FLAGS_NONE, NULL, NULL);
		g_object_unref(m);
		g_object_unref(fds);
	}
	set_active(s, true);
}

/*
 * The seat goes, the controller having answered for the cards (or not
 * in time, or not asked): libseat takes the cards' master and revokes
 * the input, and the controller is told of the rest.
 */
static void seat_gone(struct session *s)
{
	if (s->pause_timer)
		g_source_remove(s->pause_timer);
	s->pause_timer = 0;
	libseat_disable_seat(s->seat);
	for (int i = 0; i < MAX_DEVICES; i++) {
		struct device *d = &s->devices[i];
		if (!d->used)
			continue;
		d->pausing = false;
		if (d->major != 226 && d->id >= 0) {
			/* (Revoked: its file reads nothing more.  A new one on the way back.) */
			libseat_close_device(s->seat, d->id);
			d->id = -1;
		}
		if (s->controller && !(d->major == 226 && s->cards_paused))
			emit(s->path, "org.freedesktop.login1.Session", "PauseDevice",
			     g_variant_new("(uus)", d->major, d->minor, "force"));
	}
	set_active(s, false);
}

static gboolean pause_late(void *data)
{
	struct session *s = data;
	s->pause_timer = 0;
	g_message("session %s: its controller did not answer the pause in time", s->id);
	seat_gone(s);
	return G_SOURCE_REMOVE;
}

/*
 * Another terminal is shown: the seat goes, once a controller that
 * answers pauses is done with the cards.
 */
static void disable_seat(struct libseat *seat, void *data)
{
	struct session *s = data;
	if (seat != s->seat) {
		libseat_disable_seat(seat);     /* (parting: nothing to pause) */
		return;
	}
	s->cards_paused = false;
	for (int i = 0; i < MAX_DEVICES && s->controller && s->answers; i++) {
		struct device *d = &s->devices[i];
		if (d->used && d->major == 226 && d->id >= 0) {
			emit(s->path, "org.freedesktop.login1.Session", "PauseDevice",
			     g_variant_new("(uus)", d->major, d->minor, "pause"));
			d->pausing = s->cards_paused = true;
		}
	}
	if (s->cards_paused)
		s->pause_timer = g_timeout_add(PAUSE_MS, pause_late, s);
	else
		seat_gone(s);
}

static const struct libseat_seat_listener seat_listener = { enable_seat, disable_seat };

static gboolean seat_ready(int fd, GIOCondition cond, void *data)
{
	struct session *s = data;
	(void)fd;
	(void)cond;
	if (libseat_dispatch(s->seat, 0) < 0)
		g_warning("session %s: the seat: %s", s->id, g_strerror(errno));
	return G_SOURCE_CONTINUE;
}

/* The parting seat closed: the seat shows what it shows, or (if it was
 * still shown) the terminal shown before it. */
static void parting_close(void)
{
	if (!parting)
		return;
	g_source_remove(parting_watch);
	if (parting_timer)
		g_source_remove(parting_timer);
	libseat_close_seat(parting);
	parting = NULL;
	parting_watch = parting_timer = 0;
}

static gboolean parting_ready(int fd, GIOCondition cond, void *data)
{
	(void)fd;
	(void)cond;
	(void)data;
	libseat_dispatch(parting, 0);
	return G_SOURCE_CONTINUE;
}

static gboolean parting_late(void *data)
{
	(void)data;
	parting_timer = 0;
	parting_close();
	return G_SOURCE_REMOVE;
}

/* A shown session's seat, its session gone, kept for the next (PART_MS). */
static void part(struct libseat *seat)
{
	parting_close();
	parting = seat;
	parting_watch = g_unix_fd_add(libseat_get_fd(seat), G_IO_IN, parting_ready, NULL);
	parting_timer = g_timeout_add(PART_MS, parting_late, NULL);
}

/*
 * A session of the seat for s, on the first terminal free from 5 (or
 * the one asked for), shown in place of a parting one: 0, or an errno.
 */
static int seat_open(struct session *s, int want)
{
	int first = want ? want : FIRST_TERMINAL, last = want ? want : LAST_TERMINAL;
	libseat_set_log_level(LIBSEAT_LOG_LEVEL_SILENT);       /* (busy ones are no news) */
	for (int t = first; t <= last && !s->seat; t++) {
		char vt[8];
		snprintf(vt, sizeof(vt), "%d", t);
		setenv("XDG_VTNR", vt, 1);      /* (libseat's choice) */
		if ((s->seat = libseat_open_seat(&seat_listener, s)))
			s->vtnr = t;
		else if (errno != EBUSY)
			break;
	}
	unsetenv("XDG_VTNR");
	libseat_set_log_level(LIBSEAT_LOG_LEVEL_ERROR);
	if (!s->seat)
		return errno ? errno : EBUSY;
	s->seat_watch = g_unix_fd_add(libseat_get_fd(s->seat), G_IO_IN, seat_ready, s);
	libseat_dispatch(s->seat, 0);   /* (shown: it has the seat) */
	parting_close();
	return 0;
}

/* ------------------------------------------------------------- control */

static void release_control(struct session *s)
{
	if (s->pause_timer)
		seat_gone(s);           /* (no answer is coming) */
	s->answers = false;
	for (int i = 0; i < MAX_DEVICES; i++)
		if (s->devices[i].used)
			device_close(s, &s->devices[i]);
	if (s->controller_watch)
		g_bus_unwatch_name(s->controller_watch);
	s->controller_watch = 0;
	g_clear_pointer(&s->controller, g_free);
}

static void controller_gone(GDBusConnection *c, const char *name, void *data)
{
	(void)c;
	(void)name;
	release_control(data);
}

/* ------------------------------------------------------------ sessions */

static void session_method(GDBusConnection *c, const char *sender, const char *path,
			   const char *iface, const char *method, GVariant *args,
			   GDBusMethodInvocation *inv, void *data)
{
	struct session *s = data;
	(void)c;
	(void)path;
	(void)iface;

	if (strcmp(method, "Activate") == 0) {
		if (s->seat && libseat_switch_session(s->seat, s->vtnr) < 0)
			g_dbus_method_invocation_return_error(inv, G_IO_ERROR, G_IO_ERROR_FAILED,
				"%s", g_strerror(errno));
		else
			g_dbus_method_invocation_return_value(inv, NULL);
		return;
	}
	if (strcmp(method, "SetIdleHint") == 0) {
		g_variant_get(args, "(b)", &s->idle);
		write_session(s);
		g_dbus_method_invocation_return_value(inv, NULL);
		return;
	}
	if (strcmp(method, "SetType") == 0) {
		const char *type;
		g_variant_get(args, "(&s)", &type);
		g_strlcpy(s->type, type, sizeof(s->type));
		write_session(s);
		g_dbus_method_invocation_return_value(inv, NULL);
		return;
	}

	/* The rest are the controller's, who must be the session's user (or root). */
	long uid = sender_uid(sender);
	if (uid != 0 && uid != (long)s->uid) {
		g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.AccessDenied",
			"not the session's");
		return;
	}
	if (strcmp(method, "TakeControl") == 0) {
		gboolean force;
		g_variant_get(args, "(b)", &force);
		if (!s->seat) {
			g_dbus_method_invocation_return_error(inv, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
				"session %s is not graphical", s->id);
			return;
		}
		if (s->controller && strcmp(s->controller, sender) != 0) {
			if (!force) {
				g_dbus_method_invocation_return_dbus_error(inv,
					"org.freedesktop.login1.DeviceIsTaken", "the session has a controller");
				return;
			}
			release_control(s);
		}
		if (!s->controller) {
			s->controller = g_strdup(sender);
			s->controller_watch = g_bus_watch_name_on_connection(bus, sender,
				G_BUS_NAME_WATCHER_FLAGS_NONE, NULL, controller_gone, s, NULL);
		}
		g_dbus_method_invocation_return_value(inv, NULL);
		return;
	}

	/* The rest are the controller's alone. */
	if (!s->controller || strcmp(s->controller, sender) != 0) {
		g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.login1.NotInControl",
			"not the session's controller");
		return;
	}
	if (strcmp(method, "ReleaseControl") == 0) {
		release_control(s);
		g_dbus_method_invocation_return_value(inv, NULL);
		return;
	}
	if (strcmp(method, "AnswerPauses") == 0) {
		gboolean answers;
		g_variant_get(args, "(b)", &answers);
		s->answers = answers;
		g_dbus_method_invocation_return_value(inv, NULL);
		return;
	}
	guint32 major, minor;
	g_variant_get(args, "(uu)", &major, &minor);
	struct device *d = NULL, *free_one = NULL;
	for (int i = 0; i < MAX_DEVICES; i++) {
		if (s->devices[i].used && s->devices[i].major == major && s->devices[i].minor == minor)
			d = &s->devices[i];
		else if (!s->devices[i].used && !free_one)
			free_one = &s->devices[i];
	}
	if (strcmp(method, "TakeDevice") == 0) {
		char dpath[64];
		if (d) {
			g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.login1.DeviceIsTaken",
				"taken already");
			return;
		}
		if (!free_one || !device_path(major, minor, dpath, sizeof(dpath))) {
			g_dbus_method_invocation_return_error(inv, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
				"no device %u:%u", major, minor);
			return;
		}
		d = free_one;
		*d = (struct device){ .used = true, .major = major, .minor = minor, .id = -1, .fd = -1 };
		g_strlcpy(d->path, dpath, sizeof(d->path));
		if (s->active && (d->id = libseat_open_device(s->seat, dpath, &d->fd)) < 0) {
			int e = errno;
			*d = (struct device){ .id = -1, .fd = -1 };
			g_dbus_method_invocation_return_error(inv, G_IO_ERROR, g_io_error_from_errno(e),
				"%s: %s", dpath, g_strerror(e));
			return;
		}
		if (d->fd < 0) {
			/* (Not shown: opened when it is.) */
			*d = (struct device){ .id = -1, .fd = -1 };
			g_dbus_method_invocation_return_error(inv, G_IO_ERROR, G_IO_ERROR_BUSY,
				"session %s is not shown", s->id);
			return;
		}
		GUnixFDList *fds = g_unix_fd_list_new();
		int h = g_unix_fd_list_append(fds, d->fd, NULL);
		g_dbus_method_invocation_return_value_with_unix_fd_list(inv,
			g_variant_new("(hb)", h, !s->active), fds);
		g_object_unref(fds);
		return;
	}
	if (strcmp(method, "ReleaseDevice") == 0 || strcmp(method, "PauseDeviceComplete") == 0) {
		if (!d) {
			g_dbus_method_invocation_return_error(inv, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
				"device %u:%u not taken", major, minor);
			return;
		}
		g_dbus_method_invocation_return_value(inv, NULL);
		if (method[0] == 'R')
			device_close(s, d);
		else
			d->pausing = false;
		/* (The seat goes when every card paused has been answered for, or let go.) */
		bool more = false;
		for (int i = 0; i < MAX_DEVICES; i++)
			more |= s->devices[i].used && s->devices[i].pausing;
		if (!more && s->pause_timer)
			seat_gone(s);
		return;
	}
	g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD,
		"no method %s", method);
}

static GVariant *session_property(GDBusConnection *c, const char *sender, const char *path,
				  const char *iface, const char *prop, GError **error, void *data)
{
	struct session *s = data;
	(void)c;
	(void)sender;
	(void)path;
	(void)iface;
	if (strcmp(prop, "Id") == 0)
		return g_variant_new_string(s->id);
	if (strcmp(prop, "User") == 0) {
		char user[64];
		snprintf(user, sizeof(user), ROOT_PATH "/user/_%u", (unsigned)s->uid);
		return g_variant_new("(uo)", (guint32)s->uid, user);
	}
	if (strcmp(prop, "Name") == 0)
		return g_variant_new_string(s->user);
	if (strcmp(prop, "Seat") == 0)
		return s->vtnr ? g_variant_new("(so)", "seat0", SEAT_PATH) : g_variant_new("(so)", "", "/");
	if (strcmp(prop, "VTNr") == 0)
		return g_variant_new_uint32(s->vtnr);
	if (strcmp(prop, "Type") == 0)
		return g_variant_new_string(s->type);
	if (strcmp(prop, "Class") == 0)
		return g_variant_new_string(s->class);
	if (strcmp(prop, "Service") == 0)
		return g_variant_new_string(s->service);
	if (strcmp(prop, "Desktop") == 0)
		return g_variant_new_string(s->desktop);
	if (strcmp(prop, "Leader") == 0)
		return g_variant_new_uint32(s->leader);
	if (strcmp(prop, "Remote") == 0)
		return g_variant_new_boolean(FALSE);
	if (strcmp(prop, "Active") == 0)
		return g_variant_new_boolean(s->active);
	if (strcmp(prop, "State") == 0)
		return g_variant_new_string(s->active ? "active" : "online");
	if (strcmp(prop, "IdleHint") == 0)
		return g_variant_new_boolean(s->idle);
	g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "no property %s", prop);
	return NULL;
}

static const GDBusInterfaceVTable session_vtable = { session_method, session_property, NULL, { 0 } };

/* Its pipe closed: everything holding the other end has gone. */
static gboolean session_hangup(int fd, GIOCondition cond, void *data)
{
	(void)fd;
	(void)cond;
	struct session *s = data;
	s->fifo_watch = 0;
	session_end(s);
	return G_SOURCE_REMOVE;
}

static void session_end(struct session *s)
{
	char path[128];
	release_control(s);
	if (s->fifo_watch)
		g_source_remove(s->fifo_watch);
	if (s->fifo >= 0)
		close(s->fifo);
	if (s->seat_watch)
		g_source_remove(s->seat_watch);
	if (s->seat && s->active)
		part(s->seat);
	else if (s->seat)
		libseat_close_seat(s->seat);
	if (s->object)
		g_dbus_connection_unregister_object(bus, s->object);
	if (s->inix_object)
		g_dbus_connection_unregister_object(bus, s->inix_object);
	snprintf(path, sizeof(path), STATE_DIR "/sessions/%s", s->id);
	unlink(path);
	emit(ROOT_PATH, "org.freedesktop.login1.Manager", "SessionRemoved",
	     g_variant_new("(so)", s->id, s->path));
	bool was_active = s->active;
	uid_t uid = s->uid;
	*s = (struct session){ 0 };
	if (was_active)
		changed(SEAT_PATH, "org.freedesktop.login1.Seat", "ActiveSession",
			g_variant_new("(so)", "", "/"));
	bool more = false;
	for (int i = 0; i < MAX_SESSIONS; i++)
		more |= sessions[i].used && sessions[i].uid == uid;
	if (!more) {
		snprintf(path, sizeof(path), STATE_DIR "/users/%u", (unsigned)uid);
		unlink(path);
	}
	write_seat_and_users();
}

/* The user's runtime directory, theirs alone ($XDG_RUNTIME_DIR). */
static void runtime_dir(uid_t uid, gid_t gid, char *path, size_t len)
{
	snprintf(path, len, USER_RUN_DIR "/%u", (unsigned)uid);
	mkdir(USER_RUN_DIR, 0755);
	if (mkdir(path, 0700) == 0 || errno == EEXIST) {
		chown(path, uid, gid);
		chmod(path, 0700);
	}
}

static void create_session(const char *sender, GVariant *args, GDBusMethodInvocation *inv)
{
	guint32 uid, pid, vtnr;
	const char *service, *type, *class, *desktop, *seat, *tty, *display, *ruser, *rhost;
	gboolean remote;
	GVariantIter *props;
	g_variant_get(args, "(uu&s&s&s&s&su&s&sb&s&sa(sv))", &uid, &pid, &service, &type, &class,
		      &desktop, &seat, &vtnr, &tty, &display, &remote, &ruser, &rhost, &props);
	g_variant_iter_free(props);

	if (sender_uid(sender) != 0) {
		g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.AccessDenied",
			"only root makes sessions");
		return;
	}
	struct session *s = session_of_pid(pid);
	if (s) {
		/* (Already in one: that one, as logind says.) */
		g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.login1.SessionBusy",
			"already in a session");
		return;
	}
	for (int i = 0; i < MAX_SESSIONS && !s; i++)
		if (!sessions[i].used)
			s = &sessions[i];
	struct passwd *pw = getpwuid(uid);
	if (!s || !pw) {
		g_dbus_method_invocation_return_error(inv, G_IO_ERROR, s ? G_IO_ERROR_NOT_FOUND :
			G_IO_ERROR_TOO_MANY_LINKS, s ? "no user %u" : "too many sessions", uid);
		return;
	}
	*s = (struct session){ .used = true, .uid = uid, .leader = pid, .fifo = -1 };
	snprintf(s->id, sizeof(s->id), "c%u", next_session++);
	snprintf(s->path, sizeof(s->path), ROOT_PATH "/session/%s", s->id);
	g_strlcpy(s->user, pw->pw_name, sizeof(s->user));
	g_strlcpy(s->type, *type ? type : "unspecified", sizeof(s->type));
	g_strlcpy(s->class, *class ? class : "user", sizeof(s->class));
	g_strlcpy(s->service, service, sizeof(s->service));
	g_strlcpy(s->desktop, desktop, sizeof(s->desktop));

	int err = 0, p[2] = { -1, -1 };
	if (strcmp(s->type, "wayland") == 0 || strcmp(s->type, "x11") == 0 ||
	    strcmp(s->type, "mir") == 0)
		err = seat_open(s, vtnr);
	if (!err && pipe2(p, O_CLOEXEC) < 0)
		err = errno;
	if (err) {
		if (s->seat_watch)
			g_source_remove(s->seat_watch);
		if (s->seat)
			libseat_close_seat(s->seat);
		*s = (struct session){ 0 };
		g_dbus_method_invocation_return_error(inv, G_IO_ERROR, g_io_error_from_errno(err),
			"no session: %s", g_strerror(err));
		return;
	}
	s->fifo = p[0];
	s->fifo_watch = g_unix_fd_add(p[0], G_IO_HUP | G_IO_ERR, session_hangup, s);
	s->object = g_dbus_connection_register_object(bus, s->path,
		g_dbus_node_info_lookup_interface(info, "org.freedesktop.login1.Session"),
		&session_vtable, s, NULL, NULL);
	s->inix_object = g_dbus_connection_register_object(bus, s->path,
		g_dbus_node_info_lookup_interface(info, "org.inix.login1.Session"),
		&session_vtable, s, NULL, NULL);

	char run[64];
	runtime_dir(uid, pw->pw_gid, run, sizeof(run));
	write_session(s);
	emit(ROOT_PATH, "org.freedesktop.login1.Manager", "SessionNew",
	     g_variant_new("(so)", s->id, s->path));

	GUnixFDList *fds = g_unix_fd_list_new();
	int h = g_unix_fd_list_append(fds, p[1], NULL);
	close(p[1]);
	g_dbus_method_invocation_return_value_with_unix_fd_list(inv,
		g_variant_new("(sosh" "usub)", s->id, s->path, run, h, uid,
			      s->vtnr ? "seat0" : "", (guint32)s->vtnr, FALSE), fds);
	g_object_unref(fds);
}

/* ------------------------------------------------------- the manager */

/* An inhibitor lasts while the other end of its pipe is open. */
static gboolean inhibitor_gone(int fd, GIOCondition cond, void *data)
{
	(void)cond;
	(void)data;
	close(fd);
	return G_SOURCE_REMOVE;
}

static GVariant *session_list(bool seat_form)
{
	GVariantBuilder b;
	g_variant_builder_init(&b, seat_form ? G_VARIANT_TYPE("a(so)") : G_VARIANT_TYPE("a(susso)"));
	for (int i = 0; i < MAX_SESSIONS; i++) {
		struct session *s = &sessions[i];
		if (!s->used)
			continue;
		if (seat_form)
			g_variant_builder_add(&b, "(so)", s->id, s->path);
		else
			g_variant_builder_add(&b, "(susso)", s->id, (guint32)s->uid, s->user,
					      s->vtnr ? "seat0" : "", s->path);
	}
	return g_variant_builder_end(&b);
}

static void manager_method(GDBusConnection *c, const char *sender, const char *path,
			   const char *iface, const char *method, GVariant *args,
			   GDBusMethodInvocation *inv, void *data)
{
	(void)c;
	(void)path;
	(void)data;
	bool seat = strcmp(iface, "org.freedesktop.login1.Seat") == 0;

	if (strcmp(method, "CreateSession") == 0) {
		create_session(sender, args, inv);
		return;
	}
	if (strcmp(method, "GetSession") == 0 || strcmp(method, "ActivateSession") == 0) {
		const char *id;
		g_variant_get(args, "(&s)", &id);
		struct session *s = find_session(id);
		if (!s) {
			g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.login1.NoSuchSession",
				"no such session");
		} else if (method[0] == 'G') {
			g_dbus_method_invocation_return_value(inv, g_variant_new("(o)", s->path));
		} else {
			if (s->seat)
				libseat_switch_session(s->seat, s->vtnr);
			g_dbus_method_invocation_return_value(inv, NULL);
		}
		return;
	}
	if (strcmp(method, "GetSessionByPID") == 0) {
		guint32 pid;
		g_variant_get(args, "(u)", &pid);
		struct session *s = session_of_pid(pid);
		if (s)
			g_dbus_method_invocation_return_value(inv, g_variant_new("(o)", s->path));
		else
			g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.login1.NoSessionForPID",
				"no session for the process");
		return;
	}
	if (strcmp(method, "GetSeat") == 0) {
		const char *id;
		g_variant_get(args, "(&s)", &id);
		if (strcmp(id, "seat0") == 0 || strcmp(id, "auto") == 0)
			g_dbus_method_invocation_return_value(inv, g_variant_new("(o)", SEAT_PATH));
		else
			g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.login1.NoSuchSeat",
				"no such seat");
		return;
	}
	if (strcmp(method, "ListSessions") == 0) {
		g_dbus_method_invocation_return_value(inv, g_variant_new_tuple(&(GVariant *){ session_list(false) }, 1));
		return;
	}
	if (strcmp(method, "ListSeats") == 0) {
		g_dbus_method_invocation_return_value(inv, g_variant_new_parsed("([('seat0', objectpath '" SEAT_PATH "')],)"));
		return;
	}
	if (strcmp(method, "Inhibit") == 0) {
		int p[2];
		if (pipe2(p, O_CLOEXEC) < 0) {
			g_dbus_method_invocation_return_error(inv, G_IO_ERROR, g_io_error_from_errno(errno),
				"%s", g_strerror(errno));
			return;
		}
		g_unix_fd_add(p[0], G_IO_HUP | G_IO_ERR, inhibitor_gone, NULL);
		GUnixFDList *fds = g_unix_fd_list_new();
		int h = g_unix_fd_list_append(fds, p[1], NULL);
		close(p[1]);
		g_dbus_method_invocation_return_value_with_unix_fd_list(inv, g_variant_new("(h)", h), fds);
		g_object_unref(fds);
		return;
	}
	if (seat && strcmp(method, "SwitchTo") == 0) {
		guint32 vt;
		g_variant_get(args, "(u)", &vt);
		struct session *any = NULL;
		for (int i = 0; i < MAX_SESSIONS && !any; i++)
			if (sessions[i].used && sessions[i].seat)
				any = &sessions[i];
		/* (The seat's sessions may each show any terminal.) */
		if (!any || libseat_switch_session(any->seat, vt) < 0)
			g_dbus_method_invocation_return_error(inv, G_IO_ERROR, G_IO_ERROR_FAILED,
				"terminal %u: %s", vt, any ? g_strerror(errno) : "no session to switch from");
		else
			g_dbus_method_invocation_return_value(inv, NULL);
		return;
	}
	g_dbus_method_invocation_return_error(inv, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD,
		"no method %s", method);
}

static GVariant *seat_property(GDBusConnection *c, const char *sender, const char *path,
			       const char *iface, const char *prop, GError **error, void *data)
{
	(void)c;
	(void)sender;
	(void)path;
	(void)iface;
	(void)data;
	struct session *a = active_session();
	if (strcmp(prop, "Id") == 0)
		return g_variant_new_string("seat0");
	if (strcmp(prop, "ActiveSession") == 0)
		return a ? g_variant_new("(so)", a->id, a->path) : g_variant_new("(so)", "", "/");
	if (strcmp(prop, "CanGraphical") == 0 || strcmp(prop, "CanTTY") == 0)
		return g_variant_new_boolean(TRUE);
	if (strcmp(prop, "Sessions") == 0)
		return session_list(true);
	g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "no property %s", prop);
	return NULL;
}

static const GDBusInterfaceVTable manager_vtable = { manager_method, NULL, NULL, { 0 } };
static const GDBusInterfaceVTable seat_vtable = { manager_method, seat_property, NULL, { 0 } };

static void bus_acquired(GDBusConnection *c, const char *name, void *data)
{
	(void)name;
	(void)data;
	bus = c;
	g_dbus_connection_register_object(c, ROOT_PATH,
		g_dbus_node_info_lookup_interface(info, "org.freedesktop.login1.Manager"),
		&manager_vtable, NULL, NULL, NULL);
	g_dbus_connection_register_object(c, SEAT_PATH,
		g_dbus_node_info_lookup_interface(info, "org.freedesktop.login1.Seat"),
		&seat_vtable, NULL, NULL, NULL);
}

static void name_lost(GDBusConnection *c, const char *name, void *data)
{
	(void)data;
	g_printerr("logind: %s %s\n", c ? "could not own" : "no system bus for", name);
	exit(1);
}

/* (The state files of sessions a logind before us made are stale.) */
static void clean_state(void)
{
	const char *dirs[] = { STATE_DIR "/sessions", STATE_DIR "/users", STATE_DIR "/seats" };
	mkdir("/var/run", 0755);
	mkdir(STATE_DIR, 0755);
	for (size_t i = 0; i < G_N_ELEMENTS(dirs); i++) {
		GDir *d = g_dir_open(dirs[i], 0, NULL);
		const char *name;
		while (d && (name = g_dir_read_name(d))) {
			char *p = g_build_filename(dirs[i], name, NULL);
			unlink(p);
			g_free(p);
		}
		if (d)
			g_dir_close(d);
		mkdir(dirs[i], 0755);
	}
}

int main(int argc, char **argv)
{
	(void)argv;
	if (argc > 1) {
		g_printerr("usage: logind\n");
		return 2;
	}
	if (getuid() != 0) {
		g_printerr("logind: root's\n");
		return 1;
	}
	for (int i = 0; i < MAX_SESSIONS; i++)
		sessions[i].fifo = -1;
	clean_state();
	write_seat_and_users();
	info = g_dbus_node_info_new_for_xml(introspection, NULL);
	g_bus_own_name(G_BUS_TYPE_SYSTEM, BUS_NAME, G_BUS_NAME_OWNER_FLAGS_NONE, bus_acquired,
		       NULL, name_lost, NULL, NULL);
	g_main_loop_run(g_main_loop_new(NULL, FALSE));
	return 0;
}
