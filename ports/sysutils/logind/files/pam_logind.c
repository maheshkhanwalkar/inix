/*
 * pam_logind: a login's session of logind's, as Linux's pam_systemd
 * makes one: for a login screen (greetd), whose sessions are then the
 * desktop's.  See pam_logind(8).
 *
 * Opening the session asks logind for one (CreateSession), the user's,
 * led by this process: of the type, class and desktop the program put
 * in PAM's environment (XDG_SESSION_TYPE, XDG_SESSION_CLASS,
 * XDG_SESSION_DESKTOP; the type else the module's type=, else "tty"),
 * on the seat and terminal it says (XDG_SEAT, XDG_VTNR: logind's choice
 * if none).  What logind says goes into PAM's environment, for the
 * program to give the session: XDG_SESSION_ID, XDG_RUNTIME_DIR, and
 * XDG_SEAT and XDG_VTNR for a session of the seat.
 *
 * The session lasts while its pipe's end does, which logind gave us:
 * ours is kept open across exec, so the session's programs have it,
 * and closed when PAM is done with this login (pam_end).
 */
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <dbus/dbus.h>
#include <security/pam_modules.h>
#include <security/pam_appl.h>
#include <security/openpam.h>

#define DATA_FD "pam_logind.fd"

/* PAM's environment's name, or the empty string. */
static const char *env(pam_handle_t *pamh, const char *name)
{
	const char *v = pam_getenv(pamh, name);
	return v ? v : "";
}

static const char *item(pam_handle_t *pamh, int type)
{
	const void *v = NULL;
	return pam_get_item(pamh, type, &v) == PAM_SUCCESS && v ? v : "";
}

static void close_fd(pam_handle_t *pamh, void *data, int status)
{
	(void)pamh;
	(void)status;
	close((int)(intptr_t)data);
}

static int putenvf(pam_handle_t *pamh, const char *name, const char *value)
{
	char buf[256];
	snprintf(buf, sizeof(buf), "%s=%s", name, value);
	return pam_putenv(pamh, buf);
}

PAM_EXTERN int
pam_sm_open_session(pam_handle_t *pamh, int flags, int argc, const char *argv[])
{
	const char *user, *type = env(pamh, "XDG_SESSION_TYPE"), *opt;
	struct passwd *pw;
	int r;

	(void)flags;
	(void)argc;
	(void)argv;
	if ((r = pam_get_user(pamh, &user, NULL)) != PAM_SUCCESS)
		return r;
	if (!(pw = getpwnam(user)))
		return PAM_USER_UNKNOWN;
	if (!*type)
		type = (opt = openpam_get_option(pamh, "type")) ? opt : "tty";

	dbus_uint32_t uid = pw->pw_uid, pid = getpid(), vtnr = atoi(env(pamh, "XDG_VTNR"));
	const char *service = item(pamh, PAM_SERVICE), *class = env(pamh, "XDG_SESSION_CLASS");
	const char *desktop = env(pamh, "XDG_SESSION_DESKTOP"), *seat = env(pamh, "XDG_SEAT");
	const char *tty = item(pamh, PAM_TTY), *display = "", *ruser = item(pamh, PAM_RUSER);
	const char *rhost = item(pamh, PAM_RHOST);
	dbus_bool_t remote = *rhost != '\0';

	DBusError err;
	dbus_error_init(&err);
	DBusConnection *bus = dbus_bus_get_private(DBUS_BUS_SYSTEM, &err);
	DBusMessage *m = NULL, *reply = NULL;
	r = PAM_SESSION_ERR;
	if (!bus)
		goto out;
	dbus_connection_set_exit_on_disconnect(bus, FALSE);
	m = dbus_message_new_method_call("org.freedesktop.login1", "/org/freedesktop/login1",
					 "org.freedesktop.login1.Manager", "CreateSession");
	DBusMessageIter it, props;
	if (!m)
		goto out;
	if (!dbus_message_append_args(m, DBUS_TYPE_UINT32, &uid, DBUS_TYPE_UINT32, &pid,
				      DBUS_TYPE_STRING, &service, DBUS_TYPE_STRING, &type,
				      DBUS_TYPE_STRING, &class, DBUS_TYPE_STRING, &desktop,
				      DBUS_TYPE_STRING, &seat, DBUS_TYPE_UINT32, &vtnr,
				      DBUS_TYPE_STRING, &tty, DBUS_TYPE_STRING, &display,
				      DBUS_TYPE_BOOLEAN, &remote, DBUS_TYPE_STRING, &ruser,
				      DBUS_TYPE_STRING, &rhost, DBUS_TYPE_INVALID))
		goto out;
	dbus_message_iter_init_append(m, &it);          /* (after them: the properties, none) */
	if (!dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "(sv)", &props) ||
	    !dbus_message_iter_close_container(&it, &props))
		goto out;
	if (!(reply = dbus_connection_send_with_reply_and_block(bus, m, -1, &err)))
		goto out;

	const char *id, *path, *run, *got_seat;
	dbus_uint32_t got_uid, got_vtnr;
	dbus_bool_t existing;
	int fd;
	if (!dbus_message_get_args(reply, &err, DBUS_TYPE_STRING, &id, DBUS_TYPE_OBJECT_PATH, &path,
				   DBUS_TYPE_STRING, &run, DBUS_TYPE_UNIX_FD, &fd,
				   DBUS_TYPE_UINT32, &got_uid, DBUS_TYPE_STRING, &got_seat,
				   DBUS_TYPE_UINT32, &got_vtnr, DBUS_TYPE_BOOLEAN, &existing,
				   DBUS_TYPE_INVALID))
		goto out;
	/* (The session's programs keep it: the session is theirs.) */
	fcntl(fd, F_SETFD, 0);
	if (pam_set_data(pamh, DATA_FD, (void *)(intptr_t)fd, close_fd) != PAM_SUCCESS) {
		close(fd);
		goto out;
	}
	char vt[16];
	snprintf(vt, sizeof(vt), "%u", (unsigned)got_vtnr);
	r = putenvf(pamh, "XDG_SESSION_ID", id);
	if (r == PAM_SUCCESS)
		r = putenvf(pamh, "XDG_RUNTIME_DIR", run);
	if (r == PAM_SUCCESS)
		r = putenvf(pamh, "XDG_SESSION_TYPE", type);
	if (r == PAM_SUCCESS && *got_seat) {
		r = putenvf(pamh, "XDG_SEAT", got_seat);
		if (r == PAM_SUCCESS)
			r = putenvf(pamh, "XDG_VTNR", vt);
	}

out:
	if (dbus_error_is_set(&err)) {
		openlog("pam_logind", LOG_PID, LOG_AUTH);
		syslog(LOG_ERR, "no session for %s: %s", user, err.message);
		closelog();
		dbus_error_free(&err);
	}
	if (reply)
		dbus_message_unref(reply);
	if (m)
		dbus_message_unref(m);
	if (bus) {
		dbus_connection_close(bus);
		dbus_connection_unref(bus);
	}
	return r;
}

/* (The session ends when its pipe's ends have all closed: ours with pam_end.) */
PAM_EXTERN int
pam_sm_close_session(pam_handle_t *pamh, int flags, int argc, const char *argv[])
{
	(void)pamh;
	(void)flags;
	(void)argc;
	(void)argv;
	return PAM_SUCCESS;
}

PAM_MODULE_ENTRY("pam_logind");
