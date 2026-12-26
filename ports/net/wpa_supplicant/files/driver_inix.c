/*
 * WPA Supplicant - driver interface for Inix's wireless drivers
 * Copyright (c) 2026 Mahesh Khanwalkar
 *
 * Under the MIT licence, as the rest of Inix (ports/README.md), which
 * goes with wpa_supplicant's BSD licence.
 *
 * Inix's wireless drivers register each interface as wlan/<name>, and
 * speak WLAN_* (<inix/proto.h>, <inix/wlan.h>) there: scanning (the
 * driver answers with each network and its elements), joining (the
 * driver authenticates and associates, with our elements in its
 * request), keys, and opening the port, which brings the interface's
 * link up for the rest of the system (nic/<name>, an Ethernet
 * interface).  The driver authenticates (open system) and associates
 * by itself: wpa_supplicant's own SME is not used.
 *
 * EAPOL frames go through the driver too, both ways (the "control
 * port": WLAN_EAPOL, and WLAN_EV_EAPOL events), so there is no L2
 * packet socket (CONFIG_L2_PACKET=none).
 *
 * Events (associated, refused, out of the network, an EAPOL frame) the
 * driver keeps until fetched, and notifies an endpoint of: a thread of
 * ours waits on it, and wakes the event loop through a pipe.
 */

#include "includes.h"
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/wlan.h>

#include "common.h"
#include "eloop.h"
#include "common/defs.h"
#include "common/ieee802_11_defs.h"
#include "driver.h"

#define SCAN_BUF_SIZE	IPC_MAX_BULK
#define START_WAIT_S	30	/* for the driver to start (its firmware) */

struct inix_driver_data {
	void *ctx;
	char ifname[16];
	int wlan;		/* wlan/<ifname> */
	int ep;			/* ours, which the driver notifies */
	int pipe[2];		/* the event thread to the event loop */
	u8 own_addr[ETH_ALEN];
	u8 bssid[ETH_ALEN];
	u8 ssid[SSID_MAX_LEN];
	size_t ssid_len;
	int associated;
	u8 *scan_buf;		/* the last scan's networks, as the driver said */
	size_t scan_len;
	unsigned int scan_count;
};


static int chan_to_freq(unsigned int chan)
{
	if (chan == 14)
		return 2484;
	if (chan < 14)
		return 2407 + 5 * chan;
	return 5000 + 5 * chan;
}


static unsigned int freq_to_chan(int freq)
{
	if (freq == 2484)
		return 14;
	if (freq >= 2412 && freq < 2484)
		return (freq - 2407) / 5;
	if (freq >= 5000 && freq < 5900)
		return (freq - 5000) / 5;
	return 0;
}


static long wlan_rpc(struct inix_driver_data *drv, struct ipc_msg *m)
{
	long r = ipc_rpc(drv->wlan, m);
	if (r < 0)
		wpa_printf(MSG_DEBUG, "inix: request %#lx: %s",
			   (unsigned long) IPC_LABEL(m->tag), strerror(-r));
	return r;
}


/* ------------------------------------------------------------ events */

static void inix_event(struct inix_driver_data *drv, const struct wlan_event *e,
		       const u8 *data)
{
	union wpa_event_data ev;

	os_memset(&ev, 0, sizeof(ev));
	switch (e->type) {
	case WLAN_EV_ASSOC: {
		struct wlan_ev_assoc a;
		if (e->len < sizeof(a))
			return;
		os_memcpy(&a, data, sizeof(a));
		if (sizeof(a) + a.req_ie_len + a.resp_ie_len > e->len)
			return;
		os_memcpy(drv->bssid, a.bssid, ETH_ALEN);
		drv->associated = 1;
		ev.assoc_info.addr = drv->bssid;
		ev.assoc_info.freq = chan_to_freq(a.channel);
		ev.assoc_info.req_ies = data + sizeof(a);
		ev.assoc_info.req_ies_len = a.req_ie_len;
		ev.assoc_info.resp_ies = data + sizeof(a) + a.req_ie_len;
		ev.assoc_info.resp_ies_len = a.resp_ie_len;
		wpa_supplicant_event(drv->ctx, EVENT_ASSOC, &ev);
		break;
	}
	case WLAN_EV_REJECT: {
		struct wlan_ev_status s;
		if (e->len < sizeof(s))
			return;
		os_memcpy(&s, data, sizeof(s));
		ev.assoc_reject.bssid = s.bssid;
		ev.assoc_reject.status_code = s.code;
		ev.assoc_reject.timed_out = s.timed_out;
		wpa_supplicant_event(drv->ctx, EVENT_ASSOC_REJECT, &ev);
		break;
	}
	case WLAN_EV_DISCONNECT: {
		struct wlan_ev_status s;
		if (e->len < sizeof(s))
			return;
		os_memcpy(&s, data, sizeof(s));
		drv->associated = 0;
		ev.disassoc_info.addr = s.bssid;
		ev.disassoc_info.reason_code = s.code;
		ev.disassoc_info.locally_generated = s.local;
		wpa_supplicant_event(drv->ctx, EVENT_DISASSOC, &ev);
		break;
	}
	case WLAN_EV_EAPOL: {
		struct wlan_ev_eapol x;
		if (e->len < sizeof(x))
			return;
		os_memcpy(&x, data, sizeof(x));
		drv_event_eapol_rx(drv->ctx, x.src, data + sizeof(x),
				   e->len - sizeof(x));
		break;
	}
	}
}


