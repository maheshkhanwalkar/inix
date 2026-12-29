/*
 * The DHCP client (RFC 2131): an address for each Ethernet interface,
 * with its netmask, the default gateway and the name servers.
 *
 *   SELECTING   DISCOVER broadcast until a server OFFERs
 *   REQUESTING  REQUEST what was offered until it is ACKed (or NAKed)
 *   BOUND       until half the lease has gone (T1)
 *   RENEWING    REQUEST to the server that gave it, until T2
 *   REBINDING   REQUEST to any server, until the lease runs out
 *
 * DHCP replies to port 68 come here from UDP (no socket involved).
 */
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <arpa/inet.h>
#include <inix/sys.h>
#include "inet.h"

enum { SELECTING, REQUESTING, BOUND, RENEWING, REBINDING };

struct dhcp {
	int state;
	uint32_t xid;                   /* transaction: replies must match */
	in_addr_t offered, server;
	in_addr_t router;               /* the gateway we set, to unset */
	uint64_t next;                  /* ms: send again, or move on */
	uint32_t backoff;               /* ms between retries */
	int tries;
	uint64_t t1, t2, expiry;        /* ms since boot */
	uint64_t started;               /* for the secs field */
};

#define DHCP_MAGIC     0x63825363
#define BOOTREQUEST    1
#define BOOTREPLY      2

/* Message types (option 53). */
#define DHCPDISCOVER   1
#define DHCPOFFER      2
#define DHCPREQUEST    3
#define DHCPACK        5
#define DHCPNAK        6

/* Options. */
#define OPT_PAD        0
#define OPT_MASK       1
#define OPT_ROUTER     3
#define OPT_DNS        6
#define OPT_HOSTNAME   12
#define OPT_REQADDR    50
#define OPT_LEASE      51
#define OPT_TYPE       53
#define OPT_SERVER     54
#define OPT_PARAMS     55
#define OPT_T1         58
#define OPT_T2         59
#define OPT_CLIENTID   61
#define OPT_END        255

struct dhcp_msg {
	uint8_t op, htype, hlen, hops;
	uint32_t xid;
	uint16_t secs, flags;
	in_addr_t ciaddr, yiaddr, siaddr, giaddr;
	uint8_t chaddr[16];
	uint8_t sname[64], file[128];
	uint32_t magic;
	uint8_t options[312];
} __attribute__((packed));

#define FIXED_LEN offsetof(struct dhcp_msg, options)

static void set_state(struct dhcp *d, int state, uint32_t backoff)
{
	d->state = state;
	d->backoff = backoff;
	d->tries = 0;
	d->next = now_ms;
}

static void send_msg(struct netif *ifp, int type)
{
	struct dhcp *d = ifp->dhcp;
	struct dhcp_msg msg = {
		.op = BOOTREQUEST, .htype = 1, .hlen = 6, .xid = d->xid,
		.secs = htons((now_ms - d->started) / 1000),
		.magic = htonl(DHCP_MAGIC),
	};
	bool have_addr = d->state == RENEWING || d->state == REBINDING;
	if (have_addr)
		msg.ciaddr = ifp->info.addr;
	else
		msg.flags = htons(0x8000);      /* broadcast the reply: we have no address */
	memcpy(msg.chaddr, ifp->info.mac, 6);

	uint8_t *o = msg.options;
	*o++ = OPT_TYPE, *o++ = 1, *o++ = type;
	*o++ = OPT_CLIENTID, *o++ = 7, *o++ = 1;
	memcpy(o, ifp->info.mac, 6), o += 6;
	*o++ = OPT_HOSTNAME, *o++ = 4;
	memcpy(o, "inix", 4), o += 4;
	if (d->state == REQUESTING) {
		*o++ = OPT_REQADDR, *o++ = 4;
		memcpy(o, &d->offered, 4), o += 4;
		*o++ = OPT_SERVER, *o++ = 4;
		memcpy(o, &d->server, 4), o += 4;
	}
	*o++ = OPT_PARAMS, *o++ = 4, *o++ = OPT_MASK, *o++ = OPT_ROUTER, *o++ = OPT_DNS,
	*o++ = OPT_LEASE;
	*o++ = OPT_END;
	size_t len = o - (uint8_t *)&msg;
	if (len < 300)
		len = 300;                      /* (BOOTP's minimum) */

	struct in6_addr src = addr_from4(have_addr || d->state == RENEWING ? ifp->info.addr : 0);
	struct in6_addr dst = addr_from4(d->state == RENEWING ? d->server : INADDR_BROADCAST);
	udp_output(&src, 68, &dst, 67, &msg, len, d->state == RENEWING ? NULL : ifp);
}

