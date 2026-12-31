/*
 * evdev: the input devices as Linux has them, so that the programs
 * written for it (libinput, and so Wayland compositors) work unchanged:
 * /dev/input/eventN, each a device whose file reads struct input_event
 * and whose requests (EVIOC*, <linux/input.h>) say what it is and has.
 * See evdev(4).
 *
 * The events are the seat's (seat.c: a monitor session, which sees
 * every device's, whoever has the screen), their codes made Linux's.
 * The seat does not say which device an event is from, so there are
 * two devices, of the kinds libinput tells apart by what they have:
 *
 *   event0   the keyboards: every key, and the device's key repeat
 *   event1   the mice: x and y motion, the wheel, five buttons
 *
 * Each open of one is a client, with a queue of its own; a client that
 * does not read loses its queue and is told (SYN_DROPPED).  A read waits
 * for an event unless the file is non-blocking, and gives whole events
 * only.  As on Linux, every client sees every event, whatever terminal
 * is shown, unless one has grabbed the device (EVIOCGRAB): keeping a
 * session's input to it is for whoever gave it the file, which revokes
 * it (EVIOCREVOKE) when the session's terminal goes from the screen, as
 * logind does.  A revoked file reads and polls as a device gone.
 *
 * The files are root's: a session gets its from root's servers.  Anyone
 * may open one to see what the device is (its name, ids, and what it
 * has: what Linux's /sys tells everyone, and libudev wants for it), but
 * reads its events, or which keys are down, only from root's opens.
 */
#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <linux/input.h>
#include <inix/fs.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "evdev.h"

#define QUEUE_SIZE      512             /* a client's events (a power of two) */
#define NBITS(n)        (((n) + 63) / 64)       /* (bitmaps of longs, as Linux's) */

struct fs_node {
	const char *name;
	uint64_t ino;
	int index;                      /* the device's, -1: the directory */
};

struct device {
	struct fs_node node;
	const char *name;
	struct input_id id;
	uint64_t types[NBITS(EV_CNT)];
	uint64_t keys[NBITS(KEY_CNT)];  /* those it has */
	uint64_t rels[NBITS(REL_CNT)];
	uint64_t down[NBITS(KEY_CNT)];  /* those down now */
	unsigned rep[REP_CNT];          /* key repeat: delay, period (ms) */
	bool changed;                   /* events since the last SYN_REPORT */
	struct client *grab;            /* the only one sent its events, if any */
};

struct event {
	uint64_t ns;                    /* sys_clock() */
	uint16_t type, code;
	int32_t value;
};

struct client {
	struct client *next;
	struct device *dev;
	struct event queue[QUEUE_SIZE];
	unsigned head, tail;            /* added at head, taken at tail */
	uint64_t reader;                /* a read waiting (its token), or 0 */
	size_t reader_max;
	clockid_t clock;                /* of the events' times */
	bool revoked;
	bool describes;                 /* not root's: what the device is, alone */
	struct watchers watchers;
};

static struct fs_node root = { "", 1, -1 };
static struct device devices[2] = {
	{ .node = { "event0", 2, 0 }, .name = "Inix keyboard",
	  .id = { BUS_VIRTUAL, 0, 1, 1 }, .rep = { 250, 33 } },
	{ .node = { "event1", 3, 1 }, .name = "Inix mouse", .id = { BUS_VIRTUAL, 0, 2, 1 } },
};
static struct device *const keyboard = &devices[0], *const mouse = &devices[1];
static struct client *clients;

static void set_bit(uint64_t *map, unsigned bit)
{
	map[bit / 64] |= 1ull << (bit % 64);
}

static bool test_bit(const uint64_t *map, unsigned bit)
{
	return map[bit / 64] & (1ull << (bit % 64));
}

/*
 * The keys of USB HID's keyboard page, by usage, as Linux's: what the
 * seat says, made what Linux programs know.  (0: none.)
 */
