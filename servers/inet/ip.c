/*
 * IP: what the protocols above it call, for either version, and IPv4:
 * checking and dispatching what comes in, routing and sending what goes
 * out, and ICMP (answering pings, and reporting and taking note of
 * errors).  IPv6 is in ip6.c.
 *
 * IPv4 routing is by interface subnets, then the default gateway.  We
 * send with "don't fragment" and drop fragments that come in: TCP keeps
 * its segments within the MTU, and UDP may not send more than fits.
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

uint32_t cksum_pseudo(const struct in6_addr *src, const struct in6_addr *dst, uint8_t proto,
		      size_t len)
{
	if (addr_is4(dst)) {
		uint16_t w[2] = { htons(proto), htons(len) };
		uint32_t sum = cksum_add(0, &src->s6_addr32[3], 4);
		sum = cksum_add(sum, &dst->s6_addr32[3], 4);
		return cksum_add(sum, w, 4);
	}
	/* IPv6 (RFC 8200): a 32-bit length, three zero bytes, the protocol. */
	uint16_t w[4] = { htons(len >> 16), htons(len), 0, htons(proto) };
	uint32_t sum = cksum_add(0, src, 16);
	sum = cksum_add(sum, dst, 16);
	return cksum_add(sum, w, 8);
}

/* ------------------------------------------------------- either version */

int ip_output(struct pkt *p, const struct in6_addr *src, const struct in6_addr *dst,
	      uint8_t proto, struct netif *via)
{
	if (addr_is4(dst))
		return ip4_output(p, addr_4(src), addr_4(dst), proto, via);
	return ip6_output(p, src, dst, proto, via);
}

bool ip_source(const struct in6_addr *dst, struct netif *via, struct in6_addr *src)
{
	if (!addr_is4(dst))
		return ip6_source(dst, via, src);
	in_addr_t a = ip4_source(addr_4(dst), via);
	*src = addr_from4(a);
	return a || addr_4(dst) == INADDR_BROADCAST;
}

size_t ip_mtu(const struct in6_addr *dst, struct netif *via)
{
	if (!addr_is4(dst))
		return ip6_mtu(dst, via);
	in_addr_t nexthop;
	struct netif *ifp = via ? via : ip4_route(addr_4(dst), &nexthop);
	return ifp ? ifp->info.mtu : 576;
}

bool ip_ours(const struct in6_addr *a)
{
	return addr_is4(a) ? ip4_ours(addr_4(a)) : ip6_ours(a);
}

bool ip_multicast(const struct in6_addr *a)
{
	return addr_is4(a) ? ip4_broadcast(addr_4(a)) : IN6_IS_ADDR_MULTICAST(a);
}

void ip_port_unreachable(const struct ip_rcv *r)
{
	if (addr_is4(&r->dst))
		icmp_error(r->packet, r->len, ICMP_UNREACH, ICMP_UNREACH_PORT);
	else
		icmp6_error(r, ICMP6_DST_UNREACH, ICMP6_DST_UNREACH_NOPORT, 0);
}

void ip_input(struct netif *ifp, uint8_t *data, size_t len)
{
	if (len && data[0] >> 4 == 6)
		ip6_input(ifp, data, len);
	else
		ip4_input(ifp, data, len);
}

/* ---------------------------------------------------------- IPv4 routing */

static bool is_loopback_net(in_addr_t a)
{
	return (ntohl(a) >> 24) == 127;
}

bool ip4_ours(in_addr_t a)
{
	if (is_loopback_net(a))
		return true;
	for (int i = 0; i < nnetifs; i++)
		if (netifs[i].info.addr && netifs[i].info.addr == a)
			return true;
	return false;
}

bool ip4_broadcast(in_addr_t a)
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

