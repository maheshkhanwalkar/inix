/*
 * iwm: joining a network ("MLME"), leaving it, and its keys.
 *
 * Joining, as OpenBSD's iwm(4) (ISC licence) does it with net80211's
 * help: the radio context moves to the access point's channel; a MAC
 * context for us, bound to it, and a station for the access point; a
 * "time event" keeps the firmware on the channel meanwhile.  Then the
 * frames: open system authentication, and the association request with
 * the supplicant's elements (RSN: which keys), each answered by the
 * access point.  Associated, the station and MAC context say so, and
 * the station gets a table of rates to send at.
 *
 * The keys are the supplicant's work: the four-way handshake runs over
 * EAPOL frames (data.c), and the keys it agrees go to the firmware,
 * which decrypts what comes, and encrypts what we send (trans.c).
 *
 * Only legacy rates (802.11a/b/g, up to 54 Mb/s) and no QoS, so far: we
 * offer the access point neither HT nor WMM.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <inix/sys.h>
#include "iwm.h"

#define MGMT_TIMEOUT_NS 300000000ull    /* for an answer to auth or assoc, each try */
#define MGMT_TRIES      3
#define BMISS_LIMIT     20              /* beacons missed in a row: gone (~2 s) */
#define KEEP_ALIVE_S    25              /* (OpenBSD's IWM_POWER_KEEP_ALIVE_PERIOD_SEC) */

/* The legacy rates: in 500 kb/s units, as the card codes them, CCK or not. */
static const struct {
	uint8_t rate;
	uint8_t plcp;
	bool cck;
} rates[] = {
	{ 2, IWM_RATE_1M_PLCP, true }, { 4, IWM_RATE_2M_PLCP, true },
	{ 11, IWM_RATE_5M_PLCP, true }, { 22, IWM_RATE_11M_PLCP, true },
	{ 12, IWM_RATE_6M_PLCP, false }, { 18, IWM_RATE_9M_PLCP, false },
	{ 24, IWM_RATE_12M_PLCP, false }, { 36, IWM_RATE_18M_PLCP, false },
	{ 48, IWM_RATE_24M_PLCP, false }, { 72, IWM_RATE_36M_PLCP, false },
	{ 96, IWM_RATE_48M_PLCP, false }, { 108, IWM_RATE_54M_PLCP, false },
};
#define NRATES (sizeof(rates) / sizeof(rates[0]))
#define FIRST_OFDM 4

/* The rates we offer: CCK and OFDM at 2.4 GHz, OFDM at 5. */
static const uint8_t our_rates_2ghz[] = { 2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108 };
static const uint8_t our_rates_5ghz[] = { 12, 18, 24, 36, 48, 72, 96, 108 };

uint16_t iwm_rate_500k(uint32_t rate_n_flags)
{
	if (rate_n_flags & IWM_RATE_MCS_HT_MSK)
		return 0;       /* (not ours yet) */
	for (unsigned i = 0; i < NRATES; i++)
		if (rates[i].plcp == (rate_n_flags & IWM_RATE_LEGACY_RATE_MSK) &&
		    rates[i].cck == !!(rate_n_flags & IWM_RATE_MCS_CCK_MSK))
			return rates[i].rate;
	return 0;
}

static int rate_index(uint8_t rate)
{
	for (unsigned i = 0; i < NRATES; i++)
		if (rates[i].rate == (rate & 0x7f))
			return i;
	return -1;
}

static bool is_2ghz(const struct iwm_softc *sc)
{
	return sc->ni.channel <= 14;
}

/* The antenna for single-stream frames: the first there is. */
static uint32_t siso_ant(struct iwm_softc *sc)
{
	unsigned ant = 0;
	while (ant < 2 && !(iwm_valid_tx_ant(sc) & (1u << ant)))
		ant++;
	return (1u << ant) << IWM_RATE_MCS_ANT_POS;
}

/* ------------------------------------------------------------ contexts */

static int phy_ctxt(struct iwm_softc *sc, uint8_t channel)
{
	struct iwm_phy_context_cmd c = {
		.id_and_color = IWM_FW_CMD_ID_AND_COLOR(0, 0),
		.action = IWM_FW_CTXT_ACTION_MODIFY,
		.ci = {
			.band = channel <= 14 ? IWM_PHY_BAND_24 : IWM_PHY_BAND_5,
			.channel = channel,
			.width = IWM_PHY_VHT_CHANNEL_MODE20,
			.ctrl_pos = IWM_PHY_VHT_CTRL_POS_1_BELOW,
		},
		.rxchain_info = (uint32_t)iwm_valid_rx_ant(sc) << IWM_PHY_RX_CHAIN_VALID_POS |
				1u << IWM_PHY_RX_CHAIN_CNT_POS | 1u << IWM_PHY_RX_CHAIN_MIMO_CNT_POS,
		.txchain_info = iwm_valid_tx_ant(sc),
	};
	return iwm_send_cmd_pdu(sc, IWM_PHY_CONTEXT_CMD, 0, sizeof(c), &c);
}

