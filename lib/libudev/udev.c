/*
 * libudev: Linux's device database, as the programs written for it
 * (libinput, and the Wayland compositors on it) ask it, for Inix's
 * devices.
 *
 * On Linux, udev keeps each device's place in /sys, its file in /dev
 * and the properties its rules gave it, and says when one comes or
 * goes.  Inix has neither /sys nor udev: its devices are its servers'
 * files.  So this library makes the database up from those files, each
 * time it is asked, naming each device as Linux would:
 *
 *   /dev/input/eventN    subsystem "input", syspath
 *                        /sys/devices/virtual/input/inputN/eventN; its
 *                        parent is inputN (NAME, PRODUCT), and it has the
 *                        ID_INPUT_* properties udev's input_id would give
 *                        it, from what the device says it has (EVIOCGBIT)
 *   /dev/dri/cardN and   subsystem "drm", devtype "drm_minor", syspath
 *   /dev/dri/renderDN    /sys/devices/virtual/drm/<name>
 *   /dev/snd/controlCN,  subsystem "sound", syspath
 *   /dev/snd/pcmC...     /sys/devices/virtual/sound/cardN/<name>; their
 *                        parent is cardN, the card, which has no file but
 *                        the properties PipeWire looks for
 *                        (SOUND_INITIALIZED; ID_PATH and ID_MODEL, from
 *                        what its control device says it is)
 *
 * Every device with a file has DEVNAME, DEVPATH, SUBSYSTEM, MAJOR and
 * MINOR, as on Linux, and none says it is on a seat (ID_SEAT): all are
 * on the default one, seat0.  They have the tags udev's rules for seats
 * give them: "seat" (the graphics cards and the input devices), and
 * "master-of-seat" (the cards).  Inix's devices do not come and go yet,
 * so a monitor has nothing to say, and its file is never readable.
 * There are no attributes (udev_device_get_sysattr_value says NULL) or
 * links: an enumeration's match on an attribute finds nothing.  Nor is
 * there a hardware database (udev_hwdb).
 *
 * The input properties need the device open, which evdev lets root do
 * (its files are 0600): to anyone else an input device has ID_INPUT
 * alone.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <linux/input.h>
#include <sound/asound.h>
#include "libudev.h"

#define INPUT_DIR       "/dev/input"
#define INPUT_SYS       "/sys/devices/virtual/input/"
#define DRM_DIR         "/dev/dri"
#define DRM_SYS         "/sys/devices/virtual/drm/"
#define SND_DIR         "/dev/snd"
#define SND_SYS         "/sys/devices/virtual/sound/"
#define MATCHES         8               /* of each kind, in an enumeration */

struct udev {
	int refs;
	void *userdata;
};

struct udev_list_entry {
	struct udev_list_entry *next;
	char *name;
	char *value;                    /* (may be NULL) */
};

struct udev_device {
	int refs;
	struct udev *udev;
	char syspath[96];
	const char *sysname;            /* (in syspath) */
	const char *sysnum;             /* (in syspath; "" if none) */
	const char *subsystem;
	const char *devtype;            /* (NULL if none) */
	char devnode[32];               /* ("" if none) */
	dev_t devnum;
	struct udev_list_entry *props;
	struct udev_list_entry *tags;
	struct udev_device *parent;     /* (made when first asked for) */
	bool parent_made;
};

struct udev_enumerate {
	int refs;
	struct udev *udev;
	const char *subsystems[MATCHES], *nosubsystems[MATCHES], *sysnames[MATCHES];
	const char *props[MATCHES][2];
	const char *tags[MATCHES];
	int nsub, nnosub, nsys, nprop, ntag;
	bool none;                      /* a match nothing passes (an attribute's) */
	struct udev_list_entry *found;
};

struct udev_monitor {
	int refs;
	struct udev *udev;
	int fd;                         /* an eventfd nothing writes */
};

/* ------------------------------------------------------------ lists */

static void list_free(struct udev_list_entry *e)
{
	while (e) {
		struct udev_list_entry *next = e->next;
		free(e->name);
		free(e->value);
		free(e);
		e = next;
	}
}

