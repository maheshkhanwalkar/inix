/*
 * switch: a virtual Ethernet switch on each network controller, so that
 * more than one Internet server can share it (a jail's own: jail(8)).
 *
 * The drivers register each controller as nic/en0, ...  We attach to
 * each, listening for every address (NET_PROMISC), and register a port
 * for it as net/en0, ..., with the controller's own address: the
 * system's inet uses that as it would the controller.  SWITCH_PORT
 * makes another port on a controller, with an address of its own
 * (02:49:4e:..., locally administered), for whoever asked (root) to
 * hand to another inet.  A port speaks NET_* (<inix/proto.h>) as a
 * driver does; one made by SWITCH_PORT goes when its handles do.  Its
 * address goes by its slot, 02:49:4e:<interface>:00:<slot>, so that the
 * next port there has it again, and gets the same address from DHCP
 * rather than another lease.
 *
 * Frames go by their destination address, as a learning switch's would,
 * except that we need learn nothing, since we gave each port its
 * address: to the port that has it, to every port (and out) if it is
 * broadcast or multicast, and out of the controller otherwise.  From
 * the controller, a frame for no port of ours is dropped.  A port sends
 * from its own address only: we write it into each frame it sends.
 *
 * Each port keeps up to QLEN frames for its client to fetch (NET_RECV);
 * more are dropped, as a controller's full ring would.  We never wait on
 * a port's client, only on the controllers, which answer at once.
 *
 * For testing, a port's link can be made a bad one (SWITCH_IMPAIR):
 * frames to and from it lost, duplicated, reordered and delayed, as
 * Linux's netem does, so that two Internet servers on one machine can
 * be tried against what a real network does to them.  A frame delayed
 * waits in a list by when it is due, which the timer goes through; a
 * frame reordered waits REORDER_NS longer, so the frames behind it
 * overtake it.  The randomness is a generator seeded by the request,
 * for runs that can be repeated (as far as their timing allows).
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>

#define MAX_LINKS   8
#define MAX_PORTS   32
#define QLEN        64                  /* frames a port keeps */
#define FRAME_MAX   1518
#define PORT_BADGE  0x100               /* + the port's index, its generation above */
#define NOTIFY_LINK 1                   /* << the controller's index */
#define REORDER_NS  5000000ull          /* how much longer a reordered frame waits */
#define MAX_DELAYED 4096                /* frames waiting in all (more are lost) */
#define DELAY_MAX   10000000u           /* µs: the longest delay asked for (10 s) */

struct frame {
	uint16_t len;
	uint8_t data[FRAME_MAX];
};

/* How bad a port's link is (SWITCH_IMPAIR). */
struct impair {
	uint32_t loss, dup, reorder;        /* per million frames */
	uint64_t delay;                     /* ns, each way */
	uint64_t rng;                       /* the generator's state */
};

/* A frame waiting to go to a port (in) or from it (out), on a bad link. */
struct delayed {
	struct delayed *next;
	uint64_t due;                       /* sys_clock() */
	int port;
	uint32_t gen;                       /* (the port's: gone if it changed) */
	bool in;
	uint16_t len;
	uint8_t data[];
};

/* A controller, the uplink of its ports. */
struct link {
	char name[8];
	int nic;                            /* its driver's handle */
	unsigned mtu;
};

struct port {
	bool used;
	bool made;                          /* by SWITCH_PORT (not a controller's own) */
	uint32_t gen;
	int link;
	uint8_t mac[6];
	int client;                         /* endpoint to notify; 0: not attached */
	uint64_t client_bits;
	struct frame *q;                    /* QLEN of them, a ring */
	int head, count;
	bool impaired;
	struct impair imp;
};

static int endpoint;
static struct link links[MAX_LINKS];
static int nlinks;
static struct port ports[MAX_PORTS];
static int ndelayed;                    /* frames waiting (see dq) */

static uint64_t port_badge(const struct port *p)
{
	return (uint64_t)p->gen << 32 | (PORT_BADGE + (p - ports));
}

static struct port *port_get(uint64_t badge)
{
	uint64_t i = (uint32_t)badge - PORT_BADGE;
	if ((uint32_t)badge < PORT_BADGE || i >= MAX_PORTS || !ports[i].used ||
	    ports[i].gen != badge >> 32)
		return NULL;
	return &ports[i];
}

/* A port on link with address mac (NULL: one of its slot's, made by SWITCH_PORT). */
static struct port *port_new(int link, const uint8_t mac[6])
{
	for (int i = 0; i < MAX_PORTS; i++) {
		struct port *p = &ports[i];
		if (p->used)
			continue;
		if (!(p->q = malloc(QLEN * sizeof(*p->q))))
			return NULL;
		p->used = true;
		p->made = !mac;
		p->gen++;
		p->link = link;
		if (mac)
			memcpy(p->mac, mac, 6);
		else
			memcpy(p->mac, (uint8_t[6]){ 0x02, 0x49, 0x4e, link, 0, i }, 6);  /* 02:"IN"... */
		p->client = 0;
		p->head = p->count = 0;
		p->impaired = false;
		return p;
	}
	return NULL;
}

