/*
 * Interfaces: the loopback and Ethernet (one per driver-registered
 * net/... name), with the neighbour cache: the hardware addresses of
 * neighbours, found by ARP (IPv4) or neighbour discovery (IPv6, ip6.c).
 *
 * Frames come in batches: a driver's notification makes us fetch with
 * NET_RECV until there are none left.  A packet for a neighbour whose
 * address is not known yet waits (a few per neighbour) for the answer;
 * the question is repeated every second, three times.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "inet.h"

struct netif netifs[MAX_IFS];
int nnetifs;

static const uint8_t ether_bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

/* -------------------------------------------------------------- packets */

static struct pkt *pkt_pool;            /* free packets, kept for reuse */

struct pkt *pkt_alloc(void)
{
	struct pkt *p = pkt_pool;
	if (p)
		pkt_pool = p->next;
	else if (!(p = malloc(sizeof(*p))))
		return NULL;
	p->next = NULL;
	p->data = p->buf + PKT_SIZE;
	p->len = 0;
	return p;
}

void pkt_free(struct pkt *p)
{
	p->next = pkt_pool;
	pkt_pool = p;
}

/* ---------------------------------------------------------- the loopback */

static struct pkt *loop_head, **loop_tail = &loop_head;

/* Delivered later, from the server loop, so protocols never recurse. */
static void loop_output(struct netif *ifp, struct pkt *p)
{
	ifp->info.tx_packets++;
	ifp->info.tx_bytes += p->len;
	p->next = NULL;
	*loop_tail = p;
	loop_tail = &p->next;
}

bool if_loopback_pending(void)
{
	return loop_head != NULL;
}

void if_drain_loopback(void)
{
	struct pkt *p;
	while ((p = loop_head)) {
		if (!(loop_head = p->next))
			loop_tail = &loop_head;
		netifs[0].info.rx_packets++;
		netifs[0].info.rx_bytes += p->len;
		ip_input(&netifs[0], p->data, p->len);
		pkt_free(p);
	}
}

/* ------------------------------------------------------------- Ethernet */

void ether_output(struct netif *ifp, const uint8_t *dst, uint16_t type, struct pkt *p)
{
	struct ether_hdr *eh = pkt_push(p, sizeof(*eh));
	memcpy(eh->dst, dst, 6);
	memcpy(eh->src, ifp->info.mac, 6);
	eh->type = htons(type);
	struct ipc_msg m = { .tag = NET_SEND, .sbuf = p->data, .slen = p->len };
	if (ipc_rpc(ifp->driver, &m) < 0) {
		ifp->info.dropped++;
	} else {
		ifp->info.tx_packets++;
		ifp->info.tx_bytes += p->len;
	}
	pkt_free(p);
}

/* ----------------------------------------------------- neighbour cache */

/*
 * The hardware addresses of neighbours, IPv4 ones (mapped) found by ARP
 * and IPv6 ones by neighbour discovery (ip6.c).
 */
#define ND_ENTRIES   64
#define ND_LIFETIME  (20 * 60 * 1000)   /* ms a learnt address is kept */
#define ND_RETRY     1000
#define ND_TRIES     3
#define ND_MAXQUEUE  8                  /* packets held for one neighbour */

struct nd_entry {
	struct netif *ifp;              /* NULL: free */
	struct in6_addr addr;
	uint8_t mac[6];
	bool resolved;
	int tries;
	uint64_t expires;               /* resolved: forget; else: ask again */
	struct pkt *queue;
	int queued;
};

static struct nd_entry nd_table[ND_ENTRIES];

static struct nd_entry *nd_find(struct netif *ifp, const struct in6_addr *addr)
{
	for (int i = 0; i < ND_ENTRIES; i++)
		if (nd_table[i].ifp == ifp && addr_eq(&nd_table[i].addr, addr))
			return &nd_table[i];
	return NULL;
}

static void nd_forget(struct nd_entry *e)
{
	struct pkt *p, *next;
	for (p = e->queue; p; p = next) {
		next = p->next;
		e->ifp->info.dropped++;
		pkt_free(p);
	}
	*e = (struct nd_entry){ 0 };
}

