/*
 * iwm: the firmware file, the init firmware, and the card's
 * configuration memory (NVM): its address, bands and radio.
 *
 * Following OpenBSD's iwm(4) (ISC licence).
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include "iwm.h"

#define IWM_MAX_SCAN_CHANNELS 52
#define IWM_NVM_CHUNK         2048      /* read at once, at most */
#define NVM_CHANNELS          (IWM_NVM_CHANNELS)        /* (its word in the SW section) */

/* The channels of the NVM's list, in its order (7000 family). */
static const uint8_t nvm_channels[IWM_MAX_CHANNELS] = {
	1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
	36, 40, 44, 48, 52, 56, 60, 64,
	100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
	149, 153, 157, 161, 165,
};

struct iwm_tlv_calib_data {
	uint32_t ucode_type;
	struct iwm_tlv_calib_ctrl calib;
} __packed;

static int read_file(struct iwm_softc *sc, const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f)
		return -errno;
	long size = -1;
	if (fseek(f, 0, SEEK_END) == 0)
		size = ftell(f);
	rewind(f);
	if (size <= 0 || size > 16 << 20 || !(sc->fw_raw = malloc(size)) ||
	    fread(sc->fw_raw, 1, size, f) != (size_t)size) {
		fclose(f);
		free(sc->fw_raw);
		sc->fw_raw = NULL;
		return -EIO;
	}
	fclose(f);
	sc->fw_size = size;
	return 0;
}

static int store_section(struct iwm_softc *sc, int type, const uint8_t *data, uint32_t len)
{
	struct iwm_fw_image *img = &sc->fw[type];
	if (len < sizeof(uint32_t) || img->count >= IWM_UCODE_SECT_MAX)
		return -EINVAL;
	struct iwm_fw_sect *s = &img->sect[img->count++];
	memcpy(&s->devoff, data, sizeof(uint32_t));     /* where it goes, first */
	s->data = data + sizeof(uint32_t);
	s->len = len - sizeof(uint32_t);
	return 0;
}

static void version_str(struct iwm_softc *sc, uint32_t major, uint32_t minor, uint32_t api)
{
	/* (From major version 35, Linux shows the minor version in hex.) */
	snprintf(sc->fw_ver, sizeof(sc->fw_ver), major >= 35 ? "%u.%08x.%u" : "%u.%u.%u",
		 major, minor, api);
}

/*
 * Read the firmware file (once) and take it apart: a header, then
 * type-length-value records, each padded to 4 bytes: the images'
 * sections, and what the firmware can do.
 */
