/*
 * IPv6 (RFC 8200), ICMPv6 (RFC 4443) and neighbour discovery (RFC 4861):
 *
 *   - Each Ethernet interface has a link-local address (fe80::) made from
 *     its MAC (modified EUI-64), and asks for routers when it starts.
 *   - Router advertisements give the default router, addresses made from
 *     their /64 prefixes (stateless autoconfiguration, RFC 4862), and
 *     name servers (RDNSS, RFC 8106).
 *   - Neighbours' hardware addresses are found by solicitations to their
 *     solicited-node multicast addresses; the cache is the one ARP uses
 *     (if.c).  We answer solicitations for our addresses.
 *   - Echo requests are answered, and "unreachable" and "packet too big"
 *     errors go to the sockets they concern.
 *
 * Routing: our own addresses go to the loopback; link-local and
 * multicast ones out of the interface the socket names (its scope), or
 * else the first Ethernet one; then the on-link prefixes; then the
 * default router.
 *
 * Not done: duplicate address detection (an address made from a unique
 * MAC is used at once), multicast listener reports (MLD), fragments
 * (dropped, as for IPv4; we never send any), privacy addresses, more
 * than one default router.
 */
#include <errno.h>
#include <string.h>
#include "inet.h"

struct in6_addr router6;
struct netif *router6_if;
uint64_t router6_expires;
struct in6_addr nameservers6[2];

#define HOP_LIMIT     64
#define ND_HOP_LIMIT  255               /* neighbour discovery: never routed */
#define RS_COUNT      3                 /* router solicitations sent (RFC 4861) */
#define RS_INTERVAL   4000              /* ms between them */
#define MIN_MTU       1280              /* every IPv6 link takes this much */

/* Extension headers we step over, and the ones we don't take. */
#define NH_HOPOPTS    0
#define NH_ROUTING    43
#define NH_FRAGMENT   44
#define NH_NONE       59
#define NH_DSTOPTS    60

/* Neighbour discovery messages and options. */
#define ND_ROUTER_SOLICIT   133
#define ND_ROUTER_ADVERT    134
#define ND_NEIGHBOR_SOLICIT 135
#define ND_NEIGHBOR_ADVERT  136
#define ND_REDIRECT         137

#define NDO_SOURCE_LLADDR   1
#define NDO_TARGET_LLADDR   2
#define NDO_PREFIX_INFO     3
#define NDO_MTU             5
#define NDO_RDNSS           25

#define NA_ROUTER     0x80
#define NA_SOLICITED  0x40
#define NA_OVERRIDE   0x20
#define PI_ONLINK     0x80              /* prefix information: on-link */
#define PI_AUTO       0x40              /* ... and for autoconfiguration */

static const struct in6_addr all_nodes = { { { 0xff, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 } } };
static const struct in6_addr all_routers = { { { 0xff, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2 } } };

/* ------------------------------------------------------------ addresses */

/* ff02::1:ffXX:XXXX, where a neighbour soliciting a's owner sends. */
static struct in6_addr solicited_node(const struct in6_addr *a)
{
	struct in6_addr s = { { { 0xff, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0xff } } };
	memcpy(&s.s6_addr[13], &a->s6_addr[13], 3);
	return s;
}

static bool same_prefix(const struct in6_addr *a, const struct in6_addr *b, int plen)
{
	int bytes = plen / 8, bits = plen % 8;
	if (memcmp(a, b, bytes) != 0)
		return false;
	return !bits || ((a->s6_addr[bytes] ^ b->s6_addr[bytes]) >> (8 - bits)) == 0;
}

/* How many leading bits a and b share. */
static int common_bits(const struct in6_addr *a, const struct in6_addr *b)
{
	int n = 0;
	for (int i = 0; i < 16; i++) {
		uint8_t x = a->s6_addr[i] ^ b->s6_addr[i];
		if (x)
			return n + __builtin_clz(x) - 24;
		n += 8;
	}
	return n;
}

