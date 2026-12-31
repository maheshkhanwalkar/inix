/*
 * <libseat_backend.h>: a backend of libseat's, a seat other than the
 * seat server's, in a library of its own that libseat.so.1 loads.
 *
 * The seat server makes sessions for root alone.  A compositor run as a
 * user, in a session of logind's (a login screen's, a desktop's), has
 * its devices from logind instead, as on Linux: libseat-logind.so.1,
 * the logind port's (sysutils/logind), asks for them.  libseat loads it
 * (dlopen) for a user with $XDG_SESSION_ID, or whoever says
 * LIBSEAT_BACKEND=logind; LIBSEAT_BACKEND=builtin keeps the seat
 * server's.
 *
 * The library names its backend LIBSEAT_LOGIND_BACKEND, and each seat it
 * opens begins with it:
 *
 *	struct libseat { const struct libseat_backend *backend; ... };
 *
 * which is how libseat's calls find whose seat it is.  The calls are
 * libseat's own (<libseat.h>), but for open_seat, given libseat's log
 * to write to; libseat_seat_name is always "seat0".
 */
#ifndef _LIBSEAT_BACKEND_H_
#define _LIBSEAT_BACKEND_H_

#include "libseat.h"              /* (beside us, in the SDK too) */

#define LIBSEAT_BACKEND_VERSION 1
#define LIBSEAT_LOGIND_LIBRARY  "libseat-logind.so.1"
#define LIBSEAT_LOGIND_BACKEND  "libseat_logind_backend"

typedef void (*libseat_say_func)(enum libseat_log_level level, const char *fmt, ...);

struct libseat_backend {
	int version;                    /* LIBSEAT_BACKEND_VERSION */
	struct libseat *(*open_seat)(const struct libseat_seat_listener *listener,
				     void *userdata, libseat_say_func say);
	int (*close_seat)(struct libseat *seat);
	int (*disable_seat)(struct libseat *seat);
	int (*open_device)(struct libseat *seat, const char *path, int *fd);
	int (*close_device)(struct libseat *seat, int device_id);
	int (*switch_session)(struct libseat *seat, int session);
	int (*get_fd)(struct libseat *seat);
	int (*dispatch)(struct libseat *seat, int timeout);
};

#endif
