/*
 * evdev's side of the seat: a monitor session, which is sent every
 * device's events whoever has the screen (servers/seat).  The seat
 * notifies an endpoint of ours when it has some; a thread waits there,
 * and has libfs call notify with the requests (fs_notify), which takes
 * them (SEAT_FETCH) and passes them on.
 */
#include <inix/fs.h>
#include <inix/input.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/thread.h>
#include "evdev.h"

static int session = -1;                /* our session of the seat, from init */
static int notified = -1;               /* the endpoint the seat notifies */

static void waiter(void *arg)
{
	(void)arg;
	for (;;) {
		struct ipc_msg m = { 0 };
		if (ipc_recv(notified, &m) >= 0)
			fs_notify();
	}
}

bool seat_attach(void)
{
	if ((session = startup_handle("seat")) < 0 || (notified = sys_endpoint_create()) < 0)
		return false;
	int h = sys_handle_dup(notified, 0);
	struct ipc_msg m = { .tag = SEAT_ATTACH | IPC_TAG_HANDLE, .w = { 1, 0, 0, h } };
	return h >= 0 && ipc_rpc(session, &m) >= 0 && thread_create(waiter, NULL, 16384) >= 0;
}

/* The seat's events, as ours: how many (those Linux has not are left out). */
static int convert(const struct input_event *in, long n, struct seat_ev *ev)
{
	int out = 0;
	for (long i = 0; i < n; i++) {
		const struct input_event *e = &in[i];
		struct seat_ev *o = &ev[out];
		*o = (struct seat_ev){ .time = e->time, .code = e->code, .value = e->value };
		if (e->type == EV_SYN)
			o->kind = SK_SYN;
		else if (e->type == EV_KEY && e->code >= BTN_LEFT && e->code <= BTN_EXTRA)
			o->kind = SK_BUTTON, o->code = e->code - BTN_LEFT;
		else if (e->type == EV_KEY && e->code < BTN_LEFT)
			o->kind = SK_KEY;
		else if (e->type == EV_REL && (e->code == REL_X || e->code == REL_Y))
			o->kind = SK_MOTION, o->code = e->code == REL_Y;
		else if (e->type == EV_REL && e->code == REL_WHEEL)
			o->kind = SK_WHEEL;
		else if (e->type == EV_SEAT && e->code == SEAT_DROPPED)
			o->kind = SK_DROPPED;
		else
			continue;               /* (nothing Linux has) */
		out++;
	}
	return out;
}

int seat_fetch(struct seat_ev *ev, int max)
{
	static struct input_event in[64];
	int out = 0;
	long n;

	/* (Until some are Linux's, or there are none.) */
	do {
		struct ipc_msg m = { .tag = SEAT_FETCH, .rbuf = in,
				     .rmax = (max < 64 ? max : 64) * sizeof(in[0]) };
		n = ipc_rpc(session, &m);
		out = convert(in, n, ev);
	} while (out == 0 && n > 0);
	return out;
}
