/* Clients of the authentication server (see <inix/auth.h>). */
#include <errno.h>
#include <string.h>
#include <inix/auth.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include "../gen/fd.h"

#define MAX_FIELD 256

/* Send up to three strings, '\0'-separated (up to the first NULL). */
static long call(uint32_t label, const char *a, const char *b, const char *c)
{
	static int auth;
	char buf[3 * MAX_FIELD];
	const char *fields[] = { a, b, c };
	size_t len = 0;

	if (!auth) {
		int h = ns_lookup("auth", false);
		if (h < 0)
			return h;
		auth = h;
	}
	for (int i = 0; i < 3 && fields[i]; i++) {
		size_t n = strlen(fields[i]);
		if (n >= MAX_FIELD)
			return -ENAMETOOLONG;
		memcpy(buf + len, fields[i], n + 1);
		len += n + 1;
	}
	struct ipc_msg m = { .tag = label, .sbuf = buf, .slen = len };
	long r = ipc_rpc(auth, &m);
	explicit_bzero(buf, sizeof(buf));
	return r;
}

int auth_become(const char *user, const char *password)
{
	return __seterr(call(AUTH_BECOME, user, password, NULL));
}

int auth_sudo(const char *user, const char *password)
{
	return __seterr(call(AUTH_SUDO, user, password, NULL));
}

int auth_passwd(const char *user, const char *old, const char *new)
{
	return __seterr(call(AUTH_PASSWD, user, new, old));
}