/* The interface identifier from a MAC (modified EUI-64, RFC 4291). */
static void eui64(const uint8_t *mac, uint8_t *iid)
{
	iid[0] = mac[0] ^ 0x02;
	iid[1] = mac[1];
	iid[2] = mac[2];
	iid[3] = 0xff;
	iid[4] = 0xfe;
	iid[5] = mac[3];
	iid[6] = mac[4];
	iid[7] = mac[5];
}

static struct inet_if6 *addr_find(struct netif *ifp, const struct in6_addr *a)
{
	for (int i = 0; i < INET_IF_ADDRS6; i++)
		if (!addr_unspec(&ifp->info.addr6[i].addr) && addr_eq(&ifp->info.addr6[i].addr, a))
			return &ifp->info.addr6[i];
	return NULL;
}

/* Add (or renew) an address; 'expires' is in ms, 0 for never.  False if full. */
static bool addr_add(struct netif *ifp, const struct in6_addr *a, int plen, int flags,
		     uint64_t expires)
{
	struct inet_if6 *e = addr_find(ifp, a);
	for (int i = 0; !e && i < INET_IF_ADDRS6; i++)
		if (addr_unspec(&ifp->info.addr6[i].addr))
			e = &ifp->info.addr6[i];
	if (!e)
		return false;
	*e = (struct inet_if6){ .addr = *a, .plen = plen, .flags = flags };
	ifp->addr6_expires[e - ifp->info.addr6] = expires;
	return true;
}

static void addr_remove(struct netif *ifp, struct inet_if6 *e)
{
	ifp->addr6_expires[e - ifp->info.addr6] = 0;
	*e = (struct inet_if6){ 0 };
}

/* The interface's link-local address, or NULL. */
static const struct in6_addr *link_local(struct netif *ifp)
{
	for (int i = 0; i < INET_IF_ADDRS6; i++)
		if (IN6_IS_ADDR_LINKLOCAL(&ifp->info.addr6[i].addr))
			return &ifp->info.addr6[i].addr;
	return NULL;
}

bool ip6_ours(const struct in6_addr *a)
{
	for (int i = 0; i < nnetifs; i++)
		if (addr_find(&netifs[i], a))
			return true;
	return false;
}

/* Is a packet to dst, come in on ifp, for us? */
static bool for_us(struct netif *ifp, const struct in6_addr *dst)
{
	if (!IN6_IS_ADDR_MULTICAST(dst))
		return ip6_ours(dst) && (!IN6_IS_ADDR_LOOPBACK(dst) || ifp == &netifs[0]);
	if (addr_eq(dst, &all_nodes))
		return true;
	for (int i = 0; i < INET_IF_ADDRS6; i++) {
		const struct in6_addr *a = &ifp->info.addr6[i].addr;
		if (!addr_unspec(a)) {
			struct in6_addr s = solicited_node(a);
			if (addr_eq(dst, &s))
				return true;
		}
	}
	return false;
}

void ip6_set_manual(struct netif *ifp, const struct inet_if6 *want)
{
	for (int i = 0; i < INET_IF_ADDRS6; i++)
		if (ifp->info.addr6[i].flags & IN6_IFF_MANUAL)
			addr_remove(ifp, &ifp->info.addr6[i]);
	for (int i = 0; i < INET_IF_ADDRS6; i++) {
		const struct inet_if6 *w = &want[i];
		if ((w->flags & IN6_IFF_MANUAL) && !addr_unspec(&w->addr) &&
		    !IN6_IS_ADDR_MULTICAST(&w->addr) && w->plen <= 128)
			addr_add(ifp, &w->addr, w->plen, IN6_IFF_MANUAL | IN6_IFF_ONLINK, 0);
	}
}

/* -------------------------------------------------------------- routing */