static void port_free(struct port *p)
{
	if (p->client)
		sys_handle_close(p->client);
	free(p->q);
	p->used = false;
	p->q = NULL;
}

/* ------------------------------------------------------------- delivery */

/* Keep a frame for p's client, and tell it if it had none waiting. */
static void deliver(struct port *p, const uint8_t *frame, size_t len)
{
	if (!p->client || p->count == QLEN)
		return;                         /* nobody to fetch it, or full: dropped */
	struct frame *f = &p->q[(p->head + p->count) % QLEN];
	f->len = len;
	memcpy(f->data, frame, len);
	if (p->count++ == 0)
		ipc_notify(p->client, p->client_bits);
}

static void send_out(struct link *l, const uint8_t *frame, size_t len)
{
	struct ipc_msg m = { .tag = NET_SEND, .sbuf = frame, .slen = len };
	ipc_rpc(l->nic, &m);                    /* (a full ring drops it) */
}

static void forward(int link, struct port *src, const uint8_t *frame, size_t len);

/* ------------------------------------------------------------ bad links */

/*
 * Frames waiting, in two queues: those only delayed, and those held
 * back longer to be reordered.  Each is in the order it is due, since
 * every frame in it waits as long as the one before it (unless the
 * delay is changed meanwhile, when a few wait a little longer).
 */
static struct dqueue {
	struct delayed *head, **tail;
} dq[2] = { { NULL, &dq[0].head }, { NULL, &dq[1].head } };

/* A number in [0, 1000000), from the port's generator (xorshift64*). */
static uint32_t chance(struct impair *im)
{
	im->rng ^= im->rng >> 12;
	im->rng ^= im->rng << 25;
	im->rng ^= im->rng >> 27;
	return (uint32_t)((im->rng * 0x2545f4914f6cdd1dull) >> 32) % 1000000;
}

/* Where a frame to (in) or from p goes, now. */
static void pass(struct port *p, bool in, const uint8_t *frame, size_t len)
{
	if (in)
		deliver(p, frame, len);
	else
		forward(p->link, p, frame, len);
}

static void hold(struct port *p, bool in, const uint8_t *frame, size_t len, int queue,
		 uint64_t wait)
{
	struct delayed *d;
	if (ndelayed == MAX_DELAYED || !(d = malloc(sizeof(*d) + len)))
		return;                         /* (lost) */
	*d = (struct delayed){ .due = sys_clock() + wait, .port = p - ports, .gen = p->gen,
			       .in = in, .len = len };
	memcpy(d->data, frame, len);
	*dq[queue].tail = d;
	dq[queue].tail = &d->next;
	ndelayed++;
}

/* A frame to (in) or from p, over its link: as bad as it was made. */
static void impair(struct port *p, bool in, const uint8_t *frame, size_t len)
{
	struct impair *im = &p->imp;
	if (chance(im) < im->loss)
		return;
	int copies = chance(im) < im->dup ? 2 : 1;
	for (int i = 0; i < copies; i++) {
		bool late = chance(im) < im->reorder;
		if (late)
			hold(p, in, frame, len, 1, im->delay + REORDER_NS);
		else if (im->delay)
			hold(p, in, frame, len, 0, im->delay);
		else
			pass(p, in, frame, len);
	}
}

/* Send on the frames that are due; returns when the next one is (0: none). */
static uint64_t tick(uint64_t now)
{
	for (;;) {
		struct dqueue *q = NULL;
		for (int i = 0; i < 2; i++)
			if (dq[i].head && (!q || dq[i].head->due < q->head->due))
				q = &dq[i];
		if (!q)
			return 0;
		struct delayed *d = q->head;
		if (d->due > now)
			return d->due;
		if (!(q->head = d->next))
			q->tail = &q->head;
		ndelayed--;
		struct port *p = &ports[d->port];
		if (p->used && p->gen == d->gen)       /* (the port may have gone) */
			pass(p, d->in, d->data, d->len);
		free(d);
	}
}

/* SWITCH_IMPAIR, on port p. */
static long set_impair(struct port *p, const struct ipc_msg *req)
{
	uint32_t delay = req->w[3];
	if (req->w[0] > 1000000 || req->w[1] > 1000000 || req->w[2] > 1000000 ||
	    delay > DELAY_MAX)
		return -EINVAL;
	p->imp = (struct impair){ .loss = req->w[0], .dup = req->w[1], .reorder = req->w[2],
				  .delay = delay * 1000ull,
				  .rng = (req->w[3] >> 32) * 0x9e3779b97f4a7c15ull + 1 };
	p->impaired = p->imp.loss || p->imp.dup || p->imp.reorder || p->imp.delay;
	return 0;
}

