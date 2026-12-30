/*
 * The card, served as Linux's ALSA devices are, at /dev/snd: a small
 * file system of its own (libfs's device operations, <inix/fs.h>) with
 *
 *   controlC0   the control device: the card, its mixer's elements and
 *               jacks, and their events (ctl.c)
 *   pcmC0D0p    the playback PCM device: every output at once (pcm.c)
 *
 * whose ioctls are ALSA's (<sound/asound.h>), carried as <inix/ioctl.h>
 * says.  Requests are served one at a time.  The controller's
 * interrupts (MSI) wake a thread of ours, which has notify run with
 * the requests, as one; so does a ticker, while a stream runs, in case
 * an interrupt was missed or there are none (no MSI: it is then polled).
 */
#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <inix/fs.h>
#include <inix/ipc.h>
#include <inix/sys.h>
#include <inix/thread.h>
#include "hda.h"

#define SND_MAJOR 116                   /* (Linux's) */

struct hda *card;
static int irq = -1;                    /* the controller's interrupts come here (-1: none) */

enum kind { NODE_DIR, NODE_CONTROL, NODE_PCM };

struct fs_node {
	const char *name;
	uint64_t ino;
	enum kind kind;
	unsigned minor;
};

static struct fs_node root = { "", 1, NODE_DIR, 0 },
		      control = { "controlC0", 2, NODE_CONTROL, 0 },
		      playback = { "pcmC0D0p", 3, NODE_PCM, 16 };

/* An open device: which, and its own state (ctl.c's, pcm.c's). */
struct sfile {
	enum kind kind;
	void *p;
};

static int d_lookup(const char *path, struct fs_node **node)
{
	if (!*path)
		*node = &root;
	else if (strcmp(path, control.name) == 0)
		*node = &control;
	else if (strcmp(path, playback.name) == 0)
		*node = &playback;
	else
		return -ENOENT;
	return 0;
}

static int d_stat(struct fs_node *n, struct stat *st)
{
	*st = (struct stat){
		.st_ino = n->ino,
		.st_mode = n->kind == NODE_DIR ? S_IFDIR | 0755 : S_IFCHR | 0666,
		.st_nlink = n->kind == NODE_DIR ? 2 : 1,
		.st_rdev = n->kind == NODE_DIR ? 0 : makedev(SND_MAJOR, n->minor),
	};
	return 0;
}

static ssize_t d_read(struct fs_node *n, off_t off, void *buf, size_t len)
{
	return n->kind == NODE_DIR ? -EISDIR : -EINVAL;
}

static int d_readdir(struct fs_node *n, uint64_t *cookie, struct fs_dirbuf *b)
{
	static const struct fs_node dot = { ".", 1, NODE_DIR, 0 }, dotdot = { "..", 1, NODE_DIR, 0 };
	static const struct fs_node *const nodes[] = { &dot, &dotdot, &control, &playback };
	for (; *cookie < sizeof(nodes) / sizeof(nodes[0]); ++*cookie) {
		const struct fs_node *e = nodes[*cookie];
		if (!fs_dirbuf_add(b, e->ino, e->kind == NODE_DIR ? DT_DIR : DT_CHR, e->name,
				   strlen(e->name)))
			break;
	}
	return 0;
}

static int d_open(struct fs_node *n, int flags, const struct cred *cr, void **state)
{
	struct sfile *f = malloc(sizeof(*f));
	if (!f)
		return -ENOMEM;
	f->kind = n->kind;
	int err = n->kind == NODE_CONTROL ? ctl_open(&f->p) : pcm_open(&f->p);
	if (err) {
		free(f);
		return err;
	}
	*state = f;
	return 0;
}

static long d_request(void *state, struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	struct sfile *f = state;
	return f->kind == NODE_CONTROL ? ctl_request(f->p, req, buf, reply) :
				    pcm_request(f->p, req, buf, reply);
}

static void d_release(void *state)
{
	struct sfile *f = state;
	if (f->kind == NODE_CONTROL)
		ctl_release(f->p);
	else
		pcm_release(f->p);
	free(f);
}

/* The controller's news: jacks' unsolicited responses, the stream's progress. */
static void d_notify(void)
{
	hda_rirb_poll(card);
	while (card->nunsol) {
		/* (Seeing to one may send commands, and keep more.) */
		uint32_t resp = card->unsol[0].resp;
		unsigned cad = card->unsol[0].cad;
		memmove(&card->unsol[0], &card->unsol[1], --card->nunsol * sizeof(card->unsol[0]));
		ctl_unsol(cad, resp);
	}
	pcm_interrupt();
}

static void interrupts(void *arg)
{
	(void)arg;
	for (;;) {
		struct ipc_msg m = { 0 };
		if (ipc_recv(irq, &m) == 0)
			fs_notify();
	}
}

/* A look at a running stream every so often (pcm_tick); without interrupts, at the jacks too. */
static void ticker(void *arg)
{
	(void)arg;
	for (;;) {
		uint64_t ns = pcm_tick();
		if (ns == 0)
			ns = irq >= 0 ? 500 * MS : 200 * MS;
		sys_sleep(ns);
		if (pcm_tick() || irq < 0)
			fs_notify();
	}
}

static const struct fs_ops ops = {
	.lookup = d_lookup,
	.stat = d_stat,
	.read = d_read,
	.readdir = d_readdir,
	.open = d_open,
	.request = d_request,
	.release = d_release,
	.notify = d_notify,
};

void snd_serve(struct hda *h, int irq_ep)
{
	card = h;
	irq = irq_ep;
	unsigned index = GCAP_ISS(rd16(h, GCAP));       /* the first output stream */
	if (GCAP_OSS(rd16(h, GCAP)) == 0 || !pcm_init(h, index) || ctl_init(h) < 0) {
		syslog(LOG_ERR, "hda%d: cannot set the card up", h->index);
		exit(1);
	}
	if (irq >= 0 && thread_create(interrupts, NULL, 16384) < 0)
		irq = -1;
	if (irq >= 0)
		wr32(h, INTCTL, INTCTL_GIE | INTCTL_CIE | 1u << index);
	if (thread_create(ticker, NULL, 16384) < 0) {
		syslog(LOG_ERR, "hda%d: no thread for the ticker", h->index);
		exit(1);
	}
	char id[16], name[64];
	ctl_card_name(id, sizeof(id), name, sizeof(name));
	syslog(LOG_INFO, "card0: %s (hda%d)%s", name, h->index, irq < 0 ? ", polled" : "");
	fs_serve(&ops);
}