static const uint16_t hid_keys[256] = {
	[0x04] = KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J, KEY_K,
	KEY_L, KEY_M, KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W,
	KEY_X, KEY_Y, KEY_Z,
	[0x1e] = KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0,
	[0x28] = KEY_ENTER, KEY_ESC, KEY_BACKSPACE, KEY_TAB, KEY_SPACE, KEY_MINUS, KEY_EQUAL,
	KEY_LEFTBRACE, KEY_RIGHTBRACE, KEY_BACKSLASH,
	[0x32] = KEY_BACKSLASH,         /* (the key left of Enter on ISO keyboards) */
	KEY_SEMICOLON, KEY_APOSTROPHE, KEY_GRAVE, KEY_COMMA, KEY_DOT, KEY_SLASH, KEY_CAPSLOCK,
	[0x3a] = KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6, KEY_F7, KEY_F8, KEY_F9, KEY_F10,
	KEY_F11, KEY_F12,
	[0x46] = KEY_SYSRQ, KEY_SCROLLLOCK, KEY_PAUSE, KEY_INSERT, KEY_HOME, KEY_PAGEUP,
	KEY_DELETE, KEY_END, KEY_PAGEDOWN, KEY_RIGHT, KEY_LEFT, KEY_DOWN, KEY_UP,
	[0x53] = KEY_NUMLOCK, KEY_KPSLASH, KEY_KPASTERISK, KEY_KPMINUS, KEY_KPPLUS, KEY_KPENTER,
	KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6, KEY_KP7, KEY_KP8, KEY_KP9, KEY_KP0,
	KEY_KPDOT, KEY_102ND, KEY_COMPOSE, KEY_POWER, KEY_KPEQUAL,
	[0x68] = KEY_F13, KEY_F14, KEY_F15, KEY_F16, KEY_F17, KEY_F18, KEY_F19, KEY_F20,
	KEY_F21, KEY_F22, KEY_F23, KEY_F24,
	[0x7f] = KEY_MUTE, KEY_VOLUMEUP, KEY_VOLUMEDOWN,
	[0x85] = KEY_KPCOMMA,
	[0x87] = KEY_RO, KEY_KATAKANAHIRAGANA, KEY_YEN, KEY_HENKAN, KEY_MUHENKAN, KEY_KPJPCOMMA,
	[0x90] = KEY_HANGEUL, KEY_HANJA,
	[0xe0] = KEY_LEFTCTRL, KEY_LEFTSHIFT, KEY_LEFTALT, KEY_LEFTMETA, KEY_RIGHTCTRL,
	KEY_RIGHTSHIFT, KEY_RIGHTALT, KEY_RIGHTMETA,
};

static const uint16_t buttons[] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA };

static void devices_init(void)
{
	set_bit(keyboard->types, EV_SYN);
	set_bit(keyboard->types, EV_KEY);
	set_bit(keyboard->types, EV_REP);
	for (unsigned i = 0; i < 256; i++)
		if (hid_keys[i])
			set_bit(keyboard->keys, hid_keys[i]);
	set_bit(mouse->types, EV_SYN);
	set_bit(mouse->types, EV_KEY);
	set_bit(mouse->types, EV_REL);
	for (unsigned i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++)
		set_bit(mouse->keys, buttons[i]);
	set_bit(mouse->rels, REL_X);
	set_bit(mouse->rels, REL_Y);
	set_bit(mouse->rels, REL_WHEEL);
}

/* ------------------------------------------------------------ clients */

static unsigned ready(const struct client *c)
{
	if (c->revoked)
		return EPOLLERR | EPOLLHUP;
	return c->head != c->tail ? EPOLLIN | EPOLLRDNORM : 0;
}

/* An event's time, by the client's clock. */
static struct timeval event_time(const struct client *c, uint64_t ns)
{
	if (c->clock != CLOCK_MONOTONIC && c->clock != CLOCK_BOOTTIME) {
		struct timespec rt, mono;
		clock_gettime(CLOCK_REALTIME, &rt);
		clock_gettime(CLOCK_MONOTONIC, &mono);
		ns += (rt.tv_sec - mono.tv_sec) * 1000000000ll + rt.tv_nsec - mono.tv_nsec;
	}
	return (struct timeval){ ns / 1000000000, ns % 1000000000 / 1000 };
}

/* Take whole events, at most max bytes of them, into out: how many bytes. */
static size_t take(struct client *c, struct input_event *out, size_t max)
{
	size_t n = 0;
	while (c->tail != c->head && (n + 1) * sizeof(*out) <= max) {
		const struct event *e = &c->queue[c->tail++ % QUEUE_SIZE];
		out[n++] = (struct input_event){ event_time(c, e->ns), e->type, e->code, e->value };
	}
	return n * sizeof(*out);
}

/* Answer the read that waits, if there is one and something to read. */
static void answer_reader(struct client *c)
{
	static struct input_event out[IPC_MAX_BULK / sizeof(struct input_event)];
	if (!c->reader || (!c->revoked && c->head == c->tail))
		return;
	if (c->revoked) {
		server_reply(c->reader, -ENODEV, NULL, 0);
	} else {
		size_t n = take(c, out, c->reader_max);
		server_reply(c->reader, n, out, n);   /* (a reader gone: they are lost) */
	}
	c->reader = 0;
}

