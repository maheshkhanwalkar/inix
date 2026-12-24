/*
 * inet: the Internet server.
 *
 * Takes every Ethernet interface registered as net/... (the switch's
 * ports) and the loopback, configures them by DHCP, and serves sockets
 * (TCP, UDP and ping) to programs through the C library's socket calls.
 * See INET_* and SOCK_* in <inix/proto.h> for the protocol, and inet.h
 * for how the server is put together.
 *
 * A jail's inet (jail(8)) is given its one interface instead, as the
 * startup handle "net" (a switch port), and calls it vn0.  Either way,
 * root of our own process domain may configure us: the machine's root
 * for the system's, the jail's root for a jail's, whose interface is
 * its own.
 *
 * Messages: requests on the service (badge BADGE_SERVICE) and on
 * sockets (their own badges), and notifications: TICK from our ticker
 * thread every TICK_MS, and one bit per interface from its driver.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/sys/ucred.h>
#include <inix/thread.h>
#include "inet.h"

#define NOTIFY_TICK 1
#define NOTIFY_IF   2                   /* << interface index */

uint64_t now_ms;
int endpoint;
uint32_t caller_uid;
bool caller_root;               /* root of our own process domain */
static uint32_t our_domain;

static void ticker(void *arg)
{
	(void)arg;
	for (;;) {
		sys_sleep(TICK_MS * 1000000ull);
		ipc_notify(endpoint, NOTIFY_TICK);
	}
}

static void tick(void)
{
	static uint64_t last;

	tcp_tick();
	nd_tick();
	dhcp_tick();
	ip6_tick();
	so_tick();
	if (now_ms - last >= 1000) {
		last = now_ms;
		so_prune();
		so_collect();
	}
}

static long set_interface(const struct inet_if *want)
{
	for (int i = 0; i < nnetifs; i++) {
		struct netif *ifp = &netifs[i];
		if (strncmp(ifp->info.name, want->name, sizeof(want->name)) != 0)
			continue;
		if (ifp->driver < 0)
			return -EPERM;          /* the loopback stays as it is */
		ifp->info.flags = (ifp->info.flags & ~IFF_UP) | (want->flags & IFF_UP);
		ip6_set_manual(ifp, want->addr6);
		if (want->flags & IFF_DHCP) {
			dhcp_start(ifp);
		} else {
			dhcp_stop(ifp);
			if_configure(ifp, want->addr, want->mask);
		}
		return 0;
	}
	return -ENXIO;
}

/* A request to the service itself. */
static long service(const struct ipc_msg *req, const uint8_t *data, struct ipc_msg *reply,
		    int32_t pid, const struct cred *cr)
{
	static struct inet_if info;
	static struct inet_conf conf;
	static struct inet_sockinfo si;

	switch (IPC_LABEL(req->tag)) {
	case INET_SOCKET:
		return so_create(req->w[0], req->w[1], req->w[2], cr, pid, endpoint, reply);
	case INET_IFLIST:
		if (req->w[0] >= (uint64_t)nnetifs)
			return -ENOENT;
		info = netifs[req->w[0]].info;
		info.lease = dhcp_lease_left(&netifs[req->w[0]]);
		for (int i = 0; i < INET_IF_ADDRS6; i++) {
			uint64_t at = netifs[req->w[0]].addr6_expires[i];
			info.addr6[i].valid = !at ? IN6_FOREVER : at > now_ms ? (at - now_ms) / 1000 : 0;
		}
		reply->sbuf = &info;
		reply->slen = sizeof(info);
		return 0;
	case INET_IFSET:
		if (!caller_root)
			return -EPERM;
		if (req->rlen != sizeof(info))
			return -EINVAL;
		memcpy(&info, data, sizeof(info));
		return set_interface(&info);
	case INET_CONF:
		conf = (struct inet_conf){
			.gateway = gateway, .dns = { nameservers[0], nameservers[1] },
			.gateway6 = router6, .gateway6_if = router6_if ? if_index(router6_if) : 0,
			.dns6 = { nameservers6[0], nameservers6[1] },
			.gateway6_left = !router6_if ? 0 : !router6_expires ? IN6_FOREVER
				       : router6_expires > now_ms ? (router6_expires - now_ms) / 1000 : 0,
		};
		reply->sbuf = &conf;
		reply->slen = sizeof(conf);
		return 0;
	case INET_SETCONF:
		if (!caller_root)
			return -EPERM;
		if (req->rlen != sizeof(conf))
			return -EINVAL;
		memcpy(&conf, data, sizeof(conf));
		gateway = conf.gateway;
		nameservers[0] = conf.dns[0];
		nameservers[1] = conf.dns[1];
		nameservers6[0] = conf.dns6[0];
		nameservers6[1] = conf.dns6[1];
		/*
		 * The IPv6 default router: none (::), one set by hand (its
		 * lifetime IN6_FOREVER; on an interface, being link-local), or
		 * else as it is.
		 */
		if (addr_unspec(&conf.gateway6)) {
			router6 = in6addr_any;
			router6_if = NULL;
		} else if (conf.gateway6_left == IN6_FOREVER) {
			struct netif *ifp = if_byindex(conf.gateway6_if);
			if (!ifp || ifp->driver < 0)
				return -EINVAL;
			router6 = conf.gateway6;
			router6_if = ifp;
			router6_expires = 0;
		}
		return 0;
	case INET_SOCKLIST:
		return so_list(req->w[0], reply, &si);
	default:
		return -ENOSYS;
	}
}