int iwm_read_firmware(struct iwm_softc *sc)
{
	char path[128];

	if (sc->fw_raw)
		return 0;
	snprintf(path, sizeof(path), "%s/%s", IWM_FW_DIR, sc->fw_name);
	int err = read_file(sc, path);
	if (err) {
		syslog(LOG_ERR, "%s: cannot read %s: %s", sc->name, path, strerror(-err));
		return err;
	}

	const struct iwm_tlv_ucode_header *hdr = (const void *)sc->fw_raw;
	if (sc->fw_size < sizeof(*hdr) || hdr->zero != 0 || hdr->magic != IWM_TLV_UCODE_MAGIC) {
		syslog(LOG_ERR, "%s: %s is not firmware for this card", sc->name, path);
		err = -EINVAL;
		goto fail;
	}
	version_str(sc, IWM_UCODE_MAJOR(hdr->ver), IWM_UCODE_MINOR(hdr->ver),
		    IWM_UCODE_API(hdr->ver));
	sc->n_scan_channels = 40;

	const uint8_t *p = sc->fw_raw + sizeof(*hdr);
	size_t left = sc->fw_size - sizeof(*hdr);
	uint32_t type = 0;
	while (left >= sizeof(struct iwm_ucode_tlv)) {
		struct iwm_ucode_tlv tlv;
		memcpy(&tlv, p, sizeof(tlv));
		p += sizeof(tlv);
		left -= sizeof(tlv);
		type = tlv.type;
		uint32_t len = tlv.length;
		const uint8_t *data = p;
		uint32_t word = 0;
		if (len > left) {
			err = -EINVAL;
			break;
		}
		if (len >= sizeof(word))
			memcpy(&word, data, sizeof(word));

		switch (type) {
		case IWM_UCODE_TLV_SEC_RT:
			err = store_section(sc, IWM_UCODE_TYPE_REGULAR, data, len);
			break;
		case IWM_UCODE_TLV_SEC_INIT:
			err = store_section(sc, IWM_UCODE_TYPE_INIT, data, len);
			break;
		case IWM_UCODE_TLV_SEC_WOWLAN:
			err = store_section(sc, IWM_UCODE_TYPE_WOW, data, len);
			break;
		case IWM_UCODE_TLV_SEC_RT_USNIFFER:
			err = store_section(sc, IWM_UCODE_TYPE_REGULAR_USNIFFER, data, len);
			break;
		case IWM_UCODE_TLV_FLAGS:
			/* (There may be more than one word: as Linux, the first only.) */
			if (len < sizeof(uint32_t))
				err = -EINVAL;
			sc->capa_flags = word;
			break;
		case IWM_UCODE_TLV_PHY_SKU:
			if (len != sizeof(uint32_t))
				err = -EINVAL;
			sc->phy_config = word;
			break;
		case IWM_UCODE_TLV_PROBE_MAX_LEN:
			if (len < sizeof(uint32_t) || word > IWM_SCAN_OFFLOAD_PROBE_REQ_SIZE)
				err = -EINVAL;
			sc->max_probe_len = word;
			break;
		case IWM_UCODE_TLV_N_SCAN_CHANNELS:
			if (len != sizeof(uint32_t) || word > IWM_MAX_SCAN_CHANNELS)
				err = -EINVAL;
			sc->n_scan_channels = word;
			break;
		case IWM_UCODE_TLV_DEF_CALIB: {
			struct iwm_tlv_calib_data c;
			if (len != sizeof(c)) {
				err = -EINVAL;
				break;
			}
			memcpy(&c, data, sizeof(c));
			if (c.ucode_type < IWM_UCODE_TYPE_MAX)
				sc->default_calib[c.ucode_type] = c.calib;
			break;
		}
		case IWM_UCODE_TLV_API_CHANGES_SET:
		case IWM_UCODE_TLV_ENABLED_CAPABILITIES: {
			/* 32 bits of the set, and which 32 they are. */
			struct iwm_ucode_api a;
			if (len != sizeof(a)) {
				err = -EINVAL;
				break;
			}
			memcpy(&a, data, sizeof(a));
			bool api = type == IWM_UCODE_TLV_API_CHANGES_SET;
			uint8_t *set = api ? sc->ucode_api : sc->enabled_capa;
			unsigned nbits = api ? IWM_NUM_UCODE_TLV_API : IWM_NUM_UCODE_TLV_CAPA;
			if (a.api_index >= nbits / 32)
				break;          /* (newer than we know) */
			for (int i = 0; i < 32; i++)
				if (a.api_flags & (1u << i))
					set[(a.api_index * 32 + i) / 8] |= 1u << (i % 8);
			break;
		}
		case IWM_UCODE_TLV_FW_VERSION: {
			uint32_t v[3];
			if (len != sizeof(v)) {
				err = -EINVAL;
				break;
			}
			memcpy(v, data, sizeof(v));
			version_str(sc, v[0], v[1], v[2]);
			break;
		}
		case IWM_UCODE_TLV_PAGING:
			/* (Only 8000-series firmware pages: not ours.) */
			syslog(LOG_ERR, "%s: firmware wants paging, which is not done", sc->name);
			err = -ENOTSUP;
			break;
		default:
			/* Debugging, and what this driver does not use: skipped. */
			break;
		}
		if (err)
			break;
		uint32_t padded = (len + 3) & ~3u;
		if (padded > left)
			break;          /* (the last one, unpadded) */
		p += padded;
		left -= padded;
	}
	if (!err && (sc->fw[IWM_UCODE_TYPE_INIT].count == 0 ||
		     sc->fw[IWM_UCODE_TYPE_REGULAR].count == 0))
		err = -EINVAL;
	if (!err)
		return 0;
	syslog(LOG_ERR, "%s: %s: not understood (record type %u)", sc->name, path, type);
fail:
	free(sc->fw_raw);
	sc->fw_raw = NULL;
	memset(sc->fw, 0, sizeof(sc->fw));
	return err;
}

/* ---------------------------------------------------------- NVM */