/* Add name (and value) to a list, kept in order of name; once a name. */
static int list_add(struct udev_list_entry **list, const char *name, const char *value)
{
	struct udev_list_entry **p = list;
	while (*p && strcmp((*p)->name, name) < 0)
		p = &(*p)->next;
	if (*p && strcmp((*p)->name, name) == 0)
		return 0;
	struct udev_list_entry *e = calloc(1, sizeof(*e));
	if (!e || !(e->name = strdup(name)) || (value && !(e->value = strdup(value)))) {
		if (e)
			free(e->name);
		free(e);
		return -ENOMEM;
	}
	e->next = *p;
	*p = e;
	return 0;
}

struct udev_list_entry *udev_list_entry_get_next(struct udev_list_entry *e)
{
	return e ? e->next : NULL;
}

struct udev_list_entry *udev_list_entry_get_by_name(struct udev_list_entry *e,
	const char *name)
{
	for (; e; e = e->next)
		if (strcmp(e->name, name) == 0)
			return e;
	return NULL;
}

const char *udev_list_entry_get_name(struct udev_list_entry *e)
{
	return e ? e->name : NULL;
}

const char *udev_list_entry_get_value(struct udev_list_entry *e)
{
	return e ? e->value : NULL;
}

/* ------------------------------------------------------------ the context */

struct udev *udev_new(void)
{
	struct udev *u = calloc(1, sizeof(*u));
	if (u)
		u->refs = 1;
	return u;
}

struct udev *udev_ref(struct udev *u)
{
	if (u)
		u->refs++;
	return u;
}

struct udev *udev_unref(struct udev *u)
{
	if (u && --u->refs == 0)
		free(u);
	return NULL;
}

void *udev_get_userdata(struct udev *u)
{
	return u ? u->userdata : NULL;
}

void udev_set_userdata(struct udev *u, void *data)
{
	if (u)
		u->userdata = data;
}

/* ------------------------------------------------------------ input properties */

#define LONG_BITS       (8 * sizeof(long))
#define NLONGS(n)       (((n) + LONG_BITS - 1) / LONG_BITS)

static bool has(const unsigned long *bits, unsigned n)
{
	return bits[n / LONG_BITS] & (1ul << (n % LONG_BITS));
}

/*
 * What an input device is, by what it has, as udev's input_id builtin
 * says (more simply): keys, a full keyboard, a mouse, a touchpad, a
 * touchscreen, a tablet, a joystick, switches.
 */
static void input_caps(struct udev_device *d, int fd)
{
	unsigned long types[NLONGS(EV_CNT)] = { 0 }, keys[NLONGS(KEY_CNT)] = { 0 };
	unsigned long rels[NLONGS(REL_CNT)] = { 0 }, abss[NLONGS(ABS_CNT)] = { 0 };
	unsigned long props[NLONGS(INPUT_PROP_CNT)] = { 0 };

	if (ioctl(fd, EVIOCGBIT(0, sizeof(types)), types) < 0)
		return;
	if (has(types, EV_KEY))
		ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys);
	if (has(types, EV_REL))
		ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rels)), rels);
	if (has(types, EV_ABS))
		ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abss)), abss);
	ioctl(fd, EVIOCGPROP(sizeof(props)), props);

	bool any_key = false, keyboard = true;
	for (unsigned k = KEY_ESC; k < BTN_MISC; k++)
		if (has(keys, k))
			any_key = true;
	for (unsigned k = KEY_ESC; k <= KEY_D; k++)     /* (Esc, the digits, Q to D) */
		if (!has(keys, k))
			keyboard = false;
	bool abs_xy = has(abss, ABS_X) && has(abss, ABS_Y);
	bool pen = has(keys, BTN_TOOL_PEN) || has(keys, BTN_STYLUS);
	bool finger = has(keys, BTN_TOOL_FINGER);

	if (any_key)
		list_add(&d->props, "ID_INPUT_KEY", "1");
	if (keyboard)
		list_add(&d->props, "ID_INPUT_KEYBOARD", "1");
	if (has(rels, REL_X) && has(rels, REL_Y) && has(keys, BTN_MOUSE))
		list_add(&d->props, "ID_INPUT_MOUSE", "1");
	if (has(props, INPUT_PROP_POINTING_STICK))
		list_add(&d->props, "ID_INPUT_POINTINGSTICK", "1");
	if (abs_xy && pen)
		list_add(&d->props, "ID_INPUT_TABLET", "1");
	else if (abs_xy && finger && !has(props, INPUT_PROP_DIRECT))
		list_add(&d->props, "ID_INPUT_TOUCHPAD", "1");
	else if (abs_xy && has(keys, BTN_TOUCH))
		list_add(&d->props, "ID_INPUT_TOUCHSCREEN", "1");
	else if (abs_xy && (has(keys, BTN_JOYSTICK) || has(keys, BTN_GAMEPAD)))
		list_add(&d->props, "ID_INPUT_JOYSTICK", "1");
	if (has(types, EV_SW))
		list_add(&d->props, "ID_INPUT_SWITCH", "1");
}

