/*
 * Interfaces: the loopback and Ethernet (one per driver-registered
 * net/... name), with ARP to find the hardware address of a neighbour.
 *
 * Frames come in batches: a driver's notification makes us fetch with
 * NET_RECV until there are none left.  A packet for a neighbour whose
 * address is not known yet waits (a few per neighbour) for the ARP
 * reply; requests are repeated every second, three times.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

static void ether_output(struct netif *ifp, const uint8_t *dst, uint16_t type, struct pkt *p)
{
	struct ether_hdr *eh = pkt_push(p, sizeof(*eh));
	memcpy(eh->dst, dst, 6);
	memcpy(eh->src, ifp->info.mac, 6);
	eh->type = htons(type);
	struct ipc_msg m = { .tag = NET_SEND, .sbuf = p->data, .slen = p->len };
	if (ipc_call(ifp->driver, &m) < 0 || (long)m.w[0] < 0) {
		ifp->info.dropped++;
	} else {
		ifp->info.tx_packets++;
		ifp->info.tx_bytes += p->len;
	}
	pkt_free(p);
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

#define ARP_REQUEST 1
#define ARP_REPLY   2

#define ARP_ENTRIES   64
#define ARP_LIFETIME  (20 * 60 * 1000)  /* ms a learnt address is kept */
#define ARP_RETRY     1000
#define ARP_TRIES     3
#define ARP_MAXQUEUE  8                 /* packets held for one neighbour */

struct arp_entry {
	struct netif *ifp;              /* NULL: free */
	in_addr_t addr;
	uint8_t mac[6];
	bool resolved;
	int tries;
	uint64_t expires;               /* resolved: forget; else: ask again */
	struct pkt *queue;
	int queued;
};

static struct arp_entry arp_table[ARP_ENTRIES];

static struct arp_entry *arp_find(struct netif *ifp, in_addr_t addr)
{
	for (int i = 0; i < ARP_ENTRIES; i++)
		if (arp_table[i].ifp == ifp && arp_table[i].addr == addr)
			return &arp_table[i];
	return NULL;
}

static void arp_forget(struct arp_entry *e)
{
	struct pkt *p, *next;
	for (p = e->queue; p; p = next) {
		next = p->next;
		e->ifp->info.dropped++;
		pkt_free(p);
	}
	*e = (struct arp_entry){ 0 };
}

/* A free entry, or else the one closest to expiring. */
static struct arp_entry *arp_new(struct netif *ifp, in_addr_t addr)
{
	struct arp_entry *e = NULL;
	for (int i = 0; i < ARP_ENTRIES; i++) {
		struct arp_entry *c = &arp_table[i];
		if (!c->ifp) {
			e = c;
			break;
		}
		if (!e || c->expires < e->expires)
			e = c;
	}
	if (e->ifp)
		arp_forget(e);
	e->ifp = ifp;
	e->addr = addr;
	return e;
}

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

static void arp_resolved(struct arp_entry *e, const uint8_t *mac)
{
	memcpy(e->mac, mac, 6);
	e->resolved = true;
	e->expires = now_ms + ARP_LIFETIME;
	struct pkt *p = e->queue, *next;
	e->queue = NULL;
	e->queued = 0;
	for (; p; p = next) {
		next = p->next;
		ether_output(e->ifp, mac, ETHERTYPE_IP, p);
	}
}

static void arp_input(struct netif *ifp, const uint8_t *data, size_t len)
{
	const struct arp_pkt *a = (const void *)data;

	if (len < sizeof(*a) || a->htype != htons(1) || a->ptype != htons(ETHERTYPE_IP) ||
	    a->hlen != 6 || a->plen != 4 || !ifp->info.addr)
		return;
	/* Learn the sender: always if we know it, and if it is asking us. */
	struct arp_entry *e = arp_find(ifp, a->spa);
	bool for_us = a->tpa == ifp->info.addr;
	if (!e && for_us && a->spa)
		e = arp_new(ifp, a->spa);
	if (e)
		arp_resolved(e, a->sha);
	if (for_us && a->op == htons(ARP_REQUEST))
		arp_send(ifp, ARP_REPLY, a->sha, a->spa);
}