/* Read up to len bytes of an NVM section, from offset; *got: how many came. */
static int nvm_read_chunk(struct iwm_softc *sc, uint16_t section, uint16_t offset,
			  uint16_t len, uint8_t *data, uint16_t *got)
{
	struct iwm_nvm_access_cmd req = {
		.op_code = 0,                   /* read */
		.target = IWM_NVM_ACCESS_TARGET_CACHE,
		.type = section,
		.offset = offset,
		.length = len,
	};
	struct iwm_host_cmd cmd = {
		.id = IWM_NVM_ACCESS_CMD,
		.flags = IWM_CMD_WANT_RESP,
		.data = { &req },
		.len = { sizeof(req) },
	};
	int err = iwm_send_cmd(sc, &cmd);
	if (err)
		return err;

	const struct iwm_nvm_access_resp *r = (const void *)cmd.resp->data;
	uint32_t paylen = iwm_rx_packet_payload_len(cmd.resp);
	if (paylen < sizeof(*r) || r->status != 0 || r->offset != offset ||
	    r->length > len || r->length > paylen - sizeof(*r))
		err = -EIO;                     /* (no such section, mostly) */
	else {
		memcpy(data + offset, r->data, r->length);
		*got = r->length;
	}
	iwm_free_resp(sc, &cmd);
	return err;
}

/* A whole NVM section, into data (max bytes); its length, or -errno. */
static int nvm_read_section(struct iwm_softc *sc, uint16_t section, uint8_t *data, size_t max)
{
	size_t len = 0;
	uint16_t got = IWM_NVM_CHUNK;

	/* Chunk by chunk, until one comes short. */
	while (got == IWM_NVM_CHUNK && len + IWM_NVM_CHUNK <= max) {
		int err = nvm_read_chunk(sc, section, len, IWM_NVM_CHUNK, data, &got);
		if (err)
			return err;
		len += got;
	}
	return len;
}

static void parse_nvm(struct iwm_softc *sc, const uint16_t *hw, const uint16_t *sw)
{
	struct iwm_nvm *n = &sc->nvm;

	n->version = sw[IWM_NVM_VERSION];
	uint16_t radio = sw[IWM_RADIO_CFG];
	n->radio_cfg_type = IWM_NVM_RF_CFG_TYPE_MSK(radio);
	n->radio_cfg_step = IWM_NVM_RF_CFG_STEP_MSK(radio);
	n->radio_cfg_dash = IWM_NVM_RF_CFG_DASH_MSK(radio);
	n->radio_cfg_pnum = IWM_NVM_RF_CFG_PNUM_MSK(radio);
	uint16_t sku = sw[IWM_SKU];
	n->band_24ghz = sku & IWM_NVM_SKU_CAP_BAND_24GHZ;
	n->band_52ghz = sku & IWM_NVM_SKU_CAP_BAND_52GHZ;
	n->ht = sku & IWM_NVM_SKU_CAP_11N_ENABLE;
	n->vht = sku & IWM_NVM_SKU_CAP_11AC_ENABLE;
	n->mimo_disabled = sku & IWM_NVM_SKU_CAP_MIMO_DISABLE;
	n->n_hw_addrs = sw[IWM_N_HW_ADDRS];

	/* The address, in 16-bit little-endian words: bytes 214365. */
	const uint8_t *a = (const uint8_t *)(hw + IWM_HW_ADDR);
	for (int i = 0; i < 6; i += 2) {
		n->hw_addr[i] = a[i + 1];
		n->hw_addr[i + 1] = a[i];
	}

	/* The channels it may use here, a word of flags each. */
	n->n_channels = 0;
	for (int i = 0; i < IWM_MAX_CHANNELS; i++) {
		uint16_t flags = sw[NVM_CHANNELS + i];
		bool is_5ghz = nvm_channels[i] > 14;
		if (!(flags & IWM_NVM_CHANNEL_VALID) || (is_5ghz && !n->band_52ghz))
			continue;
		n->channels[n->n_channels++] = (struct iwm_channel){
			.num = nvm_channels[i],
			.passive = !(flags & IWM_NVM_CHANNEL_ACTIVE),
		};
	}
}

