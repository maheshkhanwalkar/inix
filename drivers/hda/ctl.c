/*
 * The control device, /dev/snd/controlC0: what the card is, and its
 * elements, as ALSA's mixer and jack controls:
 *
 *   Master Playback Volume  the outputs' volume amplifiers, left and
 *                           right (with their dB scale, as TLV data)
 *   Master Playback Switch  ... on or muted
 *   Speaker Playback Switch, Headphone ..., Line Out ...
 *                           each output's pin driven or not
 *   Headphone Jack, ...     whether something is plugged in (read only),
 *                           one for each output's jack that can tell
 *   Speaker Phantom Jack, ...  the others' (always plugged in)
 *
 * Every output plays the same: a speaker is switched off while
 * headphones are plugged in (as Linux's generic driver does: its
 * "auto-mute").  A program that subscribes is told of changes (an
 * element's value: a write, a jack) as events it reads.
 *
 * The names are Linux's, which PipeWire's card profiles look for: a
 * port for each output it finds a switch or jack of, and available
 * unless its jack says it is unplugged.  (With only a headphone jack,
 * unplugged, there would be no output at all.)
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <inix/fs.h>
#include <inix/ioctl.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <sound/asound.h>
#include <sound/tlv.h>
#include "hda.h"

#define MAX_ELEMS  (2 + 4 * MAX_PATHS)    /* (two codecs' outputs: a switch and a jack each) */
#define MAX_EVENTS 32

enum { EL_VOLUME, EL_SWITCH, EL_OUT, EL_JACK, EL_PHANTOM };

struct elem {
	struct snd_ctl_elem_id id;
	int kind;                       /* EL_* */
	snd_ctl_elem_type_t type;
	unsigned access;
	unsigned count;                 /* values */
	long min, max;
	long value[2];
	struct codec *c;                /* (an output's, a jack's) */
	struct path *p;
	int db_min, db_step;            /* (the volume's: 0.01 dB) */
};

static struct hda *h;
static struct elem elems[MAX_ELEMS];
static unsigned nelems;

/* An open control device. */
struct ctl_file {
	struct ctl_file *next;
	bool subscribed;
	unsigned nevents;
	struct snd_ctl_event events[MAX_EVENTS];
	uint64_t reader;                /* a read waiting for events: its token (0: none) */
	size_t reader_max;
	struct watchers watchers;
};

static struct ctl_file *files;

/* -------------------------------------------------------- the card */

void ctl_card_name(char *id, size_t idlen, char *name, size_t namelen)
{
	bool pch = intel_skl_plus(&card->pci);
	snprintf(id, idlen, "%s", pch ? "PCH" : "Intel");
	snprintf(name, namelen, "HDA Intel%s", pch ? " PCH" : "");
}

/* The first codec with outputs: the card's mixer. */
static struct codec *main_codec(void)
{
	for (unsigned cad = 0; cad < MAX_CODECS; cad++)
		if (h->codecs[cad].afg && h->codecs[cad].nout)
			return &h->codecs[cad];
	return NULL;
}

static long card_info(struct snd_ctl_card_info *ci)
{
	struct codec *c = main_codec();
	char id[16], name[32];

	ctl_card_name(id, sizeof(id), name, sizeof(name));
	memset(ci, 0, sizeof(*ci));
	ci->card = 0;
	memcpy(ci->id, id, strlen(id));
	snprintf((char *)ci->driver, sizeof(ci->driver), "HDA-Intel");
	snprintf((char *)ci->name, sizeof(ci->name), "%s", name);
	snprintf((char *)ci->longname, sizeof(ci->longname), "%s at %02x:%02x.%x", name,
	    h->pci.bus, h->pci.dev, h->pci.fn);
	snprintf((char *)ci->mixername, sizeof(ci->mixername), "%s", c ? codec_name(c) : "");
	if (c)
		snprintf((char *)ci->components, sizeof(ci->components), "HDA:%08x,%08x,%08x",
		    c->vendor, c->subsystem, c->revision);
	return 0;
}

/* ------------------------------------------------------- elements */

static struct elem *add(snd_ctl_elem_iface_t iface, const char *name, int kind)
{
	struct elem *e = &elems[nelems];
	*e = (struct elem){ .kind = kind };
	e->id.numid = ++nelems;
	e->id.iface = iface;
	snprintf((char *)e->id.name, sizeof(e->id.name), "%s", name);
	for (unsigned i = 0; i + 1 < nelems; i++)       /* (the same name again: the next index) */
		if (strcmp((char *)elems[i].id.name, name) == 0 && elems[i].id.iface == iface)
			e->id.index = elems[i].id.index + 1;
	return e;
}