struct netif *ip4_route(in_addr_t dst, in_addr_t *nexthop)
{
	*nexthop = dst;
	if (ip4_ours(dst))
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

in_addr_t ip4_source(in_addr_t dst, struct netif *via)
{
	in_addr_t nexthop;
	struct netif *ifp = via ? via : ip4_route(dst, &nexthop);
	if (!ifp)
		return 0;
	if (ifp == &netifs[0])
		return is_loopback_net(dst) ? ifp->info.addr : dst;
	return ifp->info.addr;
}

/* --------------------------------------------------------- IPv4 output */

int ip4_output(struct pkt *p, in_addr_t src, in_addr_t dst, uint8_t proto, struct netif *via)
{
	in_addr_t nexthop = dst;
	struct netif *ifp = via ? via : ip4_route(dst, &nexthop);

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
	struct in6_addr hop = addr_from4(nexthop);
	if_output(ifp, &hop, p);
	return 0;
}

/* ----------------------------------------------------------------- ICMP */

/* Tell the sender of a packet that it could not be delivered. */
void icmp_error(const uint8_t *packet, size_t len, uint8_t type, uint8_t code)
{
	const struct ip_hdr *ip = (const void *)packet;
	size_t hl = (ip->vhl & 15) * 4;

	/* Never about ICMP errors, broadcasts or fragments after the first. */
	if (ip4_broadcast(ip->dst) || (ntohs(ip->off) & IP_OFFMASK) || !ip->src ||
	    ip4_broadcast(ip->src))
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
	ip4_output(p, ip4_source(ip->src, NULL), ip->src, IPPROTO_ICMP, NULL);
}

static void icmp_input(const struct ip_rcv *r, uint8_t *data, size_t len)
{
	struct icmp_hdr *ic = (struct icmp_hdr *)data;

	if (len < sizeof(*ic) || cksum_fold(cksum_add(0, data, len)) != 0)
		return;
	switch (ic->type) {
	case ICMP_ECHO: {
		if (r->multicast)
			return;
		struct pkt *p = pkt_alloc();
		if (!p || len > PKT_SIZE - PKT_HEADROOM) {
			if (p)
				pkt_free(p);
			return;
		}
		struct icmp_hdr *e = memcpy(pkt_push(p, len), data, len);
		e->type = ICMP_ECHOREPLY;
		e->sum = 0;
		e->sum = cksum_fold(cksum_add(0, e, len));
		ip4_output(p, addr_4(&r->dst), addr_4(&r->src), IPPROTO_ICMP, NULL);
		break;
	}
	case ICMP_ECHOREPLY:
		icmp_echo_input(r, data, len);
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
		size_t mtu = 0;
		if (ic->code == ICMP_UNREACH_NEEDFRAG) {
			err = 0;                /* too big for the path: the MTU is in seq */
			mtu = ntohs(ic->seq);
		}
		struct in6_addr dst = addr_from4(orig->dst);
		so_icmp_error(orig->proto, &dst, sport, dport, err, mtu);
		break;
	}
	}
}

/* ---------------------------------------------------------- IPv4 input */

void ip4_input(struct netif *ifp, uint8_t *data, size_t len)
{
	struct ip_hdr *ip = (struct ip_hdr *)data;
	size_t hl, total;

	if (len < sizeof(*ip) || (ip->vhl >> 4) != 4 || (hl = (ip->vhl & 15) * 4) < sizeof(*ip) ||
	    hl > len || (total = ntohs(ip->len)) < hl || total > len ||
	    cksum_fold(cksum_add(0, ip, hl)) != 0)
		return;
	/* Ours, a broadcast, or anything while DHCP looks for an address. */
	bool bcast = ip4_broadcast(ip->dst);
	if (!ip4_ours(ip->dst) && !bcast && ifp->info.addr)
		return;
	if (ntohs(ip->off) & (IP_MF | IP_OFFMASK))
		return;                     /* a fragment: not reassembled */

	struct ip_rcv r = { .ifp = ifp, .src = addr_from4(ip->src), .dst = addr_from4(ip->dst),
			    .multicast = bcast, .packet = data, .len = total };
	uint8_t *payload = data + hl;
	size_t plen = total - hl;
	switch (ip->proto) {
	case IPPROTO_ICMP:
		icmp_input(&r, payload, plen);
		break;
	case IPPROTO_UDP:
		udp_input(&r, payload, plen);
		break;
	case IPPROTO_TCP:
		tcp_input(&r, payload, plen);
		break;
	default:
		icmp_error(data, total, ICMP_UNREACH, ICMP_UNREACH_PROTO);
		break;
	}
}
