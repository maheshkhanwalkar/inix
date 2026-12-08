/*
 * IPv4: checking and dispatching what comes in, routing and sending what
 * goes out, and ICMP (answering pings, and reporting and taking note of
 * errors).
 *
 * Routing is by interface subnets, then the default gateway.  We send
 * with "don't fragment" and drop fragments that come in: TCP keeps its
 * segments within the MTU, and UDP may not send more than fits.
 */
#include <errno.h>
#include <string.h>
#include "inet.h"

in_addr_t gateway;
in_addr_t nameservers[2];

static uint16_t ip_id;

/* ------------------------------------------------------------ checksums */

/*
 * The Internet checksum (RFC 1071) is the same in either byte order, so
 * we add the data as native 16-bit words; the folded result is stored as
 * it is.  Every piece but the last must have an even length.
 */
uint32_t cksum_add(uint32_t sum, const void *data, size_t len)
{
	const uint8_t *b = data;
	uint64_t s = sum;
	uint16_t w;

	for (; len >= 2; b += 2, len -= 2) {
		memcpy(&w, b, 2);
		s += w;
	}
	if (len) {
		w = 0;
		memcpy(&w, b, 1);
		s += w;
	}
	while (s >> 32)
		s = (s & 0xffffffff) + (s >> 32);
	return s;
}

uint16_t cksum_fold(uint32_t sum)
{
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return ~sum & 0xffff;
}

/* The TCP and UDP pseudo header. */
uint32_t cksum_pseudo(in_addr_t src, in_addr_t dst, uint8_t proto, size_t len)
{
	uint16_t w[2] = { htons(proto), htons(len) };
	uint32_t sum = cksum_add(0, &src, 4);
	sum = cksum_add(sum, &dst, 4);
	return cksum_add(sum, w, 4);
}

/* -------------------------------------------------------------- routing */

static bool is_loopback_net(in_addr_t a)
{
	return (ntohl(a) >> 24) == 127;
}

bool ip_ours(in_addr_t a)
{
	if (is_loopback_net(a))
		return true;
	for (int i = 0; i < nnetifs; i++)
		if (netifs[i].info.addr && netifs[i].info.addr == a)
			return true;
	return false;
}

bool ip_broadcast(in_addr_t a)
{
	if (a == INADDR_BROADCAST)
		return true;
	for (int i = 0; i < nnetifs; i++) {
		struct inet_if *f = &netifs[i].info;
		if (f->addr && f->mask != INADDR_BROADCAST && a == (f->addr | ~f->mask))
			return true;
	}
	return false;
}

struct netif *ip_route(in_addr_t dst, in_addr_t *nexthop)
{
	*nexthop = dst;
	if (ip_ours(dst))
		return &netifs[0];          /* to ourselves: the loopback */
	if (dst == INADDR_BROADCAST) {
		for (int i = 1; i < nnetifs; i++)
			if (netifs[i].info.flags & IFF_UP)
				return &netifs[i];
		return NULL;
	}
	for (int i = 1; i < nnetifs; i++) {
		struct inet_if *f = &netifs[i].info;
		if ((f->flags & IFF_UP) && f->addr && ((dst ^ f->addr) & f->mask) == 0)
			return &netifs[i];
	}
	if (!gateway)
		return NULL;
	for (int i = 1; i < nnetifs; i++) {
		struct inet_if *f = &netifs[i].info;
		if ((f->flags & IFF_UP) && f->addr && ((gateway ^ f->addr) & f->mask) == 0) {
			*nexthop = gateway;
			return &netifs[i];
		}
	}
	return NULL;
}

in_addr_t ip_source(in_addr_t dst)
{
	in_addr_t nexthop;
	struct netif *ifp = ip_route(dst, &nexthop);
	if (!ifp)
		return 0;
	if (ifp == &netifs[0])
		return is_loopback_net(dst) ? ifp->info.addr : dst;
	return ifp->info.addr;
}

/* --------------------------------------------------------------- output */

int ip_output(struct pkt *p, in_addr_t src, in_addr_t dst, uint8_t proto, struct netif *via)
{
	in_addr_t nexthop = dst;
	struct netif *ifp = via ? via : ip_route(dst, &nexthop);

	if (!ifp) {
		pkt_free(p);
		return -ENETUNREACH;
	}
	if (p->len + sizeof(struct ip_hdr) > ifp->info.mtu) {
		pkt_free(p);
		return -EMSGSIZE;
	}
	struct ip_hdr *ip = pkt_push(p, sizeof(*ip));
	*ip = (struct ip_hdr){ .vhl = 0x45, .len = htons(p->len), .id = htons(ip_id++),
			       .off = htons(IP_DF), .ttl = 64, .proto = proto,
			       .src = src ? src : ifp->info.addr, .dst = dst };
	ip->sum = cksum_fold(cksum_add(0, ip, sizeof(*ip)));
	if_output(ifp, nexthop, p);
	return 0;
}