/*
 * The rates the access point's control frames (ACKs) may come at: its
 * basic rates, and the mandatory ones below the lowest (as OpenBSD's
 * iwm_ack_rates explains, from 802.11-2007 9.6).  Bit 0: 1 Mb/s (CCK),
 * 6 Mb/s (OFDM).
 */
static void ack_rates(struct iwm_softc *sc, uint32_t *cck, uint32_t *ofdm)
{
	int low_cck = -1, low_ofdm = -1;
	*cck = *ofdm = 0;
	for (unsigned i = 0; i < sc->ni.n_rates; i++) {
		int r = rate_index(sc->ni.rates[i]);
		if (r < 0 || !(sc->ni.rates[i] & 0x80))
			continue;
		if (r < FIRST_OFDM && is_2ghz(sc)) {
			*cck |= 1u << r;
			if (low_cck < 0 || r < low_cck)
				low_cck = r;
		} else if (r >= FIRST_OFDM) {
			*ofdm |= 1u << (r - FIRST_OFDM);
			if (low_ofdm < 0 || r < low_ofdm)
				low_ofdm = r;
		}
	}
	if (low_ofdm < 0 || 8 < low_ofdm)           /* 24 Mb/s (index 8) */
		*ofdm |= 1u << (8 - FIRST_OFDM);
	if (low_ofdm < 0 || 6 < low_ofdm)           /* 12 */
		*ofdm |= 1u << (6 - FIRST_OFDM);
	*ofdm |= 1;                                 /* 6 */
	for (int r = 0; r < 4; r++)                 /* CCK: every rate below the lowest */
		if (low_cck < 0 || r < low_cck)
			*cck |= 1u << r;
}

static int mac_ctxt(struct iwm_softc *sc, uint32_t action, bool assoc)
{
	/* (802.11's default EDCA parameters for a station, OpenBSD's: BE, BK, VI, VO.) */
	static const struct {
		uint8_t fifo, ecwmin, ecwmax, aifsn;
		uint16_t txop;
	} ac[] = {
		{ IWM_TX_FIFO_BE, 4, 10, 3, 0 }, { IWM_TX_FIFO_BK, 4, 10, 7, 0 },
		{ IWM_TX_FIFO_VI, 3, 4, 2, 94 }, { IWM_TX_FIFO_VO, 2, 3, 2, 47 },
	};
	struct iwm_node *ni = &sc->ni;
	struct iwm_mac_ctx_cmd c = {
		.id_and_color = IWM_FW_CMD_ID_AND_COLOR(0, 0),
		.action = action,
		.mac_type = IWM_FW_MAC_TYPE_BSS_STA,
		.tsf_id = IWM_TSF_ID_A,
		.filter_flags = IWM_MAC_FILTER_ACCEPT_GRP,
	};
	memcpy(c.node_addr, sc->nvm.hw_addr, 6);
	memcpy(c.bssid_addr, ni->bssid, 6);
	uint32_t cck, ofdm;
	ack_rates(sc, &cck, &ofdm);
	c.cck_rates = cck;
	c.ofdm_rates = ofdm;
	if (ni->capinfo & IEEE80211_CAPINFO_SHORT_PREAMBLE)
		c.cck_short_preamble = IWM_MAC_FLG_SHORT_PREAMBLE;
	if (ni->capinfo & IEEE80211_CAPINFO_SHORT_SLOTTIME || !is_2ghz(sc))
		c.short_slot = IWM_MAC_FLG_SHORT_SLOT;
	for (int i = 0; i < 4; i++) {
		int f = ac[i].fifo;
		c.ac[f].cw_min = (1u << ac[i].ecwmin) - 1;
		c.ac[f].cw_max = (1u << ac[i].ecwmax) - 1;
		c.ac[f].aifsn = ac[i].aifsn;
		c.ac[f].fifos_mask = 1u << f;
		c.ac[f].edca_txop = ac[i].txop * 32;
	}
	if (!assoc || !ni->aid) {
		/* Beacons pass while we are not associated. */
		c.filter_flags |= IWM_MAC_FILTER_IN_BEACON;
	} else {
		/* When the beacons (and DTIMs) come, from the one the scan heard. */
		uint32_t dtim_off = ni->dtim_count * ni->beacon_int * 1024;
		c.sta.is_assoc = 1;
		c.sta.dtim_time = ni->rstamp + dtim_off;
		c.sta.dtim_tsf = ni->tsf + dtim_off;
		c.sta.bi = ni->beacon_int;
		c.sta.bi_reciprocal = iwm_reciprocal(ni->beacon_int);
		c.sta.dtim_interval = ni->beacon_int * ni->dtim_period;
		c.sta.dtim_reciprocal = iwm_reciprocal(c.sta.dtim_interval);
		c.sta.listen_interval = 10;
		c.sta.assoc_id = ni->aid;
		c.sta.assoc_beacon_arrive_time = ni->rstamp;
	}
	return iwm_send_cmd_pdu(sc, IWM_MAC_CONTEXT_CMD, 0, sizeof(c), &c);
}

