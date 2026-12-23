/*
 * inputtest: watch the seat's devices (a monitor session, so root only).
 *
 *   inputtest [seconds]
 *
 * Takes events until the left mouse button goes up, or for 10 seconds,
 * and then says what came: how far the mouse moved, the wheel, the
 * buttons, and how many keys went down.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inix/input.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>

int main(int argc, char **argv)
{
	int seat = ns_lookup("seat", false), ep = sys_endpoint_create();
	uint64_t deadline = sys_clock() + (argc > 1 ? atoi(argv[1]) : 10) * 1000000000ull;
	struct ipc_msg m = { .tag = SEAT_SESSION, .w = { 0, 0 } };
	if (seat < 0 || ep < 0 || ipc_rpc(seat, &m) < 0 || !(m.tag & IPC_TAG_HANDLE)) {
		fprintf(stderr, "inputtest: no monitor session (root only)\n");
		return 1;
	}
	int session = m.w[3], notify = sys_handle_dup(ep, 1);
	m = (struct ipc_msg){ .tag = SEAT_ATTACH | IPC_TAG_HANDLE, .w = { 1, 0, 0, notify } };
	if (ipc_rpc(session, &m) < 0)
		return 1;
	printf("watching\n");
	fflush(stdout);

	long dx = 0, dy = 0, wheel = 0, keys = 0, syns = 0;
	int downs = 0, ups = 0;
	bool done = false;
	while (!done) {
		struct ipc_msg n = { 0 };
		if (ipc_recv_until(ep, deadline, &n) < 0)
			break;
		static struct input_event ev[128];
		long k;
		do {
			m = (struct ipc_msg){ .tag = SEAT_FETCH, .rbuf = ev, .rmax = sizeof(ev) };
			k = ipc_rpc(session, &m);
			for (long i = 0; i < k; i++) {
				struct input_event *e = &ev[i];
				if (e->type == EV_REL && e->code == REL_X)
					dx += e->value;
				else if (e->type == EV_REL && e->code == REL_Y)
					dy += e->value;
				else if (e->type == EV_REL && e->code == REL_WHEEL)
					wheel += e->value;
				else if (e->type == EV_SYN)
					syns++;
				else if (e->type == EV_KEY && e->code == BTN_LEFT && e->value == 1)
					downs++;
				else if (e->type == EV_KEY && e->code == BTN_LEFT && e->value == 0)
					ups++, done = true;
				else if (e->type == EV_KEY && e->code < BTN_LEFT && e->value == 1)
					keys++;
			}
		} while (k == (long)(sizeof(ev) / sizeof(ev[0])));
	}
	printf("moved %ld %ld\n", dx, dy);
	printf("wheel %ld\n", wheel);
	printf("left button down %d up %d\n", downs, ups);
	printf("keys %ld, packets %ld\n", keys, syns);
	return 0;
}
