/*
 * alsatest: the sound card, /dev/snd (drivers/hda), through Linux's ALSA
 * interface (<sound/asound.h>, its ioctls as alsa-lib makes them).
 *
 *   alsatest               the control device (the card, its elements,
 *                          the volume and its dB scale, events of a
 *                          change), the playback device (the
 *                          parameters refined and set, a buffer filled
 *                          until it is full, one opener at a time), and
 *                          the card as libudev says it (PipeWire's way
 *                          of finding it).
 *                          Prints "alsatest: N failed".
 *   alsatest play secs     a tone of 1 kHz for secs, written (WRITEI),
 *                          then drained, as aplay plays
 *   alsatest play secs mmap  the same through the mapped buffer and
 *                          SYNC_PTR, as PipeWire plays
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sound/asound.h>
#include <sound/tlv.h>
#include <libudev.h>

#define CONTROL "/dev/snd/controlC0"
#define PCM     "/dev/snd/pcmC0D0p"
#define RATE    48000
#define PERIOD  1024                    /* frames */
#define PERIODS 4
#define TONE    1000

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		failures++;
}

static double seconds(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ------------------------------------------------------ parameters */

static struct snd_mask *mask(struct snd_pcm_hw_params *p, int k)
{
	return &p->masks[k - SNDRV_PCM_HW_PARAM_FIRST_MASK];
}

static struct snd_interval *interval(struct snd_pcm_hw_params *p, int k)
{
	return &p->intervals[k - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

/* Anything at all, as alsa-lib starts. */
static void any(struct snd_pcm_hw_params *p)
{
	memset(p, 0, sizeof(*p));
	for (int k = SNDRV_PCM_HW_PARAM_FIRST_MASK; k <= SNDRV_PCM_HW_PARAM_LAST_MASK; k++)
		memset(mask(p, k), 0xff, sizeof(struct snd_mask));
	for (int k = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; k <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; k++)
		*interval(p, k) = (struct snd_interval){ .min = 0, .max = UINT_MAX };
	p->rmask = ~0u;
	p->info = ~0u;
}

static void set_mask(struct snd_pcm_hw_params *p, int k, unsigned v)
{
	memset(mask(p, k), 0, sizeof(struct snd_mask));
	mask(p, k)->bits[v / 32] = 1u << (v % 32);
}

static void set_interval(struct snd_pcm_hw_params *p, int k, unsigned v)
{
	*interval(p, k) = (struct snd_interval){ .min = v, .max = v, .integer = 1 };
}

/* S16_LE, stereo, 48 kHz, PERIODS periods of PERIOD frames; the access given. */
static int setup(int fd, snd_pcm_access_t access)
{
	struct snd_pcm_hw_params p;
	any(&p);
	set_mask(&p, SNDRV_PCM_HW_PARAM_ACCESS, access);
	set_mask(&p, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
	set_interval(&p, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
	set_interval(&p, SNDRV_PCM_HW_PARAM_RATE, RATE);
	set_interval(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, PERIOD);
	set_interval(&p, SNDRV_PCM_HW_PARAM_PERIODS, PERIODS);
	if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &p) < 0) {
		printf("HW_PARAMS: %s\n", strerror(errno));
		return -errno;
	}
	struct snd_pcm_sw_params sw = {
		.avail_min = PERIOD, .start_threshold = PERIOD * PERIODS,
		.stop_threshold = PERIOD * PERIODS, .xfer_align = 1, .period_step = 1,
	};
	sw.boundary = PERIOD * PERIODS;
	while (sw.boundary * 2 <= LONG_MAX - PERIOD * PERIODS)
		sw.boundary *= 2;
	if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) < 0) {
		printf("SW_PARAMS: %s\n", strerror(errno));
		return -errno;
	}
	if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) {
		printf("PREPARE: %s\n", strerror(errno));
		return -errno;
	}
	return 0;
}

/* The next n frames of the tone (from frame *t on). */
static void tone(int16_t *out, size_t n, unsigned long *t)
{
	for (size_t i = 0; i < n; i++, ++*t)
		out[2 * i] = out[2 * i + 1] = 8000 * sin(2 * M_PI * TONE * (*t % RATE) / RATE);
}

/* ---------------------------------------------------- the control device */

static struct snd_ctl_elem_id *find_elem(struct snd_ctl_elem_id *ids, unsigned n, const char *name)
{
	for (unsigned i = 0; i < n; i++)
		if (strcmp((char *)ids[i].name, name) == 0)
			return &ids[i];
	return NULL;
}

