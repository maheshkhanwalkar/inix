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
#include "iwm.h"

#define IWM_MAX_SCAN_CHANNELS 52
#define IWM_NVM_CHUNK         2048      /* read at once, at most */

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
		printf("%s: cannot read %s: %s\n", sc->name, path, strerror(-err));
		return err;
	}

	const struct iwm_tlv_ucode_header *hdr = (const void *)sc->fw_raw;
	if (sc->fw_size < sizeof(*hdr) || hdr->zero != 0 || hdr->magic != IWM_TLV_UCODE_MAGIC) {
		printf("%s: %s is not firmware for this card\n", sc->name, path);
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
			printf("%s: firmware wants paging, which is not done\n", sc->name);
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
	printf("%s: %s: not understood (record type %u)\n", sc->name, path, type);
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
		printf("%s: cannot read the card's configuration (NVM)\n", sc->name);
		goto out;
	}
	if ((size_t)hwlen < (IWM_HW_ADDR + 3) * 2 || (size_t)swlen < (IWM_N_HW_ADDRS + 1) * 2) {
		printf("%s: the card's configuration (NVM) is too short\n", sc->name);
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

/* ---------------------------------------------------------- init firmware */

static int send_bt_init_conf(struct iwm_softc *sc)
{
	struct iwm_bt_coex_cmd c = {
		.mode = IWM_BT_COEX_WIFI,
		.enabled_modules = IWM_BT_COEX_HIGH_BAND_RET,
	};
	return iwm_send_cmd_pdu(sc, IWM_BT_CONFIG, 0, sizeof(c), &c);
}

/*
 * Run the init firmware far enough to read the card's configuration
 * memory; the caller stops the card afterwards.  (Calibrating the radio,
 * which it also does, waits for the runtime firmware's needs.)
 */
int iwm_run_init_ucode(struct iwm_softc *sc)
{
	int err = iwm_load_ucode_wait_alive(sc, IWM_UCODE_TYPE_INIT);
	if (err)
		return err;
	err = send_bt_init_conf(sc);
	if (err) {
		printf("%s: Bluetooth coexistence not set up\n", sc->name);
		return err;
	}
	return iwm_nvm_init(sc);
}