/* ------------------------------------------------------------ devices */

/* Set syspath and the names in it. */
static void set_syspath(struct udev_device *d, const char *fmt, const char *a, const char *b)
{
	snprintf(d->syspath, sizeof(d->syspath), fmt, a, b);
	d->sysname = strrchr(d->syspath, '/') + 1;
	const char *n = d->sysname + strlen(d->sysname);
	while (n > d->sysname && n[-1] >= '0' && n[-1] <= '9')
		n--;
	d->sysnum = n;
}

static struct udev_device *device_alloc(struct udev *u)
{
	struct udev_device *d = calloc(1, sizeof(*d));
	if (!d) {
		errno = ENOMEM;
		return NULL;
	}
	d->refs = 1;
	d->udev = udev_ref(u);
	return d;
}

/* The properties every device with a file has, as udev gives them. */
static int file_props(struct udev_device *d)
{
	char n[16];
	int r = list_add(&d->props, "DEVNAME", d->devnode);
	r = r ? r : list_add(&d->props, "DEVPATH", d->syspath + strlen("/sys"));
	r = r ? r : list_add(&d->props, "SUBSYSTEM", d->subsystem);
	snprintf(n, sizeof(n), "%u", major(d->devnum));
	r = r ? r : list_add(&d->props, "MAJOR", n);
	snprintf(n, sizeof(n), "%u", minor(d->devnum));
	r = r ? r : list_add(&d->props, "MINOR", n);
	if (!r && d->devtype)
		r = list_add(&d->props, "DEVTYPE", d->devtype);
	return r;
}

/* The digits name ends with (after prefix), or NULL. */
static const char *number_after(const char *name, const char *prefix)
{
	size_t n = strlen(prefix);
	if (strncmp(name, prefix, n) != 0 || !name[n] || strspn(name + n, "0123456789") !=
	    strlen(name + n))
		return NULL;
	return name + n;
}

/*
 * A sound card's properties, from what its control device says: its
 * name, and where it is (a PCI function's address, the end of its long
 * name, "... at 00:1b.0"), as udev's path_id names it.
 */