/* A free entry, or else the one closest to expiring. */
static struct nd_entry *nd_new(struct netif *ifp, const struct in6_addr *addr)
{
	struct nd_entry *e = NULL;
	for (int i = 0; i < ND_ENTRIES; i++) {
		struct nd_entry *c = &nd_table[i];
		if (!c->ifp) {
			e = c;
			break;
		}
		if (!e || c->expires < e->expires)
			e = c;
	}
	if (e->ifp)
		nd_forget(e);
	e->ifp = ifp;
	e->addr = *addr;
	return e;
}

static uint16_t ethertype(const struct in6_addr *a)
{
	return addr_is4(a) ? ETHERTYPE_IP : ETHERTYPE_IPV6;
}

static void nd_resolved(struct nd_entry *e, const uint8_t *mac)
{
	memcpy(e->mac, mac, 6);
	e->resolved = true;
	e->expires = now_ms + ND_LIFETIME;
	struct pkt *p = e->queue, *next;
	e->queue = NULL;
	e->queued = 0;
	for (; p; p = next) {
		next = p->next;
		ether_output(e->ifp, mac, ethertype(&e->addr), p);
	}
}

void nd_learn(struct netif *ifp, const struct in6_addr *addr, const uint8_t *mac, bool create)
{
	struct nd_entry *e = nd_find(ifp, addr);
	if (!e && create)
		e = nd_new(ifp, addr);
	if (e)
		nd_resolved(e, mac);
}

static void arp_send(struct netif *ifp, uint16_t op, const uint8_t *tha, in_addr_t tpa);

/* Ask who has addr: by ARP or by neighbour discovery. */
static void nd_solicit(struct netif *ifp, const struct in6_addr *addr)
{
	if (addr_is4(addr))
		arp_send(ifp, ARP_REQUEST, NULL, addr_4(addr));
	else
		nd6_solicit(ifp, addr);
}

void nd_tick(void)
{
	for (int i = 0; i < ND_ENTRIES; i++) {
		struct nd_entry *e = &nd_table[i];
		if (!e->ifp || e->expires > now_ms)
			continue;
		if (e->resolved || ++e->tries > ND_TRIES) {
			nd_forget(e);           /* (the waiting packets are lost) */
		} else {
			nd_solicit(e->ifp, &e->addr);
			e->expires = now_ms + ND_RETRY;
		}
	}
}

/* ------------------------------------------------------------------ ARP */

struct arp_pkt {
	uint16_t htype, ptype;
	uint8_t hlen, plen;
	uint16_t op;
	uint8_t sha[6];
	in_addr_t spa;
	uint8_t tha[6];
	in_addr_t tpa;
} __attribute__((packed));

static void arp_send(struct netif *ifp, uint16_t op, const uint8_t *tha, in_addr_t tpa)
{
	struct pkt *p = pkt_alloc();
	if (!p)
		return;
	struct arp_pkt *a = pkt_push(p, sizeof(*a));
	*a = (struct arp_pkt){ .htype = htons(1), .ptype = htons(ETHERTYPE_IP), .hlen = 6,
			       .plen = 4, .op = htons(op), .spa = ifp->info.addr, .tpa = tpa };
	memcpy(a->sha, ifp->info.mac, 6);
	memcpy(a->tha, op == ARP_REPLY ? tha : (const uint8_t[6]){ 0 }, 6);
	ether_output(ifp, op == ARP_REPLY ? tha : ether_bcast, ETHERTYPE_ARP, p);
}

static void arp_input(struct netif *ifp, const uint8_t *data, size_t len)
{
	const struct arp_pkt *a = (const void *)data;

	if (len < sizeof(*a) || a->htype != htons(1) || a->ptype != htons(ETHERTYPE_IP) ||
	    a->hlen != 6 || a->plen != 4 || !ifp->info.addr)
		return;
	/* Learn the sender: always if we know it, and if it is asking us. */
	bool for_us = a->tpa == ifp->info.addr;
	struct in6_addr sender = addr_from4(a->spa);
	nd_learn(ifp, &sender, a->sha, for_us && a->spa);
	if (for_us && a->op == htons(ARP_REQUEST))
		arp_send(ifp, ARP_REPLY, a->sha, a->spa);
}

