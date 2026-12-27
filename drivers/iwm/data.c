/*
 * iwm: frames in and out, as the rest of the system sees them: Ethernet
 * frames (nic/wl0), and the supplicant's EAPOL frames and events
 * (wlan/wl0).
 *
 * A data frame from the access point (from the DS) has the receiver,
 * the access point and the sender as its addresses, then 802.2 LLC and
 * SNAP before the payload, which name its Ethernet type; one to it, the
 * access point, us and the destination.  We turn one into the other.
 *
 * The firmware decrypts what comes (CCMP, with the keys the supplicant
 * set) and says so in the frame's status; the CCMP header and MIC stay,
 * and we check the packet number against replays, as OpenBSD's iwm(4)
 * does, then take them off.
 */
#include <errno.h>
#include <string.h>
#include <syslog.h>
#include <inix/ipc.h>
#include <inix/sys.h>
#include "iwm.h"

#define ETHER_HDR_LEN 14

/* ------------------------------------------------------------- events */

/*
 * An event for the supplicant: a header and up to two pieces of data
 * after it.  Kept until fetched; when there is no room the event is
 * lost, and said to be.
 */
void iwm_event(struct iwm_softc *sc, unsigned type, const void *hdr, size_t hdrlen,
	       const void *data, size_t len, const void *data2, size_t len2)
{
	struct wlan_event e = { .type = type, .len = hdrlen + len + len2 };
	size_t size = wlan_event_size(&e);
	if (sc->evlen + size > sizeof(sc->evbuf)) {
		syslog(LOG_WARNING, "%s: an event (%u) was lost: nobody fetches them", sc->name, type);
		return;
	}
	uint8_t *p = sc->evbuf + sc->evlen;
	memset(p, 0, size);
	memcpy(p, &e, sizeof(e));
	memcpy(p + sizeof(e), hdr, hdrlen);
	if (len)
		memcpy(p + sizeof(e) + hdrlen, data, len);
	if (len2)
		memcpy(p + sizeof(e) + hdrlen + len, data2, len2);
	sc->evlen += size;
	sc->nev++;
	if (sc->wlan_client)
		ipc_notify(sc->wlan_client, sc->wlan_bits);
}

/* The events kept, as many whole ones as fit in max, into buf (WLAN_EVENTS). */
size_t iwm_fetch_events(struct iwm_softc *sc, uint8_t *buf, size_t max, uint64_t *count)
{
	size_t off = 0;
	*count = 0;
	while (off < sc->evlen) {
		struct wlan_event e;
		memcpy(&e, sc->evbuf + off, sizeof(e));
		if (off + wlan_event_size(&e) > max)
			break;
		off += wlan_event_size(&e);
		(*count)++;
	}
	memcpy(buf, sc->evbuf, off);
	memmove(sc->evbuf, sc->evbuf + off, sc->evlen - off);
	sc->evlen -= off;
	sc->nev -= *count;
	return off;
}

/* --------------------------------------------------------------- nic/ */

/* The link went up or down: nic/'s client finds out by fetching nothing. */
void iwm_link_changed(struct iwm_softc *sc)
{
	if (sc->net_client)
		ipc_notify(sc->net_client, sc->net_bits);
}

/* Received Ethernet frames, into buf as NET_RECV wants them. */
size_t iwm_recv_frames(struct iwm_softc *sc, uint8_t *buf, size_t max, uint64_t *count)
{
	size_t len = 0;
	*count = 0;
	while (sc->rxf_count > 0) {
		unsigned i = sc->rxf_head;
		size_t fl = sc->rxf[i].len;
		if (len + 2 + ((fl + 1) & ~(size_t)1) > max)
			break;                  /* the next batch takes it */
		buf[len] = fl;
		buf[len + 1] = fl >> 8;
		memcpy(buf + len + 2, sc->rxf[i].data, fl);
		len += 2 + ((fl + 1) & ~(size_t)1);
		(*count)++;
		sc->rxf_head = (i + 1) % IWM_RXQ_FRAMES;
		sc->rxf_count--;
	}
	return len;
}