/* The interface for dst, and the neighbour to hand the packet to; NULL if none. */
static struct netif *route(const struct in6_addr *dst, struct netif *via,
			   struct in6_addr *nexthop)
{
	*nexthop = *dst;
	if (ip6_ours(dst))
		return &netifs[0];              /* to ourselves: the loopback */
	if (via)
		return via;
	if (IN6_IS_ADDR_LINKLOCAL(dst) || IN6_IS_ADDR_MULTICAST(dst)) {
		for (int i = 1; i < nnetifs; i++)
			if (netifs[i].info.flags & IFF_UP)
				return &netifs[i];      /* (no scope given: the first) */
		return NULL;
	}
	for (int i = 1; i < nnetifs; i++) {
		struct netif *ifp = &netifs[i];
		if (!(ifp->info.flags & IFF_UP))
			continue;
		for (int j = 0; j < INET_IF_ADDRS6; j++) {
			struct inet_if6 *a = &ifp->info.addr6[j];
			if ((a->flags & IN6_IFF_ONLINK) && same_prefix(dst, &a->addr, a->plen))
				return ifp;
		}
	}
	if (router6_if && (router6_if->info.flags & IFF_UP)) {
		*nexthop = router6;
		return router6_if;
	}
	return NULL;
}

/*
 * The source for dst (RFC 6724, simplified): a link-local address for a
 * link-local or link multicast destination, otherwise the interface's
 * address sharing the longest prefix with it.
 */
bool ip6_source(const struct in6_addr *dst, struct netif *via, struct in6_addr *src)
{
	struct in6_addr hop;
	struct netif *ifp = route(dst, via, &hop);

	if (!ifp)
		return false;
	if (ifp == &netifs[0]) {
		*src = *dst;                    /* ourselves: from the same address */
		return true;
	}
	const struct in6_addr *ll = link_local(ifp), *best = NULL;
	if (!IN6_IS_ADDR_LINKLOCAL(dst) && !IN6_IS_ADDR_MC_LINKLOCAL(dst)) {
		int best_bits = -1;
		for (int i = 0; i < INET_IF_ADDRS6; i++) {
			const struct in6_addr *a = &ifp->info.addr6[i].addr;
			if (addr_unspec(a) || IN6_IS_ADDR_LINKLOCAL(a))
				continue;
			int bits = common_bits(a, dst);
			if (bits > best_bits) {
				best = a;
				best_bits = bits;
			}
		}
	}
	if (!best)
		best = ll;
	if (!best)
		return false;
	*src = *best;
	return true;
}

size_t ip6_mtu(const struct in6_addr *dst, struct netif *via)
{
	struct in6_addr hop;
	struct netif *ifp = route(dst, via, &hop);
	return ifp && ifp->info.mtu >= MIN_MTU ? ifp->info.mtu : MIN_MTU;
}

/* --------------------------------------------------------------- output */

static int send6(struct pkt *p, const struct in6_addr *src, const struct in6_addr *dst,
		 uint8_t proto, uint8_t hlim, struct netif *via)
{
	struct in6_addr hop;
	struct netif *ifp = route(dst, via, &hop);

	if (!ifp) {
		pkt_free(p);
		return -ENETUNREACH;
	}
	if (p->len + sizeof(struct ip6_hdr) > ifp->info.mtu) {
		pkt_free(p);
		return -EMSGSIZE;
	}
	struct ip6_hdr *ip = pkt_push(p, sizeof(*ip));
	*ip = (struct ip6_hdr){ .vtcfl = htonl(6u << 28), .plen = htons(p->len - sizeof(*ip)),
				.next = proto, .hlim = hlim, .src = *src, .dst = *dst };
	if_output(ifp, &hop, p);
	return 0;
}

int ip6_output(struct pkt *p, const struct in6_addr *src, const struct in6_addr *dst,
	       uint8_t proto, struct netif *via)
{
	struct in6_addr s = *src;
	if (addr_unspec(&s) && !ip6_source(dst, via, &s)) {
		pkt_free(p);
		return -ENETUNREACH;
	}
	return send6(p, &s, dst, proto, IN6_IS_ADDR_MULTICAST(dst) ? 1 : HOP_LIMIT, via);
}

/* ---------------------------------------------------------------- ICMPv6 */

/*
 * Send p, an ICMPv6 message whose checksum is still 0, from src (:: to
 * choose) to dst.
 */
static void icmp6_send(struct pkt *p, const struct in6_addr *src, const struct in6_addr *dst,
		       uint8_t hlim, struct netif *via)
{
	struct in6_addr s = *src;
	if (addr_unspec(&s) && !ip6_source(dst, via, &s)) {
		pkt_free(p);
		return;
	}
	struct icmp_hdr *ic = (struct icmp_hdr *)p->data;
	ic->sum = cksum_fold(cksum_add(cksum_pseudo(&s, dst, IPPROTO_ICMPV6, p->len),
				       p->data, p->len));
	send6(p, &s, dst, IPPROTO_ICMPV6, hlim, via);
}

