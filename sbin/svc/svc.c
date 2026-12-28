/*
 * svc: the services svcd keeps running (/etc/svc.conf).
 *
 *	svc [status [name]]     how they are
 *	svc start name          start one stopped
 *	svc stop name           stop one (until started, or the next boot)
 *	svc restart name
 *	svc reload              read /etc/svc.conf again
 *
 * All but status are root's.  svcd answers with the text to print.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>

static const struct {
	const char *verb;
	unsigned label;
	bool named;             /* takes a service's name */
} verbs[] = {
	{ "status", SVC_STATUS, false },
	{ "start", SVC_START, true },
	{ "stop", SVC_STOP, true },
	{ "restart", SVC_RESTART, true },
	{ "reload", SVC_RELOAD, false },
};

static int usage(void)
{
	fprintf(stderr, "usage: svc [status [name]]\n"
		"       svc start|stop|restart name\n"
		"       svc reload\n");
	return 2;
}

int main(int argc, char **argv)
{
	static char out[16 * 1024];
	const char *verb = argc > 1 ? argv[1] : "status", *name = argc > 2 ? argv[2] : "";
	size_t i;

	for (i = 0; i < sizeof(verbs) / sizeof(verbs[0]); i++)
		if (strcmp(verbs[i].verb, verb) == 0)
			break;
	if (i == sizeof(verbs) / sizeof(verbs[0]) || argc > 3 ||
	    (verbs[i].named && argc != 3) || (!verbs[i].named && verbs[i].label != SVC_STATUS && argc > 2))
		return usage();

	int cache = 0, h = ns_service(&cache, "svc", false);
	if (h < 0) {
		fprintf(stderr, "svc: svcd is not running\n");
		return 1;
	}
	struct ipc_msg m = { .tag = verbs[i].label, .sbuf = name, .slen = strlen(name) };
	long r = ipc_rpc_str(h, &m, out, sizeof(out));
	fputs(out, stdout);
	if (r == -ESRCH)
		fprintf(stderr, "svc: %s: no such service\n", name);
	else if (r == -EPERM)
		fprintf(stderr, "svc: only root may do that\n");
	else if (r < 0)
		fprintf(stderr, "svc: %s\n", strerror(-r));
	return r < 0;
}