static void queue_frame(struct iwm_softc *sc, const uint8_t eh[ETHER_HDR_LEN],
			const uint8_t *payload, size_t len)
{
	if (len > IWM_FRAME_MAX - ETHER_HDR_LEN)
		return;
	if (sc->rxf_count == IWM_RXQ_FRAMES) {
		sc->stats.rx_dropped++;         /* (as by a full ring) */
		return;
	}
	sc->stats.rx_frames++;
	unsigned i = (sc->rxf_head + sc->rxf_count) % IWM_RXQ_FRAMES;
	memcpy(sc->rxf[i].data, eh, ETHER_HDR_LEN);
	memcpy(sc->rxf[i].data + ETHER_HDR_LEN, payload, len);
	sc->rxf[i].len = ETHER_HDR_LEN + len;
	if (sc->rxf_count++ == 0 && sc->net_client)
		ipc_notify(sc->net_client, sc->net_bits);
}

/*
 * Send an Ethernet frame, as a data frame to the access point: encrypted
 * with the pairwise key, if there is one and encrypt says so.  (From our
 * own address, whatever the frame says: the access point knows no other.)
 */
int iwm_send_ether(struct iwm_softc *sc, const uint8_t *frame, size_t len, bool encrypt)
{
	static uint8_t f[sizeof(struct ieee80211_frame) + 8 + IWM_FRAME_MAX];
	if (sc->state < WLAN_STATE_ASSOCIATED)
		return -ENETDOWN;
	if (len < ETHER_HDR_LEN || len > IWM_FRAME_MAX)
		return -EINVAL;
	struct ieee80211_frame *wh = (void *)f;
	memset(wh, 0, sizeof(*wh));
	wh->fc[0] = FC0_TYPE_DATA;
	wh->fc[1] = FC1_TO_DS;
	memcpy(wh->addr1, sc->ni.bssid, 6);
	memcpy(wh->addr2, sc->nvm.hw_addr, 6);
	memcpy(wh->addr3, frame, 6);                    /* the destination */
	size_t n = sizeof(*wh);
	memcpy(f + n, ieee80211_llc_snap, sizeof(ieee80211_llc_snap));
	n += sizeof(ieee80211_llc_snap);
	memcpy(f + n, frame + 12, len - 12);            /* the type, the payload */
	n += len - 12;
	return iwm_tx(sc, f, n, encrypt && sc->ptk.valid ? &sc->ptk : NULL);
}

/* ------------------------------------------------------------ receiving */

/*
 * A protected frame the firmware decrypted: check its CCMP header's
 * packet number against the key's (by TID) for replays.  *hdrlen grows
 * past the CCMP header; false if the frame must go.
 */
static bool ccmp_check(struct iwm_softc *sc, const uint8_t *frame, size_t len, size_t *hdrlen,
		       uint32_t status, unsigned tid, bool group)
{
	if ((status & IWM_RX_MPDU_RES_STATUS_SEC_ENC_MSK) != IWM_RX_MPDU_RES_STATUS_SEC_CCM_ENC ||
	    (status & (IWM_RX_MPDU_RES_STATUS_DEC_DONE | IWM_RX_MPDU_RES_STATUS_MIC_OK)) !=
		    (IWM_RX_MPDU_RES_STATUS_DEC_DONE | IWM_RX_MPDU_RES_STATUS_MIC_OK))
		return false;
	if (len < *hdrlen + IEEE80211_CCMP_HDRLEN + IEEE80211_CCMP_MICLEN)
		return false;
	const uint8_t *iv = frame + *hdrlen;
	if (!(iv[3] & IEEE80211_WEP_EXTIV))
		return false;
	struct iwm_key *k = group ? &sc->gtk[iv[3] >> 6] : &sc->ptk;
	if (!k->valid)
		return false;
	uint64_t pn = (uint64_t)iv[0] | (uint64_t)iv[1] << 8 | (uint64_t)iv[4] << 16 |
		      (uint64_t)iv[5] << 24 | (uint64_t)iv[6] << 32 | (uint64_t)iv[7] << 40;
	if (pn <= k->rsc[tid]) {
		sc->stats.rx_replays++;         /* (or the access point's retry, which we had) */
		return false;
	}
	k->rsc[tid] = pn;
	*hdrlen += IEEE80211_CCMP_HDRLEN;
	return true;
}

/*
 * A data frame: from the access point we are with, to us or to a group.
 * EAPOL goes to the supplicant; the rest to nic/, once the port is open.
 */
