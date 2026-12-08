/*
 * inet: the Internet server.
 *
 * Takes every Ethernet interface the drivers registered (net/...) and
 * the loopback, configures them by DHCP, and serves sockets (TCP, UDP
 * and ping) to programs through the C library's socket calls.  See
 * INET_* and SOCK_* in <inix/proto.h> for the protocol, and inet.h for
 * how the server is put together.
 *
 * Messages: requests on the service (badge BADGE_SERVICE) and on
 * sockets (their own badges), and notifications: TICK from our ticker
 * thread every TICK_MS, and one bit per interface from its driver.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/ucred.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/thread.h>
#include "inet.h"

#define NOTIFY_TICK 1
#define NOTIFY_IF   2                   /* << interface index */

uint64_t now_ms;
int endpoint;
uint32_t caller_uid;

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
	arp_tick();
	dhcp_tick();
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
		    int32_t pid)
{
	static struct inet_if info;
	static struct inet_conf conf;
	static struct inet_sockinfo si;

	switch (IPC_LABEL(req->tag)) {
	case INET_SOCKET:
		return so_create(req->w[0], req->w[1], caller_uid, pid, endpoint, reply);
	case INET_IFLIST:
		if (req->w[0] >= (uint64_t)nnetifs)
			return -ENOENT;
		info = netifs[req->w[0]].info;
		info.lease = dhcp_lease_left(&netifs[req->w[0]]);
		reply->sbuf = &info;
		reply->slen = sizeof(info);
		return 0;
	case INET_IFSET:
		if (caller_uid != 0)
			return -EPERM;
		if (req->rlen != sizeof(info))
			return -EINVAL;
		memcpy(&info, data, sizeof(info));
		return set_interface(&info);
	case INET_CONF:
		conf = (struct inet_conf){ .gateway = gateway, .dns = { nameservers[0], nameservers[1] } };
		reply->sbuf = &conf;
		reply->slen = sizeof(conf);
		return 0;
	case INET_SETCONF:
		if (caller_uid != 0)
			return -EPERM;
		if (req->rlen != sizeof(conf))
			return -EINVAL;
		memcpy(&conf, data, sizeof(conf));
		gateway = conf.gateway;
		nameservers[0] = conf.dns[0];
		nameservers[1] = conf.dns[1];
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

/* Answer at once, rather than together with the next receive. */
static void reply_now(uint64_t token, struct ipc_msg *m)
{
	ipc_reply(token, m);
	if (m->tag & IPC_TAG_HANDLE)
		sys_handle_close(m->w[3]);
}

int main(void)
{
	static uint8_t buf[IPC_MAX_BULK];

	if ((endpoint = sys_endpoint_create()) < 0)
		return 1;
	now_ms = sys_clock() / 1000000;
	if_attach_all(endpoint, NOTIFY_IF);
	for (int i = 1; i < nnetifs; i++)
		dhcp_start(&netifs[i]);
	if (thread_create(ticker, NULL, 16384) < 0 || server_announce(endpoint) < 0)
		return 1;

	struct ipc_msg m = { 0 };
	uint64_t token = 0;
	for (;;) {
		if (server_reply_recv(token, endpoint, &m, buf, sizeof(buf)) < 0) {
			token = 0;
			m = (struct ipc_msg){ 0 };
			continue;
		}
		now_ms = sys_clock() / 1000000;
		token = m.token;
		struct ipc_msg req = m;
		m = (struct ipc_msg){ 0 };

		if (IPC_LABEL(req.tag) == IPC_LABEL_NOTIFY) {
			token = 0;
			if (req.w[0] & NOTIFY_TICK)
				tick();
			for (int i = 1; i < nnetifs; i++)
				if (req.w[0] & (NOTIFY_IF << i))
					if_poll(i);
		} else {
			struct ucred cr;
			int32_t pid = sys_ipc_cred(token, &cr);
			if (req.tag & IPC_TAG_HANDLE)
				sys_handle_close(req.w[3]);     /* we take none */
			if (pid < 0) {
				token = 0;              /* the caller is gone already */
				continue;
			}
			caller_uid = cr.uid;
			struct socket *so;
			bool deferred = false;
			if (req.badge == BADGE_SERVICE) {
				m.w[0] = service(&req, buf, &m, pid);
			} else if ((so = badge_socket(req.badge))) {
				so_note_holder(so, pid);
				m.w[0] = so_request(so, &req, buf, &m, token, &deferred);
			} else {
				m.w[0] = -EBADF;
			}
			if (deferred)
				token = 0;      /* answered later */
		}

		/*
		 * Acknowledgements due, and what we sent ourselves.  Delivering
		 * that may answer other requests, which reuse the reply buffers:
		 * so this request is answered first.
		 */
		tcp_flush();
		if (if_loopback_pending()) {
			if (token)
				reply_now(token, &m);
			token = 0;
			m = (struct ipc_msg){ 0 };
			do {
				if_drain_loopback();
				tcp_flush();
			} while (if_loopback_pending());
		}
	}
}