static int card_props(struct udev_device *d, const char *control)
{
	struct snd_ctl_card_info info = { 0 };
	int fd = open(control, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return 0;
	int ok = ioctl(fd, SNDRV_CTL_IOCTL_CARD_INFO, &info) == 0;
	close(fd);
	if (!ok)
		return 0;
	int r = info.name[0] ? list_add(&d->props, "ID_MODEL", (char *)info.name) : 0;
	const char *at = strstr((char *)info.longname, " at ");
	unsigned bus, dev, fn;
	if (!r && at && sscanf(at, " at %x:%x.%x", &bus, &dev, &fn) == 3) {
		char path[32];
		snprintf(path, sizeof(path), "pci-0000:%02x:%02x.%x", bus, dev, fn);
		r = list_add(&d->props, "ID_PATH", path);
		r = r ? r : list_add(&d->props, "ID_BUS", "pci");
	}
	return r;
}

/* The card's number in a sound device's name (controlCN, pcmCNDM...), or -1. */
static int card_of(const char *name)
{
	unsigned card;
	if (sscanf(name, "controlC%u", &card) == 1 || sscanf(name, "pcmC%uD", &card) == 1)
		return card;
	return -1;
}

/*
 * The device of a subsystem by its name, if there is such a file (or,
 * for an input device's parent, inputN, if there is eventN), or NULL
 * and errno set.
 */
static struct udev_device *device_new(struct udev *u, const char *subsystem,
	const char *sysname)
{
	struct udev_device *d;
	const char *num;
	struct stat st;
	int r = 0;

	if (!u || !subsystem || !sysname) {
		errno = EINVAL;
		return NULL;
	}
	if (strcmp(subsystem, "input") == 0 && (num = number_after(sysname, "input"))) {
		/* An input device, whose event device is our file. */
		char path[32], name[128] = "", product[48];
		struct input_id id = { 0 };
		snprintf(path, sizeof(path), INPUT_DIR "/event%s", num);
		if (stat(path, &st) < 0 || !(d = device_alloc(u)))
			return NULL;
		d->subsystem = "input";
		set_syspath(d, INPUT_SYS "input%s", num, NULL);
		int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd >= 0) {
			ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
			ioctl(fd, EVIOCGID, &id);
			close(fd);
		}
		snprintf(product, sizeof(product), "%x/%x/%x/%x", id.bustype, id.vendor,
			id.product, id.version);
		r = list_add(&d->props, "SUBSYSTEM", "input");
		r = r ? r : list_add(&d->props, "DEVPATH", d->syspath + strlen("/sys"));
		r = r ? r : list_add(&d->props, "PRODUCT", product);
		if (!r && name[0]) {
			char quoted[sizeof(name) + 2];
			snprintf(quoted, sizeof(quoted), "\"%s\"", name);  /* (as Linux's are) */
			r = list_add(&d->props, "NAME", quoted);
		}
		r = r ? r : list_add(&d->tags, "seat", NULL);
	} else if (strcmp(subsystem, "input") == 0 && (num = number_after(sysname, "event"))) {
		char path[32];
		snprintf(path, sizeof(path), INPUT_DIR "/%s", sysname);
		if (stat(path, &st) < 0 || !(d = device_alloc(u)))
			return NULL;
		d->subsystem = "input";
		set_syspath(d, INPUT_SYS "input%s/%s", num, sysname);
		snprintf(d->devnode, sizeof(d->devnode), "%s", path);
		d->devnum = st.st_rdev;
		r = file_props(d);
		r = r ? r : list_add(&d->props, "ID_INPUT", "1");
		r = r ? r : list_add(&d->tags, "seat", NULL);
		int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd >= 0) {
			input_caps(d, fd);
			close(fd);
		}
	} else if (strcmp(subsystem, "drm") == 0 &&
		   (number_after(sysname, "card") || number_after(sysname, "renderD"))) {
		char path[32];
		snprintf(path, sizeof(path), DRM_DIR "/%s", sysname);
		if (stat(path, &st) < 0 || !(d = device_alloc(u)))
			return NULL;
		d->subsystem = "drm";
		d->devtype = "drm_minor";
		set_syspath(d, DRM_SYS "%s", sysname, NULL);
		snprintf(d->devnode, sizeof(d->devnode), "%s", path);
		d->devnum = st.st_rdev;
		r = file_props(d);
		if (!r && number_after(sysname, "card")) {
			r = list_add(&d->tags, "seat", NULL);
			r = r ? r : list_add(&d->tags, "master-of-seat", NULL);
		}
	} else if (strcmp(subsystem, "sound") == 0 && (num = number_after(sysname, "card"))) {
		/* A card, whose control device is our file. */
		char path[32];
		snprintf(path, sizeof(path), SND_DIR "/controlC%s", num);
		if (stat(path, &st) < 0 || !(d = device_alloc(u)))
			return NULL;
		d->subsystem = "sound";
		set_syspath(d, SND_SYS "card%s", num, NULL);
		r = list_add(&d->props, "SUBSYSTEM", "sound");
		r = r ? r : list_add(&d->props, "DEVPATH", d->syspath + strlen("/sys"));
		r = r ? r : list_add(&d->props, "SOUND_INITIALIZED", "1");
		r = r ? r : card_props(d, path);
	} else if (strcmp(subsystem, "sound") == 0 && card_of(sysname) >= 0) {
		char path[300], card[16];
		snprintf(path, sizeof(path), SND_DIR "/%s", sysname);
		if (stat(path, &st) < 0 || !S_ISCHR(st.st_mode) || strlen(path) >= 32 ||
		    !(d = device_alloc(u)))
			return NULL;
		d->subsystem = "sound";
		snprintf(card, sizeof(card), "card%d", card_of(sysname));
		set_syspath(d, SND_SYS "%s/%s", card, sysname);
		snprintf(d->devnode, sizeof(d->devnode), "%s", path);
		d->devnum = st.st_rdev;
		r = file_props(d);
	} else {
		errno = ENODEV;
		return NULL;
	}
	if (r) {
		udev_device_unref(d);
		errno = -r;
		return NULL;
	}
	return d;
}