static void push(struct client *c, uint64_t ns, uint16_t type, uint16_t code, int32_t value)
{
	if (c->head - c->tail == QUEUE_SIZE - 1) {
		/* Full: what it has is lost, and it is told so (as Linux does). */
		c->tail = c->head;
		c->queue[c->head++ % QUEUE_SIZE] = (struct event){ ns, EV_SYN, SYN_DROPPED, 0 };
		return;
	}
	c->queue[c->head++ % QUEUE_SIZE] = (struct event){ ns, type, code, value };
}

/* An event of dev's, for each of its clients (or the one grabbing it). */
static void send(struct device *dev, uint64_t ns, uint16_t type, uint16_t code, int32_t value)
{
	for (struct client *c = clients; c; c = c->next) {
		if (c->dev != dev || c->revoked || c->describes || (dev->grab && dev->grab != c))
			continue;
		push(c, ns, type, code, value);
		if (type == EV_SYN) {
			answer_reader(c);       /* (at the end of a packet: it is whole) */
			server_wake(&c->watchers, ready(c));
		}
	}
}

/* The seat's events: Linux's, each for its device. */
static void from_seat(const struct seat_ev *e)
{
	struct device *dev = e->kind == SK_KEY ? keyboard : mouse;
	uint16_t code;

	switch (e->kind) {
	case SK_SYN:
		for (int i = 0; i < 2; i++)
			if (devices[i].changed) {
				devices[i].changed = false;
				send(&devices[i], e->time, EV_SYN, SYN_REPORT, 0);
			}
		return;
	case SK_DROPPED:
		for (int i = 0; i < 2; i++) {
			devices[i].changed = false;
			send(&devices[i], e->time, EV_SYN, SYN_DROPPED, 0);
		}
		return;
	case SK_KEY:
	case SK_BUTTON:
		if (e->kind == SK_KEY)
			code = e->code < 256 ? hid_keys[e->code] : 0;
		else
			code = e->code < sizeof(buttons) / sizeof(buttons[0]) ? buttons[e->code] : 0;
		if (!code)
			return;                 /* (none Linux has) */
		if (e->value == 0)
			dev->down[code / 64] &= ~(1ull << (code % 64));
		else
			set_bit(dev->down, code);
		send(dev, e->time, EV_KEY, code, e->value);
		break;
	case SK_MOTION:
		send(dev, e->time, EV_REL, e->code ? REL_Y : REL_X, e->value);
		break;
	case SK_WHEEL:
		send(dev, e->time, EV_REL, REL_WHEEL, e->value);
		break;
	}
	dev->changed = true;
}

static void e_notify(void)
{
	struct seat_ev ev[64];
	int n;
	while ((n = seat_fetch(ev, 64)) > 0)
		for (int i = 0; i < n; i++)
			from_seat(&ev[i]);
}

/* ----------------------------------------------------------- requests */

/* A bitmap (bits of them), as much as fits in len bytes: how many bytes went. */
static long bits_out(struct ipc_msg *reply, void *out, size_t len, const uint64_t *map,
		     unsigned bits)
{
	size_t have = NBITS(bits) * 8;
	size_t n = len < have ? len : have;
	memset(out, 0, len);
	if (map)
		memcpy(out, map, n);
	reply->sbuf = out;
	reply->slen = len;              /* (all of it: the C library takes the size it asked) */
	return n;
}

static long string_out(struct ipc_msg *reply, void *out, size_t len, const char *s)
{
	size_t n = strlen(s) + 1;
	if (n > len)
		n = len;
	memset(out, 0, len);
	memcpy(out, s, n);
	reply->sbuf = out;
	reply->slen = len;
	return n;
}

static long grab(struct client *c, long on)
{
	struct device *dev = c->dev;
	if (on) {
		if (dev->grab)
			return -EBUSY;
		dev->grab = c;
	} else {
		if (dev->grab != c)
			return -EINVAL;
		dev->grab = NULL;
	}
	return 0;
}

static void revoke(struct client *c)
{
	c->revoked = true;
	c->tail = c->head;
	if (c->dev->grab == c)
		c->dev->grab = NULL;
	answer_reader(c);
	server_wake(&c->watchers, ready(c));
}