static void rx_data(struct iwm_softc *sc, const uint8_t *frame, size_t len, uint32_t status)
{
	const struct ieee80211_frame *wh = (const void *)frame;
	uint8_t subtype = wh->fc[0] & FC0_SUBTYPE_MASK;
	bool group = wh->addr1[0] & 1;

	if (sc->state < WLAN_STATE_ASSOCIATED ||
	    (wh->fc[1] & (FC1_TO_DS | FC1_FROM_DS)) != FC1_FROM_DS ||
	    memcmp(wh->addr2, sc->ni.bssid, 6) != 0 || (subtype & FC0_SUBTYPE_NODATA) ||
	    (!group && memcmp(wh->addr1, sc->nvm.hw_addr, 6) != 0) ||
	    memcmp(wh->addr3, sc->nvm.hw_addr, 6) == 0)         /* (our own, back) */
		return;
	sc->ni.rssi = iwm_signal_dbm(&sc->last_phy_info);

	size_t hdrlen = sizeof(*wh);
	unsigned tid = 0;
	if (subtype & FC0_SUBTYPE_QOS) {
		if (len < hdrlen + 2)
			return;
		tid = frame[hdrlen] & 0x0f;
		if (tid > IWM_MAX_TID_COUNT)
			tid = IWM_MAX_TID_COUNT;
		hdrlen += 2;
		if (wh->fc[1] & 0x80)
			hdrlen += 4;    /* (HT control) */
	}
	bool prot = wh->fc[1] & FC1_PROTECTED;
	if (prot) {
		if (!ccmp_check(sc, frame, len, &hdrlen, status, tid, group))
			return;
		len -= IEEE80211_CCMP_MICLEN;
	}
	if (len < hdrlen + 8 || memcmp(frame + hdrlen, ieee80211_llc_snap, 6) != 0)
		return;
	const uint8_t *p = frame + hdrlen + 6;
	uint16_t type = p[0] << 8 | p[1];
	const uint8_t *payload = p + 2;
	size_t plen = len - hdrlen - 8;

	if (type == ETHERTYPE_EAPOL) {
		struct wlan_ev_eapol e = { 0 };
		memcpy(e.src, wh->addr2, 6);
		iwm_event(sc, WLAN_EV_EAPOL, &e, sizeof(e), payload, plen, NULL, 0);
		return;
	}
	/* With keys, only what came encrypted; and only through an open port. */
	if (!sc->port_open || (sc->ptk.valid && !prot))
		return;
	uint8_t eh[ETHER_HDR_LEN];
	memcpy(eh, wh->addr1, 6);
	memcpy(eh + 6, wh->addr3, 6);
	eh[12] = type >> 8;
	eh[13] = type;
	queue_frame(sc, eh, payload, plen);
}

/*
 * A frame received (the interrupt handler's): its description, the
 * frame, and its status word after it.  Beacons and probe responses
 * while scanning; management frames from the access point (mlme.c);
 * data frames.
 */
void iwm_rx_mpdu(struct iwm_softc *sc, const struct iwm_rx_packet *pkt, size_t maxlen)
{
	struct iwm_rx_mpdu_res_start res;
	uint32_t status;

	if (maxlen < sizeof(res))
		return;
	memcpy(&res, pkt->data, sizeof(res));
	size_t len = res.byte_count;
	if (len < sizeof(struct ieee80211_frame) || len + sizeof(status) > maxlen - sizeof(res))
		return;
	const uint8_t *frame = pkt->data + sizeof(res);
	memcpy(&status, frame + len, sizeof(status));
	if (!(status & IWM_RX_MPDU_RES_STATUS_CRC_OK) ||
	    !(status & IWM_RX_MPDU_RES_STATUS_OVERRUN_OK) || sc->last_phy_info.cfg_phy_cnt > 20)
		return;

	uint8_t fc0 = frame[0];
	switch (fc0 & FC0_TYPE_MASK) {
	case FC0_TYPE_MGT:
		if (sc->scanning && ((fc0 & FC0_SUBTYPE_MASK) == FC0_SUBTYPE_BEACON ||
				     (fc0 & FC0_SUBTYPE_MASK) == FC0_SUBTYPE_PROBE_RESP))
			iwm_scan_add(sc, frame, len);
		iwm_rx_mgmt(sc, frame, len);
		break;
	case FC0_TYPE_DATA:
		rx_data(sc, frame, len, status);
		break;
	}
}