struct udev_device *udev_device_ref(struct udev_device *d)
{
	if (d)
		d->refs++;
	return d;
}

struct udev_device *udev_device_unref(struct udev_device *d)
{
	if (d && --d->refs == 0) {
		udev_device_unref(d->parent);
		list_free(d->props);
		list_free(d->tags);
		udev_unref(d->udev);
		free(d);
	}
	return NULL;
}

struct udev *udev_device_get_udev(struct udev_device *d)
{
	return d ? d->udev : NULL;
}

/* By its place in /sys: ours, or /sys/class/<subsystem>/<name>, as Linux's links are. */
struct udev_device *udev_device_new_from_syspath(struct udev *u, const char *syspath)
{
	const char *name = syspath ? strrchr(syspath, '/') : NULL;
	if (!name) {
		errno = EINVAL;
		return NULL;
	}
	name++;
	if (strncmp(syspath, INPUT_SYS, strlen(INPUT_SYS)) == 0 ||
	    strncmp(syspath, "/sys/class/input/", 17) == 0)
		return device_new(u, "input", name);
	if (strncmp(syspath, DRM_SYS, strlen(DRM_SYS)) == 0 ||
	    strncmp(syspath, "/sys/class/drm/", 15) == 0)
		return device_new(u, "drm", name);
	if (strncmp(syspath, SND_SYS, strlen(SND_SYS)) == 0 ||
	    strncmp(syspath, "/sys/class/sound/", 17) == 0)
		return device_new(u, "sound", name);
	errno = ENODEV;
	return NULL;
}

struct udev_device *udev_device_new_from_subsystem_sysname(struct udev *u,
	const char *subsystem, const char *sysname)
{
	return device_new(u, subsystem, sysname);
}

/* By its device number: whichever of our files has it. */
struct udev_device *udev_device_new_from_devnum(struct udev *u, char type, dev_t devnum)
{
	static const struct { const char *dir, *subsystem; } dirs[] = {
		{ INPUT_DIR, "input" }, { DRM_DIR, "drm" }, { SND_DIR, "sound" },
	};
	if (type != 'c') {
		errno = ENODEV;
		return NULL;
	}
	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		DIR *dir = opendir(dirs[i].dir);
		struct dirent *e;
		while (dir && (e = readdir(dir))) {
			char path[300];
			struct stat st;
			snprintf(path, sizeof(path), "%s/%s", dirs[i].dir, e->d_name);
			if (e->d_name[0] != '.' && stat(path, &st) == 0 && S_ISCHR(st.st_mode) &&
			    st.st_rdev == devnum) {
				struct udev_device *d = device_new(u, dirs[i].subsystem, e->d_name);
				closedir(dir);
				return d;
			}
		}
		if (dir)
			closedir(dir);
	}
	errno = ENODEV;
	return NULL;
}

/* By udev's id: "c<major>:<minor>" (or "+<subsystem>:<name>"). */
struct udev_device *udev_device_new_from_device_id(struct udev *u, const char *id)
{
	unsigned maj, min;
	char subsystem[16];
	if (id && sscanf(id, "c%u:%u", &maj, &min) == 2)
		return udev_device_new_from_devnum(u, 'c', makedev(maj, min));
	if (id && id[0] == '+' && sscanf(id + 1, "%15[^:]:", subsystem) == 1)
		return device_new(u, subsystem, id + 2 + strlen(subsystem));
	errno = ENODEV;
	return NULL;
}

/* An event device's parent is its input device, a sound device's its card; nothing else has one. */
struct udev_device *udev_device_get_parent(struct udev_device *d)
{
	if (!d)
		return NULL;
	if (!d->parent_made) {
		d->parent_made = true;
		if (strcmp(d->subsystem, "input") == 0 && strncmp(d->sysname, "event", 5) == 0) {
			char name[24];
			snprintf(name, sizeof(name), "input%s", d->sysnum);
			d->parent = device_new(d->udev, "input", name);
		} else if (strcmp(d->subsystem, "sound") == 0 && card_of(d->sysname) >= 0) {
			char name[24];
			snprintf(name, sizeof(name), "card%d", card_of(d->sysname));
			d->parent = device_new(d->udev, "sound", name);
		}
	}
	return d->parent;
}