/* Does request r say what the device is, and nothing of what it is doing? */
static bool describing(uint32_t r)
{
	unsigned nr = _IOC_NR(r);
	if (_IOC_DIR(r) == _IOC_READ &&
	    (nr == _IOC_NR(EVIOCGNAME(0)) || nr == _IOC_NR(EVIOCGPHYS(0)) ||
	     nr == _IOC_NR(EVIOCGUNIQ(0)) || nr == _IOC_NR(EVIOCGPROP(0)) ||
	     (nr >= _IOC_NR(EVIOCGBIT(0, 0)) && nr < _IOC_NR(EVIOCGBIT(EV_CNT, 0)))))
		return true;
	return r == EVIOCGVERSION || r == EVIOCGID || r == EVIOCGREP || r == EVIOCGEFFECTS;
}

static long do_ioctl(struct client *c, struct ipc_msg *req, const void *buf,
		     struct ipc_msg *reply)
{
	static uint64_t out[IPC_MAX_BULK / 8];
	uint32_t r = req->w[0];
	size_t size = _IOC_SIZE(r);
	unsigned nr = _IOC_NR(r);
	struct device *dev = c->dev;

	if (_IOC_TYPE(r) != 'E')
		return -ENOTTY;
	if (c->revoked)
		return -ENODEV;
	if (c->describes && !describing(r))
		return -EACCES;
	if (size > sizeof(out) || ((_IOC_DIR(r) & _IOC_WRITE) && req->rlen < size))
		return -EINVAL;
	/* (The two given their int itself: the C library sends them as _IO('E', nr).) */
	if (r == _IO('E', _IOC_NR(EVIOCGRAB)))
		return grab(c, req->w[1]);
	if (r == _IO('E', _IOC_NR(EVIOCREVOKE))) {
		if (req->w[1])
			return -EINVAL;
		revoke(c);
		return 0;
	}
	if (_IOC_DIR(r) == _IOC_READ) {
		switch (nr) {
		case _IOC_NR(EVIOCGNAME(0)):
			return string_out(reply, out, size, dev->name);
		case _IOC_NR(EVIOCGPHYS(0)):
			return string_out(reply, out, size, dev == keyboard ? "seat0/input0" :
								      "seat0/input1");
		case _IOC_NR(EVIOCGUNIQ(0)):
			return -ENOENT;         /* (as Linux, for a device with none) */
		case _IOC_NR(EVIOCGPROP(0)):
			return bits_out(reply, out, size, NULL, INPUT_PROP_CNT);
		case _IOC_NR(EVIOCGKEY(0)):
			return bits_out(reply, out, size, dev->down, KEY_CNT);
		case _IOC_NR(EVIOCGLED(0)):
			return bits_out(reply, out, size, NULL, LED_CNT);
		case _IOC_NR(EVIOCGSND(0)):
			return bits_out(reply, out, size, NULL, SND_CNT);
		case _IOC_NR(EVIOCGSW(0)):
			return bits_out(reply, out, size, NULL, SW_CNT);
		}
		if (nr >= _IOC_NR(EVIOCGBIT(0, 0)) && nr < _IOC_NR(EVIOCGBIT(EV_CNT, 0))) {
			static const unsigned counts[EV_CNT] = {
				[0] = EV_CNT, [EV_KEY] = KEY_CNT, [EV_REL] = REL_CNT,
				[EV_ABS] = ABS_CNT, [EV_MSC] = MSC_CNT, [EV_SW] = SW_CNT,
				[EV_LED] = LED_CNT, [EV_SND] = SND_CNT, [EV_FF] = FF_CNT,
			};
			unsigned ev = nr - _IOC_NR(EVIOCGBIT(0, 0));
			const uint64_t *map = ev == 0 ? dev->types : ev == EV_KEY ? dev->keys :
					      ev == EV_REL ? dev->rels : NULL;
			return counts[ev] ? bits_out(reply, out, size, map, counts[ev]) : -EINVAL;
		}
	}
	int value;
	switch (r) {
	case EVIOCGVERSION:
		value = EV_VERSION;
		memcpy(out, &value, sizeof(value));
		break;
	case EVIOCGID:
		memcpy(out, &dev->id, sizeof(dev->id));
		break;
	case EVIOCGREP:
		if (!test_bit(dev->types, EV_REP))
			return -ENOSYS;
		memcpy(out, dev->rep, sizeof(dev->rep));
		break;
	case EVIOCSREP:
		if (!test_bit(dev->types, EV_REP))
			return -ENOSYS;
		memcpy(dev->rep, buf, sizeof(dev->rep));      /* (kept: the drivers repeat) */
		return 0;
	case EVIOCGEFFECTS:
		value = 0;              /* (no force feedback) */
		memcpy(out, &value, sizeof(value));
		break;
	case EVIOCSCLOCKID: {
		int id = *(const int *)buf;
		if (id != CLOCK_REALTIME && id != CLOCK_MONOTONIC && id != CLOCK_BOOTTIME)
			return -EINVAL;
		c->clock = id;
		return 0;
	}
	default:
		return -EINVAL;         /* (absolute axes, key maps, force feedback, masks) */
	}
	reply->sbuf = out;
	reply->slen = size;
	return 0;
}