static int binding(struct iwm_softc *sc, uint32_t action)
{
	struct iwm_binding_cmd_v1 c = {
		.id_and_color = IWM_FW_CMD_ID_AND_COLOR(0, 0),
		.action = action,
		.phy = IWM_FW_CMD_ID_AND_COLOR(0, 0),
		.macs = { IWM_FW_CMD_ID_AND_COLOR(0, 0), IWM_FW_CTXT_INVALID,
			  IWM_FW_CTXT_INVALID },
	};
	uint32_t status = 0;
	int err = iwm_send_cmd_status(sc, IWM_BINDING_CONTEXT_CMD, sizeof(c), &c, &status);
	return err ? err : status ? -EIO : 0;
}

/* The access point's station: added, or (update) its queues said again. */
static int add_sta(struct iwm_softc *sc, bool update)
{
	struct iwm_add_sta_cmd_v7 c = {
		.sta_id = IWM_STATION_ID,
		.mac_id_n_color = IWM_FW_CMD_ID_AND_COLOR(0, 0),
		.add_modify = update,
		.station_flags_msk = IWM_STA_FLG_FAT_EN_MSK | IWM_STA_FLG_MIMO_EN_MSK,
		.tid_disable_tx = 0xffff,       /* (no aggregation) */
		.tfd_queue_msk = 0xfu << IWM_DQA_MIN_MGMT_QUEUE,
	};
	if (update)
		c.modify_mask = IWM_STA_MODIFY_QUEUES | IWM_STA_MODIFY_TID_DISABLE_TX;
	else
		memcpy(c.addr, sc->ni.bssid, 6);
	uint32_t status = IWM_ADD_STA_SUCCESS;
	int err = iwm_send_cmd_status(sc, IWM_ADD_STA, sizeof(c), &c, &status);
	if (!err && (status & IWM_ADD_STA_STATUS_MASK) != IWM_ADD_STA_SUCCESS)
		err = -EIO;
	return err;
}

/* Keep the firmware on the channel, for duration TUs, while we join. */
static void protect_session(struct iwm_softc *sc, uint32_t duration, uint32_t max_delay)
{
	struct iwm_time_event_cmd c = {
		.id_and_color = IWM_FW_CMD_ID_AND_COLOR(0, 0),
		.action = IWM_FW_CTXT_ACTION_ADD,
		.id = IWM_TE_BSS_STA_AGGRESSIVE_ASSOC,
		.max_frags = IWM_TE_V2_FRAG_NONE,
		.max_delay = max_delay,
		.interval = 1,
		.duration = duration,
		.repeat = 1,
		.policy = IWM_TE_V2_NOTIF_HOST_EVENT_START | IWM_TE_V2_NOTIF_HOST_EVENT_END |
			  IWM_T2_V2_START_IMMEDIATELY,
	};
	struct iwm_host_cmd cmd = {
		.id = IWM_TIME_EVENT_CMD,
		.flags = IWM_CMD_WANT_RESP,
		.data = { &c },
		.len = { sizeof(c) },
		.resp_len = sizeof(struct iwm_rx_packet) + sizeof(struct iwm_time_event_resp),
	};
	if (sc->te_active || iwm_send_cmd(sc, &cmd))
		return;
	const struct iwm_time_event_resp *r = cmd.resp ? (const void *)cmd.resp->data : NULL;
	if (r && iwm_rx_packet_payload_len(cmd.resp) == sizeof(*r) && r->status == 0) {
		sc->te_uid = r->unique_id;
		sc->te_active = true;
	}
	iwm_free_resp(sc, &cmd);
}

static void unprotect_session(struct iwm_softc *sc)
{
	struct iwm_time_event_cmd c = {
		.id_and_color = IWM_FW_CMD_ID_AND_COLOR(0, 0),
		.action = IWM_FW_CTXT_ACTION_REMOVE,
		.id = sc->te_uid,
	};
	struct iwm_host_cmd cmd = {
		.id = IWM_TIME_EVENT_CMD,
		.flags = IWM_CMD_WANT_RESP,
		.data = { &c },
		.len = { sizeof(c) },
		.resp_len = sizeof(struct iwm_rx_packet) + sizeof(struct iwm_time_event_resp),
	};
	if (!sc->te_active)
		return;
	if (iwm_send_cmd(sc, &cmd) == 0)
		sc->te_active = false;
	iwm_free_resp(sc, &cmd);
}