struct udev_device *udev_device_get_parent_with_subsystem_devtype(struct udev_device *d,
	const char *subsystem, const char *devtype)
{
	while ((d = udev_device_get_parent(d)))
		if (strcmp(d->subsystem, subsystem) == 0 &&
		    (!devtype || (d->devtype && strcmp(d->devtype, devtype) == 0)))
			return d;
	return NULL;
}

const char *udev_device_get_devpath(struct udev_device *d)
{
	return d ? d->syspath + strlen("/sys") : NULL;
}

const char *udev_device_get_subsystem(struct udev_device *d)
{
	return d ? d->subsystem : NULL;
}

const char *udev_device_get_devtype(struct udev_device *d)
{
	return d ? d->devtype : NULL;
}

const char *udev_device_get_syspath(struct udev_device *d)
{
	return d ? d->syspath : NULL;
}

const char *udev_device_get_sysname(struct udev_device *d)
{
	return d ? d->sysname : NULL;
}

const char *udev_device_get_sysnum(struct udev_device *d)
{
	return d && d->sysnum[0] ? d->sysnum : NULL;
}

const char *udev_device_get_devnode(struct udev_device *d)
{
	return d && d->devnode[0] ? d->devnode : NULL;
}

dev_t udev_device_get_devnum(struct udev_device *d)
{
	return d ? d->devnum : makedev(0, 0);
}

/* (Every device is: there are no rules to wait for.) */
int udev_device_get_is_initialized(struct udev_device *d)
{
	return d != NULL;
}

struct udev_list_entry *udev_device_get_properties_list_entry(struct udev_device *d)
{
	return d ? d->props : NULL;
}

const char *udev_device_get_property_value(struct udev_device *d, const char *key)
{
	return d && key ? udev_list_entry_get_value(udev_list_entry_get_by_name(d->props, key)) :
		NULL;
}

/* Tags; no links, attributes or drivers; no events, so no actions. */
struct udev_list_entry *udev_device_get_devlinks_list_entry(struct udev_device *d)
{
	return NULL;
}

struct udev_list_entry *udev_device_get_tags_list_entry(struct udev_device *d)
{
	return d ? d->tags : NULL;
}

struct udev_list_entry *udev_device_get_current_tags_list_entry(struct udev_device *d)
{
	return d ? d->tags : NULL;
}

struct udev_list_entry *udev_device_get_sysattr_list_entry(struct udev_device *d)
{
	return NULL;
}

const char *udev_device_get_sysattr_value(struct udev_device *d, const char *sysattr)
{
	errno = ENOENT;
	return NULL;
}

int udev_device_set_sysattr_value(struct udev_device *d, const char *sysattr, const char *value)
{
	return -ENOENT;
}

int udev_device_has_tag(struct udev_device *d, const char *tag)
{
	return d && tag && udev_list_entry_get_by_name(d->tags, tag) != NULL;
}

const char *udev_device_get_driver(struct udev_device *d)
{
	return NULL;
}

const char *udev_device_get_action(struct udev_device *d)
{
	return NULL;
}

unsigned long long udev_device_get_seqnum(struct udev_device *d)
{
	return 0;
}

unsigned long long udev_device_get_usec_since_initialized(struct udev_device *d)
{
	return 0;
}

/* ------------------------------------------------------------ monitors */

struct udev_monitor *udev_monitor_new_from_netlink(struct udev *u, const char *name)
{
	struct udev_monitor *m = calloc(1, sizeof(*m));
	if (!u || !m) {
		free(m);
		errno = u ? ENOMEM : EINVAL;
		return NULL;
	}
	m->fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (m->fd < 0) {
		free(m);
		return NULL;
	}
	m->refs = 1;
	m->udev = udev_ref(u);
	return m;
}

struct udev_monitor *udev_monitor_ref(struct udev_monitor *m)
{
	if (m)
		m->refs++;
	return m;
}

struct udev_monitor *udev_monitor_unref(struct udev_monitor *m)
{
	if (m && --m->refs == 0) {
		close(m->fd);
		udev_unref(m->udev);
		free(m);
	}
	return NULL;
}

struct udev *udev_monitor_get_udev(struct udev_monitor *m)
{
	return m ? m->udev : NULL;
}

int udev_monitor_get_fd(struct udev_monitor *m)
{
	return m ? m->fd : -EINVAL;
}

struct udev_device *udev_monitor_receive_device(struct udev_monitor *m)
{
	errno = EAGAIN;
	return NULL;
}

int udev_monitor_enable_receiving(struct udev_monitor *m)
{
	return 0;
}