/* From the address a packet was sent to, if it is one of ours (not multicast). */
static const struct in6_addr *reply_src(const struct ip_rcv *r)
{
	return r->multicast ? &in6addr_any : &r->dst;
}

void icmp6_error(const struct ip_rcv *r, uint8_t type, uint8_t code, uint32_t param)
{
	const struct ip6_hdr *ip = (const void *)r->packet;

	/* Never to multicast or unspecified senders, or about errors. */
	if (r->multicast || addr_unspec(&r->src) || IN6_IS_ADDR_MULTICAST(&r->src))
		return;
	if (ip->next == IPPROTO_ICMPV6 && r->len > sizeof(*ip) &&
	    r->packet[sizeof(*ip)] < ICMP6_ECHO_REQUEST)
		return;
	/* As much of it as fits in the least MTU. */
	size_t quote = r->len;
	if (quote > MIN_MTU - sizeof(struct ip6_hdr) - sizeof(struct icmp_hdr))
		quote = MIN_MTU - sizeof(struct ip6_hdr) - sizeof(struct icmp_hdr);
	struct pkt *p = pkt_alloc();
	if (!p)
		return;
	memcpy(pkt_push(p, quote), r->packet, quote);
	struct icmp_hdr *ic = pkt_push(p, sizeof(*ic));
	*ic = (struct icmp_hdr){ .type = type, .code = code, .id = htons(param >> 16),
				 .seq = htons(param) };
	icmp6_send(p, reply_src(r), &r->src, HOP_LIMIT, rcv_via(r));
}

/* An error about a packet we sent (quoted after the header): tell its socket. */
static void error_input(const struct icmp_hdr *ic, size_t len)
{
	const struct ip6_hdr *orig = (const void *)(ic + 1);
	const uint8_t *ports = (const uint8_t *)(orig + 1);
	if (len < sizeof(*ic) + sizeof(*orig) + 4)
		return;
	uint16_t sport = ports[0] << 8 | ports[1], dport = ports[2] << 8 | ports[3];
	int err = 0;
	size_t mtu = 0;
	if (ic->type == ICMP6_PACKET_TOO_BIG)
		mtu = (size_t)ntohs(ic->id) << 16 | ntohs(ic->seq);
	else if (ic->code == ICMP6_DST_UNREACH_NOPORT)
		err = -ECONNREFUSED;
	else if (ic->code == ICMP6_DST_UNREACH_NOROUTE)
		err = -ENETUNREACH;
	else if (ic->code == ICMP6_DST_UNREACH_ADMIN)
		err = -EACCES;
	else
		err = -EHOSTUNREACH;
	struct in6_addr dst = orig->dst;
	so_icmp_error(orig->next, &dst, sport, dport, err, mtu);
}

/* ------------------------------------------------- neighbour discovery */

/* An option of 'type' among those in opt[0..len), or NULL. */
static const uint8_t *nd_option(const uint8_t *opt, size_t len, uint8_t type, size_t *olen)
{
	while (len >= 2) {
		size_t l = opt[1] * 8;
		if (l == 0 || l > len)
			return NULL;            /* malformed: ignore the rest */
		if (opt[0] == type) {
			*olen = l;
			return opt;
		}
		opt += l;
		len -= l;
	}
	return NULL;
}

/* A link-layer address option (source or target) at the end of p. */
static void push_lladdr(struct pkt *p, uint8_t type, const uint8_t *mac)
{
	uint8_t *o = pkt_push(p, 8);
	o[0] = type;
	o[1] = 1;                               /* 8 bytes */
	memcpy(o + 2, mac, 6);
}