static long do_read(struct client *c, struct ipc_msg *req, struct ipc_msg *reply)
{
	static struct input_event out[IPC_MAX_BULK / sizeof(struct input_event)];
	size_t max = req->w[1] < sizeof(out) ? req->w[1] : sizeof(out);
	if (c->revoked)
		return -ENODEV;
	if (max < sizeof(out[0]))
		return -EINVAL;                 /* (whole events only) */
	if (c->head == c->tail) {
		if (req->w[2] & IO_NOWAIT)
			return -EAGAIN;
		if (c->reader)
			return -EBUSY;          /* (one reader at a time) */
		c->reader = req->token;
		c->reader_max = max;
		return SERVER_DEFER;
	}
	size_t n = take(c, out, max);
	reply->sbuf = out;
	reply->slen = n;
	return n;
}

static long e_request(void *state, struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	struct client *c = state;
	switch (IPC_LABEL(req->tag)) {
	case FILE_IOCTL:
		return do_ioctl(c, req, buf, reply);
	case FILE_READ:
		return c->describes ? -EACCES : do_read(c, req, reply);
	case FILE_WRITE:
		/* (Events written to a device: its LEDs, say.  Taken, and dropped.) */
		if (c->revoked)
			return -ENODEV;
		return req->rlen / sizeof(struct input_event) * sizeof(struct input_event);
	case FILE_POLL:
		return server_poll(&c->watchers, req, ready(c));
	default:
		return FS_UNHANDLED;
	}
}

/* ---------------------------------------------------------------- files */

static int e_lookup(const char *path, struct fs_node **node)
{
	if (!*path) {
		*node = &root;
		return 0;
	}
	for (int i = 0; i < 2; i++)
		if (strcmp(path, devices[i].node.name) == 0) {
			*node = &devices[i].node;
			return 0;
		}
	return -ENOENT;
}

static int e_stat(struct fs_node *n, struct stat *st)
{
	bool dir = n->index < 0;
	*st = (struct stat){
		.st_ino = n->ino,
		.st_mode = dir ? S_IFDIR | 0755 : S_IFCHR | 0644,     /* (see the top) */
		.st_nlink = dir ? 2 : 1,
		.st_rdev = dir ? 0 : makedev(13, 64 + n->index),      /* (Linux's numbers) */
	};
	return 0;
}

static ssize_t e_read(struct fs_node *n, off_t off, void *buf, size_t len)
{
	return n->index < 0 ? -EISDIR : -EINVAL;
}

static int e_readdir(struct fs_node *n, uint64_t *cookie, struct fs_dirbuf *b)
{
	static const struct fs_node dot = { ".", 1, -1 }, dotdot = { "..", 1, -1 };
	const struct fs_node *nodes[] = { &dot, &dotdot, &devices[0].node, &devices[1].node };
	for (; *cookie < 4; ++*cookie) {
		const struct fs_node *e = nodes[*cookie];
		if (!fs_dirbuf_add(b, e->ino, e->index < 0 ? DT_DIR : DT_CHR, e->name,
				   strlen(e->name)))
			break;
	}
	return 0;
}

static int e_open(struct fs_node *n, int flags, const struct cred *cr, void **state)
{
	struct client *c = calloc(1, sizeof(*c));
	if (!c)
		return -ENOMEM;
	c->dev = &devices[n->index];
	c->clock = CLOCK_REALTIME;      /* (Linux's, until EVIOCSCLOCKID) */
	c->describes = !cred_is_root(cr);
	c->next = clients;
	clients = c;
	*state = c;
	return 0;
}

static void e_release(void *state)
{
	struct client *c = state;
	if (c->dev->grab == c)
		c->dev->grab = NULL;
	for (struct client **p = &clients; *p; p = &(*p)->next)
		if (*p == c) {
			*p = c->next;
			break;
		}
	server_unwatch(&c->watchers);
	free(c);
}

static const struct fs_ops ops = {
	.lookup = e_lookup,
	.stat = e_stat,
	.read = e_read,
	.readdir = e_readdir,
	.open = e_open,
	.request = e_request,
	.release = e_release,
	.notify = e_notify,
};

int main(void)
{
	openlog(NULL, 0, LOG_DAEMON);
	devices_init();
	if (!seat_attach()) {
		syslog(LOG_ERR, "no session of the seat");
		return 1;
	}
	fs_serve(&ops);
}
