/*
 * seat: the input devices, and which session has them.
 *
 * Input drivers send their events here (SEAT_EVENTS, <inix/input.h>),
 * and the seat passes them on to the session whose virtual terminal is
 * on the screen.  A session is a program that draws the whole screen
 * and takes the input while it does: the console (terminals 1 to 4).
 * Each owns a range of terminal numbers, given when init
 * makes it (SEAT_SESSION, root only), and is told when one of its
 * terminals is shown (SEAT_ACTIVE) and when none is any more
 * (SEAT_INACTIVE): it draws only in between.
 *
 * Ctrl-Alt-F1 to F12 show terminal 1 to 12, whoever has the input: the
 * seat takes those keys itself.  A session may also ask for a terminal
 * to be shown (SEAT_ACTIVATE): the console does, for Alt-F1..., and so
 * may root, on the service handle.
 *
 * The seat never waits for a session.  Events queue for it, and it is
 * sent a notification (SEAT_ATTACH says which), on which it comes and
 * takes them (SEAT_FETCH).  If its queue filled, the newest were lost,
 * and what it takes next begins with SEAT_DROPPED.  When the screen changes hands, the keys
 * held down go up for the session that had it and down for the one
 * that has it now, so each knows which modifiers are held.
 *
 * The keymap (keymap(5)) is kept here, one for every session: root sets
 * it (SEAT_KEYMAP), and each session is told and fetches it.
 *
 * A monitor (a session without terminals) is sent every device's
 * events, whoever has the input: evdev is one.  A quiet session is told
 * when its terminals are shown and when not, and nothing else: a
 * graphical one (libseat's), whose input comes from evdev.
 *
 * A session lasts while a handle to it does (a watched badge): when the
 * last goes, as its program exits, its terminals are free again, and if
 * one was shown, the terminal shown before it is shown again.
 */
#include <errno.h>
#include <string.h>
#include <inix/input.h>
#include <inix/ipc.h>
#include <inix/kbd.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>

#define MAX_SESSIONS    8
#define MAX_TERMINALS   12
#define QUEUE_SIZE      512             /* events (a power of two) */
#define BADGE_DRIVER    2
#define BADGE_SESSION   16              /* + the session's index, + its generation << 16 */

struct session {
	bool used;
	bool quiet;                     /* told of the screen alone */
	uint32_t gen;                   /* counts the times the slot was used */
	int first, count;               /* its terminals; count 0: a monitor */
	int notify;                     /* its endpoint, -1: not attached */
	uint64_t bits;
	struct input_event queue[QUEUE_SIZE];
	unsigned head, tail;            /* taken at tail, added at head */
	bool lost;                      /* the queue overflowed */
};

static struct session sessions[MAX_SESSIONS];
static struct session *active;          /* the one with the input */
static int shown;                       /* its terminal on the screen, 0: none */
static int back;                        /* the one shown before another session's */
static int endpoint;
static uint32_t down[(KEY_MAX + 31) / 32];      /* keys and buttons down */
static char keymap[32768];                      /* its text; none: US */
static size_t keymap_len;

static bool is_down(unsigned code)
{
	return down[code / 32] & (1u << (code % 32));
}

static void queue(struct session *s, uint16_t type, uint16_t code, int32_t value)
{
	if (s->quiet && type != EV_SEAT)
		return;
	if (s->head - s->tail == QUEUE_SIZE) {
		s->lost = true;                 /* (too slow: forget the newest) */
		return;
	}
	s->queue[s->head++ % QUEUE_SIZE] = (struct input_event){ sys_clock(), type, code, value };
}

/* Tell the sessions that have events waiting. */
static void notify_all(void)
{
	for (int i = 0; i < MAX_SESSIONS; i++) {
		struct session *s = &sessions[i];
		if (s->used && s->notify >= 0 && s->head != s->tail &&
		    ipc_notify(s->notify, s->bits) < 0) {
			sys_handle_close(s->notify);    /* gone */
			s->notify = -1;
		}
	}
}