void iwm_time_event_notif(struct iwm_softc *sc, const struct iwm_time_event_notif *n)
{
	if (n->unique_id == sc->te_uid && (n->action & IWM_TE_V2_NOTIF_HOST_EVENT_END))
		sc->te_active = false;
}

/* How the firmware's time is shared between bindings: all ours (running), or none. */
static int update_quotas(struct iwm_softc *sc, bool running)
{
	struct iwm_time_quota_cmd_v1 c = { 0 };
	for (int i = 0; i < IWM_MAX_BINDINGS; i++)
		c.quotas[i].id_and_color = IWM_FW_CTXT_INVALID;
	c.quotas[0].id_and_color = IWM_FW_CMD_ID_AND_COLOR(0, 0);
	c.quotas[0].quota = running ? IWM_MAX_QUOTA : 0;
	return iwm_send_cmd_pdu(sc, IWM_TIME_QUOTA_CMD, 0, sizeof(c), &c);
}

/*
 * The station's rate table, which data frames go at: the access
 * point's rates that we have, fastest first from start (a retry takes
 * the next), then the slowest over again.
 */
static int set_rates(struct iwm_softc *sc, unsigned start, unsigned flags)
{
	struct iwm_lq_cmd c = {
		.sta_id = IWM_STATION_ID,
		.single_stream_ant_msk = IWM_ANT_A,
		.dual_stream_ant_msk = IWM_ANT_AB,
		.agg_time_limit = 4000,
		.agg_disable_start_th = 3,
		.agg_frame_cnt_limit = 0x3f,
	};
	int list[NRATES], n = 0;
	for (int r = NRATES - 1; r >= 0; r--)
		for (unsigned i = 0; i < sc->ni.n_rates; i++)
			if (rate_index(sc->ni.rates[i]) == r && (is_2ghz(sc) || r >= FIRST_OFDM))
				list[n++] = r;
	if (n == 0 || start >= (unsigned)n)
		return -EINVAL;
	for (unsigned j = 0; j < IWM_LQ_MAX_RETRY_NUM; j++) {
		int r = list[start + j < (unsigned)n ? start + j : (unsigned)n - 1];
		c.rs_table[j] = rates[r].plcp | siso_ant(sc) | (rates[r].cck ? IWM_RATE_MCS_CCK_MSK : 0);
	}
	struct iwm_host_cmd cmd = { .id = IWM_LQ_CMD, .flags = flags, .data = { &c },
				    .len = { sizeof(c) } };
	return iwm_send_cmd(sc, &cmd);
}

/*
 * Rate adaptation, AMRR's idea simply: every RA_FRAMES data frames sent,
 * start a step slower if many needed retries, a step faster if few did.
 */
#define RA_FRAMES 20

void iwm_tx_feedback(struct iwm_softc *sc, bool ok, unsigned retries)
{
	if (!sc->lq_set)
		return;
	sc->ra_frames++;
	if (!ok || retries)
		sc->ra_retried++;
	if (sc->ra_frames < RA_FRAMES)
		return;
	unsigned start = sc->ra_start;
	if (sc->ra_retried * 3 > sc->ra_frames)
		start++;
	else if (sc->ra_retried * 10 < sc->ra_frames && start > 0)
		start--;
	sc->ra_frames = sc->ra_retried = 0;
	if (start != sc->ra_start && set_rates(sc, start, IWM_CMD_ASYNC) == 0)
		sc->ra_start = start;
}

/* --------------------------------------------------------------- frames */

/* A management frame's header, to the access point. */
static size_t mgmt_header(struct iwm_softc *sc, uint8_t *f, uint8_t subtype)
{
	struct ieee80211_frame *wh = (void *)f;
	memset(wh, 0, sizeof(*wh));
	wh->fc[0] = FC0_TYPE_MGT | subtype;
	memcpy(wh->addr1, sc->ni.bssid, 6);
	memcpy(wh->addr2, sc->nvm.hw_addr, 6);
	memcpy(wh->addr3, sc->ni.bssid, 6);
	return sizeof(*wh);
}

static int send_auth(struct iwm_softc *sc)
{
	uint8_t f[64];
	size_t n = mgmt_header(sc, f, FC0_SUBTYPE_AUTH);
	/* Open system (algorithm 0), the first of two frames, status 0. */
	static const uint8_t body[] = { 0, 0, 1, 0, 0, 0 };
	memcpy(f + n, body, sizeof(body));
	return iwm_tx(sc, f, n + sizeof(body), NULL);
}