/* The event thread woke us: fetch the driver's events, and handle them. */
static void inix_event_receive(int sock, void *eloop_ctx, void *sock_ctx)
{
	struct inix_driver_data *drv = eloop_ctx;
	static u8 buf[IPC_MAX_BULK];
	char drain[64];

	while (read(sock, drain, sizeof(drain)) > 0)
		;
	for (;;) {
		struct ipc_msg m = { .tag = WLAN_EVENTS, .rbuf = buf,
				     .rmax = sizeof(buf) };
		size_t off = 0;
		uint64_t i;

		if (wlan_rpc(drv, &m) < 0 || m.w[1] == 0)
			return;
		for (i = 0; i < m.w[1] && off + sizeof(struct wlan_event) <= m.rlen;
		     i++) {
			struct wlan_event e;
			os_memcpy(&e, buf + off, sizeof(e));
			if (off + wlan_event_size(&e) > m.rlen)
				break;
			inix_event(drv, &e, buf + off + sizeof(e));
			off += wlan_event_size(&e);
		}
	}
}


static void * inix_event_thread(void *arg)
{
	struct inix_driver_data *drv = arg;

	for (;;) {
		struct ipc_msg m;
		os_memset(&m, 0, sizeof(m));
		if (ipc_recv(drv->ep, &m) < 0)
			continue;
		if (write(drv->pipe[1], "e", 1) < 0)
			continue;	/* (full: the loop has been woken already) */
	}
	return NULL;
}


/* ---------------------------------------------------------- scanning */

static void inix_scan_done(void *eloop_ctx, void *timeout_ctx)
{
	wpa_supplicant_event(timeout_ctx, EVENT_SCAN_RESULTS, NULL);
}


/*
 * The driver scans every channel, passively, in a few seconds, and
 * answers when it is done: so we wait (the events meanwhile wait for us
 * in the driver), and say the results are there at once after.
 */
static int wpa_driver_inix_scan(void *priv, struct wpa_driver_scan_params *params)
{
	struct inix_driver_data *drv = priv;
	struct ipc_msg m = { .tag = WLAN_SCAN, .rbuf = drv->scan_buf,
			     .rmax = SCAN_BUF_SIZE };

	if (wlan_rpc(drv, &m) < 0)
		return -1;
	drv->scan_len = m.rlen;
	drv->scan_count = m.w[1];
	eloop_cancel_timeout(inix_scan_done, drv, drv->ctx);
	eloop_register_timeout(0, 0, inix_scan_done, drv, drv->ctx);
	return 0;
}


static struct wpa_scan_results * wpa_driver_inix_get_scan_results2(void *priv)
{
	struct inix_driver_data *drv = priv;
	struct wpa_scan_results *res;
	size_t off = 0;
	unsigned int i;