/* The socket a badge names, if it is still that socket. */
static struct socket *badge_socket(uint64_t badge)
{
	uint64_t index = (badge & 0xffff) - 2;
	if ((badge & 0xffff) < 2 || index >= MAX_SOCKETS)
		return NULL;
	struct socket *so = sockets[index];
	return so && so->gen == badge >> 16 && !so->closed ? so : NULL;
}

/* A request from a client: on the service, or on a socket. */
static long client_request(struct ipc_msg *req, uint8_t *buf, struct ipc_msg *reply)
{
	struct cred cr;
	struct socket *so;
	bool deferred = false;
	long r;

	int32_t pid = sys_ipc_cred(req->token, &cr);
	if (pid < 0)
		return SERVER_DEFER;            /* the caller is gone already */
	caller_uid = cr.uid;
	caller_root = cr.uid == 0 && cr.domain == our_domain;
	if (req->badge == BADGE_SERVICE) {
		r = service(req, buf, reply, pid, &cr);
	} else if ((so = badge_socket(req->badge))) {
		so_note_holder(so, pid);
		r = so_request(so, req, buf, reply, req->token, &deferred);
	} else {
		r = -EBADF;
	}
	return deferred ? SERVER_DEFER : r;
}

/* Notifications (timers, interfaces) and requests. */
static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	long r = 0;

	now_ms = sys_clock() / 1000000;
	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY) {
		if (req->w[0] & NOTIFY_TICK)
			tick();
		for (int i = 1; i < nnetifs; i++)
			if (req->w[0] & (NOTIFY_IF << i))
				if_poll(i);
	} else {
		r = client_request(req, buf, reply);
	}

	/*
	 * Acknowledgements due, and what we sent ourselves.  Delivering
	 * that may answer other requests, which reuse the reply buffers:
	 * so this request is answered first.
	 */
	tcp_flush();
	if (if_loopback_pending()) {
		if (req->token && r != SERVER_DEFER) {
			reply->w[0] = r;
			ipc_reply(req->token, reply);
			if (reply->tag & IPC_TAG_HANDLE)
				sys_handle_close(reply->w[3]);
		}
		r = SERVER_DEFER;
		do {
			if_drain_loopback();
			tcp_flush();
		} while (if_loopback_pending());
	}
	return r;
}

int main(void)
{
	static uint8_t buf[IPC_MAX_BULK];

	if ((endpoint = sys_endpoint_create()) < 0)
		return 1;
	now_ms = sys_clock() / 1000000;
	struct cred me;
	if (sys_getcred(&me) == 0)
		our_domain = me.domain;
	if_attach_all(endpoint, NOTIFY_IF, startup_handle("net"));
	for (int i = 1; i < nnetifs; i++) {
		dhcp_start(&netifs[i]);
		ip6_start(&netifs[i]);
	}
	if (thread_create(ticker, NULL, 16384) < 0 || server_announce(endpoint) < 0)
		return 1;
	server_run(endpoint, buf, sizeof(buf), request);
}