/* Read the card's configuration (7000 family: its HW and SW sections). */
int iwm_nvm_init(struct iwm_softc *sc)
{
	uint8_t *hw = malloc(IWM_NVM_MAX_SECTION), *sw = malloc(IWM_NVM_MAX_SECTION);
	int err = -ENOMEM;
	if (!hw || !sw)
		goto out;
	int hwlen = nvm_read_section(sc, IWM_NVM_SECTION_TYPE_HW, hw, IWM_NVM_MAX_SECTION);
	int swlen = nvm_read_section(sc, IWM_NVM_SECTION_TYPE_SW, sw, IWM_NVM_MAX_SECTION);
	if (hwlen < 0 || swlen < 0) {
		err = hwlen < 0 ? hwlen : swlen;
		syslog(LOG_ERR, "%s: cannot read the card's configuration (NVM)", sc->name);
		goto out;
	}
	if ((size_t)hwlen < (IWM_HW_ADDR + 3) * 2 ||
	    (size_t)swlen < (NVM_CHANNELS + IWM_MAX_CHANNELS) * 2) {
		syslog(LOG_ERR, "%s: the card's configuration (NVM) is too short", sc->name);
		err = -EIO;
		goto out;
	}
	parse_nvm(sc, (const uint16_t *)hw, (const uint16_t *)sw);
	err = 0;
out:
	free(hw);
	free(sw);
	return err;
}

/* ---------------------------------------------------------- calibration */

uint8_t iwm_valid_tx_ant(struct iwm_softc *sc)
{
	return (sc->phy_config & IWM_FW_PHY_CFG_TX_CHAIN) >> IWM_FW_PHY_CFG_TX_CHAIN_POS;
}

uint8_t iwm_valid_rx_ant(struct iwm_softc *sc)
{
	return (sc->phy_config & IWM_FW_PHY_CFG_RX_CHAIN) >> IWM_FW_PHY_CFG_RX_CHAIN_POS;
}

static struct iwm_phy_db_entry *phy_db_entry(struct iwm_softc *sc, uint16_t type, uint16_t group)
{
	struct iwm_phy_db *db = &sc->phy_db;
	switch (type) {
	case IWM_PHY_DB_CFG:
		return &db->cfg;
	case IWM_PHY_DB_CALIB_NCH:
		return &db->calib_nch;
	case IWM_PHY_DB_CALIB_CHG_PAPD:
		return group < IWM_NUM_PAPD_CH_GROUPS ? &db->papd[group] : NULL;
	case IWM_PHY_DB_CALIB_CHG_TXP:
		return group < IWM_NUM_TXP_CH_GROUPS ? &db->txp[group] : NULL;
	default:
		return NULL;
	}
}

/* A calibration result from the init firmware (the interrupt handler's). */
void iwm_phy_db_set(struct iwm_softc *sc, const struct iwm_rx_packet *pkt)
{
	const struct iwm_calib_res_notif_phy_db *n = (const void *)pkt->data;
	uint32_t paylen = iwm_rx_packet_payload_len(pkt);
	if (paylen < sizeof(*n) || n->length > paylen - sizeof(*n))
		return;
	uint16_t group = 0;
	if ((n->type == IWM_PHY_DB_CALIB_CHG_PAPD || n->type == IWM_PHY_DB_CALIB_CHG_TXP) &&
	    n->length >= sizeof(uint16_t))
		memcpy(&group, n->data, sizeof(group));  /* (its group first) */
	struct iwm_phy_db_entry *e = phy_db_entry(sc, n->type, group);
	if (!e)
		return;
	free(e->data);
	e->size = 0;
	if ((e->data = malloc(n->length ? n->length : 1))) {
		memcpy(e->data, n->data, n->length);
		e->size = n->length;
	}
}

static int send_phy_db_entry(struct iwm_softc *sc, uint16_t type, const struct iwm_phy_db_entry *e)
{
	struct iwm_phy_db_cmd hdr = { .type = type, .length = e->size };
	struct iwm_host_cmd cmd = {
		.id = IWM_PHY_DB_CMD,
		.data = { &hdr, e->data },
		.len = { sizeof(hdr), e->size },
	};
	return iwm_send_cmd(sc, &cmd);
}