static size_t put_rates(uint8_t *p, uint8_t id, const uint8_t *r, size_t n)
{
	p[0] = id;
	p[1] = n;
	memcpy(p + 2, r, n);
	return 2 + n;
}

static int send_assoc(struct iwm_softc *sc)
{
	uint8_t f[512];
	struct iwm_node *ni = &sc->ni;
	size_t n = mgmt_header(sc, f, FC0_SUBTYPE_ASSOC_REQ);

	uint16_t capinfo = IEEE80211_CAPINFO_ESS;
	if (ni->capinfo & IEEE80211_CAPINFO_PRIVACY)
		capinfo |= IEEE80211_CAPINFO_PRIVACY;
	if (is_2ghz(sc))
		capinfo |= ni->capinfo &
			   (IEEE80211_CAPINFO_SHORT_PREAMBLE | IEEE80211_CAPINFO_SHORT_SLOTTIME);
	f[n++] = capinfo;
	f[n++] = capinfo >> 8;
	f[n++] = 10;                    /* listen interval, in beacons */
	f[n++] = 0;
	f[n++] = IEEE80211_ELEMID_SSID;
	f[n++] = ni->ssid_len;
	memcpy(f + n, ni->ssid, ni->ssid_len);
	n += ni->ssid_len;
	const uint8_t *r = is_2ghz(sc) ? our_rates_2ghz : our_rates_5ghz;
	size_t nr = is_2ghz(sc) ? sizeof(our_rates_2ghz) : sizeof(our_rates_5ghz);
	n += put_rates(f + n, IEEE80211_ELEMID_RATES, r, nr < 8 ? nr : 8);
	if (nr > 8)
		n += put_rates(f + n, IEEE80211_ELEMID_XRATES, r + 8, nr - 8);
	if (n + ni->req_ie_len > sizeof(f))
		return -EINVAL;
	memcpy(f + n, ni->req_ie, ni->req_ie_len);
	n += ni->req_ie_len;
	return iwm_tx(sc, f, n, NULL);
}

/* Send a frame, and wait for the access point's answer (iwm_rx_mgmt): its status. */
static int exchange(struct iwm_softc *sc, int (*send)(struct iwm_softc *), const char *what)
{
	for (int try = 0; try < MGMT_TRIES; try++) {
		sc->mgmt_resp = false;
		int err = send(sc);
		if (err)
			return err;
		if (iwm_wait(sc, &sc->mgmt_resp, MGMT_TIMEOUT_NS))
			return sc->mgmt_status == IEEE80211_STATUS_SUCCESS ? 0 : -ECONNREFUSED;
		if (sc->hw_error)
			return -EIO;
	}
	printf("%s: no answer to our %s request\n", sc->name, what);
	return -ETIMEDOUT;
}

/*
 * A management frame from the access point we join (or joined): the
 * answers to our requests, and its telling us to go.
 */
void iwm_rx_mgmt(struct iwm_softc *sc, const uint8_t *frame, size_t len)
{
	const struct ieee80211_frame *wh = (const void *)frame;
	const uint8_t *body = frame + sizeof(*wh);
	size_t blen = len - sizeof(*wh);
	uint8_t subtype = wh->fc[0] & FC0_SUBTYPE_MASK;

	if (sc->state < WLAN_STATE_JOINING || memcmp(wh->addr2, sc->ni.bssid, 6) != 0 ||
	    (memcmp(wh->addr1, sc->nvm.hw_addr, 6) != 0 && subtype != FC0_SUBTYPE_BEACON))
		return;
	switch (subtype) {
	case FC0_SUBTYPE_BEACON:
		sc->ni.rssi = iwm_signal_dbm(&sc->last_phy_info);
		break;
	case FC0_SUBTYPE_AUTH:
		/* Algorithm, sequence (2: the answer), status. */
		if (sc->state == WLAN_STATE_JOINING && blen >= 6 && (body[2] | body[3] << 8) == 2) {
			sc->mgmt_status = body[4] | body[5] << 8;
			sc->mgmt_resp = true;
		}
		break;
	case FC0_SUBTYPE_ASSOC_RESP:
	case FC0_SUBTYPE_REASSOC_RESP:
		/* Capabilities, status, association ID, elements. */
		if (sc->state == WLAN_STATE_JOINING && blen >= 6) {
			sc->mgmt_status = body[2] | body[3] << 8;
			sc->ni.aid = (body[4] | body[5] << 8) & 0x3fff;
			sc->resp_ie_len = blen - 6 < sizeof(sc->resp_ie) ? blen - 6 : 0;
			memcpy(sc->resp_ie, body + 6, sc->resp_ie_len);
			sc->mgmt_resp = true;
		}
		break;
	case FC0_SUBTYPE_DEAUTH:
	case FC0_SUBTYPE_DISASSOC:
		if (blen >= 2 && sc->state >= WLAN_STATE_ASSOCIATED && !sc->leave_pending) {
			uint16_t reason = body[0] | body[1] << 8;
			printf("%s: the access point sent us away (%s, reason %u)\n", sc->name,
			       subtype == FC0_SUBTYPE_DEAUTH ? "deauthenticated" : "disassociated",
			       reason);
			sc->leave_pending = true;
			sc->leave_reason = reason;
			sc->leave_local = false;
		}
		break;
	}
}