static struct elem *find_kind(int kind)
{
	for (unsigned i = 0; i < nelems; i++)
		if (elems[i].kind == kind)
			return &elems[i];
	return NULL;
}

/* An element by its id: its number, or (0) its interface, device, name and index. */
static struct elem *find(const struct snd_ctl_elem_id *id)
{
	if (id->numid)
		return id->numid <= nelems ? &elems[id->numid - 1] : NULL;
	for (unsigned i = 0; i < nelems; i++) {
		struct elem *e = &elems[i];
		if (e->id.iface == id->iface && e->id.device == id->device &&
		    e->id.subdevice == id->subdevice && e->id.index == id->index &&
		    strncmp((char *)e->id.name, (const char *)id->name, sizeof(e->id.name)) == 0)
			return e;
	}
	return NULL;
}

/* Every output's amplifiers, as the volume and switch say. */
static void apply_volume(void)
{
	struct elem *vol = find_kind(EL_VOLUME), *sw = find_kind(EL_SWITCH);
	for (unsigned cad = 0; cad < MAX_CODECS; cad++) {
		struct codec *c = &h->codecs[cad];
		for (unsigned i = 0; c->afg && i < c->nout; i++) {
			long gain[2] = { 0, 0 };
			bool on[2] = { true, true };
			for (int ch = 0; ch < 2; ch++) {
				gain[ch] = vol ? vol->value[ch] : (long)AMP_OFFSET(c->out[i].vol_caps);
				on[ch] = sw ? sw->value[ch] : true;
			}
			codec_set_volume(h, c, &c->out[i], gain, on);
		}
	}
}

/*
 * Each output's pin, driven if its switch is on, unless it is a speaker
 * (or line out) and headphones are plugged in.
 */
static void apply_pins(void)
{
	bool hp = false;
	for (unsigned i = 0; i < nelems; i++)
		if (elems[i].kind == EL_JACK && codec_pin_device(elems[i].c, elems[i].p) == DEV_HP_OUT)
			hp |= elems[i].p->present;
	for (unsigned i = 0; i < nelems; i++) {
		struct elem *e = &elems[i];
		if (e->kind == EL_OUT)
			codec_pin_out(h, e->c, e->p, e->value[0] &&
			    !(hp && codec_pin_device(e->c, e->p) != DEV_HP_OUT));
	}
}

/* ---------------------------------------------------------- events */

/* Tell the subscribers that element e changed (SNDRV_CTL_EVENT_MASK_*). */
static void event(struct elem *e, unsigned mask)
{
	for (struct ctl_file *f = files; f; f = f->next) {
		if (!f->subscribed)
			continue;
		struct snd_ctl_event *ev = NULL;
		for (unsigned i = 0; i < f->nevents && !ev; i++)        /* (one each, as Linux) */
			if (f->events[i].data.elem.id.numid == e->id.numid)
				ev = &f->events[i];
		if (!ev && f->nevents == MAX_EVENTS)
			continue;               /* (a reader that never reads: dropped) */
		if (!ev) {
			ev = &f->events[f->nevents++];
			*ev = (struct snd_ctl_event){ .type = SNDRV_CTL_EVENT_ELEM };
			ev->data.elem.id = e->id;
		}
		ev->data.elem.mask |= mask;

		if (f->reader) {
			size_t n = 0;
			while (n < f->nevents && (n + 1) * sizeof(*ev) <= f->reader_max)
				n++;
			if (n && server_waiting(f->reader)) {
				server_reply(f->reader, n * sizeof(*ev), f->events, n * sizeof(*ev));
				memmove(f->events, f->events + n, (f->nevents - n) * sizeof(*ev));
				f->nevents -= n;
			}
			f->reader = 0;
		}
		server_wake(&f->watchers, f->nevents ? EPOLLIN : 0);
	}
}