/* The calibration, to the runtime firmware. */
static int send_phy_db(struct iwm_softc *sc)
{
	struct iwm_phy_db *db = &sc->phy_db;
	if (!db->cfg.size || !db->calib_nch.size) {
		syslog(LOG_ERR, "%s: no calibration from the init firmware", sc->name);
		return -EIO;
	}
	int err = send_phy_db_entry(sc, IWM_PHY_DB_CFG, &db->cfg);
	if (!err)
		err = send_phy_db_entry(sc, IWM_PHY_DB_CALIB_NCH, &db->calib_nch);
	for (int i = 0; !err && i < IWM_NUM_PAPD_CH_GROUPS; i++)
		if (db->papd[i].size)
			err = send_phy_db_entry(sc, IWM_PHY_DB_CALIB_CHG_PAPD, &db->papd[i]);
	for (int i = 0; !err && i < IWM_NUM_TXP_CH_GROUPS; i++)
		if (db->txp[i].size)
			err = send_phy_db_entry(sc, IWM_PHY_DB_CALIB_CHG_TXP, &db->txp[i]);
	return err;
}

/* ---------------------------------------------------------- commands */

static int send_bt_init_conf(struct iwm_softc *sc)
{
	struct iwm_bt_coex_cmd c = {
		.mode = IWM_BT_COEX_WIFI,
		.enabled_modules = IWM_BT_COEX_HIGH_BAND_RET,
	};
	return iwm_send_cmd_pdu(sc, IWM_BT_CONFIG, 0, sizeof(c), &c);
}

static int send_tx_ant_cfg(struct iwm_softc *sc)
{
	struct iwm_tx_ant_cfg_cmd c = { .valid = iwm_valid_tx_ant(sc) };
	return iwm_send_cmd_pdu(sc, IWM_TX_ANT_CONFIGURATION_CMD, 0, sizeof(c), &c);
}

/* The radio's configuration: and, to the init firmware, "calibrate". */
static int send_phy_cfg(struct iwm_softc *sc)
{
	struct iwm_phy_cfg_cmd c = {
		.phy_cfg = sc->phy_config,
		.calib_control = {
			.event_trigger = sc->default_calib[sc->ucode_current].event_trigger,
			.flow_trigger = sc->default_calib[sc->ucode_current].flow_trigger,
		},
	};
	return iwm_send_cmd_pdu(sc, IWM_PHY_CONFIGURATION_CMD, 0, sizeof(c), &c);
}

/* Smart FIFO ("SF"): off, while there is no association. */
static int send_sf_init_off(struct iwm_softc *sc)
{
	static const uint32_t full_on[IWM_SF_NUM_SCENARIO][IWM_SF_NUM_TIMEOUT_TYPES] = {
		{ IWM_SF_SINGLE_UNICAST_AGING_TIMER_DEF, IWM_SF_SINGLE_UNICAST_IDLE_TIMER_DEF },
		{ IWM_SF_AGG_UNICAST_AGING_TIMER_DEF, IWM_SF_AGG_UNICAST_IDLE_TIMER_DEF },
		{ IWM_SF_MCAST_AGING_TIMER_DEF, IWM_SF_MCAST_IDLE_TIMER_DEF },
		{ IWM_SF_BA_AGING_TIMER_DEF, IWM_SF_BA_IDLE_TIMER_DEF },
		{ IWM_SF_TX_RE_AGING_TIMER_DEF, IWM_SF_TX_RE_IDLE_TIMER_DEF },
	};
	struct iwm_sf_cfg_cmd c = { .state = IWM_SF_INIT_OFF };
	c.watermark[IWM_SF_LONG_DELAY_ON] = IWM_SF_W_MARK_SCAN;
	c.watermark[IWM_SF_FULL_ON] = IWM_SF_W_MARK_MIMO2;
	for (int i = 0; i < IWM_SF_NUM_SCENARIO; i++)
		for (int j = 0; j < IWM_SF_NUM_TIMEOUT_TYPES; j++)
			c.long_delay_timeouts[i][j] = IWM_SF_LONG_DELAY_AGING_TIMER;
	memcpy(c.full_on_timeouts, full_on, sizeof(full_on));
	return iwm_send_cmd_pdu(sc, IWM_REPLY_SF_CFG_CMD, IWM_CMD_ASYNC, sizeof(c), &c);
}

