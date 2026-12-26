/*
 * iwm: scanning (the firmware's "LMAC" scan offload), and the networks
 * found: from the beacons and probe responses received meanwhile.
 *
 * Following OpenBSD's iwm(4) (ISC licence).
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inix/wlan.h>
#include "iwm.h"

#define SCAN_TIMEOUT_NS 15000000000ull  /* (a passive scan: some 4 s) */

/* 802.11 frame types: management frames, beacons and probe responses. */
#define FC0_TYPE_MASK       0x0c
#define FC0_TYPE_MGT        0x00
#define FC0_SUBTYPE_MASK    0xf0
#define FC0_SUBTYPE_PROBE_REQ   0x40
#define FC0_SUBTYPE_PROBE_RESP  0x50
#define FC0_SUBTYPE_BEACON      0x80

/* The rates we offer, in 500 kb/s units (0x80: basic), as probe requests list them. */
static const uint8_t rates_2ghz[] = { 0x01, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24,
				      0x32, 4, 0x30, 0x48, 0x60, 0x6c };
static const uint8_t rates_5ghz[] = { 0x01, 8, 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c };

/*
 * The probe request the firmware sends (on channels where it may,
 * when a scan is active): a header, an SSID element it fills in, and
 * each band's rates, which it picks by channel.
 */
static void fill_probe_req(struct iwm_softc *sc, struct iwm_scan_probe_req_v1 *preq)
{
	struct ieee80211_frame *wh = (struct ieee80211_frame *)preq->buf;
	uint8_t *frm = (uint8_t *)(wh + 1);

	wh->fc[0] = FC0_TYPE_MGT | FC0_SUBTYPE_PROBE_REQ;
	memset(wh->addr1, 0xff, IEEE80211_ADDR_LEN);
	memcpy(wh->addr2, sc->nvm.hw_addr, IEEE80211_ADDR_LEN);
	memset(wh->addr3, 0xff, IEEE80211_ADDR_LEN);
	*frm++ = WLAN_EID_SSID;
	*frm++ = 0;
	preq->mac_header.offset = 0;
	preq->mac_header.len = frm - preq->buf;

	preq->band_data[0].offset = frm - preq->buf;
	preq->band_data[0].len = sizeof(rates_2ghz);
	memcpy(frm, rates_2ghz, sizeof(rates_2ghz));
	frm += sizeof(rates_2ghz);
	if (sc->nvm.band_52ghz) {
		preq->band_data[1].offset = frm - preq->buf;
		preq->band_data[1].len = sizeof(rates_5ghz);
		memcpy(frm, rates_5ghz, sizeof(rates_5ghz));
		frm += sizeof(rates_5ghz);
	}
	preq->common_data.offset = frm - preq->buf;
	preq->common_data.len = 0;
}