static void control(void)
{
	int fd = open(CONTROL, O_RDWR | O_CLOEXEC);
	check("open " CONTROL, fd >= 0);
	if (fd < 0)
		return;

	int v = 0;
	check("PVERSION", ioctl(fd, SNDRV_CTL_IOCTL_PVERSION, &v) == 0 &&
	      SNDRV_PROTOCOL_MAJOR(v) == 2);
	struct snd_ctl_card_info ci;
	check("CARD_INFO", ioctl(fd, SNDRV_CTL_IOCTL_CARD_INFO, &ci) == 0 &&
	      strcmp((char *)ci.driver, "HDA-Intel") == 0);
	printf("card: %s, mixer %s\n", ci.name, ci.mixername);

	struct snd_ctl_elem_list list = { 0 };
	check("ELEM_LIST: how many", ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list) == 0 &&
	      list.count > 0 && list.used == 0);
	struct snd_ctl_elem_id ids[32];
	list.space = list.count < 32 ? list.count : 32;
	list.pids = ids;
	check("ELEM_LIST: their ids", ioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list) == 0 &&
	      list.used == list.space);
	for (unsigned i = 0; i < list.used; i++)
		printf("element: %s\n", ids[i].name);

	struct snd_ctl_elem_id *vol = find_elem(ids, list.used, "Master Playback Volume");
	check("a volume", vol != NULL);
	if (!vol) {
		close(fd);
		return;
	}
	struct snd_ctl_elem_info info = { .id = { .iface = SNDRV_CTL_ELEM_IFACE_MIXER } };
	strcpy((char *)info.id.name, "Master Playback Volume");         /* (by its name) */
	check("ELEM_INFO", ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) == 0 &&
	      info.id.numid == vol->numid && info.type == SNDRV_CTL_ELEM_TYPE_INTEGER &&
	      info.count == 2 && info.value.integer.max > 0 &&
	      (info.access & SNDRV_CTL_ELEM_ACCESS_TLV_READ));

	unsigned buf[2 + 16];
	struct snd_ctl_tlv *tlv = (void *)buf;
	tlv->numid = vol->numid;
	tlv->length = sizeof(buf) - sizeof(*tlv);
	check("TLV_READ: a dB scale", ioctl(fd, SNDRV_CTL_IOCTL_TLV_READ, tlv) == 0 &&
	      tlv->tlv[0] == SNDRV_CTL_TLVT_DB_SCALE && tlv->tlv[1] == 8);
	printf("volume: 0..%ld, %.2f dB to %.2f dB\n", info.value.integer.max,
	    (int)tlv->tlv[2] / 100.0,
	    ((int)tlv->tlv[2] + info.value.integer.max * (tlv->tlv[3] & 0xffff)) / 100.0);

	/* A change, told to a subscriber (a second open), and read back. */
	int fd2 = open(CONTROL, O_RDWR | O_CLOEXEC | O_NONBLOCK);
	int one = 1;
	check("SUBSCRIBE_EVENTS", fd2 >= 0 && ioctl(fd2, SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS, &one) == 0);
	struct snd_ctl_event ev;
	check("no events yet", read(fd2, &ev, sizeof(ev)) < 0 && errno == EAGAIN);

	struct snd_ctl_elem_value old = { .id = { .numid = vol->numid } }, val;
	check("ELEM_READ", ioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &old) == 0);
	val = old;
	val.value.integer.value[0] = val.value.integer.value[1] = info.value.integer.max / 2;
	check("ELEM_WRITE", ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &val) == 0);
	struct pollfd pfd = { fd2, POLLIN, 0 };
	check("the event polled", poll(&pfd, 1, 1000) == 1 && (pfd.revents & POLLIN));
	check("the event read", read(fd2, &ev, sizeof(ev)) == sizeof(ev) &&
	      ev.type == SNDRV_CTL_EVENT_ELEM && ev.data.elem.id.numid == vol->numid &&
	      (ev.data.elem.mask & SNDRV_CTL_EVENT_MASK_VALUE));
	memset(&val.value, 0, sizeof(val.value));
	check("the value read back", ioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &val) == 0 &&
	      val.value.integer.value[0] == info.value.integer.max / 2);
	val.value.integer.value[0] = info.value.integer.max + 1;
	check("ELEM_WRITE: out of range", ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &val) < 0 &&
	      errno == EINVAL);
	check("ELEM_WRITE: back", ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &old) == 0);

	int dev = -1;
	check("PCM_NEXT_DEVICE", ioctl(fd, SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, &dev) == 0 && dev == 0 &&
	      ioctl(fd, SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, &dev) == 0 && dev == -1);
	struct snd_pcm_info pi = { .device = 0, .stream = SNDRV_PCM_STREAM_PLAYBACK };
	check("PCM_INFO", ioctl(fd, SNDRV_CTL_IOCTL_PCM_INFO, &pi) == 0 && pi.subdevices_count == 1);
	printf("pcm: %s\n", pi.name);
	close(fd2);
	close(fd);
}