/* ------------------------------------------------------------- joining */

static void mac_str(char *s, const uint8_t *a)
{
	sprintf(s, "%02x:%02x:%02x:%02x:%02x:%02x", a[0], a[1], a[2], a[3], a[4], a[5]);
}

/* What the network's beacon (from the scan) says: rates, DTIM. */
static void node_from_bss(struct iwm_node *ni, const struct iwm_bss *b)
{
	ni->capinfo = b->capinfo;
	ni->beacon_int = b->beacon_int ? b->beacon_int : 100;
	ni->tsf = b->tsf;
	ni->rstamp = b->rstamp;
	ni->rssi = b->rssi;
	ni->n_rates = 0;
	for (int id = IEEE80211_ELEMID_RATES; id; id = id == IEEE80211_ELEMID_RATES ?
						      IEEE80211_ELEMID_XRATES : 0) {
		const uint8_t *e = iwm_find_ie(b->ies, b->ie_len, id);
		for (unsigned i = 0; e && i < e[1] && ni->n_rates < sizeof(ni->rates); i++)
			ni->rates[ni->n_rates++] = e[2 + i];
	}
	const uint8_t *tim = iwm_find_ie(b->ies, b->ie_len, IEEE80211_ELEMID_TIM);
	ni->dtim_count = tim && tim[1] >= 2 ? tim[2] : 0;
	ni->dtim_period = tim && tim[1] >= 2 && tim[3] ? tim[3] : 1;
}

static void reject(struct iwm_softc *sc, uint16_t status, bool timed_out)
{
	struct wlan_ev_status e = { .code = status, .timed_out = timed_out };
	memcpy(e.bssid, sc->ni.bssid, 6);
	iwm_event(sc, WLAN_EV_REJECT, &e, sizeof(e), NULL, 0, NULL, 0);
}

/*
 * Join the network a names, with elements ie for the request: a second
 * or so.  0 when associated (WLAN_EV_ASSOC follows); otherwise
 * WLAN_EV_REJECT does, and -ECONNREFUSED says the access point refused
 * (why: sc->mgmt_status).
 */
