/* The network server's own calls (see <inix/inet.h>). */
#include <errno.h>
#include <stdbool.h>
#include <string.h>
#include <inix/inet.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include "libc.h"

/* Ask inet; again if it had died (each request may be made twice). */
static long inet_call(struct ipc_msg *m)
{
	static int server;
	struct ipc_msg req = *m;

	for (bool again = false;; again = true) {
		int h = ns_service(&server, "inet", false);
		if (h < 0)
			return -ENETDOWN;       /* no networking */
		*m = req;
		long r = ipc_rpc(h, m);
		if (r != -EPIPE || again || !ns_service_lost(&server, h, "inet"))
			return r;
	}
}

int inet_iflist(int i, struct inet_if *ifp)
{
	struct ipc_msg m = { .tag = INET_IFLIST, .w = { i }, .rbuf = ifp, .rmax = sizeof(*ifp) };
	long r = inet_call(&m);
	return __seterr(r < 0 ? r : m.rlen == sizeof(*ifp) ? 0 : -EIO);
}

int inet_ifset(const struct inet_if *ifp)
{
	struct ipc_msg m = { .tag = INET_IFSET, .sbuf = ifp, .slen = sizeof(*ifp) };
	return __seterr(inet_call(&m));
}

int inet_getconf(struct inet_conf *conf)
{
	struct ipc_msg m = { .tag = INET_CONF, .rbuf = conf, .rmax = sizeof(*conf) };
	long r = inet_call(&m);
	return __seterr(r < 0 ? r : m.rlen == sizeof(*conf) ? 0 : -EIO);
}

int inet_setconf(const struct inet_conf *conf)
{
	struct ipc_msg m = { .tag = INET_SETCONF, .sbuf = conf, .slen = sizeof(*conf) };
	return __seterr(inet_call(&m));
}

int inet_socklist(int *cursor, struct inet_sockinfo *si)
{
	struct ipc_msg m = { .tag = INET_SOCKLIST, .w = { *cursor }, .rbuf = si,
			     .rmax = sizeof(*si) };
	long r = inet_call(&m);
	if (r < 0)
		return __seterr(r);
	*cursor = m.w[1];
	return 0;
}

/*
 * The name servers the network was configured with (by DHCP), for the
 * resolver when /etc/resolv.conf names none: up to max, as IPv6
 * addresses (IPv4 ones mapped).  Returns how many.
 */
int __inet_nameservers(struct in6_addr *out, int max)
{
	struct inet_conf conf;
	int n = 0;
	if (inet_getconf(&conf) < 0)
		return 0;
	for (int i = 0; i < 2 && n < max; i++) {
		if (conf.dns[i]) {
			out[n] = (struct in6_addr){ 0 };
			out[n].s6_addr[10] = out[n].s6_addr[11] = 0xff;
			memcpy(&out[n++].s6_addr[12], &conf.dns[i], 4);
		}
	}
	for (int i = 0; i < 2 && n < max; i++)
		if (!IN6_IS_ADDR_UNSPECIFIED(&conf.dns6[i]))
			out[n++] = conf.dns6[i];
	return n;
}
