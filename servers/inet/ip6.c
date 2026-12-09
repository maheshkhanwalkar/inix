/* IPv6: not yet; a socket may name an IPv6 address, which is unreachable. */
#include <errno.h>
#include "inet.h"

void ip6_input(struct netif *ifp, uint8_t *data, size_t len)
{
	(void)ifp, (void)data, (void)len;
}

int ip6_output(struct pkt *p, const struct in6_addr *src, const struct in6_addr *dst,
	       uint8_t proto, struct netif *via)
{
	(void)src, (void)dst, (void)proto, (void)via;
	pkt_free(p);
	return -ENETUNREACH;
}

bool ip6_source(const struct in6_addr *dst, struct netif *via, struct in6_addr *src)
{
	(void)dst, (void)via, (void)src;
	return false;
}

size_t ip6_mtu(const struct in6_addr *dst, struct netif *via)
{
	(void)dst, (void)via;
	return 1280;
}

bool ip6_ours(const struct in6_addr *a)
{
	(void)a;
	return false;
}

void icmp6_error(const struct ip_rcv *r, uint8_t type, uint8_t code, uint32_t param)
{
	(void)r, (void)type, (void)code, (void)param;
}

void nd6_solicit(struct netif *ifp, const struct in6_addr *addr)
{
	(void)ifp, (void)addr;
}