	res = os_zalloc(sizeof(*res));
	if (!res)
		return NULL;
	res->res = os_calloc(drv->scan_count ? drv->scan_count : 1,
			     sizeof(struct wpa_scan_res *));
	if (!res->res) {
		os_free(res);
		return NULL;
	}
	for (i = 0; i < drv->scan_count &&
		     off + sizeof(struct wlan_bss) <= drv->scan_len; i++) {
		struct wlan_bss b;
		struct wpa_scan_res *r;

		os_memcpy(&b, drv->scan_buf + off, sizeof(b));
		if (off + wlan_bss_size(&b) > drv->scan_len)
			break;
		r = os_zalloc(sizeof(*r) + b.ie_len);
		if (!r)
			break;
		r->flags = WPA_SCAN_QUAL_INVALID | WPA_SCAN_NOISE_INVALID |
			WPA_SCAN_LEVEL_DBM;
		os_memcpy(r->bssid, b.bssid, ETH_ALEN);
		r->freq = chan_to_freq(b.channel);
		r->beacon_int = b.beacon_int;
		r->caps = b.capinfo;
		r->level = b.rssi;
		r->ie_len = b.ie_len;
		os_memcpy(r + 1, drv->scan_buf + off + sizeof(b), b.ie_len);
		res->res[res->num++] = r;
		off += wlan_bss_size(&b);
	}
	return res;
}


/* ----------------------------------------------------------- joining */

static int wpa_driver_inix_associate(void *priv,
				     struct wpa_driver_associate_params *params)
{
	struct inix_driver_data *drv = priv;
	const u8 *bssid = params->bssid ? params->bssid : params->bssid_hint;
	u8 buf[sizeof(struct wlan_assoc) + 256];
	struct wlan_assoc a;
	struct ipc_msg m;
	long r;

	if (!bssid || params->ssid_len > sizeof(a.ssid) ||
	    params->wpa_ie_len > sizeof(buf) - sizeof(a)) {
		wpa_printf(MSG_ERROR, "inix: cannot associate without a BSSID");
		return -1;
	}
	if (params->key_mgmt_suite & ~(WPA_KEY_MGMT_PSK | WPA_KEY_MGMT_NONE)) {
		wpa_printf(MSG_ERROR, "inix: only WPA2-PSK (or open) networks, so far");
		return -1;
	}
	os_memset(&a, 0, sizeof(a));
	os_memcpy(a.bssid, bssid, ETH_ALEN);
	a.channel = freq_to_chan(params->freq.freq);
	a.ssid_len = params->ssid_len;
	os_memcpy(a.ssid, params->ssid, params->ssid_len);
	a.ie_len = params->wpa_ie_len;
	os_memcpy(buf, &a, sizeof(a));
	if (params->wpa_ie_len)
		os_memcpy(buf + sizeof(a), params->wpa_ie, params->wpa_ie_len);
	os_memcpy(drv->ssid, params->ssid, params->ssid_len);
	drv->ssid_len = params->ssid_len;

	/* (A second or so: the events, associated or refused, follow.) */
	os_memset(&m, 0, sizeof(m));
	m.tag = WLAN_ASSOC;
	m.sbuf = buf;
	m.slen = sizeof(a) + params->wpa_ie_len;
	r = wlan_rpc(drv, &m);
	if (r < 0 && r != -ECONNREFUSED && r != -ETIMEDOUT)
		return -1;
	return 0;
}


static int wpa_driver_inix_deauthenticate(void *priv, const u8 *addr,
					  u16 reason_code)
{
	struct inix_driver_data *drv = priv;
	struct ipc_msg m = { .tag = WLAN_DISCONNECT, .w = { reason_code } };

	drv->associated = 0;
	return wlan_rpc(drv, &m) < 0 ? -1 : 0;
}


static int wpa_driver_inix_set_key(void *priv,
				   struct wpa_driver_set_key_params *params)
{
	struct inix_driver_data *drv = priv;
	struct wlan_key k;
	struct ipc_msg m;
	size_t i;

	os_memset(&k, 0, sizeof(k));
	if (params->key_idx < 0 || params->key_idx > 3)
		return -1;
	k.index = params->key_idx;
	if (params->alg == WPA_ALG_NONE) {
		k.cipher = WLAN_CIPHER_NONE;
		k.pairwise = params->addr && !is_broadcast_ether_addr(params->addr) &&
			!is_zero_ether_addr(params->addr);
	} else if (params->alg == WPA_ALG_CCMP && params->key_len == 16) {
		k.cipher = WLAN_CIPHER_CCMP;
		k.pairwise = !!(params->key_flag & KEY_FLAG_PAIRWISE);
		k.len = params->key_len;
		os_memcpy(k.key, params->key, params->key_len);
		for (i = 0; params->seq && i < params->seq_len && i < sizeof(k.rsc); i++)
			k.rsc[i] = params->seq[i];
	} else {
		wpa_printf(MSG_ERROR, "inix: key algorithm %d not supported",
			   params->alg);
		return -1;
	}
	os_memset(&m, 0, sizeof(m));
	m.tag = WLAN_SETKEY;
	m.sbuf = &k;
	m.slen = sizeof(k);
	if (wlan_rpc(drv, &m) < 0)
		return k.cipher == WLAN_CIPHER_NONE ? 0 : -1;
	return 0;
}