/* The firmware's own station, which scans send from, and its queue. */
static int add_aux_sta(struct iwm_softc *sc)
{
	int qid = IWM_DQA_AUX_QUEUE;
	int err = iwm_enable_txq(sc, IWM_AUX_STA_ID, qid, IWM_TX_FIFO_MCAST, IWM_MAX_TID_COUNT);
	if (err)
		return err;
	struct iwm_add_sta_cmd_v7 c = {
		.sta_id = IWM_AUX_STA_ID,
		.mac_id_n_color = IWM_FW_CMD_ID_AND_COLOR(IWM_MAC_INDEX_AUX, 0),
		.tfd_queue_msk = 1u << qid,
		.tid_disable_tx = 0xffff,
	};
	uint32_t status = 0;
	err = iwm_send_cmd_status(sc, IWM_ADD_STA, sizeof(c), &c, &status);
	if (!err && (status & IWM_ADD_STA_STATUS_MASK) != IWM_ADD_STA_SUCCESS)
		err = -EIO;
	return err;
}

/* The radio's contexts (channel, width, chains): on the first channel, till used. */
static int add_phy_contexts(struct iwm_softc *sc)
{
	for (int i = 0; i < IWM_NUM_PHY_CTX; i++) {
		struct iwm_phy_context_cmd c = {
			.id_and_color = IWM_FW_CMD_ID_AND_COLOR(i, 0),
			.action = IWM_FW_CTXT_ACTION_ADD,
			.ci = {
				.band = IWM_PHY_BAND_24,
				.channel = sc->nvm.channels[0].num,
				.width = IWM_PHY_VHT_CHANNEL_MODE20,
				.ctrl_pos = IWM_PHY_VHT_CTRL_POS_1_BELOW,
			},
			.rxchain_info = (uint32_t)iwm_valid_rx_ant(sc) << IWM_PHY_RX_CHAIN_VALID_POS |
					1u << IWM_PHY_RX_CHAIN_CNT_POS |
					1u << IWM_PHY_RX_CHAIN_MIMO_CNT_POS,
			.txchain_info = iwm_valid_tx_ant(sc),
		};
		int err = iwm_send_cmd_pdu(sc, IWM_PHY_CONTEXT_CMD, 0, sizeof(c), &c);
		if (err)
			return err;
	}
	return 0;
}

/*
 * The regulatory domain: with LAR ("location aware regulatory") the
 * firmware works out where it is, from what it hears; "ZZ" is the
 * world, until then.
 */
static int send_mcc_update(struct iwm_softc *sc)
{
	struct iwm_mcc_update_cmd c = {
		.mcc = 'Z' << 8 | 'Z',
		.source_id = iwm_isset(sc->ucode_api, IWM_UCODE_TLV_API_WIFI_MCC_UPDATE) ?
			     IWM_MCC_SOURCE_GET_CURRENT : IWM_MCC_SOURCE_OLD_FW,
	};
	bool v3 = iwm_isset(sc->enabled_capa, IWM_UCODE_TLV_CAPA_LAR_SUPPORT_V3);
	struct iwm_host_cmd cmd = {
		.id = IWM_MCC_UPDATE_CMD,
		.flags = IWM_CMD_WANT_RESP,
		.data = { &c },
		.len = { v3 ? sizeof(c) : sizeof(struct iwm_mcc_update_cmd_v1) },
	};
	int err = iwm_send_cmd(sc, &cmd);
	if (err)
		return err;
	/* (The answer: the channels allowed, which the NVM's list has too.) */
	iwm_free_resp(sc, &cmd);
	return 0;
}

/* ---------------------------------------------------------- starting */

/*
 * Run the init firmware: read the card's configuration memory, and
 * have it calibrate the radio, keeping the results (iwm_phy_db_set) for
 * the runtime firmware.  The caller stops the card afterwards.
 */
int iwm_run_init_ucode(struct iwm_softc *sc)
{
	sc->init_complete = sc->calib_complete = false;
	int err = iwm_load_ucode_wait_alive(sc, IWM_UCODE_TYPE_INIT);
	if (err)
		return err;
	if ((err = send_bt_init_conf(sc))) {
		syslog(LOG_WARNING, "%s: Bluetooth coexistence not set up", sc->name);
		return err;
	}
	if ((err = iwm_nvm_init(sc)))
		return err;
	if (sc->rfkill)
		return 0;               /* (no calibrating with the radio off) */
	if ((err = send_sf_init_off(sc)) || (err = send_tx_ant_cfg(sc)) ||
	    (err = send_phy_cfg(sc)))
		return err;
	if (!iwm_wait(sc, &sc->init_complete, 2000000000ull)) {
		syslog(LOG_ERR, "%s: the init firmware did not finish calibrating", sc->name);
		return -ETIMEDOUT;
	}
	return 0;
}