static void restart(struct netif *ifp)
{
	struct dhcp *d = ifp->dhcp;
	if (ifp->info.addr) {
		syslog(LOG_WARNING, "%s: lost its address", ifp->info.name);
		if_configure(ifp, 0, 0);
		if (d->router && gateway == d->router)
			gateway = 0;
	}
	sys_getrandom(&d->xid, sizeof(d->xid));
	d->started = now_ms;
	set_state(d, SELECTING, 2000);
}

void dhcp_start(struct netif *ifp)
{
	if (ifp->dhcp || ifp->driver < 0)
		return;
	if (!(ifp->dhcp = calloc(1, sizeof(*ifp->dhcp))))
		return;
	ifp->info.flags |= IFF_DHCP;
	if_configure(ifp, 0, 0);
	restart(ifp);
}

/* The link came up (perhaps on another network): start asking again, now. */
void dhcp_link_up(struct netif *ifp)
{
	if (ifp->dhcp)
		restart(ifp);
}

void dhcp_stop(struct netif *ifp)
{
	free(ifp->dhcp);
	ifp->dhcp = NULL;
	ifp->info.flags &= ~IFF_DHCP;
}

uint64_t dhcp_lease_left(const struct netif *ifp)
{
	const struct dhcp *d = ifp->dhcp;
	if (!d || d->state < BOUND || d->expiry <= now_ms)
		return 0;
	return (d->expiry - now_ms) / 1000;
}

/* Find option 'code' in a reply; its length in *len, or NULL. */
static const uint8_t *option(const uint8_t *opt, size_t optlen, uint8_t code, size_t *len)
{
	for (size_t i = 0; i < optlen;) {
		if (opt[i] == OPT_PAD) {
			i++;
			continue;
		}
		if (opt[i] == OPT_END || i + 1 >= optlen || i + 2 + opt[i + 1] > optlen)
			break;
		if (opt[i] == code) {
			*len = opt[i + 1];
			return opt + i + 2;
		}
		i += 2 + opt[i + 1];
	}
	return NULL;
}

static uint32_t opt32(const uint8_t *opt, size_t optlen, uint8_t code, uint32_t def)
{
	size_t len;
	const uint8_t *v = option(opt, optlen, code, &len);
	uint32_t x;
	if (!v || len < 4)
		return def;
	memcpy(&x, v, 4);
	return x;
}

