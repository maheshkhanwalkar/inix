/*
 * iwm: Intel Wireless 3165 cards (7000 family): finding the card, and
 * starting it once its firmware can be read.
 *
 * The firmware comes from the iwm-firmware package (ports/net), in
 * /local, which /etc/rc mounts after the drivers have started: so the
 * driver registers the card at once, as nic/wl0 (its frames, as an
 * Ethernet interface's) and wlan/wl0 (scanning, joining: WLAN_* in
 * <inix/proto.h>), for the boot to go on, and looks for the file each
 * second meanwhile.  Then it runs the init firmware (the card's
 * configuration, and calibrating the radio), and the runtime firmware.
 *
 * One thread does the work: requests, and what the card says, on
 * interrupts (iwm_irq_thread passes them on) and between them.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <inix/ipc.h>
#include <inix/pci.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/wlan.h>
#include "iwm.h"

#define FW_WAIT_S 60    /* for the firmware file to appear, before saying it has not */
#define IDLE_NS   100000000ull  /* the card serviced between requests, this often */

static const struct {
	uint16_t device;
	const char *name, *fw;
} cards[] = {
	{ 0x3165, "Intel Wireless 3165", "iwlwifi-7265D-29.ucode" },
	{ 0x3166, "Intel Wireless 3165", "iwlwifi-7265D-29.ucode" },
};

static struct iwm_softc softc;

static int attach(struct iwm_softc *sc, const struct pci_dev *dev, const char *fw)
{
	sc->pci = *dev;
	sc->name = "iwm0";
	sc->fw_name = fw;
	if (!(sc->regs = pci_map_bar(dev, 0, MAP_UNCACHED, NULL))) {
		syslog(LOG_ERR, "%s: cannot map its registers", sc->name);
		return -ENOMEM;
	}
	/* (No PCI retry timeout: its retries would hold the CPU out of C3.) */
	pci_write32(dev, 0x40, pci_read32(dev, 0x40) & ~0xff00u);
	pci_write16(dev, PCI_COMMAND, pci_read16(dev, PCI_COMMAND) | PCI_CMD_MEMORY |
					      PCI_CMD_MASTER | PCI_CMD_INTX_OFF);
	sc->irq_ep = sys_endpoint_create();
	if (sc->irq_ep < 0)
		return sc->irq_ep;
	/* (Without MSI, iwm_wait polls.) */
	sc->msi = pci_enable_msi(dev, sc->irq_ep, 1) >= 0;
	sc->hw_rev = iwm_read(sc, IWM_CSR_HW_REV);
	return iwm_hw_attach(sc);
}

/*
 * Start the card: the init firmware (configuration, calibration), then
 * the runtime firmware.
 */
static int start(struct iwm_softc *sc, const char *what)
{
	int err = iwm_start_hw(sc);
	if (err) {
		syslog(LOG_ERR, "%s: the card does not come up (%s)", sc->name, strerror(-err));
		return err;
	}
	err = iwm_run_init_ucode(sc);
	iwm_stop_device(sc);
	if (err) {
		syslog(LOG_ERR, "%s: the init firmware failed (%s)", sc->name, strerror(-err));
		return err;
	}
	const struct iwm_nvm *n = &sc->nvm;
	const uint8_t *a = n->hw_addr;
	syslog(LOG_INFO, "%s: %s, rev %#x, firmware %s, address %02x:%02x:%02x:%02x:%02x:%02x",
	       sc->name, what, sc->hw_rev, sc->fw_ver, a[0], a[1], a[2], a[3], a[4], a[5]);
	syslog(LOG_INFO, "%s: NVM version %#x, %s%s%s%s%s", sc->name, n->version,
	       n->band_24ghz ? "2.4 GHz" : "", n->band_24ghz && n->band_52ghz ? " and " : "",
	       n->band_52ghz ? "5 GHz" : "", n->ht ? ", 802.11n" : "", n->vht ? ", 802.11ac" : "");
	if (sc->rfkill) {
		syslog(LOG_NOTICE, "%s: the radio is switched off", sc->name);
		return -ENETDOWN;
	}
	if ((err = iwm_init_hw(sc))) {
		iwm_stop_device(sc);
		return err;
	}
	syslog(LOG_INFO, "%s: %u channels, ready", sc->name, sc->nvm.n_channels);
	return 0;
}

/*
 * Requests come on two handles: nic/wl0's, for the frames (the switch's),
 * and wlan/wl0's, for the rest; and notifications, of interrupts.
 */
#define BADGE_NIC  2
#define BADGE_WLAN 3
#define NOTIFY_IRQ 1
#define FW_CHECK_NS 1000000000ull       /* how often to look for the firmware */

static const char *what;                /* the card's name */
static int server_ep;
static uint64_t fw_since;               /* (when we began looking) */

/*
 * Before the card has started: look for its firmware, each second, and
 * start it when it is there.  Then: take in what the card says, between
 * requests, as interrupts do.
 */