/* The session that has terminal t, or NULL. */
static struct session *owner(int t)
{
	for (int i = 0; i < MAX_SESSIONS; i++) {
		struct session *s = &sessions[i];
		if (s->used && s->count && t >= s->first && t < s->first + s->count)
			return s;
	}
	return NULL;
}

/* Show terminal t: its session gets the input, with the keys held now. */
static int activate(int t)
{
	struct session *s = owner(t);
	if (!s)
		return -ENXIO;
	if (s != active) {
		if (active) {
			for (unsigned c = 1; c < KEY_MAX; c++)
				if (is_down(c))
					queue(active, EV_KEY, c, 0);
			queue(active, EV_SYN, 0, 0);
			queue(active, EV_SEAT, SEAT_INACTIVE, 0);
		}
		queue(s, EV_SEAT, SEAT_ACTIVE, t);
		for (unsigned c = 1; c < KEY_MAX; c++)
			if (is_down(c))
				queue(s, EV_KEY, c, 1);
		queue(s, EV_SYN, 0, 0);
		back = shown;
	} else if (t != shown) {
		queue(s, EV_SEAT, SEAT_ACTIVE, t);
	}
	active = s;
	shown = t;
	notify_all();
	return 0;
}

/* Ctrl-Alt-Fn: the seat's own keys. */
static bool switch_key(const struct input_event *e)
{
	bool ctrl = is_down(KEY_LEFTCTRL) || is_down(KEY_RIGHTCTRL);
	bool alt = is_down(KEY_LEFTALT) || is_down(KEY_RIGHTALT);
	if (e->type != EV_KEY || e->code < KEY_F1 || e->code > KEY_F12 || !ctrl || !alt)
		return false;
	if (e->value == 1)
		activate(e->code - KEY_F1 + 1);
	return true;    /* (not passed on, nor its release) */
}

static long driver_events(const struct input_event *ev, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		const struct input_event *e = &ev[i];
		if (e->type == EV_KEY && (e->code == 0 || e->code >= KEY_MAX))
			continue;
		if (e->type == EV_KEY) {
			if (e->value)
				down[e->code / 32] |= 1u << (e->code % 32);
			else
				down[e->code / 32] &= ~(1u << (e->code % 32));
		}
		for (int j = 0; j < MAX_SESSIONS; j++)
			if (sessions[j].used && !sessions[j].count)
				queue(&sessions[j], e->type, e->code, e->value);
		if (switch_key(e))
			continue;
		if (active && e->type != EV_SEAT)
			queue(active, e->type, e->code, e->value);
	}
	notify_all();
	return 0;
}

static long session_request(struct session *s, struct ipc_msg *req, struct ipc_msg *reply)
{
	static struct input_event out[IPC_MAX_BULK / sizeof(struct input_event)];

	switch (IPC_LABEL(req->tag)) {
	case SEAT_ATTACH: {
		int h = server_take_handle(req);
		if (h < 0)
			return h;
		if (s->notify >= 0)
			sys_handle_close(s->notify);
		s->notify = h;
		s->bits = req->w[0];
		/* The first session to come has the screen. */
		if (!active && s->count)
			activate(s->first);
		notify_all();
		return 0;
	}
	case SEAT_FETCH: {
		size_t max = req->rmax / sizeof(out[0]), n = 0;
		if (max > sizeof(out) / sizeof(out[0]))
			max = sizeof(out) / sizeof(out[0]);
		if (s->lost && max > 0)
			out[n++] = (struct input_event){ sys_clock(), EV_SEAT, SEAT_DROPPED, 0 };
		while (n < max && s->tail != s->head)
			out[n++] = s->queue[s->tail++ % QUEUE_SIZE];
		s->lost = false;
		reply->sbuf = out;
		reply->slen = n * sizeof(out[0]);
		return n;
	}
	case SEAT_ACTIVATE:
		return activate(req->w[0]);
	case SEAT_GET_KEYMAP:
		reply->sbuf = keymap;
		reply->slen = keymap_len;
		return 0;
	}
	return -ENOSYS;
}

/* Is the caller root?  (Notifications have no caller.) */
static bool from_root(const struct ipc_msg *req)
{
	struct cred cr;
	return req->token && sys_ipc_cred(req->token, &cr) >= 0 && cred_is_root(&cr);
}