/* Ask who has target (through its solicited-node address). */
void nd6_solicit(struct netif *ifp, const struct in6_addr *target)
{
	/*
	 * From the address we would send to target from (RFC 4861 7.2.2:
	 * that of the packet waiting), so the answer finds that address
	 * already known: some neighbours (QEMU's) drop their reply to an
	 * address they have not resolved.
	 */
	struct in6_addr from;
	const struct in6_addr *src = ip6_source(target, ifp, &from) ? &from : link_local(ifp);
	struct pkt *p;
	if (!src || !(p = pkt_alloc()))
		return;
	push_lladdr(p, NDO_SOURCE_LLADDR, ifp->info.mac);
	memcpy(pkt_push(p, 16), target, 16);
	struct icmp_hdr *ic = pkt_push(p, sizeof(*ic));
	*ic = (struct icmp_hdr){ .type = ND_NEIGHBOR_SOLICIT };
	struct in6_addr dst = solicited_node(target);
	icmp6_send(p, src, &dst, ND_HOP_LIMIT, ifp);
}

/* Say we have target: to whoever asked, or to everyone. */
static void nd6_advertise(struct netif *ifp, const struct in6_addr *target,
			  const struct in6_addr *to)
{
	struct pkt *p = pkt_alloc();
	if (!p)
		return;
	bool solicited = !addr_unspec(to);
	push_lladdr(p, NDO_TARGET_LLADDR, ifp->info.mac);
	memcpy(pkt_push(p, 16), target, 16);
	struct icmp_hdr *ic = pkt_push(p, sizeof(*ic));
	*ic = (struct icmp_hdr){ .type = ND_NEIGHBOR_ADVERT };
	((uint8_t *)ic)[4] = NA_OVERRIDE | (solicited ? NA_SOLICITED : 0);
	icmp6_send(p, target, solicited ? to : &all_nodes, ND_HOP_LIMIT, ifp);
}

static void router_solicit(struct netif *ifp)
{
	const struct in6_addr *src = link_local(ifp);
	struct pkt *p;
	if (!src || !(p = pkt_alloc()))
		return;
	push_lladdr(p, NDO_SOURCE_LLADDR, ifp->info.mac);
	struct icmp_hdr *ic = pkt_push(p, sizeof(*ic));
	*ic = (struct icmp_hdr){ .type = ND_ROUTER_SOLICIT };
	icmp6_send(p, src, &all_routers, ND_HOP_LIMIT, ifp);
}

static void neighbor_solicit_input(const struct ip_rcv *r, const uint8_t *data, size_t len)
{
	struct in6_addr target;
	size_t olen;
	if (len < 24)
		return;
	memcpy(&target, data + 8, 16);
	if (IN6_IS_ADDR_MULTICAST(&target) || !addr_find(r->ifp, &target))
		return;
	const uint8_t *o = nd_option(data + 24, len - 24, NDO_SOURCE_LLADDR, &olen);
	if (o && !addr_unspec(&r->src))
		nd_learn(r->ifp, &r->src, o + 2, true);
	nd6_advertise(r->ifp, &target, &r->src);
}

static void neighbor_advert_input(const struct ip_rcv *r, const uint8_t *data, size_t len)
{
	struct in6_addr target;
	size_t olen;
	if (len < 24)
		return;
	memcpy(&target, data + 8, 16);
	const uint8_t *o = nd_option(data + 24, len - 24, NDO_TARGET_LLADDR, &olen);
	if (o && !IN6_IS_ADDR_MULTICAST(&target))
		nd_learn(r->ifp, &target, o + 2, false);   /* (only what we asked about) */
}

static uint32_t get32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

/* ms from now for a lifetime in seconds (0xffffffff: forever, 0). */
static uint64_t expiry(uint32_t seconds)
{
	return seconds == IN6_FOREVER ? 0 : now_ms + (uint64_t)seconds * 1000;
}

