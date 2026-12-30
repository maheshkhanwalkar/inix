/*
 * logind-run: run a program in a session of its own, which logind makes
 * (CreateSession), as Linux's PAM module asks at a login: a graphical
 * one (-t wayland, the default, or x11) on a virtual terminal of its
 * own, which is shown.  The program is given the session's environment
 * (XDG_SESSION_ID, XDG_SESSION_TYPE, XDG_SEAT, XDG_VTNR, and
 * XDG_RUNTIME_DIR), and the descriptor whose closing ends the session:
 * when the program, and whatever it started, have all exited.
 *
 *	logind-run [-t type] [-d desktop] program [argument ...]
 *
 * Root's, as logind makes sessions only for root.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>

static void usage(void)
{
	fprintf(stderr, "usage: logind-run [-t type] [-d desktop] program [argument ...]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	const char *type = "wayland", *desktop = "";
	GError *error = NULL;
	int c;

	while ((c = getopt(argc, argv, "+t:d:")) != -1) {
		if (c == 't')
			type = optarg;
		else if (c == 'd')
			desktop = optarg;
		else
			usage();
	}
	if (optind == argc)
		usage();

	GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
	if (!bus) {
		fprintf(stderr, "logind-run: the system bus: %s\n", error->message);
		return 1;
	}
	GUnixFDList *fds = NULL;
	GVariantBuilder props;
	g_variant_builder_init(&props, G_VARIANT_TYPE("a(sv)"));
	GVariant *r = g_dbus_connection_call_with_unix_fd_list_sync(bus, "org.freedesktop.login1",
		"/org/freedesktop/login1", "org.freedesktop.login1.Manager", "CreateSession",
		g_variant_new("(uusssssussbssa(sv))", (guint32)getuid(), (guint32)getpid(),
			      "logind-run", type, "user", desktop, "seat0", 0, "", "", FALSE,
			      "", "", &props),
		G_VARIANT_TYPE("(soshusub)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, &fds, NULL, &error);
	if (!r) {
		fprintf(stderr, "logind-run: no session: %s\n", error->message);
		return 1;
	}
	const char *id, *path, *run, *seat;
	gint32 h;
	guint32 uid, vtnr;
	gboolean existing;
	g_variant_get(r, "(&s&o&shu&sub)", &id, &path, &run, &h, &uid, &seat, &vtnr, &existing);
	(void)path;
	(void)uid;
	(void)existing;
	int fifo = g_unix_fd_list_get(fds, h, &error);
	if (fifo < 0) {
		fprintf(stderr, "logind-run: %s\n", error->message);
		return 1;
	}
	fcntl(fifo, F_SETFD, 0);        /* (the program keeps it: the session is its) */

	char vt[16];
	snprintf(vt, sizeof(vt), "%u", vtnr);
	setenv("XDG_SESSION_ID", id, 1);
	setenv("XDG_SESSION_TYPE", type, 1);
	setenv("XDG_SESSION_CLASS", "user", 1);
	if (*desktop)
		setenv("XDG_SESSION_DESKTOP", desktop, 1);
	if (*seat) {
		setenv("XDG_SEAT", seat, 1);
		setenv("XDG_VTNR", vt, 1);
	}
	setenv("XDG_RUNTIME_DIR", run, 1);       /* (the session's, as PAM's module sets it) */
	g_object_unref(fds);
	g_dbus_connection_close_sync(bus, NULL, NULL);

	execvp(argv[optind], argv + optind);
	fprintf(stderr, "logind-run: %s: %s\n", argv[optind], strerror(errno));
	return 127;
}