static int wpa_driver_inix_set_supp_port(void *priv, int authorized)
{
	struct inix_driver_data *drv = priv;
	struct ipc_msg m = { .tag = WLAN_SETPORT, .w = { authorized ? 1 : 0 } };

	return wlan_rpc(drv, &m) < 0 ? -1 : 0;
}


static int wpa_driver_inix_tx_control_port(void *priv, const u8 *dest, u16 proto,
					   const u8 *data, size_t len,
					   int no_encrypt, int link_id)
{
	struct inix_driver_data *drv = priv;
	u8 *frame;
	struct ipc_msg m;
	long r;

	frame = os_malloc(14 + len);
	if (!frame)
		return -1;
	os_memcpy(frame, dest, ETH_ALEN);
	os_memcpy(frame + 6, drv->own_addr, ETH_ALEN);
	WPA_PUT_BE16(frame + 12, proto);
	os_memcpy(frame + 14, data, len);
	os_memset(&m, 0, sizeof(m));
	m.tag = WLAN_EAPOL;
	m.w[0] = no_encrypt ? WLAN_TX_NO_ENCRYPT : 0;
	m.sbuf = frame;
	m.slen = 14 + len;
	r = wlan_rpc(drv, &m);
	os_free(frame);
	return r < 0 ? -1 : 0;
}


/* -------------------------------------------------------- what it is */

static int wpa_driver_inix_get_bssid(void *priv, u8 *bssid)
{
	struct inix_driver_data *drv = priv;

	if (drv->associated)
		os_memcpy(bssid, drv->bssid, ETH_ALEN);
	else
		os_memset(bssid, 0, ETH_ALEN);
	return 0;
}


static int wpa_driver_inix_get_ssid(void *priv, u8 *ssid)
{
	struct inix_driver_data *drv = priv;

	if (!drv->associated)
		return 0;
	os_memcpy(ssid, drv->ssid, drv->ssid_len);
	return drv->ssid_len;
}


static const u8 * wpa_driver_inix_get_mac_addr(void *priv)
{
	struct inix_driver_data *drv = priv;

	return drv->own_addr;
}


static int wpa_driver_inix_get_capa(void *priv, struct wpa_driver_capa *capa)
{
	int i;

	os_memset(capa, 0, sizeof(*capa));
	capa->key_mgmt = WPA_DRIVER_CAPA_KEY_MGMT_WPA2 |
		WPA_DRIVER_CAPA_KEY_MGMT_WPA2_PSK;
	for (i = 0; i < WPA_IF_MAX; i++)
		capa->key_mgmt_iftype[i] = capa->key_mgmt;
	capa->enc = WPA_DRIVER_CAPA_ENC_CCMP;
	capa->auth = WPA_DRIVER_AUTH_OPEN;
	capa->flags = WPA_DRIVER_FLAGS_CONTROL_PORT;
	capa->flags2 = WPA_DRIVER_FLAGS2_CONTROL_PORT_RX;
	capa->max_scan_ssids = 1;
	return 0;
}


/* ---------------------------------------------------------- start, end */

/* The interface's address, once its driver has started (it says DOWN until). */
static int inix_wait_started(struct inix_driver_data *drv)
{
	int s;

	for (s = 0; s < START_WAIT_S; s++) {
		struct wlan_status st;
		struct ipc_msg m = { .tag = WLAN_STATUS, .rbuf = &st,
				     .rmax = sizeof(st) };
		if (wlan_rpc(drv, &m) < 0 || m.rlen < sizeof(st))
			return -1;
		if (st.state != WLAN_STATE_DOWN) {
			os_memcpy(drv->own_addr, st.mac, ETH_ALEN);
			return 0;
		}
		if (s == 0)
			wpa_printf(MSG_INFO, "inix: waiting for %s to start",
				   drv->ifname);
		sleep(1);
	}
	wpa_printf(MSG_ERROR, "inix: %s has not started (no firmware?)",
		   drv->ifname);
	return -1;
}