/* ---------------------------------------------------------------- output */

void if_output(struct netif *ifp, const struct in6_addr *nexthop, struct pkt *p)
{
	if (!(ifp->info.flags & IFF_UP)) {
		ifp->info.dropped++;
		pkt_free(p);
		return;
	}
	if (ifp->driver < 0) {
		loop_output(ifp, p);
		return;
	}
	if (addr_is4(nexthop)) {
		in_addr_t a = addr_4(nexthop), bcast = ifp->info.addr | ~ifp->info.mask;
		if (a == INADDR_BROADCAST || (ifp->info.mask && a == bcast)) {
			ether_output(ifp, ether_bcast, ETHERTYPE_IP, p);
			return;
		}
	} else if (IN6_IS_ADDR_MULTICAST(nexthop)) {
		/* 33:33 and the address's last 32 bits (RFC 2464). */
		uint8_t mac[6] = { 0x33, 0x33 };
		memcpy(mac + 2, &nexthop->s6_addr[12], 4);
		ether_output(ifp, mac, ETHERTYPE_IPV6, p);
		return;
	}
	struct nd_entry *e = nd_find(ifp, nexthop);
	if (e && e->resolved) {
		ether_output(ifp, e->mac, ethertype(nexthop), p);
		return;
	}
	if (!e) {
		e = nd_new(ifp, nexthop);
		e->tries = 1;
		e->expires = now_ms + ND_RETRY;
		nd_solicit(ifp, nexthop);
	}
	if (e->queued == ND_MAXQUEUE) {
		ifp->info.dropped++;
		pkt_free(p);
		return;
	}
	struct pkt **q = &e->queue;
	while (*q)
		q = &(*q)->next;
	p->next = NULL;
	*q = p;
	e->queued++;
}

/* --------------------------------------------------------------- input */

static void ether_input(struct netif *ifp, uint8_t *data, size_t len)
{
	struct ether_hdr *eh = (struct ether_hdr *)data;

	if (len < sizeof(*eh))
		return;
	ifp->info.rx_packets++;
	ifp->info.rx_bytes += len;
	if (eh->type == htons(ETHERTYPE_IP))
		ip4_input(ifp, data + sizeof(*eh), len - sizeof(*eh));
	else if (eh->type == htons(ETHERTYPE_IPV6))
		ip6_input(ifp, data + sizeof(*eh), len - sizeof(*eh));
	else if (eh->type == htons(ETHERTYPE_ARP))
		arp_input(ifp, data + sizeof(*eh), len - sizeof(*eh));
}

/*
 * The link changed: up or down, and perhaps the address with it (a
 * wireless card knows its own only once its firmware has started).
 * Coming up, it may be another network than before: ask DHCP and the
 * routers again, at once.
 */
static void update_link(struct netif *ifp)
{
	struct ipc_msg m = { .tag = NET_INFO };
	if (ipc_rpc(ifp->driver, &m) < 0)
		return;
	uint8_t mac[6];
	for (int b = 0; b < 6; b++)
		mac[b] = m.w[2] >> (8 * b);
	bool new_mac = memcmp(mac, ifp->info.mac, 6) != 0;
	bool was_up = ifp->info.flags & IFF_RUNNING;
	memcpy(ifp->info.mac, mac, 6);
	if (!m.w[0]) {
		ifp->info.flags &= ~IFF_RUNNING;
		return;
	}
	ifp->info.flags |= IFF_RUNNING;
	if (!was_up || new_mac) {
		ip6_link_up(ifp, new_mac);
		dhcp_link_up(ifp);
	}
}