int iwm_join(struct iwm_softc *sc, const struct wlan_assoc *a, const uint8_t *ie)
{
	char bssid[18];
	if (sc->state >= WLAN_STATE_JOINING)
		iwm_leave(sc, IEEE80211_REASON_ASSOC_LEAVE, true, true);

	const struct iwm_bss *b = iwm_scan_find(sc, a->bssid);
	if (!b || a->ssid_len > sizeof(sc->ni.ssid) || a->ie_len > sizeof(sc->ni.req_ie))
		return b ? -EINVAL : -ENOENT;   /* (not heard: scan first) */
	struct iwm_node *ni = &sc->ni;
	memset(ni, 0, sizeof(*ni));
	memcpy(ni->bssid, a->bssid, 6);
	ni->channel = a->channel ? a->channel : b->channel;
	ni->ssid_len = a->ssid_len;
	memcpy(ni->ssid, a->ssid, a->ssid_len);
	memcpy(ni->req_ie, ie, a->ie_len);
	ni->req_ie_len = a->ie_len;
	node_from_bss(ni, b);
	mac_str(bssid, ni->bssid);
	printf("%s: joining \"%.*s\" (%s, channel %u, %d dBm)\n", sc->name, ni->ssid_len,
	       ni->ssid, bssid, ni->channel, ni->rssi);

	sc->state = WLAN_STATE_JOINING;
	const char *step = "radio context";
	int err = phy_ctxt(sc, ni->channel);
	if (err)
		goto fail;
	step = "MAC context";
	if ((err = mac_ctxt(sc, IWM_FW_CTXT_ACTION_ADD, false)))
		goto fail;
	sc->mac_active = true;
	step = "binding";
	if ((err = binding(sc, IWM_FW_CTXT_ACTION_ADD)))
		goto fail;
	sc->binding_active = true;
	step = "station";
	if ((err = add_sta(sc, false)))
		goto fail;
	sc->sta_active = true;
	protect_session(sc, 3 * ni->beacon_int + 200, ni->beacon_int / 2);

	step = "authentication";
	if ((err = exchange(sc, send_auth, "authentication")))
		goto refused;
	printf("%s: authenticated\n", sc->name);
	step = "association";
	if ((err = exchange(sc, send_assoc, "association")))
		goto refused;

	/* Associated: the station, the MAC context, power, time, rates. */
	sc->state = WLAN_STATE_ASSOCIATED;
	step = "station update";
	if ((err = add_sta(sc, true)))
		goto fail;
	step = "MAC context update";
	if ((err = mac_ctxt(sc, IWM_FW_CTXT_ACTION_MODIFY, true)))
		goto fail;
	step = "multicast";
	struct iwm_mcast_filter_cmd mc = { .filter_own = 1, .pass_all = 1 };
	memcpy(mc.bssid, ni->bssid, 6);
	if ((err = iwm_send_cmd_pdu(sc, IWM_MCAST_FILTER_CMD, 0, (sizeof(mc) + 3) & ~3u, &mc)))
		goto fail;
	step = "power";
	struct iwm_mac_power_cmd pc = {
		.id_and_color = IWM_FW_CMD_ID_AND_COLOR(0, 0),
		.flags = IWM_POWER_FLAGS_POWER_SAVE_ENA_MSK,
	};
	unsigned keep_alive = 3 * ni->dtim_period * ni->beacon_int;     /* ms, about */
	if (keep_alive < 1000 * KEEP_ALIVE_S)
		keep_alive = 1000 * KEEP_ALIVE_S;
	pc.keep_alive_seconds = (keep_alive + 999) / 1000;
	if ((err = iwm_send_cmd_pdu(sc, IWM_MAC_PM_POWER_TABLE, 0, sizeof(pc), &pc)))
		goto fail;
	step = "time quota";
	if ((err = update_quotas(sc, true)))
		goto fail;
	step = "rates";
	if ((err = set_rates(sc, 0, 0)))
		goto fail;
	sc->lq_set = true;
	sc->ra_start = sc->ra_frames = sc->ra_retried = 0;
	unprotect_session(sc);

	printf("%s: associated (id %u)\n", sc->name, ni->aid);
	struct wlan_ev_assoc e = { .channel = ni->channel, .req_ie_len = ni->req_ie_len,
				   .resp_ie_len = sc->resp_ie_len };
	memcpy(e.bssid, ni->bssid, 6);
	iwm_event(sc, WLAN_EV_ASSOC, &e, sizeof(e), ni->req_ie, ni->req_ie_len, sc->resp_ie,
		  sc->resp_ie_len);
	return 0;

refused:
	if (err == -ECONNREFUSED)
		printf("%s: %s refused (status %u)\n", sc->name, step, sc->mgmt_status);
	reject(sc, err == -ECONNREFUSED ? sc->mgmt_status : IEEE80211_REASON_UNSPECIFIED,
	       err == -ETIMEDOUT);
	iwm_leave(sc, IEEE80211_REASON_UNSPECIFIED, true, false);
	return err;
fail:
	printf("%s: joining failed (%s): %s\n", sc->name, step, strerror(-err));
	reject(sc, IEEE80211_REASON_UNSPECIFIED, false);
	iwm_leave(sc, IEEE80211_REASON_UNSPECIFIED, true, false);
	return err;
}

/*
 * Leave the network: tell the access point (local, if we were in it),
 * close the port, take the firmware's station and contexts down; tell
 * the supplicant, if asked.
 */
void iwm_leave(struct iwm_softc *sc, uint16_t reason, bool local, bool tell)
{
	sc->leave_pending = false;
	if (sc->state < WLAN_STATE_JOINING)
		return;
	if (local && sc->state >= WLAN_STATE_ASSOCIATED) {
		uint8_t f[64];
		size_t n = mgmt_header(sc, f, FC0_SUBTYPE_DEAUTH);
		f[n++] = reason;
		f[n++] = reason >> 8;
		iwm_tx(sc, f, n, NULL);
		bool never = false;
		iwm_wait(sc, &never, 20000000ull);      /* (for it to go) */
	}
	bool was_up = sc->port_open;
	sc->port_open = false;
	sc->rxf_count = 0;
	sc->ptk.valid = false;
	for (int i = 0; i < 4; i++)
		sc->gtk[i].valid = false;
	if (was_up)
		iwm_link_changed(sc);

	unprotect_session(sc);
	if (sc->lq_set)
		update_quotas(sc, false);
	if (sc->sta_active) {
		struct iwm_tx_path_flush_cmd fl = { .sta_id = IWM_STATION_ID, .tid_mask = 0xffff };
		iwm_send_cmd_pdu(sc, IWM_TXPATH_FLUSH, 0, sizeof(fl), &fl);
		struct iwm_rm_sta_cmd rm = { .sta_id = IWM_STATION_ID };
		iwm_send_cmd_pdu(sc, IWM_REMOVE_STA, 0, sizeof(rm), &rm);
	}
	if (sc->binding_active)
		binding(sc, IWM_FW_CTXT_ACTION_REMOVE);
	if (sc->mac_active)
		mac_ctxt(sc, IWM_FW_CTXT_ACTION_REMOVE, false);
	sc->sta_active = sc->binding_active = sc->mac_active = sc->lq_set = false;
	phy_ctxt(sc, sc->nvm.channels[0].num);
	sc->state = WLAN_STATE_IDLE;

	printf("%s: left \"%.*s\"\n", sc->name, sc->ni.ssid_len, sc->ni.ssid);
	if (tell) {
		struct wlan_ev_status e = { .code = reason, .local = local };
		memcpy(e.bssid, sc->ni.bssid, 6);
		iwm_event(sc, WLAN_EV_DISCONNECT, &e, sizeof(e), NULL, 0, NULL, 0);
	}
}

