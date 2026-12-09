/*
 * Readiness watches, the server's half of poll (see <inix/server.h>).
 *
 * A watch is a poller's request to be notified once: an endpoint, the
 * bits to send it and the events it waits for.  A list per waitable
 * thing; each poller has at most one watch on it, named by the watcher
 * id it chose, so the list is as long as the number of pollers.
 */
#include <errno.h>
#include <sys/epoll.h>
#include <stdlib.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>

struct watch {
	struct watch *next;
	uint64_t watcher;               /* the poller's name for it */
	uint64_t bits;
	int endpoint;
	unsigned events;                /* POLL*, with EPOLLERR and EPOLLHUP */
};

static void drop(struct watch **link)
{
	struct watch *w = *link;
	*link = w->next;
	sys_handle_close(w->endpoint);
	free(w);
}

/* Tell the poller and forget the watch. */
static void fire(struct watch **link)
{
	ipc_notify((*link)->endpoint, (*link)->bits);
	drop(link);
}

long server_poll(struct watchers *ws, struct ipc_msg *req, unsigned ready)
{
	unsigned events = (req->w[0] & 0xffff) | EPOLLERR | EPOLLHUP;
	uint64_t bits = req->w[1], watcher = req->w[2];
	unsigned now = ready & events;

	for (struct watch **link = &ws->first; *link; link = &(*link)->next) {
		if ((*link)->watcher == watcher) {
			drop(link);
			break;
		}
	}
	if (bits && (!now || (req->w[0] & POLL_EDGE))) {
		int ep = server_take_handle(req);
		if (ep < 0)
			return ep;
		struct watch *w = malloc(sizeof(*w));
		if (!w) {
			sys_handle_close(ep);
			return -ENOMEM;
		}
		*w = (struct watch){ ws->first, watcher, bits, ep, events };
		ws->first = w;
	}
	return now;
}

void server_wake(struct watchers *ws, unsigned ready)
{
	struct watch **link = &ws->first;
	while (*link) {
		if ((*link)->events & ready)
			fire(link);
		else
			link = &(*link)->next;
	}
}

void server_unwatch(struct watchers *ws)
{
	while (ws->first)
		fire(&ws->first);       /* (they will find out it is gone) */
}