static uint64_t tick(uint64_t now)
{
	struct iwm_softc *sc = &softc;
	if (sc->state == WLAN_STATE_DOWN) {
		char path[128];
		snprintf(path, sizeof(path), "%s/%s", IWM_FW_DIR, sc->fw_name);
		if (!fw_since)
			fw_since = now;
		if (access(path, R_OK) != 0) {
			if (fw_since && now - fw_since >= FW_WAIT_S * 1000000000ull) {
				syslog(LOG_ERR, "%s: no firmware (%s): the iwm-firmware package installs it",
				       sc->name, path);
				fw_since = ~0ull / 2;   /* (said once; still looking) */
			}
			return now + FW_CHECK_NS;
		}
		if (start(sc, what) != 0)
			return 0;               /* (said why; stays down) */
		sc->state = WLAN_STATE_IDLE;
		if (iwm_irq_thread(sc, server_ep, NOTIFY_IRQ) < 0)
			syslog(LOG_WARNING, "%s: no interrupt thread: polled", sc->name);
		iwm_link_changed(sc);           /* (our address, for the switch) */
		return sys_clock() + IDLE_NS;
	}
	iwm_service(sc);
	iwm_deferred(sc);
	return now + IDLE_NS;
}

static uint64_t mac_word(const uint8_t *mac)
{
	uint64_t w = 0;
	for (int i = 5; i >= 0; i--)
		w = w << 8 | mac[i];
	return w;
}

static bool caller_is_root(const struct ipc_msg *req)
{
	struct cred cr;
	return sys_ipc_cred(req->token, &cr) >= 0 && cred_is_root(&cr);
}

/* nic/wl0: an Ethernet interface, its link up while the port is open. */
static long nic_request(struct iwm_softc *sc, struct ipc_msg *req, uint8_t *buf,
			struct ipc_msg *reply)
{
	static uint8_t frames[IPC_MAX_BULK];
	uint32_t label = IPC_LABEL(req->tag);
	if (label != NET_INFO && !caller_is_root(req))
		return -EPERM;
	switch (label) {
	case NET_INFO:
		reply->w[1] = IWM_FRAME_MAX - 14;
		reply->w[2] = sc->state == WLAN_STATE_DOWN ? 0 : mac_word(sc->nvm.hw_addr);
		return sc->port_open;
	case NET_ATTACH:
		if (!(req->tag & IPC_TAG_HANDLE))
			return -EINVAL;
		if (sc->net_client)
			sys_handle_close(sc->net_client);
		sc->net_client = server_take_handle(req);
		sc->net_bits = req->w[0];
		return 0;
	case NET_SEND:
		return sc->port_open ? iwm_send_ether(sc, buf, req->rlen, true) : -ENETDOWN;
	case NET_RECV:
		reply->slen = iwm_recv_frames(sc, frames, sizeof(frames), &reply->w[1]);
		reply->sbuf = frames;
		return 0;
	default:
		return -ENOSYS;
	}
}

static long wlan_status(struct iwm_softc *sc, struct ipc_msg *reply)
{
	static struct wlan_status st;
	memset(&st, 0, sizeof(st));
	st.state = sc->state;
	memcpy(st.mac, sc->nvm.hw_addr, 6);
	if (sc->state >= WLAN_STATE_JOINING) {
		st.channel = sc->ni.channel;
		st.rssi = sc->ni.rssi;
		memcpy(st.bssid, sc->ni.bssid, 6);
		st.ssid_len = sc->ni.ssid_len;
		memcpy(st.ssid, sc->ni.ssid, sc->ni.ssid_len);
		st.rate = sc->ni.txrate;
		st.tx_frames = sc->stats.tx_frames;
		st.tx_failed = sc->stats.tx_failed;
		st.tx_dropped = sc->stats.tx_dropped;
		st.tx_queued = sc->txq[IWM_TXQ_DATA].queued;
		st.rx_frames = sc->stats.rx_frames;
		st.rx_dropped = sc->stats.rx_dropped;
		st.rx_replays = sc->stats.rx_replays;
	}
	reply->sbuf = &st;
	reply->slen = sizeof(st);
	return 0;
}

/* wlan/wl0: scanning and status for anyone; joining, keys, EAPOL for root. */
static long wlan_request(struct iwm_softc *sc, struct ipc_msg *req, uint8_t *buf,
			 struct ipc_msg *reply)
{
	static uint8_t out[IPC_MAX_BULK];
	uint32_t label = IPC_LABEL(req->tag);
	if (label == WLAN_STATUS)
		return wlan_status(sc, reply);
	if (label != WLAN_SCAN && !caller_is_root(req))
		return -EPERM;
	if (label == WLAN_ATTACH) {
		if (!(req->tag & IPC_TAG_HANDLE))
			return -EINVAL;
		if (sc->wlan_client)
			sys_handle_close(sc->wlan_client);
		sc->wlan_client = server_take_handle(req);
		sc->wlan_bits = req->w[0];
		if (sc->nev)
			ipc_notify(sc->wlan_client, sc->wlan_bits);
		return 0;
	}
	if (label == WLAN_EVENTS) {
		reply->slen = iwm_fetch_events(sc, out, sizeof(out), &reply->w[1]);
		reply->sbuf = out;
		return 0;
	}
	if (sc->state == WLAN_STATE_DOWN)
		return -ENETDOWN;               /* (not started yet: no firmware) */