int udev_monitor_set_receive_buffer_size(struct udev_monitor *m, int size)
{
	return 0;
}

int udev_monitor_filter_add_match_subsystem_devtype(struct udev_monitor *m,
	const char *subsystem, const char *devtype)
{
	return 0;
}

int udev_monitor_filter_add_match_tag(struct udev_monitor *m, const char *tag)
{
	return 0;
}

int udev_monitor_filter_update(struct udev_monitor *m)
{
	return 0;
}

int udev_monitor_filter_remove(struct udev_monitor *m)
{
	return 0;
}

/* ------------------------------------------------------------ enumerations */

struct udev_enumerate *udev_enumerate_new(struct udev *u)
{
	struct udev_enumerate *e = calloc(1, sizeof(*e));
	if (!u || !e) {
		free(e);
		errno = u ? ENOMEM : EINVAL;
		return NULL;
	}
	e->refs = 1;
	e->udev = udev_ref(u);
	return e;
}

struct udev_enumerate *udev_enumerate_ref(struct udev_enumerate *e)
{
	if (e)
		e->refs++;
	return e;
}

/* (The matches' strings are the caller's, which keeps them, as all do.) */
struct udev_enumerate *udev_enumerate_unref(struct udev_enumerate *e)
{
	if (e && --e->refs == 0) {
		list_free(e->found);
		udev_unref(e->udev);
		free(e);
	}
	return NULL;
}

struct udev *udev_enumerate_get_udev(struct udev_enumerate *e)
{
	return e ? e->udev : NULL;
}

static int add_match(const char **v, int *n, const char *s)
{
	if (!s)
		return -EINVAL;
	if (*n == MATCHES)
		return -ENOMEM;
	v[(*n)++] = s;
	return 0;
}

int udev_enumerate_add_match_subsystem(struct udev_enumerate *e, const char *subsystem)
{
	return e ? add_match(e->subsystems, &e->nsub, subsystem) : -EINVAL;
}

int udev_enumerate_add_nomatch_subsystem(struct udev_enumerate *e, const char *subsystem)
{
	return e ? add_match(e->nosubsystems, &e->nnosub, subsystem) : -EINVAL;
}

int udev_enumerate_add_match_sysname(struct udev_enumerate *e, const char *sysname)
{
	return e ? add_match(e->sysnames, &e->nsys, sysname) : -EINVAL;
}

int udev_enumerate_add_match_property(struct udev_enumerate *e, const char *property,
	const char *value)
{
	if (!e || !property)
		return -EINVAL;
	if (e->nprop == MATCHES)
		return -ENOMEM;
	e->props[e->nprop][0] = property;
	e->props[e->nprop++][1] = value;
	return 0;
}

int udev_enumerate_add_match_is_initialized(struct udev_enumerate *e)
{
	return 0;
}

/* No device has attributes: none passes a match on one, all one against. */
int udev_enumerate_add_match_sysattr(struct udev_enumerate *e, const char *sysattr,
    const char *value)
{
	if (!e || !sysattr)
		return -EINVAL;
	e->none = true;
	return 0;
}

int udev_enumerate_add_nomatch_sysattr(struct udev_enumerate *e, const char *sysattr,
    const char *value)
{
	return e && sysattr ? 0 : -EINVAL;
}

int udev_enumerate_add_match_tag(struct udev_enumerate *e, const char *tag)
{
	return e && tag ? add_match(e->tags, &e->ntag, tag) : -EINVAL;
}

/* A device for the list, by its syspath, as it is (no matches asked of it). */
int udev_enumerate_add_syspath(struct udev_enumerate *e, const char *syspath)
{
	struct udev_device *d;
	int r;
	if (!e || !syspath)
		return -EINVAL;
	if (!(d = udev_device_new_from_syspath(e->udev, syspath)))
		return -ENODEV;
	r = list_add(&e->found, d->syspath, NULL);
	udev_device_unref(d);
	return r;
}

/* Does a subsystem pass the matches?  (Any of those given; none of the others.) */
static bool subsystem_ok(struct udev_enumerate *e, const char *subsystem)
{
	for (int i = 0; i < e->nnosub; i++)
		if (strcmp(e->nosubsystems[i], subsystem) == 0)
			return false;
	for (int i = 0; i < e->nsub; i++)
		if (strcmp(e->subsystems[i], subsystem) == 0)
			return true;
	return e->nsub == 0;
}