static void bind_lease(struct netif *ifp, const struct dhcp_msg *msg, const uint8_t *opt,
		       size_t optlen)
{
	struct dhcp *d = ifp->dhcp;
	in_addr_t addr = msg->yiaddr;
	/* A netmask by the address class if the server gives none. */
	uint32_t a = ntohl(addr);
	in_addr_t mask = opt32(opt, optlen, OPT_MASK,
			       htonl(a < 0x80000000 ? 0xff000000 : a < 0xc0000000 ? 0xffff0000
										: 0xffffff00));
	uint32_t lease = ntohl(opt32(opt, optlen, OPT_LEASE, htonl(3600)));
	if (lease < 60)
		lease = 60;
	uint32_t t1 = ntohl(opt32(opt, optlen, OPT_T1, htonl(lease / 2)));
	uint32_t t2 = ntohl(opt32(opt, optlen, OPT_T2, htonl(lease / 8 * 7)));

	bool changed = ifp->info.addr != addr || ifp->info.mask != mask;
	if_configure(ifp, addr, mask);
	in_addr_t router = opt32(opt, optlen, OPT_ROUTER, 0);
	if (router) {
		gateway = router;
		d->router = router;
	}
	size_t len;
	const uint8_t *dns = option(opt, optlen, OPT_DNS, &len);
	for (int i = 0; dns && i < 2; i++)
		nameservers[i] = (size_t)(i + 1) * 4 <= len ? *(const in_addr_t *)(dns + 4 * i) : 0;

	uint64_t base = now_ms;
	d->t1 = base + (uint64_t)t1 * 1000;
	d->t2 = base + (uint64_t)t2 * 1000;
	d->expiry = base + (uint64_t)lease * 1000;
	set_state(d, BOUND, 0);
	d->next = d->t1;
	if (changed) {
		struct in_addr ia = { addr };
		char buf[16];
		strcpy(buf, inet_ntoa(ia));
		ia.s_addr = router;
		syslog(LOG_NOTICE, "%s: %s/%d from DHCP, gateway %s", ifp->info.name, buf,
		       __builtin_popcount(mask), router ? inet_ntoa(ia) : "none");
	}
}

void dhcp_input(struct netif *ifp, const uint8_t *data, size_t len)
{
	const struct dhcp_msg *msg = (const void *)data;
	struct dhcp *d = ifp->dhcp;

	if (len < FIXED_LEN || msg->op != BOOTREPLY || msg->xid != d->xid ||
	    memcmp(msg->chaddr, ifp->info.mac, 6) != 0 || msg->magic != htonl(DHCP_MAGIC))
		return;
	const uint8_t *opt = data + FIXED_LEN;
	size_t optlen = len - FIXED_LEN, tlen;
	const uint8_t *type = option(opt, optlen, OPT_TYPE, &tlen);
	if (!type || tlen != 1)
		return;

	switch (d->state) {
	case SELECTING:
		if (*type != DHCPOFFER || !msg->yiaddr)
			return;
		d->offered = msg->yiaddr;
		d->server = opt32(opt, optlen, OPT_SERVER, msg->siaddr);
		set_state(d, REQUESTING, 2000);
		break;
	case REQUESTING:
	case RENEWING:
	case REBINDING:
		if (*type == DHCPACK && msg->yiaddr) {
			in_addr_t server = opt32(opt, optlen, OPT_SERVER, 0);
			if (server)
				d->server = server;
			bind_lease(ifp, msg, opt, optlen);
		} else if (*type == DHCPNAK) {
			restart(ifp);
		}
		break;
	}
}

void dhcp_tick(void)
{
	for (int i = 0; i < nnetifs; i++) {
		struct netif *ifp = &netifs[i];
		struct dhcp *d = ifp->dhcp;
		if (!d || now_ms < d->next)
			continue;
		uint32_t jitter;
		sys_getrandom(&jitter, sizeof(jitter));
		switch (d->state) {
		case SELECTING:
			send_msg(ifp, DHCPDISCOVER);
			d->next = now_ms + d->backoff + jitter % 1000;
			if (d->backoff < 32000)
				d->backoff *= 2;
			break;
		case REQUESTING:
			if (++d->tries > 4) {
				restart(ifp);   /* the offer went away */
				break;
			}
			send_msg(ifp, DHCPREQUEST);
			d->next = now_ms + d->backoff;
			d->backoff *= 2;
			break;
		case BOUND:
			set_state(d, RENEWING, 0);
			/* fall through */
		case RENEWING:
		case REBINDING:
			if (now_ms >= d->expiry) {
				restart(ifp);
				break;
			}
			if (d->state == RENEWING && now_ms >= d->t2)
				d->state = REBINDING;
			send_msg(ifp, DHCPREQUEST);
			/* Half the time that is left, at least a minute. */
			uint64_t until = d->state == RENEWING ? d->t2 : d->expiry;
			uint64_t wait = (until - now_ms) / 2;
			d->next = now_ms + (wait < 60000 ? 60000 : wait);
			if (d->next > until)
				d->next = until;
			break;
		}
	}
}