/* A jack's unsolicited response: sense it again, and tell. */
void ctl_unsol(unsigned cad, uint32_t resp)
{
	unsigned tag = UNSOL_TAG(resp);
	if (tag == 0 || tag > nelems)
		return;
	struct elem *e = &elems[tag - 1];
	if (e->kind != EL_JACK || e->c->cad != cad)
		return;
	bool was = e->p->present;
	if (codec_jack_sense(h, e->c, e->p) != was) {
		e->value[0] = e->p->present;
		apply_pins();
		event(e, SNDRV_CTL_EVENT_MASK_VALUE);
	}
}

/* ----------------------------------------------------------- setup */

/* An output's name, as Linux has it (and its elements': "Speaker Playback Switch"). */
static const char *out_name(unsigned dev)
{
	return dev == DEV_HP_OUT ? "Headphone" : dev == DEV_SPEAKER ? "Speaker" : "Line Out";
}

/* A switch, or a jack, of one value: on. */
static struct elem *add_bool(snd_ctl_elem_iface_t iface, const char *name, const char *what,
			     int kind, unsigned access, struct codec *c, struct path *p)
{
	char full[sizeof(((struct snd_ctl_elem_id *)0)->name)];
	snprintf(full, sizeof(full), "%s %s", name, what);
	struct elem *e = add(iface, full, kind);
	e->type = SNDRV_CTL_ELEM_TYPE_BOOLEAN;
	e->access = access;
	e->count = 1;
	e->max = 1;
	e->value[0] = 1;
	e->c = c;
	e->p = p;
	return e;
}

int ctl_init(struct hda *hda)
{
	h = hda;
	struct path *vp = NULL;
	bool can_mute = false;

	for (unsigned cad = 0; cad < MAX_CODECS; cad++) {
		struct codec *c = &h->codecs[cad];
		for (unsigned i = 0; c->afg && i < c->nout; i++) {
			codec_enable_output(h, c, &c->out[i]);
			if (!vp && c->out[i].vol)
				vp = &c->out[i];
			can_mute |= c->out[i].vol || c->out[i].mute;
		}
	}
	if (vp) {
		/* Steps of 0.25 dB times (size + 1); 0 dB at the offset, where it starts. */
		struct elem *e = add(SNDRV_CTL_ELEM_IFACE_MIXER, "Master Playback Volume", EL_VOLUME);
		unsigned step = (AMP_STEP_SIZE(vp->vol_caps) + 1) * 25;
		e->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
		e->access = SNDRV_CTL_ELEM_ACCESS_READWRITE | SNDRV_CTL_ELEM_ACCESS_TLV_READ;
		e->count = 2;
		e->max = AMP_STEPS(vp->vol_caps);
		e->value[0] = e->value[1] = AMP_OFFSET(vp->vol_caps) <= e->max ?
					    AMP_OFFSET(vp->vol_caps) : e->max;
		e->db_min = -(int)(AMP_OFFSET(vp->vol_caps) * step);
		e->db_step = step;
	}
	if (can_mute) {
		struct elem *e = add(SNDRV_CTL_ELEM_IFACE_MIXER, "Master Playback Switch", EL_SWITCH);
		e->type = SNDRV_CTL_ELEM_TYPE_BOOLEAN;
		e->access = SNDRV_CTL_ELEM_ACCESS_READWRITE;
		e->count = 2;
		e->max = 1;
		e->value[0] = e->value[1] = 1;
	}
	apply_volume();
	for (unsigned cad = 0; cad < MAX_CODECS; cad++) {
		struct codec *c = &h->codecs[cad];
		for (unsigned i = 0; c->afg && i < c->nout && nelems < MAX_ELEMS; i++)
			add_bool(SNDRV_CTL_ELEM_IFACE_MIXER, out_name(codec_pin_device(c, &c->out[i])),
			    "Playback Switch", EL_OUT, SNDRV_CTL_ELEM_ACCESS_READWRITE, c, &c->out[i]);
	}
	for (unsigned cad = 0; cad < MAX_CODECS; cad++) {
		struct codec *c = &h->codecs[cad];
		for (unsigned i = 0; c->afg && i < c->nout && nelems < MAX_ELEMS; i++) {
			struct path *p = &c->out[i];
			const char *name = out_name(codec_pin_device(c, p));
			if (!p->jack) {
				add_bool(SNDRV_CTL_ELEM_IFACE_CARD, name, "Phantom Jack", EL_PHANTOM,
				    SNDRV_CTL_ELEM_ACCESS_READ, c, p);
				continue;
			}
			struct elem *e = add_bool(SNDRV_CTL_ELEM_IFACE_CARD, name, "Jack", EL_JACK,
			    SNDRV_CTL_ELEM_ACCESS_READ | SNDRV_CTL_ELEM_ACCESS_VOLATILE, c, p);
			codec_jack_enable(h, c, p, e->id.numid);        /* (its number, its tag) */
			e->value[0] = p->present;
		}
	}
	apply_pins();
	return 0;
}