/* Start the runtime firmware, given the calibration, and set it up for scanning. */
int iwm_init_hw(struct iwm_softc *sc)
{
	int err = iwm_start_hw(sc);
	if (err)
		return err;
	if ((err = iwm_load_ucode_wait_alive(sc, IWM_UCODE_TYPE_REGULAR)))
		return err;
	/* (Awake throughout, as OpenBSD keeps it.) */
	if (!iwm_nic_lock(sc))
		return -EBUSY;

	const char *step = "antennas";
	if ((err = send_tx_ant_cfg(sc)))
		goto fail;
	step = "calibration";
	if ((err = send_phy_db(sc)))
		goto fail;
	step = "radio";
	if ((err = send_phy_cfg(sc)))
		goto fail;
	step = "Bluetooth coexistence";
	if ((err = send_bt_init_conf(sc)))
		goto fail;
	step = "queues";
	if (iwm_isset(sc->enabled_capa, IWM_UCODE_TLV_CAPA_DQA_SUPPORT)) {
		struct iwm_dqa_enable_cmd c = { .cmd_queue = IWM_DQA_CMD_QUEUE };
		if ((err = iwm_send_cmd_pdu(sc, iwm_cmd_id(IWM_DQA_ENABLE_CMD, IWM_DATA_PATH_GROUP, 0),
					    0, sizeof(c), &c)))
			goto fail;
	}
	step = "scanning station";
	if ((err = add_aux_sta(sc)))
		goto fail;
	step = "radio contexts";
	if ((err = add_phy_contexts(sc)))
		goto fail;
	step = "station queues";
	/* The access point's station's, by access category (we use the first, best effort). */
	static const uint8_t ac_fifo[] = { IWM_TX_FIFO_BE, IWM_TX_FIFO_BK, IWM_TX_FIFO_VI,
					   IWM_TX_FIFO_VO };
	for (int ac = 0; ac < 4; ac++)
		if ((err = iwm_enable_txq(sc, IWM_STATION_ID, IWM_DQA_MIN_MGMT_QUEUE + ac,
					  ac_fifo[ac], IWM_TID_NON_QOS)))
			goto fail;
	step = "thermal";
	/* (Transmit power: none held back.  Not fatal, as for OpenBSD.) */
	uint32_t backoff = 0;
	iwm_send_cmd_pdu(sc, IWM_REPLY_THERMAL_MNG_BACKOFF, 0, sizeof(backoff), &backoff);
	if (iwm_isset(sc->enabled_capa, IWM_UCODE_TLV_CAPA_CT_KILL_BY_FW)) {
		/* (Empty: the firmware itself guards against overheating.) */
		struct iwm_temp_report_ths_cmd c = { 0 };
		if ((err = iwm_send_cmd_pdu(sc, IWM_WIDE_ID(IWM_PHY_OPS_GROUP,
							   IWM_TEMP_REPORTING_THRESHOLDS_CMD),
					    0, sizeof(c), &c)))
			goto fail;
	}
	step = "power";
	struct iwm_device_power_cmd pc = { .flags = IWM_DEVICE_POWER_FLAGS_POWER_SAVE_ENA_MSK };
	if ((err = iwm_send_cmd_pdu(sc, IWM_POWER_TABLE_CMD, 0, sizeof(pc), &pc)))
		goto fail;
	step = "regulatory domain";
	if (iwm_isset(sc->enabled_capa, IWM_UCODE_TLV_CAPA_LAR_SUPPORT) &&
	    (err = send_mcc_update(sc)))
		goto fail;
	step = "beacon filter";
	struct iwm_beacon_filter_cmd bf = { 0 };
	if ((err = iwm_send_cmd_pdu(sc, IWM_REPLY_BEACON_FILTERING_CMD, 0, sizeof(bf), &bf)))
		goto fail;
	iwm_nic_unlock(sc);
	return 0;
fail:
	iwm_nic_unlock(sc);
	syslog(LOG_ERR, "%s: the runtime firmware's setup failed (%s): %s", sc->name, step,
	       strerror(-err));
	return err;
}