static void router_advert_input(const struct ip_rcv *r, const uint8_t *data, size_t len)
{
	struct netif *ifp = r->ifp;
	size_t olen;

	if (len < 16 || !IN6_IS_ADDR_LINKLOCAL(&r->src))
		return;
	ifp->rs_left = 0;                       /* answered */
	const uint8_t *opts = data + 16;
	size_t optlen = len - 16;
	const uint8_t *o = nd_option(opts, optlen, NDO_SOURCE_LLADDR, &olen);
	if (o)
		nd_learn(ifp, &r->src, o + 2, true);

	/* The default router, while its lifetime lasts. */
	uint16_t lifetime = data[6] << 8 | data[7];
	if (lifetime) {
		if (!router6_if || router6_expires) {   /* (one set by hand stays) */
			router6 = r->src;
			router6_if = ifp;
			router6_expires = now_ms + lifetime * 1000ull;
		}
	} else if (router6_if == ifp && addr_eq(&router6, &r->src)) {
		router6_if = NULL;
		router6 = in6addr_any;
	}

	/* Each option in turn: prefixes, name servers. */
	while (optlen >= 2) {
		size_t l = opts[1] * 8;
		if (l == 0 || l > optlen)
			break;
		if (opts[0] == NDO_PREFIX_INFO && l == 32) {
			uint8_t plen = opts[2], flags = opts[3];
			uint32_t valid = get32(opts + 4), preferred = get32(opts + 8);
			struct in6_addr prefix;
			memcpy(&prefix, opts + 16, 16);
			/* A /64 to make our address in (RFC 4862 5.5.3). */
			if ((flags & PI_AUTO) && plen == 64 && preferred <= valid &&
			    !IN6_IS_ADDR_LINKLOCAL(&prefix)) {
				struct in6_addr a = prefix;
				eui64(ifp->info.mac, &a.s6_addr[8]);
				struct inet_if6 *e = addr_find(ifp, &a);
				if (valid == 0 && e && (e->flags & IN6_IFF_AUTOCONF))
					addr_remove(ifp, e);
				else if (valid && (!e || (e->flags & IN6_IFF_AUTOCONF)))
					addr_add(ifp, &a, 64,
						 IN6_IFF_AUTOCONF | (flags & PI_ONLINK ? IN6_IFF_ONLINK : 0),
						 expiry(valid));
			}
		} else if (opts[0] == NDO_RDNSS && l >= 24) {
			uint32_t life = get32(opts + 4);
			int n = (l - 8) / 16;
			for (int i = 0; i < 2; i++) {
				if (life && i < n)
					memcpy(&nameservers6[i], opts + 8 + 16 * i, 16);
				else if (!life)
					nameservers6[i] = in6addr_any;
			}
		}
		opts += l;
		optlen -= l;
	}
}

/* --------------------------------------------------------------- ICMPv6 */

static void icmp6_input(const struct ip_rcv *r, uint8_t *data, size_t len, uint8_t hlim)
{
	struct icmp_hdr *ic = (struct icmp_hdr *)data;

	if (len < sizeof(*ic) ||
	    cksum_fold(cksum_add(cksum_pseudo(&r->src, &r->dst, IPPROTO_ICMPV6, len), data, len)))
		return;
	/* Neighbour discovery comes from the link itself, never through a router. */
	if (ic->type >= ND_ROUTER_SOLICIT && ic->type <= ND_REDIRECT &&
	    (hlim != ND_HOP_LIMIT || ic->code != 0 || r->ifp->driver < 0))
		return;
	switch (ic->type) {
	case ICMP6_ECHO_REQUEST: {
		struct pkt *p = pkt_alloc();
		if (!p || len > PKT_SIZE - PKT_HEADROOM) {
			if (p)
				pkt_free(p);
			return;
		}
		struct icmp_hdr *e = memcpy(pkt_push(p, len), data, len);
		e->type = ICMP6_ECHO_REPLY;
		e->sum = 0;
		icmp6_send(p, reply_src(r), &r->src, HOP_LIMIT, rcv_via(r));
		break;
	}
	case ICMP6_ECHO_REPLY:
		icmp_echo_input(r, data, len);
		break;
	case ICMP6_DST_UNREACH:
	case ICMP6_PACKET_TOO_BIG:
		error_input(ic, len);
		break;
	case ND_NEIGHBOR_SOLICIT:
		neighbor_solicit_input(r, data, len);
		break;
	case ND_NEIGHBOR_ADVERT:
		neighbor_advert_input(r, data, len);
		break;
	case ND_ROUTER_ADVERT:
		router_advert_input(r, data, len);
		break;
	}
}