/* ------------------------------------------------------- the PCM device */

static void playback(void)
{
	int fd = open(PCM, O_RDWR | O_CLOEXEC | O_NONBLOCK);
	check("open " PCM, fd >= 0);
	if (fd < 0)
		return;
	check("a second open: EBUSY", open(PCM, O_RDWR | O_CLOEXEC) < 0 && errno == EBUSY);
	int v = 0;
	check("PVERSION", ioctl(fd, SNDRV_PCM_IOCTL_PVERSION, &v) == 0 &&
	      SNDRV_PROTOCOL_MAJOR(v) == 2);

	/* (As alsa-lib's open does, the status page refused it.) */
	struct snd_pcm_sync_ptr sp = { 0 };
	check("SYNC_PTR before the parameters", ioctl(fd, SNDRV_PCM_IOCTL_SYNC_PTR, &sp) == 0 &&
	      sp.s.status.state == SNDRV_PCM_STATE_OPEN);

	struct snd_pcm_hw_params p;
	any(&p);
	check("HW_REFINE: anything", ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &p) == 0);
	struct snd_interval *ch = interval(&p, SNDRV_PCM_HW_PARAM_CHANNELS),
			    *rate = interval(&p, SNDRV_PCM_HW_PARAM_RATE);
	check("S16_LE, stereo, 48 kHz among them",
	      (mask(&p, SNDRV_PCM_HW_PARAM_FORMAT)->bits[0] & (1u << SNDRV_PCM_FORMAT_S16_LE)) &&
	      ch->min <= 2 && ch->max >= 2 && rate->min <= RATE && rate->max >= RATE &&
	      (p.info & SNDRV_PCM_INFO_MMAP));
	printf("channels %u..%u, rates %u..%u, periods %u..%u\n", ch->min, ch->max,
	    rate->min, rate->max, interval(&p, SNDRV_PCM_HW_PARAM_PERIODS)->min,
	    interval(&p, SNDRV_PCM_HW_PARAM_PERIODS)->max);

	/* A period's time narrows its size, at a rate. */
	any(&p);
	set_interval(&p, SNDRV_PCM_HW_PARAM_RATE, RATE);
	set_interval(&p, SNDRV_PCM_HW_PARAM_PERIOD_TIME, 10000);
	set_mask(&p, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
	check("HW_REFINE: 10 ms at 48 kHz is 480 frames, 1920 bytes",
	      ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &p) == 0 &&
	      interval(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->min == 480 &&
	      interval(&p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->max == 480 &&
	      interval(&p, SNDRV_PCM_HW_PARAM_PERIOD_BYTES)->min == 1920 && p.rate_num == RATE);
	any(&p);
	set_interval(&p, SNDRV_PCM_HW_PARAM_CHANNELS, 7);
	check("HW_REFINE: 7 channels, EINVAL", ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &p) < 0 &&
	      errno == EINVAL);

	int16_t frames[2 * PERIOD];
	struct snd_xferi x = { .buf = frames, .frames = PERIOD };
	check("WRITEI before HW_PARAMS: EBADFD", ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x) < 0 &&
	      errno == EBADFD);
	check("HW_PARAMS, SW_PARAMS, PREPARE", setup(fd, SNDRV_PCM_ACCESS_RW_INTERLEAVED) == 0);

	struct snd_pcm_status st;
	check("STATUS: prepared, all room", ioctl(fd, SNDRV_PCM_IOCTL_STATUS, &st) == 0 &&
	      st.state == SNDRV_PCM_STATE_PREPARED && st.avail == PERIOD * PERIODS);
	unsigned long t = 0;
	tone(frames, PERIOD, &t);
	long n = 0;
	for (int i = 0; i < PERIODS - 1; i++)
		if (ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x) == 0)
			n += x.result;
	check("three periods written, not started", n == 3 * PERIOD &&
	      ioctl(fd, SNDRV_PCM_IOCTL_STATUS, &st) == 0 && st.state == SNDRV_PCM_STATE_PREPARED &&
	      st.avail == PERIOD);
	/* The fourth fills the buffer: that starts it (start_threshold); then no room. */
	check("the fourth starts it", ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x) == 0 &&
	      x.result == PERIOD && ioctl(fd, SNDRV_PCM_IOCTL_STATUS, &st) == 0 &&
	      st.state == SNDRV_PCM_STATE_RUNNING);
	int r = ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x);
	check("full: EAGAIN (or a part, as it plays)", (r < 0 && errno == EAGAIN) ||
	      (r == 0 && x.result < PERIOD));
	snd_pcm_sframes_t delay = 0;
	check("DELAY", ioctl(fd, SNDRV_PCM_IOCTL_DELAY, &delay) == 0 && delay > 0 &&
	      delay <= PERIOD * PERIODS);
	struct pollfd pfd = { fd, POLLOUT, 0 };
	check("poll: room again within a period", poll(&pfd, 1, 200) == 1 && (pfd.revents & POLLOUT));
	check("PAUSE", ioctl(fd, SNDRV_PCM_IOCTL_PAUSE, 1) == 0 &&
	      ioctl(fd, SNDRV_PCM_IOCTL_STATUS, &st) == 0 && st.state == SNDRV_PCM_STATE_PAUSED);
	check("... and on", ioctl(fd, SNDRV_PCM_IOCTL_PAUSE, 0) == 0 &&
	      ioctl(fd, SNDRV_PCM_IOCTL_STATUS, &st) == 0 && st.state == SNDRV_PCM_STATE_RUNNING);
	/* Nothing more written: it runs dry, an underrun. */
	usleep(300000);
	check("an underrun: XRUN, EPIPE", ioctl(fd, SNDRV_PCM_IOCTL_STATUS, &st) == 0 &&
	      st.state == SNDRV_PCM_STATE_XRUN && ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x) < 0 &&
	      errno == EPIPE);
	check("DROP", ioctl(fd, SNDRV_PCM_IOCTL_DROP) == 0 &&
	      ioctl(fd, SNDRV_PCM_IOCTL_STATUS, &st) == 0 && st.state == SNDRV_PCM_STATE_SETUP);
	check("HW_FREE", ioctl(fd, SNDRV_PCM_IOCTL_HW_FREE) == 0);
	close(fd);
	fd = open(PCM, O_RDWR | O_CLOEXEC);
	check("open again, once closed", fd >= 0);
	close(fd);
}