static long service_request(struct ipc_msg *req, const void *buf, struct ipc_msg *reply)
{
	int h;

	switch (IPC_LABEL(req->tag)) {
	case SEAT_DRIVER:
		h = sys_handle_dup(endpoint, BADGE_DRIVER);
		break;
	case SEAT_SESSION: {
		uint64_t first = req->w[0], count = req->w[1];
		if (count && (first < 1 || count > MAX_TERMINALS || first + count > MAX_TERMINALS + 1))
			return -EINVAL;
		for (int t = first; count && t < (int)(first + count); t++)
			if (owner(t))
				return -EBUSY;
		int i = 0;
		while (i < MAX_SESSIONS && sessions[i].used)
			i++;
		if (i == MAX_SESSIONS)
			return -ENOSPC;
		uint32_t gen = sessions[i].gen + 1;
		h = sys_handle_dup_watched(endpoint, BADGE_SESSION + i + ((uint64_t)gen << 16));
		if (h < 0)
			return h;
		sessions[i] = (struct session){ .used = true, .gen = gen, .first = first,
						.count = count, .quiet = req->w[2] & SEAT_QUIET,
						.notify = -1 };
		break;
	}
	case SEAT_KEYMAP: {
		static struct kbd_map m;
		const char *why;
		int line = kbd_parse(&m, buf, req->rlen, &why);
		if (line || req->rlen > sizeof(keymap)) {
			reply->w[1] = line;
			return -EINVAL;
		}
		memcpy(keymap, buf, req->rlen);
		keymap_len = req->rlen;
		for (int i = 0; i < MAX_SESSIONS; i++)
			if (sessions[i].used && sessions[i].count)
				queue(&sessions[i], EV_SEAT, SEAT_KEYMAP_CHANGED, 0);
		notify_all();
		return 0;
	}
	case SEAT_ACTIVATE:
		return activate(req->w[0]);
	default:
		return -ENOSYS;
	}
	if (h < 0)
		return h;
	reply->tag = IPC_TAG_HANDLE;
	reply->w[3] = h;
	return 0;
}

/* The session a badge names, or NULL (one ended since). */
static struct session *session_of(uint64_t badge)
{
	uint64_t i = (badge & 0xffff) - BADGE_SESSION;
	if ((badge & 0xffff) < BADGE_SESSION || i >= MAX_SESSIONS || !sessions[i].used ||
	    badge >> 16 != sessions[i].gen)
		return NULL;
	return &sessions[i];
}

/*
 * The sessions nobody holds any more: their programs are gone.  If one
 * had the screen, the terminal shown before it is shown again, or else
 * the first any session has.
 */
static void released(void)
{
	uint64_t badge;
	while (sys_badge_released(endpoint, &badge) == 0) {
		struct session *s = session_of(badge);
		if (!s)
			continue;
		if (s->notify >= 0)
			sys_handle_close(s->notify);
		s->used = false;
		if (s != active)
			continue;
		active = NULL;
		shown = 0;
		if (back && activate(back) == 0)
			continue;
		for (int t = 1; t <= MAX_TERMINALS; t++)
			if (activate(t) == 0)
				break;
	}
}

static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY) {
		if (req->w[0] & IPC_NOTIFY_RELEASED)
			released();
		return 0;
	}
	if (req->badge == BADGE_SERVICE)
		return from_root(req) ? service_request(req, buf, reply) : -EPERM;
	if (req->badge == BADGE_DRIVER) {
		if (IPC_LABEL(req->tag) != SEAT_EVENTS)
			return -ENOSYS;
		return driver_events(buf, req->rlen / sizeof(struct input_event));
	}
	struct session *s = session_of(req->badge);
	return s ? session_request(s, req, reply) : -EBADF;
}

int main(void)
{
	static struct input_event buf[IPC_MAX_BULK / sizeof(struct input_event)];
	endpoint = sys_endpoint_create();
	if (endpoint < 0)
		return 1;
	server_announce(endpoint);
	server_run(endpoint, buf, sizeof(buf), request);
}