/* --------------------------------------------------------- requests */

static long elem_list(struct ioc_req *io)
{
	struct snd_ctl_elem_list *l = (void *)io->arg;
	unsigned room = io->len[0];
	l->count = nelems;
	l->used = 0;
	memset(io->out[0], 0, room * sizeof(struct snd_ctl_elem_id));
	for (unsigned i = l->offset; i < nelems && l->used < room; i++)
		((struct snd_ctl_elem_id *)io->out[0])[l->used++] = elems[i].id;
	return 0;
}

static long elem_info(struct snd_ctl_elem_info *info)
{
	struct elem *e = find(&info->id);
	if (!e)
		return -ENOENT;
	memset(info, 0, sizeof(*info));
	info->id = e->id;
	info->type = e->type;
	info->access = e->access;
	info->count = e->count;
	if (e->type == SNDRV_CTL_ELEM_TYPE_INTEGER) {
		info->value.integer.min = e->min;
		info->value.integer.max = e->max;
		info->value.integer.step = 0;
	}
	return 0;
}

static long elem_read(struct snd_ctl_elem_value *v)
{
	struct elem *e = find(&v->id);
	if (!e)
		return -ENOENT;
	if (e->kind == EL_JACK)
		e->value[0] = e->p->present;
	v->id = e->id;
	memset(&v->value, 0, sizeof(v->value));
	for (unsigned i = 0; i < e->count; i++)
		v->value.integer.value[i] = e->value[i];
	return 0;
}

static long elem_write(struct snd_ctl_elem_value *v)
{
	struct elem *e = find(&v->id);
	bool changed = false;
	if (!e)
		return -ENOENT;
	if (!(e->access & SNDRV_CTL_ELEM_ACCESS_WRITE))
		return -EPERM;
	for (unsigned i = 0; i < e->count; i++)
		if (v->value.integer.value[i] < e->min || v->value.integer.value[i] > e->max)
			return -EINVAL;
	for (unsigned i = 0; i < e->count; i++) {
		changed |= e->value[i] != v->value.integer.value[i];
		e->value[i] = v->value.integer.value[i];
	}
	v->id = e->id;
	if (changed) {
		if (e->kind == EL_OUT)
			apply_pins();
		else
			apply_volume();
		event(e, SNDRV_CTL_EVENT_MASK_VALUE);
	}
	return 0;
}

/* An element's TLV data: the volume's dB scale. */
static long tlv_read(struct ioc_req *io)
{
	struct snd_ctl_tlv *t = (void *)io->arg;
	struct elem *e = t->numid && t->numid <= nelems ? &elems[t->numid - 1] : NULL;
	if (!e)
		return -ENOENT;
	if (!(e->access & SNDRV_CTL_ELEM_ACCESS_TLV_READ))
		return -ENXIO;
	unsigned tlv[] = { SNDRV_CTL_TLVD_DB_SCALE_ITEM(e->db_min, e->db_step, 0) };
	if (io->len[0] < (long)sizeof(tlv))
		return -ENOMEM;
	ioc_put(io, 0, tlv, sizeof(tlv));
	return 0;
}