/* ------------------------------------------------------- libudev */

static void udev(void)
{
	struct udev *u = udev_new();
	struct udev_enumerate *e = udev_enumerate_new(u);
	udev_enumerate_add_match_subsystem(e, "sound");
	udev_enumerate_scan_devices(e);
	int n = 0;
	bool card = false, control = false, pcm = false;
	struct udev_list_entry *l;
	udev_list_entry_foreach(l, udev_enumerate_get_list_entry(e)) {
		struct udev_device *d = udev_device_new_from_syspath(u, udev_list_entry_get_name(l));
		const char *name = d ? udev_device_get_sysname(d) : "";
		const char *node = udev_device_get_devnode(d);
		n++;
		if (strcmp(name, "card0") == 0) {
			const char *path = udev_device_get_property_value(d, "ID_PATH");
			printf("udev: card0 %s, %s\n", path, udev_device_get_property_value(d, "ID_MODEL"));
			card = !node && udev_device_get_property_value(d, "SOUND_INITIALIZED") &&
			       path && strncmp(path, "pci-0000:", 9) == 0;
		} else if (strcmp(name, "controlC0") == 0) {
			control = node && strcmp(node, CONTROL) == 0;
		} else if (strcmp(name, "pcmC0D0p") == 0) {
			struct udev_device *p = udev_device_get_parent(d);
			pcm = node && strcmp(node, PCM) == 0 && p &&
			      strcmp(udev_device_get_sysname(p), "card0") == 0 &&
			      strcmp(udev_device_get_devpath(p), "/devices/virtual/sound/card0") == 0;
		}
		udev_device_unref(d);
	}
	check("libudev: three sound devices", n == 3);
	check("libudev: card0, initialized, its PCI path", card);
	check("libudev: controlC0", control);
	check("libudev: pcmC0D0p, card0's", pcm);
	udev_enumerate_unref(e);
	udev_unref(u);
}

/* ------------------------------------------------------------- play */