/* Scan every channel the card may use, once; wait for it to finish. */
int iwm_scan(struct iwm_softc *sc)
{
	size_t chans_len = sizeof(struct iwm_scan_channel_cfg_lmac) * sc->n_scan_channels;
	size_t len = sizeof(struct iwm_scan_req_lmac) + chans_len +
		     sizeof(struct iwm_scan_probe_req_v1);
	if (len > IWM_MAX_CMD_PAYLOAD_SIZE)
		return -ENOMEM;
	struct iwm_scan_req_lmac *req = calloc(1, len);
	if (!req)
		return -ENOMEM;

	/* (iwlwifi's timings for a scan while not associated.) */
	req->active_dwell = 10;
	req->passive_dwell = 110;
	req->fragmented_dwell = 44;
	req->extended_dwell = 90;
	req->scan_prio = IWM_SCAN_PRIORITY_HIGH;
	uint8_t rx_ant = iwm_valid_rx_ant(sc);
	req->rx_chain_select = rx_ant << IWM_PHY_RX_CHAIN_VALID_POS |
			       rx_ant << IWM_PHY_RX_CHAIN_FORCE_MIMO_SEL_POS |
			       rx_ant << IWM_PHY_RX_CHAIN_FORCE_SEL_POS |
			       1 << IWM_PHY_RX_CHAIN_DRIVER_FORCE_POS;
	req->iter_num = 1;
	/* Passive (listening for beacons), every frame passed up, a notice at the end. */
	req->scan_flags = IWM_LMAC_SCAN_FLAG_PASS_ALL | IWM_LMAC_SCAN_FLAG_ITER_COMPLETE |
			  IWM_LMAC_SCAN_FLAG_EXTENDED_DWELL | IWM_LMAC_SCAN_FLAG_PASSIVE;
	req->flags = IWM_PHY_BAND_24 | (sc->nvm.band_52ghz ? IWM_PHY_BAND_5 : 0);
	req->filter_flags = IWM_MAC_FILTER_ACCEPT_GRP | IWM_MAC_FILTER_IN_BEACON;

	/* Probe requests: at 6 Mb/s (OFDM, as OpenBSD), from the first antenna there is. */
	unsigned ant = 0;
	while (ant < 3 && !(iwm_valid_tx_ant(sc) & (1u << ant)))
		ant++;
	for (int i = 0; i < 2; i++) {
		req->tx_cmd[i].tx_flags = IWM_TX_CMD_FLG_SEQ_CTL | IWM_TX_CMD_FLG_BT_DIS;
		req->tx_cmd[i].rate_n_flags = IWM_RATE_6M_PLCP | (1u << ant) << IWM_RATE_MCS_ANT_POS;
		req->tx_cmd[i].sta_id = IWM_AUX_STA_ID;
	}

	struct iwm_scan_channel_cfg_lmac *chan = (void *)req->data;
	unsigned n = 0;
	for (unsigned i = 0; i < sc->nvm.n_channels && n < sc->n_scan_channels; i++, n++) {
		chan[n].channel_num = sc->nvm.channels[i].num;
		chan[n].iter_count = 1;
		chan[n].flags = IWM_UNIFIED_SCAN_CHANNEL_PARTIAL;
	}
	req->n_channels = n;
	fill_probe_req(sc, (struct iwm_scan_probe_req_v1 *)(req->data + chans_len));

	/* One iteration, and EBS ("energy based scan") off. */
	req->schedule[0].iterations = 1;
	req->schedule[0].full_scan_mul = 1;
	req->channel_opt[0].non_ebs_ratio = 1;
	req->channel_opt[1].non_ebs_ratio = 1;

	sc->n_bss = 0;
	sc->scan_done = false;
	int err = iwm_send_cmd_pdu(sc, IWM_SCAN_OFFLOAD_REQUEST_CMD, 0, len, req);
	free(req);
	if (err)
		return err;
	if (!iwm_wait(sc, &sc->scan_done, SCAN_TIMEOUT_NS)) {
		printf("%s: the scan did not finish\n", sc->name);
		return -ETIMEDOUT;
	}
	return 0;
}

/* The strongest of the antennas' signals, in dBm. */
static int signal_dbm(const struct iwm_rx_phy_info *phy)
{
	uint32_t v = phy->non_cfg_phy[IWM_RX_INFO_ENERGY_ANT_ABC_IDX];
	int a = (v & IWM_RX_INFO_ENERGY_ANT_A_MSK) >> IWM_RX_INFO_ENERGY_ANT_A_POS;
	int b = (v & IWM_RX_INFO_ENERGY_ANT_B_MSK) >> IWM_RX_INFO_ENERGY_ANT_B_POS;
	int c = (v & IWM_RX_INFO_ENERGY_ANT_C_MSK) >> IWM_RX_INFO_ENERGY_ANT_C_POS;
	int max = -256;
	if (a && -a > max)
		max = -a;
	if (b && -b > max)
		max = -b;
	if (c && -c > max)
		max = -c;
	return max;
}

/* The channel a beacon's DS element names, or 0. */
static unsigned ie_channel(const uint8_t *ie, size_t len)
{
	while (len >= 2 && ie[1] <= len - 2) {
		if (ie[0] == WLAN_EID_DS && ie[1] >= 1)
			return ie[2];
		len -= 2 + ie[1];
		ie += 2 + ie[1];
	}
	return 0;
}