/* ----------------------------------------------------------------- ICMP */

/* Tell the sender of a packet that it could not be delivered. */
void icmp_error(const uint8_t *packet, size_t len, uint8_t type, uint8_t code)
{
	const struct ip_hdr *ip = (const void *)packet;
	size_t hl = (ip->vhl & 15) * 4;

	/* Never about ICMP errors, broadcasts or fragments after the first. */
	if (ip_broadcast(ip->dst) || (ntohs(ip->off) & IP_OFFMASK) || !ip->src ||
	    ip_broadcast(ip->src))
		return;
	if (ip->proto == IPPROTO_ICMP && len >= hl + 1 &&
	    packet[hl] != ICMP_ECHO && packet[hl] != ICMP_ECHOREPLY)
		return;
	size_t quote = len < hl + 8 ? len : hl + 8;     /* its header and 8 bytes */
	struct pkt *p = pkt_alloc();
	if (!p)
		return;
	memcpy(pkt_push(p, quote), packet, quote);
	struct icmp_hdr *ic = pkt_push(p, sizeof(*ic));
	*ic = (struct icmp_hdr){ .type = type, .code = code };
	ic->sum = cksum_fold(cksum_add(0, p->data, p->len));
	ip_output(p, ip_source(ip->src), ip->src, IPPROTO_ICMP, NULL);
}

static void icmp_input(struct netif *ifp, const struct ip_hdr *ip, uint8_t *data, size_t len)
{
	struct icmp_hdr *ic = (struct icmp_hdr *)data;

	(void)ifp;
	if (len < sizeof(*ic) || cksum_fold(cksum_add(0, data, len)) != 0)
		return;
	switch (ic->type) {
	case ICMP_ECHO: {
		if (ip_broadcast(ip->dst))
			return;
		struct pkt *p = pkt_alloc();
		if (!p || len > PKT_SIZE - PKT_HEADROOM) {
			if (p)
				pkt_free(p);
			return;
		}
		struct icmp_hdr *r = memcpy(pkt_push(p, len), data, len);
		r->type = ICMP_ECHOREPLY;
		r->sum = 0;
		r->sum = cksum_fold(cksum_add(0, r, len));
		ip_output(p, ip->dst, ip->src, IPPROTO_ICMP, NULL);
		break;
	}
	case ICMP_ECHOREPLY:
		icmp_echo_input(ip, data, len);
		break;
	case ICMP_UNREACH: {
		/* The packet we sent: its IP header and the ports after it. */
		const struct ip_hdr *orig = (const void *)(ic + 1);
		size_t ohl;
		if (len < sizeof(*ic) + sizeof(*orig) ||
		    len < sizeof(*ic) + (ohl = (orig->vhl & 15) * 4) + 4)
			return;
		const uint8_t *ports = (const uint8_t *)orig + ohl;
		uint16_t sport = ports[0] << 8 | ports[1], dport = ports[2] << 8 | ports[3];
		int err = ic->code == ICMP_UNREACH_PORT || ic->code == ICMP_UNREACH_PROTO
				  ? -ECONNREFUSED
			  : ic->code == ICMP_UNREACH_NET ? -ENETUNREACH : -EHOSTUNREACH;
		so_icmp_error(orig->proto, orig->dst, sport, dport, err);
		break;
	}
	}
}

/* ---------------------------------------------------------------- input */

void ip_input(struct netif *ifp, uint8_t *data, size_t len)
{
	struct ip_hdr *ip = (struct ip_hdr *)data;
	size_t hl, total;

	if (len < sizeof(*ip) || (ip->vhl >> 4) != 4 || (hl = (ip->vhl & 15) * 4) < sizeof(*ip) ||
	    hl > len || (total = ntohs(ip->len)) < hl || total > len ||
	    cksum_fold(cksum_add(0, ip, hl)) != 0)
		return;
	/* Ours, a broadcast, or anything while DHCP looks for an address. */
	if (!ip_ours(ip->dst) && !ip_broadcast(ip->dst) && ifp->info.addr)
		return;
	if (ntohs(ip->off) & (IP_MF | IP_OFFMASK))
		return;                     /* a fragment: not reassembled */

	uint8_t *payload = data + hl;
	size_t plen = total - hl;
	switch (ip->proto) {
	case IPPROTO_ICMP:
		icmp_input(ifp, ip, payload, plen);
		break;
	case IPPROTO_UDP:
		udp_input(ifp, ip, payload, plen);
		break;
	case IPPROTO_TCP:
		tcp_input(ip, payload, plen);
		break;
	default:
		icmp_error(data, total, ICMP_UNREACH, ICMP_UNREACH_PROTO);
		break;
	}
}