/* Play the tone for secs, written (WRITEI, blocking), then drained. */
static int play_writes(int fd, int secs)
{
	int16_t frames[2 * PERIOD];
	unsigned long t = 0, total = (unsigned long)secs * RATE;
	while (t < total) {
		unsigned long at = t;
		tone(frames, PERIOD, &t);
		for (size_t done = 0; done < PERIOD;) {
			struct snd_xferi x = { .buf = frames + 2 * done, .frames = PERIOD - done };
			if (ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &x) < 0) {
				printf("alsatest: WRITEI at frame %lu: %s\n", at + done, strerror(errno));
				return -1;
			}
			done += x.result;
		}
	}
	if (ioctl(fd, SNDRV_PCM_IOCTL_DRAIN) < 0) {
		printf("alsatest: DRAIN: %s\n", strerror(errno));
		return -1;
	}
	return 0;
}

/* The same through the mapped buffer: SYNC_PTR for the positions, poll for room. */
static int play_mmap(int fd, int secs)
{
	size_t bytes = PERIOD * PERIODS * 4;
	int16_t *buf = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
			    SNDRV_PCM_MMAP_OFFSET_DATA);
	if (buf == MAP_FAILED) {
		printf("alsatest: mmap: %s\n", strerror(errno));
		return -1;
	}
	check("the status page cannot be mapped (SYNC_PTR instead)",
	      mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, SNDRV_PCM_MMAP_OFFSET_STATUS) == MAP_FAILED);
	unsigned long t = 0, total = (unsigned long)secs * RATE, appl = 0;
	struct snd_pcm_sync_ptr sp = { 0 };
	while (t < total) {
		sp.flags = SNDRV_PCM_SYNC_PTR_HWSYNC | SNDRV_PCM_SYNC_PTR_APPL |
			   SNDRV_PCM_SYNC_PTR_AVAIL_MIN;
		if (ioctl(fd, SNDRV_PCM_IOCTL_SYNC_PTR, &sp) < 0)
			return -1;
		if (sp.s.status.state == SNDRV_PCM_STATE_XRUN) {
			printf("alsatest: an underrun at frame %lu\n", t);
			return -1;
		}
		long room = (long)sp.s.status.hw_ptr + PERIOD * PERIODS - (long)appl;
		if (room < PERIOD) {
			struct pollfd pfd = { fd, POLLOUT, 0 };
			poll(&pfd, 1, 1000);
			continue;
		}
		size_t at = appl % (PERIOD * PERIODS);  /* (a period at a time: never across the end) */
		tone(buf + 2 * at, PERIOD, &t);
		appl += PERIOD;
		sp.flags = 0;           /* (ours given: appl_ptr) */
		sp.c.control.appl_ptr = appl;
		sp.c.control.avail_min = PERIOD;
		if (ioctl(fd, SNDRV_PCM_IOCTL_SYNC_PTR, &sp) < 0)
			return -1;
		if (sp.s.status.state == SNDRV_PCM_STATE_PREPARED && appl == PERIOD * PERIODS &&
		    ioctl(fd, SNDRV_PCM_IOCTL_START) < 0) {
			printf("alsatest: START: %s\n", strerror(errno));
			return -1;
		}
	}
	return ioctl(fd, SNDRV_PCM_IOCTL_DRAIN) < 0 ? -1 : 0;
}

static int play(int secs, bool use_mmap)
{
	int fd = open(PCM, O_RDWR | O_CLOEXEC);
	if (fd < 0 || setup(fd, use_mmap ? SNDRV_PCM_ACCESS_MMAP_INTERLEAVED :
					  SNDRV_PCM_ACCESS_RW_INTERLEAVED) < 0) {
		printf("alsatest: cannot set up " PCM ": %s\n", strerror(errno));
		return 1;
	}
	double t0 = seconds();
	int r = use_mmap ? play_mmap(fd, secs) : play_writes(fd, secs);
	double took = seconds() - t0;
	close(fd);
	if (r < 0)
		return 1;
	/* (Took the tone's time, near enough: the sound card's clock, not ours.) */
	printf("alsatest: played %d s%s, %s\n", secs, use_mmap ? " (mmap)" : "",
	    took > secs - 0.2 && took < secs + 1.0 ? "in time" : "not in time");
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 3 && strcmp(argv[1], "play") == 0)
		return play(atoi(argv[2]), argc > 3 && strcmp(argv[3], "mmap") == 0);
	if (argc != 1) {
		fprintf(stderr, "usage: alsatest [play secs [mmap]]\n");
		return 2;
	}
	control();
	playback();
	udev();
	printf("alsatest: %d failed\n", failures);
	return failures != 0;
}