/* How many of the elements' bytes fit in max, at an element's end. */
static size_t ie_fit(const uint8_t *ie, size_t len, size_t max)
{
	size_t used = 0;
	while (len - used >= 2 && ie[used + 1] <= len - used - 2 &&
	       used + 2 + ie[used + 1] <= max)
		used += 2 + ie[used + 1];
	return used;
}

/* A beacon or probe response heard: the network, in the table. */
static void add_bss(struct iwm_softc *sc, const uint8_t *frame, size_t len)
{
	const struct ieee80211_frame *wh = (const void *)frame;
	const size_t fixed = 12;        /* timestamp, beacon interval, capabilities */
	if (len < sizeof(*wh) + fixed)
		return;
	const uint8_t *body = frame + sizeof(*wh), *ie = body + fixed;
	size_t ie_len = len - sizeof(*wh) - fixed;

	struct iwm_bss *b = NULL;
	for (unsigned i = 0; i < sc->n_bss && !b; i++)
		if (memcmp(sc->bss[i].bssid, wh->addr3, 6) == 0)
			b = &sc->bss[i];
	int16_t rssi = signal_dbm(&sc->last_phy_info);
	if (!b && sc->n_bss < IWM_MAX_BSS)
		b = &sc->bss[sc->n_bss++];
	else if (!b) {
		/* Full (a crowded street): the weakest makes way, if weaker. */
		b = &sc->bss[0];
		for (unsigned i = 1; i < sc->n_bss; i++)
			if (sc->bss[i].rssi < b->rssi)
				b = &sc->bss[i];
		if (b->rssi >= rssi)
			return;
	}
	memcpy(b->bssid, wh->addr3, 6);
	b->channel = ie_channel(ie, ie_len);
	if (!b->channel)
		b->channel = sc->last_phy_info.channel;
	b->rssi = rssi;
	b->beacon_int = body[8] | body[9] << 8;
	b->capinfo = body[10] | body[11] << 8;
	b->ie_len = ie_fit(ie, ie_len, IWM_MAX_IES);
	memcpy(b->ies, ie, b->ie_len);
}

/*
 * A frame received (the interrupt handler's): its description, the
 * frame, and its status word after it.  Only management frames that say
 * what networks there are matter, so far.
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
	if ((fc0 & FC0_TYPE_MASK) == FC0_TYPE_MGT &&
	    ((fc0 & FC0_SUBTYPE_MASK) == FC0_SUBTYPE_BEACON ||
	     (fc0 & FC0_SUBTYPE_MASK) == FC0_SUBTYPE_PROBE_RESP))
		add_bss(sc, frame, len);
}

/*
 * The last scan's networks, strongest first, as WLAN_SCAN answers
 * (struct wlan_bss records) in buf: its length; *count: how many.
 */
size_t iwm_scan_results(struct iwm_softc *sc, uint8_t *buf, size_t max, unsigned *count)
{
	bool done[IWM_MAX_BSS] = { false };
	size_t off = 0;

	*count = 0;
	for (;;) {
		int best = -1;
		for (unsigned i = 0; i < sc->n_bss; i++)
			if (!done[i] && (best < 0 || sc->bss[i].rssi > sc->bss[best].rssi))
				best = i;
		if (best < 0)
			break;
		done[best] = true;
		const struct iwm_bss *b = &sc->bss[best];
		struct wlan_bss r = {
			.channel = b->channel,
			.rssi = b->rssi,
			.capinfo = b->capinfo,
			.beacon_int = b->beacon_int,
			.ie_len = b->ie_len,
		};
		memcpy(r.bssid, b->bssid, 6);
		unsigned size = wlan_bss_size(&r);
		if (off + size > max)
			break;
		memset(buf + off, 0, size);
		memcpy(buf + off, &r, sizeof(r));
		memcpy(buf + off + sizeof(r), b->ies, b->ie_len);
		off += size;
		(*count)++;
	}
	return off;
}