	switch (label) {
	case WLAN_SCAN: {
		int err = iwm_scan(sc);
		if (err)
			return err;
		unsigned count;
		reply->slen = iwm_scan_results(sc, out, sizeof(out), &count);
		reply->sbuf = out;
		reply->w[1] = count;
		return 0;
	}
	case WLAN_ASSOC: {
		struct wlan_assoc a;
		if (req->rlen < sizeof(a))
			return -EINVAL;
		memcpy(&a, buf, sizeof(a));
		if (req->rlen < sizeof(a) + a.ie_len)
			return -EINVAL;
		int err = iwm_join(sc, &a, buf + sizeof(a));
		if (err == -ECONNREFUSED)
			reply->w[1] = sc->mgmt_status;
		return err;
	}
	case WLAN_DISCONNECT:
		iwm_leave(sc, req->w[0] ? req->w[0] : IEEE80211_REASON_ASSOC_LEAVE, true, false);
		return 0;
	case WLAN_SETKEY: {
		struct wlan_key k;
		if (req->rlen < sizeof(k))
			return -EINVAL;
		memcpy(&k, buf, sizeof(k));
		return iwm_set_key(sc, &k);
	}
	case WLAN_SETPORT: {
		bool open = req->w[0] && sc->state >= WLAN_STATE_ASSOCIATED;
		if (open == sc->port_open)
			return 0;
		sc->port_open = open;
		sc->rxf_count = 0;
		if (sc->state >= WLAN_STATE_ASSOCIATED)
			sc->state = open ? WLAN_STATE_RUNNING : WLAN_STATE_ASSOCIATED;
		/*
		 * On the console: the link coming and going, and what fails.
		 * The steps of joining, and keys, are wpa_supplicant's to log.
		 */
		if (open)
			syslog(LOG_NOTICE, "%s: link up, in \"%.*s\" (channel %u)", sc->name,
			       sc->ni.ssid_len, sc->ni.ssid, sc->ni.channel);
		else
			syslog(LOG_NOTICE, "%s: link down", sc->name);
		iwm_link_changed(sc);
		return 0;
	}
	case WLAN_EAPOL:
		return iwm_send_ether(sc, buf, req->rlen, !(req->w[0] & WLAN_TX_NO_ENCRYPT));
	default:
		return -ENOSYS;
	}
}

static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	struct iwm_softc *sc = &softc;
	long r;
	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY) {
		if ((req->w[0] & NOTIFY_IRQ) && sc->state != WLAN_STATE_DOWN)
			iwm_service(sc);
		r = 0;
	} else if (req->badge == BADGE_NIC) {
		r = nic_request(sc, req, buf, reply);
	} else if (req->badge == BADGE_WLAN) {
		r = wlan_request(sc, req, buf, reply);
	} else {
		r = -EBADF;
	}
	if (sc->state != WLAN_STATE_DOWN)
		iwm_deferred(sc);
	return r;
}

static void register_as(int ep, uint64_t badge, const char *name)
{
	int h = sys_handle_dup(ep, badge);
	if (h < 0 || ns_register(name, h) < 0)
		syslog(LOG_ERR, "%s: cannot register %s", softc.name, name);
	if (h >= 0)
		sys_handle_close(h);
}

int main(void)
{
	static uint8_t buf[IPC_MAX_BULK];
	struct pci_dev dev = { 0 };
	int ep = sys_endpoint_create();

	openlog(NULL, 0, LOG_KERN);
	if (ep < 0)
		return 1;
	server_ep = ep;
	/* Network controllers (class 2), "other" (0x80), that we know. */
	while (!what && pci_find_class(2, 0x80, -1, &dev)) {
		for (size_t i = 0; i < sizeof(cards) / sizeof(cards[0]); i++) {
			if (dev.vendor == 0x8086 && dev.device == cards[i].device &&
			    attach(&softc, &dev, cards[i].fw) == 0) {
				what = cards[i].name;
				break;
			}
		}
		if (!what)
			pci_release(&dev);      /* for some other driver */
	}
	if (!what)
		return 0;               /* nothing to drive: not an error */

	/*
	 * The names at once, for the switch and the supplicant to find, the
	 * link down and (until the firmware has read it) no address yet.
	 */
	register_as(ep, BADGE_NIC, "nic/wl0");
	register_as(ep, BADGE_WLAN, "wlan/wl0");
	if (server_announce(ep) < 0)
		return 1;
	server_run_timer(ep, buf, sizeof(buf), request, tick);
}