/* The firmware heard none of the access point's last beacons: gone, past a few. */
void iwm_missed_beacons(struct iwm_softc *sc, uint32_t missed)
{
	if (sc->state >= WLAN_STATE_ASSOCIATED && missed > BMISS_LIMIT && !sc->leave_pending) {
		printf("%s: no beacons from the access point (%u missed)\n", sc->name, missed);
		sc->leave_pending = true;
		sc->leave_reason = IEEE80211_REASON_INACTIVE;
		sc->leave_local = true;
	}
}

/*
 * What the interrupt handler could not do itself (it may not wait for
 * the firmware's answers, as leaving does): run between requests.
 */
void iwm_deferred(struct iwm_softc *sc)
{
	if (sc->leave_pending) {
		sc->leave_pending = false;
		iwm_leave(sc, sc->leave_reason, sc->leave_local, true);
	}
}

/* ---------------------------------------------------------------- keys */

/*
 * A key from the supplicant, for the firmware: the pairwise key (slot
 * 0) and group keys (slot = their index, 1-3), CCMP only.  NONE deletes.
 */
int iwm_set_key(struct iwm_softc *sc, const struct wlan_key *k)
{
	if (k->index > 3)
		return -EINVAL;
	struct iwm_key *key = k->pairwise ? &sc->ptk : &sc->gtk[k->index];
	uint8_t slot = k->pairwise ? 0 : k->index;
	struct iwm_add_sta_key_cmd_v1 c = { 0 };
	c.common.sta_id = IWM_STATION_ID;
	c.common.key_offset = slot;

	if (k->cipher == WLAN_CIPHER_NONE) {
		bool had = key->valid;
		key->valid = false;
		if (!had || !sc->sta_active)
			return 0;
		c.common.key_flags = IWM_STA_KEY_NOT_VALID | IWM_STA_KEY_FLG_NO_ENC |
				     IWM_STA_KEY_FLG_WEP_KEY_MAP |
				     (k->index << IWM_STA_KEY_FLG_KEYID_POS & IWM_STA_KEY_FLG_KEYID_MSK);
		return iwm_send_cmd_pdu(sc, IWM_ADD_STA_KEY, 0, sizeof(c), &c);
	}
	if (k->cipher != WLAN_CIPHER_CCMP || k->len != 16)
		return -ENOTSUP;
	if (!sc->sta_active)
		return -ENOTCONN;
	c.common.key_flags = IWM_STA_KEY_FLG_CCM | IWM_STA_KEY_FLG_WEP_KEY_MAP |
			     (k->index << IWM_STA_KEY_FLG_KEYID_POS & IWM_STA_KEY_FLG_KEYID_MSK) |
			     (k->pairwise ? 0 : IWM_STA_KEY_MULTICAST);
	memcpy(c.common.key, k->key, 16);
	uint32_t status = IWM_ADD_STA_SUCCESS;
	int err = iwm_send_cmd_status(sc, IWM_ADD_STA_KEY, sizeof(c), &c, &status);
	if (!err && (status & IWM_ADD_STA_STATUS_MASK) != IWM_ADD_STA_SUCCESS)
		err = -EIO;
	if (err) {
		printf("%s: the %s key was not taken: %s\n", sc->name,
		       k->pairwise ? "pairwise" : "group", strerror(-err));
		return err;
	}
	uint64_t rsc = 0;
	for (int i = 5; i >= 0; i--)
		rsc = rsc << 8 | k->rsc[i];
	*key = (struct iwm_key){ .valid = true, .index = k->index };
	memcpy(key->key, k->key, 16);
	for (int i = 0; i <= IWM_MAX_TID_COUNT; i++)
		key->rsc[i] = k->pairwise ? 0 : rsc;
	printf("%s: %s key %u set\n", sc->name, k->pairwise ? "pairwise" : "group", k->index);
	return 0;
}