static void * wpa_driver_inix_init(void *ctx, const char *ifname)
{
	struct inix_driver_data *drv;
	char name[32];
	struct ipc_msg m;
	pthread_t thread;
	int h;

	drv = os_zalloc(sizeof(*drv));
	if (!drv)
		return NULL;
	drv->ctx = ctx;
	drv->ep = drv->wlan = drv->pipe[0] = drv->pipe[1] = -1;
	os_strlcpy(drv->ifname, ifname, sizeof(drv->ifname));
	os_snprintf(name, sizeof(name), "wlan/%s", ifname);
	drv->wlan = ns_lookup(name, false);
	if (drv->wlan < 0) {
		wpa_printf(MSG_ERROR, "inix: no wireless interface %s", name);
		goto fail;
	}
	drv->scan_buf = os_malloc(SCAN_BUF_SIZE);
	if (!drv->scan_buf || inix_wait_started(drv) < 0)
		goto fail;

	/* Events: the driver notifies our endpoint; the thread wakes the loop. */
	if (pipe(drv->pipe) < 0 ||
	    fcntl(drv->pipe[0], F_SETFL, O_NONBLOCK) < 0 ||
	    fcntl(drv->pipe[1], F_SETFL, O_NONBLOCK) < 0)
		goto fail;
	drv->ep = sys_endpoint_create();
	if (drv->ep < 0)
		goto fail;
	h = sys_handle_dup(drv->ep, 1);
	if (h < 0)
		goto fail;
	os_memset(&m, 0, sizeof(m));
	m.tag = WLAN_ATTACH | IPC_TAG_HANDLE;
	m.w[0] = 1;
	m.w[3] = h;
	if (wlan_rpc(drv, &m) < 0) {
		sys_handle_close(h);
		goto fail;
	}
	sys_handle_close(h);	/* (the driver has its own copy) */

	/*
	 * The thread blocks every signal (it starts with the mask we have
	 * meanwhile), so that signals come to the main thread: in select,
	 * which they interrupt, for the event loop to handle them at once
	 * (SIGHUP: read the configuration again; SIGTERM).
	 */
	sigset_t all, old;
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);
	int err = pthread_create(&thread, NULL, inix_event_thread, drv);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
	if (err != 0)
		goto fail;
	pthread_detach(thread);
	eloop_register_read_sock(drv->pipe[0], inix_event_receive, drv, NULL);

	/* Out of whatever network it was in, and no keys. */
	wpa_driver_inix_deauthenticate(drv, NULL, WLAN_REASON_DEAUTH_LEAVING);
	return drv;

fail:
	if (drv->pipe[0] >= 0) {
		close(drv->pipe[0]);
		close(drv->pipe[1]);
	}
	if (drv->ep >= 0)
		sys_handle_close(drv->ep);
	if (drv->wlan >= 0)
		sys_handle_close(drv->wlan);
	os_free(drv->scan_buf);
	os_free(drv);
	return NULL;
}


static void * wpa_driver_inix_init2(void *ctx, const char *ifname,
				    void *global_priv)
{
	return wpa_driver_inix_init(ctx, ifname);
}


static void wpa_driver_inix_deinit(void *priv)
{
	struct inix_driver_data *drv = priv;

	eloop_cancel_timeout(inix_scan_done, drv, drv->ctx);
	eloop_unregister_read_sock(drv->pipe[0]);
	if (drv->associated)
		wpa_driver_inix_deauthenticate(drv, NULL,
					       WLAN_REASON_DEAUTH_LEAVING);
	wpa_driver_inix_set_supp_port(drv, 0);
	/* (The event thread goes with the process.) */
	os_free(drv->scan_buf);
	os_free(drv);
}


const struct wpa_driver_ops wpa_driver_inix_ops = {
	.name = "inix",
	.desc = "Inix wireless drivers (wlan/<interface>)",
	.init2 = wpa_driver_inix_init2,
	.deinit = wpa_driver_inix_deinit,
	.get_bssid = wpa_driver_inix_get_bssid,
	.get_ssid = wpa_driver_inix_get_ssid,
	.get_mac_addr = wpa_driver_inix_get_mac_addr,
	.get_capa = wpa_driver_inix_get_capa,
	.scan2 = wpa_driver_inix_scan,
	.get_scan_results2 = wpa_driver_inix_get_scan_results2,
	.associate = wpa_driver_inix_associate,
	.deauthenticate = wpa_driver_inix_deauthenticate,
	.set_key = wpa_driver_inix_set_key,
	.set_supp_port = wpa_driver_inix_set_supp_port,
	.tx_control_port = wpa_driver_inix_tx_control_port,
};