/* ------------------------------------------------------------ switching */

/* A frame for port p: kept for its client, over its link. */
static void enqueue(struct port *p, const uint8_t *frame, size_t len)
{
	if (p->impaired)
		impair(p, true, frame, len);
	else
		deliver(p, frame, len);
}

/* A frame on link from port src (NULL: in from the controller). */
static void forward(int link, struct port *src, const uint8_t *frame, size_t len)
{
	bool group = frame[0] & 1;              /* broadcast or multicast */
	bool ours = false;

	for (int i = 0; i < MAX_PORTS; i++) {
		struct port *p = &ports[i];
		if (!p->used || p->link != link || p == src)
			continue;
		if (group || memcmp(p->mac, frame, 6) == 0) {
			enqueue(p, frame, len);
			ours = true;
		}
	}
	if (src && (group || !ours))
		send_out(&links[link], frame, len);
}

/* The controller's own port (not one SWITCH_PORT made) has its address. */
static void update_mac(int i)
{
	struct ipc_msg m = { .tag = NET_INFO };
	if (ipc_rpc(links[i].nic, &m) < 0)
		return;
	for (int j = 0; j < MAX_PORTS; j++)
		if (ports[j].used && ports[j].link == i && !ports[j].made)
			for (int b = 0; b < 6; b++)
				ports[j].mac[b] = m.w[2] >> (8 * b);
}

/* The controller has frames (or its link changed): fetch and pass them on. */
static void link_poll(int i)
{
	static uint8_t batch[IPC_MAX_BULK];

	for (bool first = true;; first = false) {
		struct ipc_msg m = { .tag = NET_RECV, .rbuf = batch, .rmax = sizeof(batch) };
		if (ipc_rpc(links[i].nic, &m) < 0)
			return;
		if (m.w[1] == 0) {
			/*
			 * Woken for nothing: the link changed (and perhaps the
			 * controller's address, which its own port has).  Tell
			 * the ports' clients.
			 */
			if (first)
				update_mac(i);
			for (int j = 0; first && j < MAX_PORTS; j++)
				if (ports[j].used && ports[j].link == i && ports[j].client &&
				    ports[j].count == 0)
					ipc_notify(ports[j].client, ports[j].client_bits);
			return;
		}
		size_t off = 0;
		for (uint64_t n = 0; n < m.w[1] && off + 2 <= m.rlen; n++) {
			size_t fl = batch[off] | batch[off + 1] << 8;
			if (off + 2 + fl > m.rlen)
				break;
			if (fl >= 14 && fl <= FRAME_MAX)
				forward(i, NULL, batch + off + 2, fl);
			off += 2 + ((fl + 1) & ~(size_t)1);
		}
	}
}

/* -------------------------------------------------------------- requests */

static bool caller_is_root(uint64_t token)
{
	struct cred cr;
	return sys_ipc_cred(token, &cr) >= 0 && cred_is_root(&cr);
}

static uint64_t mac_word(const uint8_t mac[6])
{
	uint64_t w = 0;
	for (int i = 5; i >= 0; i--)
		w = w << 8 | mac[i];
	return w;
}

/*
 * A controller's own port is root's to attach to and to send and receive
 * on (it is the system's interface, in the name service for anyone to
 * look up); a made one, its holder's.
 */
static long port_request(struct port *p, struct ipc_msg *req, uint8_t *buf,
			 struct ipc_msg *reply)
{
	uint32_t label = IPC_LABEL(req->tag);
	if (!p->made && label != NET_INFO && !caller_is_root(req->token))
		return -EPERM;
	switch (label) {
	case NET_INFO: {
		struct ipc_msg m = { .tag = NET_INFO };
		long up = ipc_rpc(links[p->link].nic, &m);
		reply->w[1] = links[p->link].mtu;
		reply->w[2] = mac_word(p->mac);
		return up > 0;
	}
	case NET_ATTACH:
		if (!(req->tag & IPC_TAG_HANDLE))
			return -EINVAL;
		if (p->client)
			sys_handle_close(p->client);
		p->client = server_take_handle(req);
		p->client_bits = req->w[0];
		if (p->count)
			ipc_notify(p->client, p->client_bits);
		return 0;
	case NET_SEND:
		if (req->rlen < 14 || req->rlen > FRAME_MAX)
			return -EINVAL;
		memcpy(buf + 6, p->mac, 6);     /* (from its own address only) */
		if (p->impaired)
			impair(p, false, buf, req->rlen);
		else
			forward(p->link, p, buf, req->rlen);
		return 0;
	case SWITCH_IMPAIR:
		return set_impair(p, req);
	case NET_RECV: {
		size_t len = 0;
		reply->w[1] = 0;
		while (p->count) {
			struct frame *f = &p->q[p->head];
			size_t need = 2 + ((f->len + 1) & ~(size_t)1);
			if (len + need > IPC_MAX_BULK)
				break;                  /* the next batch takes it */
			buf[len] = f->len;
			buf[len + 1] = f->len >> 8;
			memcpy(buf + len + 2, f->data, f->len);
			len += need;
			reply->w[1]++;
			p->head = (p->head + 1) % QLEN;
			p->count--;
		}
		reply->sbuf = buf;
		reply->slen = len;
		return 0;
	}
	default:
		return -ENOSYS;
	}
}