static long do_ioctl(struct ctl_file *f, struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	static struct ioc_req io;
	static char out[IPC_MAX_BULK];
	long r = ioc_unpack(&io, req, buf, 0, out, sizeof(out));
	int *ip = (int *)io.arg;

	if (r < 0)
		return r;
	switch (io.request) {
	case SNDRV_CTL_IOCTL_PVERSION:
		*ip = SNDRV_CTL_VERSION;
		break;
	case SNDRV_CTL_IOCTL_CARD_INFO:
		r = card_info((void *)io.arg);
		break;
	case SNDRV_CTL_IOCTL_ELEM_LIST:
		r = elem_list(&io);
		break;
	case SNDRV_CTL_IOCTL_ELEM_INFO:
		r = elem_info((void *)io.arg);
		break;
	case SNDRV_CTL_IOCTL_ELEM_READ:
		r = elem_read((void *)io.arg);
		break;
	case SNDRV_CTL_IOCTL_ELEM_WRITE:
		r = elem_write((void *)io.arg);
		break;
	case SNDRV_CTL_IOCTL_ELEM_LOCK:
	case SNDRV_CTL_IOCTL_ELEM_UNLOCK:
		r = find((void *)io.arg) ? 0 : -ENOENT;
		break;
	case SNDRV_CTL_IOCTL_ELEM_ADD:
	case SNDRV_CTL_IOCTL_ELEM_REPLACE:
	case SNDRV_CTL_IOCTL_ELEM_REMOVE:
		r = -EPERM;             /* (no elements of programs' own) */
		break;
	case SNDRV_CTL_IOCTL_TLV_READ:
		r = tlv_read(&io);
		break;
	case SNDRV_CTL_IOCTL_TLV_WRITE:
	case SNDRV_CTL_IOCTL_TLV_COMMAND:
		r = -ENXIO;
		break;
	case SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS:
		if (*ip < 0) {
			*ip = f->subscribed;
		} else {
			f->subscribed = *ip;
			if (!f->subscribed)
				f->nevents = 0;
		}
		break;
	case SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE:
		*ip = *ip < 0 ? 0 : -1;         /* (one PCM device: 0) */
		break;
	case SNDRV_CTL_IOCTL_PCM_INFO: {
		struct snd_pcm_info *pi = (void *)io.arg;
		if (pi->device != 0)
			r = -ENXIO;
		else if (pi->stream != SNDRV_PCM_STREAM_PLAYBACK || pi->subdevice != 0)
			r = -ENOENT;            /* (no capture yet) */
		else
			r = pcm_info(pi);
		break;
	}
	case SNDRV_CTL_IOCTL_PCM_PREFER_SUBDEVICE:
		break;
	case SNDRV_CTL_IOCTL_POWER_STATE:
		*ip = SNDRV_CTL_POWER_D0;
		break;
	case SNDRV_CTL_IOCTL_POWER:
		r = *ip == SNDRV_CTL_POWER_D0 ? 0 : -EINVAL;
		break;
	default:
		return -ENOTTY;
	}
	if (r >= 0) {
		reply->sbuf = out;
		reply->slen = ioc_pack(&io);
	}
	return r;
}

/* Events, as many whole ones as fit; with none, wait (unless IO_NOWAIT). */
static long do_read(struct ctl_file *f, struct ipc_msg *req, struct ipc_msg *reply)
{
	static struct snd_ctl_event copy[MAX_EVENTS];
	size_t max = req->w[1] < IPC_MAX_BULK ? req->w[1] : IPC_MAX_BULK, n = 0;

	if (max < sizeof(struct snd_ctl_event))
		return -EINVAL;
	if (f->nevents == 0) {
		if (req->w[2] & IO_NOWAIT)
			return -EAGAIN;
		if (f->reader)
			return -EBUSY;          /* (one reader at a time) */
		f->reader = req->token;
		f->reader_max = max;
		return SERVER_DEFER;
	}
	while (n < f->nevents && (n + 1) * sizeof(copy[0]) <= max)
		n++;
	memcpy(copy, f->events, n * sizeof(copy[0]));
	memmove(f->events, f->events + n, (f->nevents - n) * sizeof(copy[0]));
	f->nevents -= n;
	reply->sbuf = copy;
	reply->slen = n * sizeof(copy[0]);
	return reply->slen;
}

int ctl_open(void **file)
{
	struct ctl_file *f = calloc(1, sizeof(*f));
	if (!f)
		return -ENOMEM;
	f->next = files;
	files = f;
	*file = f;
	return 0;
}

long ctl_request(void *file, struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	struct ctl_file *f = file;
	switch (IPC_LABEL(req->tag)) {
	case FILE_IOCTL:
		return do_ioctl(f, req, buf, reply);
	case FILE_READ:
		return do_read(f, req, reply);
	case FILE_WRITE:
		return -EINVAL;
	case FILE_POLL:
		return server_poll(&f->watchers, req, f->nevents ? EPOLLIN : 0);
	default:
		return FS_UNHANDLED;
	}
}

void ctl_release(void *file)
{
	struct ctl_file *f = file;
	for (struct ctl_file **p = &files; *p; p = &(*p)->next)
		if (*p == f) {
			*p = f->next;
			break;
		}
	server_unwatch(&f->watchers);
	free(f);
}