void if_poll(int i)
{
	static uint8_t batch[IPC_MAX_BULK];
	struct netif *ifp = &netifs[i];

	if (i <= 0 || i >= nnetifs)
		return;
	for (bool first = true;; first = false) {
		struct ipc_msg m = { .tag = NET_RECV, .rbuf = batch, .rmax = sizeof(batch) };
		if (ipc_rpc(ifp->driver, &m) < 0)
			return;
		if (m.w[1] == 0) {
			if (first)
				update_link(ifp);   /* woken for nothing: the link changed */
			return;
		}
		/* Each frame: a 16-bit length (little-endian) and the frame, padded to even. */
		size_t off = 0;
		for (uint64_t n = 0; n < m.w[1] && off + 2 <= m.rlen; n++) {
			size_t fl = batch[off] | batch[off + 1] << 8;
			if (off + 2 + fl > m.rlen)
				break;
			ether_input(ifp, batch + off + 2, fl);
			off += 2 + ((fl + 1) & ~(size_t)1);
		}
		if_drain_loopback();
	}
}

/* --------------------------------------------------------- configuration */

void if_configure(struct netif *ifp, in_addr_t addr, in_addr_t mask)
{
	if (ifp->info.addr != addr) {
		/* Neighbours learnt with the old address may not answer the new one. */
		for (int i = 0; i < ND_ENTRIES; i++)
			if (nd_table[i].ifp == ifp && addr_is4(&nd_table[i].addr))
				nd_forget(&nd_table[i]);
	}
	ifp->info.addr = addr;
	ifp->info.mask = mask;
}

/* The loopback, then every net/... a driver registered. */
/* Attach to interface h (ours now) as name; false if it will not have us. */
static bool if_attach(int endpoint, uint64_t first_bit, const char *name, int h)
{
	struct netif *ifp = &netifs[nnetifs];
	struct ipc_msg m = { .tag = NET_INFO };
	if (ipc_rpc(h, &m) < 0) {
		sys_handle_close(h);
		return false;
	}
	*ifp = (struct netif){ .driver = h };
	strlcpy(ifp->info.name, name, sizeof(ifp->info.name));
	ifp->info.mtu = m.w[1];
	for (int b = 0; b < 6; b++)
		ifp->info.mac[b] = m.w[2] >> (8 * b);
	ifp->info.flags = IFF_UP | (m.w[0] ? IFF_RUNNING : 0);

	/* The driver notifies us through a handle to our endpoint. */
	int ep = sys_handle_dup(endpoint, BADGE_SERVICE);
	m = (struct ipc_msg){ .tag = NET_ATTACH | IPC_TAG_HANDLE,
			      .w = { first_bit << nnetifs, 0, 0, ep } };
	long r = ep < 0 ? ep : ipc_rpc(h, &m);
	if (ep >= 0)
		sys_handle_close(ep);   /* the driver has its own copy */
	if (r < 0) {
		syslog(LOG_ERR, "cannot attach to %s", name);
		sys_handle_close(h);
		return false;
	}
	nnetifs++;
	return true;
}

void if_attach_all(int endpoint, uint64_t first_bit, int only)
{
	struct netif *lo = &netifs[nnetifs++];
	strcpy(lo->info.name, "lo0");
	lo->info.flags = IFF_UP | IFF_LOOPBACK | IFF_RUNNING;
	lo->info.mtu = 1500;
	lo->info.addr = htonl(INADDR_LOOPBACK);
	lo->info.mask = htonl(0xff000000);
	lo->info.addr6[0] = (struct inet_if6){ .addr = in6addr_loopback, .plen = 128 };
	lo->driver = -1;

	if (only > 0) {
		if_attach(endpoint, first_bit, "vn0", only);
		return;
	}
	char name[64];
	for (int i = 0; ns_list(i, name, sizeof(name)) == 0 && nnetifs < MAX_IFS; i++) {
		if (strncmp(name, "net/", 4) != 0 || strlen(name + 4) >= sizeof(lo->info.name))
			continue;
		int h = ns_lookup(name, false);
		if (h >= 0)
			if_attach(endpoint, first_bit, name + 4, h);
	}
}