/* SWITCH_PORT: a new port on controller w0, its handle watched. */
static long make_port(struct ipc_msg *req, struct ipc_msg *reply)
{
	if (!caller_is_root(req->token))
		return -EPERM;
	if (req->w[0] >= (uint64_t)nlinks)
		return -ENXIO;
	struct port *p = port_new(req->w[0], NULL);
	if (!p)
		return -ENOSPC;
	int h = sys_handle_dup_watched(endpoint, port_badge(p));
	if (h < 0) {
		port_free(p);
		return h;
	}
	reply->tag = IPC_TAG_HANDLE;
	reply->w[2] = mac_word(p->mac);
	reply->w[3] = h;                        /* (moved to the caller) */
	return 0;
}

/* The ports nobody holds any more. */
static void released(void)
{
	uint64_t badge;
	while (sys_badge_released(endpoint, &badge) == 0) {
		struct port *p = port_get(badge);
		if (p && p->made)
			port_free(p);
	}
}

static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY) {
		if (req->w[0] & IPC_NOTIFY_RELEASED)
			released();
		for (int i = 0; i < nlinks; i++)
			if (req->w[0] & (NOTIFY_LINK << i))
				link_poll(i);
		return 0;
	}
	if (req->badge == BADGE_SERVICE)
		return IPC_LABEL(req->tag) == SWITCH_PORT ? make_port(req, reply) : -ENOSYS;
	struct port *p = port_get(req->badge);
	return p ? port_request(p, req, buf, reply) : -EBADF;
}

/* Attach to controller nic/<name>, and register its own port as net/<name>. */
static void add_link(const char *name, int nic)
{
	struct link *l = &links[nlinks];
	struct ipc_msg m = { .tag = NET_INFO };
	if (ipc_rpc(nic, &m) < 0)
		goto fail;
	uint8_t mac[6];
	for (int b = 0; b < 6; b++)
		mac[b] = m.w[2] >> (8 * b);
	*l = (struct link){ .nic = nic, .mtu = m.w[1] };
	strlcpy(l->name, name, sizeof(l->name));

	int ep = sys_handle_dup(endpoint, BADGE_SERVICE);
	m = (struct ipc_msg){ .tag = NET_ATTACH | IPC_TAG_HANDLE,
			      .w = { NOTIFY_LINK << nlinks, NET_PROMISC, 0, ep } };
	long r = ep < 0 ? ep : ipc_rpc(nic, &m);
	if (ep >= 0)
		sys_handle_close(ep);           /* (the driver has its own copy) */
	struct port *p = r < 0 ? NULL : port_new(nlinks, mac);
	if (!p)
		goto fail;
	char path[4 + sizeof(l->name)];
	snprintf(path, sizeof(path), "net/%s", l->name);
	int h = sys_handle_dup(endpoint, port_badge(p));
	r = h < 0 ? h : ns_register(path, h);
	if (h >= 0)
		sys_handle_close(h);            /* (the name service has its own copy) */
	if (r < 0) {
		port_free(p);
		goto fail;
	}
	nlinks++;
	return;
fail:
	syslog(LOG_ERR, "cannot attach to nic/%s", name);
	sys_handle_close(nic);
}

int main(void)
{
	static uint8_t buf[IPC_MAX_BULK];
	char name[64], nics[MAX_LINKS][4 + sizeof(links[0].name)];      /* nic/... */
	int n = 0;

	openlog(NULL, 0, LOG_DAEMON);
	if ((endpoint = sys_endpoint_create()) < 0)
		return 1;
	/* The names first: registering ours would move them in the list. */
	for (int i = 0; ns_list(i, name, sizeof(name)) == 0 && n < MAX_LINKS; i++)
		if (strncmp(name, "nic/", 4) == 0 && strlen(name) < sizeof(nics[0]))
			strcpy(nics[n++], name);
	for (int i = 0; i < n; i++) {
		int nic = ns_lookup(nics[i], false);
		if (nic >= 0)
			add_link(nics[i] + 4, nic);
	}
	if (server_announce(endpoint) < 0)
		return 1;
	server_run_timer(endpoint, buf, sizeof(buf), request, tick);
}