/* Does a device pass the matches on its name and properties (any of each), and tags (all)? */
static bool device_ok(struct udev_enumerate *e, struct udev_device *d)
{
	for (int i = 0; i < e->ntag; i++)
		if (!udev_device_has_tag(d, e->tags[i]))
			return false;
	bool ok = e->nsys == 0;
	for (int i = 0; i < e->nsys && !ok; i++)
		ok = fnmatch(e->sysnames[i], d->sysname, 0) == 0;
	if (!ok || e->nprop == 0)
		return ok;
	for (int i = 0; i < e->nprop; i++) {
		const char *v = udev_device_get_property_value(d, e->props[i][0]);
		if (v && (!e->props[i][1] || fnmatch(e->props[i][1], v, 0) == 0))
			return true;
	}
	return false;
}

/* Consider the device subsystem/name: in the list if it passes. */
static int consider(struct udev_enumerate *e, const char *subsystem, const char *name)
{
	struct udev_device *d = device_new(e->udev, subsystem, name);
	int r = 0;
	if (!d)
		return 0;
	if (device_ok(e, d))
		r = list_add(&e->found, d->syspath, NULL);
	udev_device_unref(d);
	return r;
}

/* Find the devices, which the list then names by syspath (in order). */
int udev_enumerate_scan_devices(struct udev_enumerate *e)
{
	DIR *dir;
	struct dirent *de;
	int r = 0;

	if (!e)
		return -EINVAL;
	if (e->none)
		return 0;
	if (subsystem_ok(e, "input") && (dir = opendir(INPUT_DIR))) {
		while (!r && (de = readdir(dir))) {
			const char *num = number_after(de->d_name, "event");
			if (!num)
				continue;
			char parent[24];
			snprintf(parent, sizeof(parent), "input%s", num);
			r = consider(e, "input", de->d_name);
			r = r ? r : consider(e, "input", parent);
		}
		closedir(dir);
	}
	if (subsystem_ok(e, "drm") && (dir = opendir(DRM_DIR))) {
		while (!r && (de = readdir(dir)))
			if (de->d_name[0] != '.')
				r = consider(e, "drm", de->d_name);
		closedir(dir);
	}
	if (subsystem_ok(e, "sound") && (dir = opendir(SND_DIR))) {
		while (!r && (de = readdir(dir))) {
			const char *num = number_after(de->d_name, "controlC");
			if (num) {
				char card[24];
				snprintf(card, sizeof(card), "card%s", num);
				r = consider(e, "sound", card);
			}
			if (!r && card_of(de->d_name) >= 0)
				r = consider(e, "sound", de->d_name);
		}
		closedir(dir);
	}
	return r;
}

/* The subsystems, which the list names as /sys/subsystem/<name>. */
int udev_enumerate_scan_subsystems(struct udev_enumerate *e)
{
	static const char *const names[] = { "drm", "input", "sound" };
	int r = 0;
	if (!e)
		return -EINVAL;
	for (size_t i = 0; !r && i < sizeof(names) / sizeof(names[0]); i++) {
		char path[48];
		snprintf(path, sizeof(path), "/sys/subsystem/%s", names[i]);
		if (subsystem_ok(e, names[i]))
			r = list_add(&e->found, path, NULL);
	}
	return r;
}

struct udev_list_entry *udev_enumerate_get_list_entry(struct udev_enumerate *e)
{
	return e ? e->found : NULL;
}

/* ------------------------------------------------------------ hwdb */

/*
 * udev's hardware database (vendors' names, by their IDs): Inix has
 * none, so it knows of nothing.
 */
struct udev_hwdb {
	int refs;
};

struct udev_hwdb *udev_hwdb_new(struct udev *u)
{
	struct udev_hwdb *h = calloc(1, sizeof(*h));
	if (h)
		h->refs = 1;
	return h;
}

struct udev_hwdb *udev_hwdb_ref(struct udev_hwdb *h)
{
	if (h)
		h->refs++;
	return h;
}

struct udev_hwdb *udev_hwdb_unref(struct udev_hwdb *h)
{
	if (h && --h->refs == 0)
		free(h);
	return NULL;
}

struct udev_list_entry *udev_hwdb_get_properties_list_entry(struct udev_hwdb *h,
    const char *modalias, unsigned flags)
{
	return NULL;
}