/* ---------------------------------------------------------------- input */

void ip6_input(struct netif *ifp, uint8_t *data, size_t len)
{
	struct ip6_hdr *ip = (struct ip6_hdr *)data;
	size_t total;

	if (len < sizeof(*ip) || data[0] >> 4 != 6 ||
	    (total = sizeof(*ip) + ntohs(ip->plen)) > len)
		return;
	struct ip_rcv r = { .ifp = ifp, .src = ip->src, .dst = ip->dst, .packet = data,
			    .len = total };
	if (!for_us(ifp, &r.dst) || IN6_IS_ADDR_MULTICAST(&r.src) ||
	    (IN6_IS_ADDR_LOOPBACK(&r.src) && ifp != &netifs[0]))
		return;
	r.multicast = IN6_IS_ADDR_MULTICAST(&r.dst);
	/* Step over the extension headers we may ignore. */
	uint8_t next = ip->next;
	size_t off = sizeof(*ip), next_at = offsetof(struct ip6_hdr, next);
	for (;;) {
		if (next == NH_HOPOPTS || next == NH_DSTOPTS || next == NH_ROUTING) {
			if (off + 8 > total || (next == NH_HOPOPTS && off != sizeof(*ip)))
				return;
			if (next == NH_ROUTING && data[off + 3] != 0) {
				/* Segments left: we route nothing (RFC 8200 4.4). */
				icmp6_error(&r, ICMP6_PARAM_PROB, 0, off + 2);
				return;
			}
			next_at = off;
			next = data[off];
			off += (data[off + 1] + 1) * 8;
			continue;
		}
		break;
	}
	if (off > total || next == NH_NONE || next == NH_FRAGMENT)
		return;                         /* (fragments are not reassembled) */

	uint8_t *payload = data + off;
	size_t plen = total - off;
	switch (next) {
	case IPPROTO_ICMPV6:
		icmp6_input(&r, payload, plen, ip->hlim);
		break;
	case IPPROTO_UDP:
		udp_input(&r, payload, plen);
		break;
	case IPPROTO_TCP:
		tcp_input(&r, payload, plen);
		break;
	default:
		icmp6_error(&r, ICMP6_PARAM_PROB, ICMP6_PARAMPROB_NEXTHEADER, next_at);
		break;
	}
}

/* --------------------------------------------------------- the interfaces */

void ip6_start(struct netif *ifp)
{
	struct in6_addr ll = { { { 0xfe, 0x80 } } };
	eui64(ifp->info.mac, &ll.s6_addr[8]);
	addr_add(ifp, &ll, 64, IN6_IFF_ONLINK, 0);
	ifp->rs_left = RS_COUNT;
	ifp->rs_next = now_ms;
}

/*
 * The link came up: ask for routers again.  With a new hardware address,
 * the addresses made from the old one go, and a link-local address is
 * made from the new.
 */
void ip6_link_up(struct netif *ifp, bool new_mac)
{
	if (new_mac) {
		for (int i = 0; i < INET_IF_ADDRS6; i++)
			if (!addr_unspec(&ifp->info.addr6[i].addr) &&
			    !(ifp->info.addr6[i].flags & IN6_IFF_MANUAL))
				addr_remove(ifp, &ifp->info.addr6[i]);
		ip6_start(ifp);
		return;
	}
	ifp->rs_left = RS_COUNT;
	ifp->rs_next = now_ms;
}

void ip6_tick(void)
{
	for (int i = 1; i < nnetifs; i++) {
		struct netif *ifp = &netifs[i];
		if (ifp->rs_left && now_ms >= ifp->rs_next && (ifp->info.flags & IFF_UP)) {
			router_solicit(ifp);
			ifp->rs_left--;
			ifp->rs_next = now_ms + RS_INTERVAL;
		}
		for (int j = 0; j < INET_IF_ADDRS6; j++)
			if (ifp->addr6_expires[j] && now_ms >= ifp->addr6_expires[j])
				addr_remove(ifp, &ifp->info.addr6[j]);
	}
	if (router6_if && router6_expires && now_ms >= router6_expires) {
		router6_if = NULL;
		router6 = in6addr_any;
	}
}
