/*
 * evdevtest: the input devices as Linux has them, /dev/input/eventN
 * (servers/evdev), through Linux's interface (<linux/input.h>).
 *
 *   evdevtest          what the devices say they are and have, reads
 *                      and polls with nothing to read, the clock,
 *                      grabbing and revoking.  Prints "evdevtest: N
 *                      failed".
 *   evdevtest watch    reads both devices until Enter or the left
 *                      button goes up (or 10 seconds), then says what
 *                      came: the keys that went down (Linux's codes),
 *                      the motion, the wheel and the left button, and
 *                      whether each packet ended with SYN_REPORT and
 *                      the times were the monotonic clock's.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <linux/input.h>

#define KBD     "/dev/input/event0"
#define MOUSE   "/dev/input/event1"

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		failures++;
}

static bool has(const unsigned long *bits, unsigned bit)
{
	return bits[bit / (8 * sizeof(long))] & (1ul << (bit % (8 * sizeof(long))));
}

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static int checks(void)
{
	struct stat st;
	check("the keyboard is Linux's input device 13:64, root's (anyone's to describe)",
	      stat(KBD, &st) == 0 && S_ISCHR(st.st_mode) && major(st.st_rdev) == 13 &&
	      minor(st.st_rdev) == 64 && (st.st_mode & 0777) == 0644);
	int kbd = open(KBD, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	int mouse = open(MOUSE, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	check("open both", kbd >= 0 && mouse >= 0);
	if (kbd < 0 || mouse < 0)
		goto out;

	int version = 0;
	struct input_id id;
	char name[64] = "";
	check("its version", ioctl(kbd, EVIOCGVERSION, &version) == 0 && version == EV_VERSION);
	check("its id: a virtual device", ioctl(kbd, EVIOCGID, &id) == 0 &&
	      id.bustype == BUS_VIRTUAL);
	int n = ioctl(kbd, EVIOCGNAME(sizeof(name)), name);
	check("its name, with how long it is", n == (int)strlen("Inix keyboard") + 1 &&
	      strcmp(name, "Inix keyboard") == 0);
	check("cut short where asked", ioctl(mouse, EVIOCGNAME(5), name) == 5 &&
	      memcmp(name, "Inix ", 5) == 0);
	check("no unique id", ioctl(kbd, EVIOCGUNIQ(sizeof(name)), name) < 0 && errno == ENOENT);

	unsigned long types[EV_CNT / 64 + 1] = { 0 }, keys[KEY_CNT / 64 + 1] = { 0 };
	unsigned long rels[REL_CNT / 64 + 1] = { 0 }, props[INPUT_PROP_CNT / 64 + 1] = { 1 };
	check("the keyboard has keys, and repeats them",
	      ioctl(kbd, EVIOCGBIT(0, sizeof(types)), types) > 0 && has(types, EV_SYN) &&
	      has(types, EV_KEY) && has(types, EV_REP) && !has(types, EV_REL));
	check("letters, Enter, modifiers; no buttons",
	      ioctl(kbd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) > 0 && has(keys, KEY_A) &&
	      has(keys, KEY_Z) && has(keys, KEY_ENTER) && has(keys, KEY_LEFTSHIFT) &&
	      has(keys, KEY_RIGHTMETA) && has(keys, KEY_F12) && !has(keys, BTN_LEFT));
	unsigned rep[2] = { 0 };
	check("key repeat: 250 ms, then every 33", ioctl(kbd, EVIOCGREP, rep) == 0 &&
	      rep[0] == 250 && rep[1] == 33);
	check("no properties", ioctl(kbd, EVIOCGPROP(sizeof(props)), props) >= 0 && props[0] == 0);
	memset(types, 0, sizeof(types));
	memset(keys, 0, sizeof(keys));
	check("the mouse moves and has buttons",
	      ioctl(mouse, EVIOCGBIT(0, sizeof(types)), types) > 0 && has(types, EV_REL) &&
	      has(types, EV_KEY) && !has(types, EV_REP) &&
	      ioctl(mouse, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) > 0 && has(keys, BTN_LEFT) &&
	      has(keys, BTN_RIGHT) && has(keys, BTN_MIDDLE) && !has(keys, KEY_A));
	check("x, y and the wheel",
	      ioctl(mouse, EVIOCGBIT(EV_REL, sizeof(rels)), rels) > 0 && has(rels, REL_X) &&
	      has(rels, REL_Y) && has(rels, REL_WHEEL) && !has(rels, REL_HWHEEL));
	check("no absolute axes", ioctl(mouse, EVIOCGABS(ABS_X), &(struct input_absinfo){ 0 }) < 0 &&
	      errno == EINVAL);
	memset(keys, 0xff, sizeof(keys));
	check("no key down now", ioctl(kbd, EVIOCGKEY(sizeof(keys)), keys) >= 0 && !has(keys, KEY_A) &&
	      !has(keys, KEY_ENTER));

	struct input_event ev[4];
	struct pollfd pfd = { kbd, POLLIN, 0 };
	check("nothing to read", read(kbd, ev, sizeof(ev)) < 0 && errno == EAGAIN &&
	      poll(&pfd, 1, 0) == 0);
	check("nor a part of an event", read(kbd, ev, 10) < 0 && errno == EINVAL);
	int clock = CLOCK_MONOTONIC;
	check("the clock: monotonic", ioctl(kbd, EVIOCSCLOCKID, &clock) == 0);
	clock = 42;
	check("not one there is not", ioctl(kbd, EVIOCSCLOCKID, &clock) < 0 && errno == EINVAL);

	/* Grabbing: one file at a time. */
	int other = open(KBD, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	check("grabbed", ioctl(kbd, EVIOCGRAB, 1) == 0);
	check("not by two", other >= 0 && ioctl(other, EVIOCGRAB, 1) < 0 && errno == EBUSY);
	check("let go, by the one", ioctl(other, EVIOCGRAB, 0) < 0 && errno == EINVAL &&
	      ioctl(kbd, EVIOCGRAB, 0) == 0 && ioctl(other, EVIOCGRAB, 1) == 0);
	close(other);           /* (and its grab with it) */
	check("a closed file's grab goes", ioctl(kbd, EVIOCGRAB, 1) == 0 &&
	      ioctl(kbd, EVIOCGRAB, 0) == 0);

	/* Revoked: the file is as a device gone. */
	other = open(MOUSE, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	check("revoked", other >= 0 && ioctl(other, EVIOCREVOKE, 0) == 0);
	pfd = (struct pollfd){ other, POLLIN, 0 };
	check("then it reads, polls and asks as gone", read(other, ev, sizeof(ev)) < 0 &&
	      errno == ENODEV && poll(&pfd, 1, 0) == 1 && (pfd.revents & (POLLERR | POLLHUP)) &&
	      ioctl(other, EVIOCGVERSION, &version) < 0 && errno == ENODEV);
	close(other);
	int fresh = open(MOUSE, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	check("another file of it is not", fresh >= 0 && ioctl(fresh, EVIOCGVERSION, &version) == 0);
	close(fresh);
out:
	printf("evdevtest: %d failed\n", failures);
	return failures != 0;
}

/* What comes from both, until Enter or the left button goes up. */
static int watch(void)
{
	struct pollfd pfd[2] = {
		{ open(KBD, O_RDONLY | O_CLOEXEC), POLLIN, 0 },
		{ open(MOUSE, O_RDONLY | O_CLOEXEC), POLLIN, 0 },
	};
	int clock = CLOCK_MONOTONIC;
	if (pfd[0].fd < 0 || pfd[1].fd < 0 || ioctl(pfd[0].fd, EVIOCSCLOCKID, &clock) < 0 ||
	    ioctl(pfd[1].fd, EVIOCSCLOCKID, &clock) < 0) {
		perror("evdevtest");
		return 1;
	}
	printf("watching\n");
	fflush(stdout);

	char typed[512] = "";
	long dx = 0, dy = 0, wheel = 0;
	int downs = 0, ups = 0, unsynced = 0, late = 0;
	bool done = false, pending[2] = { false, false };
	uint64_t deadline = now_ns() + 10000000000ull;
	/* (Done, the packet it was in is read to its end, for a second at most.) */
	while ((!done || pending[0] || pending[1]) && now_ns() < deadline &&
	       poll(pfd, 2, 1000) >= 0) {
		if (done && deadline > now_ns() + 1000000000ull)
			deadline = now_ns() + 1000000000ull;
		for (int d = 0; d < 2; d++) {
			struct input_event ev[64];
			if (!(pfd[d].revents & POLLIN))
				continue;
			ssize_t n = read(pfd[d].fd, ev, sizeof(ev));
			for (ssize_t i = 0; i < n / (ssize_t)sizeof(ev[0]); i++) {
				const struct input_event *e = &ev[i];
				uint64_t t = e->input_event_sec * 1000000000ull + e->input_event_usec * 1000ull;
				if (t > now_ns() || now_ns() - t > 5000000000ull)
					late++;
				if (e->type == EV_SYN && e->code == SYN_REPORT) {
					pending[d] = false;
					continue;
				}
				pending[d] = true;
				if (e->type == EV_KEY && e->code == BTN_LEFT)
					e->value ? downs++ : (ups++, done = true);
				else if (e->type == EV_KEY && e->value == 1)
					snprintf(typed + strlen(typed), sizeof(typed) - strlen(typed),
						 " %u", e->code);
				else if (e->type == EV_KEY && e->code == KEY_ENTER && e->value == 0)
					done = true;
				else if (e->type == EV_REL && e->code == REL_X)
					dx += e->value;
				else if (e->type == EV_REL && e->code == REL_Y)
					dy += e->value;
				else if (e->type == EV_REL && e->code == REL_WHEEL)
					wheel += e->value;
			}
		}
	}
	unsynced = pending[0] + pending[1];
	printf("typed%s\n", typed);
	printf("moved %ld %ld\n", dx, dy);
	printf("wheel %ld\n", wheel);
	printf("left button down %d up %d\n", downs, ups);
	printf("packets %s, times %s\n", unsynced ? "not ended" : "ended",
	       late ? "wrong" : "monotonic");
	return 0;
}

/*
 * As a user: a device's file says what it is (as libudev asks, to tell
 * libinput), and nothing of what it does, which is root's opens' alone.
 */
static int describe(void)
{
	unsigned long types[1] = { 0 }, keys[KEY_CNT / (8 * sizeof(long)) + 1] = { 0 };
	struct input_event ev;
	char name[64] = "";

	int kbd = open(KBD, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	check("a user opens the keyboard's file, read-only", kbd >= 0);
	check("but not to write", open(KBD, O_RDWR | O_CLOEXEC) < 0 && errno == EACCES);
	if (kbd < 0)
		return 1;
	check("its name", ioctl(kbd, EVIOCGNAME(sizeof(name)), name) > 0 &&
	      strcmp(name, "Inix keyboard") == 0);
	check("what it has: keys", ioctl(kbd, EVIOCGBIT(0, sizeof(types)), types) >= 0 &&
	      has(types, EV_KEY));
	check("no events", read(kbd, &ev, sizeof(ev)) < 0 && errno == EACCES);
	check("no keys down", ioctl(kbd, EVIOCGKEY(sizeof(keys)), keys) < 0 && errno == EACCES);
	check("no grab", ioctl(kbd, EVIOCGRAB, 1) < 0 && errno == EACCES);
	close(kbd);
	printf("evdevtest: %d failed\n", failures);
	return failures != 0;
}

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "watch") == 0)
		return watch();
	if (argc > 1 && strcmp(argv[1], "describe") == 0)
		return describe();
	return checks();
}