void arp_tick(void)
{
	for (int i = 0; i < ARP_ENTRIES; i++) {
		struct arp_entry *e = &arp_table[i];
		if (!e->ifp || e->expires > now_ms)
			continue;
		if (e->resolved || ++e->tries > ARP_TRIES) {
			arp_forget(e);          /* (the waiting packets are lost) */
		} else {
			arp_send(e->ifp, ARP_REQUEST, NULL, e->addr);
			e->expires = now_ms + ARP_RETRY;
		}
	}
}

/* ---------------------------------------------------------------- output */

void if_output(struct netif *ifp, in_addr_t nexthop, struct pkt *p)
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
	in_addr_t bcast = ifp->info.addr | ~ifp->info.mask;
	if (nexthop == INADDR_BROADCAST || (ifp->info.mask && nexthop == bcast)) {
		ether_output(ifp, ether_bcast, ETHERTYPE_IP, p);
		return;
	}
	struct arp_entry *e = arp_find(ifp, nexthop);
	if (e && e->resolved) {
		ether_output(ifp, e->mac, ETHERTYPE_IP, p);
		return;
	}
	if (!e) {
		e = arp_new(ifp, nexthop);
		e->tries = 1;
		e->expires = now_ms + ARP_RETRY;
		arp_send(ifp, ARP_REQUEST, NULL, nexthop);
	}
	if (e->queued == ARP_MAXQUEUE) {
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
		ip_input(ifp, data + sizeof(*eh), len - sizeof(*eh));
	else if (eh->type == htons(ETHERTYPE_ARP))
		arp_input(ifp, data + sizeof(*eh), len - sizeof(*eh));
}

static void update_link(struct netif *ifp)
{
	struct ipc_msg m = { .tag = NET_INFO };
	if (ipc_call(ifp->driver, &m) == 0 && (long)m.w[0] >= 0) {
		if (m.w[0])
			ifp->info.flags |= IFF_RUNNING;
		else
			ifp->info.flags &= ~IFF_RUNNING;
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
		if (ipc_call(ifp->driver, &m) < 0 || (long)m.w[0] < 0)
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
		for (int i = 0; i < ARP_ENTRIES; i++)
			if (arp_table[i].ifp == ifp)
				arp_forget(&arp_table[i]);
	}
	ifp->info.addr = addr;
	ifp->info.mask = mask;
}

/* The loopback, then every net/... a driver registered. */
void if_attach_all(int endpoint, uint64_t first_bit)
{
	struct netif *lo = &netifs[nnetifs++];
	strcpy(lo->info.name, "lo0");
	lo->info.flags = IFF_UP | IFF_LOOPBACK | IFF_RUNNING;
	lo->info.mtu = 1500;
	lo->info.addr = htonl(INADDR_LOOPBACK);
	lo->info.mask = htonl(0xff000000);
	lo->driver = -1;

	char name[64];
	for (int i = 0; ns_list(i, name, sizeof(name)) == 0 && nnetifs < MAX_IFS; i++) {
		if (strncmp(name, "net/", 4) != 0 || strlen(name + 4) >= sizeof(lo->info.name))
			continue;
		int h = ns_lookup(name, false);
		if (h < 0)
			continue;
		struct netif *ifp = &netifs[nnetifs];
		struct ipc_msg m = { .tag = NET_INFO };
		if (ipc_call(h, &m) < 0 || (long)m.w[0] < 0) {
			sys_handle_close(h);
			continue;
		}
		*ifp = (struct netif){ .driver = h };
		strcpy(ifp->info.name, name + 4);
		ifp->info.mtu = m.w[1];
		for (int b = 0; b < 6; b++)
			ifp->info.mac[b] = m.w[2] >> (8 * b);
		ifp->info.flags = IFF_UP | (m.w[0] ? IFF_RUNNING : 0);

		/* The driver notifies us through a handle to our endpoint. */
		int ep = sys_handle_dup(endpoint, BADGE_SERVICE);
		m = (struct ipc_msg){ .tag = NET_ATTACH | IPC_TAG_HANDLE,
				      .w = { first_bit << nnetifs, 0, 0, ep } };
		long r = ep < 0 ? ep : ipc_call(h, &m);
		if (ep >= 0)
			sys_handle_close(ep);   /* the driver has its own copy */
		if (r < 0 || (long)m.w[0] < 0) {
			printf("inet: cannot attach to %s\n", name);
			sys_handle_close(h);
			continue;
		}
		nnetifs++;
	}
}
