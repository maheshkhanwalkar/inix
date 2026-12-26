/*
 * wifi: wireless interfaces (wifi(8)): scan for networks, say which one
 * the interface is in, and keep the networks to join (networks.c).
 *
 * It asks the driver (wlan/wl0, WLAN_* in <inix/proto.h>), which
 * returns each network's information elements as they came; what they
 * say (the name, the security) is worked out here.  Joining is
 * wpa_supplicant's (a port), with the networks we keep for it.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/wlan.h>
#include "wifi.h"

static void usage(void)
{
	fprintf(stderr, "usage: wifi scan | status | networks | join network | forget network\n");
	exit(2);
}

/* The element id in the elements, or NULL; *len gets its length. */
static const uint8_t *find_ie(const uint8_t *ie, size_t n, uint8_t id, size_t *len)
{
	while (n >= 2 && ie[1] <= n - 2) {
		if (ie[0] == id) {
			*len = ie[1];
			return ie + 2;
		}
		n -= 2 + ie[1];
		ie += 2 + ie[1];
	}
	return NULL;
}

/* WPA's first version: a vendor element, Microsoft's OUI and type 1. */
static bool has_wpa1(const uint8_t *ie, size_t n)
{
	while (n >= 2 && ie[1] <= n - 2) {
		if (ie[0] == WLAN_EID_VENDOR && ie[1] >= 4 && ie[2] == 0x00 && ie[3] == 0x50 &&
		    ie[4] == 0xf2 && ie[5] == 1)
			return true;
		n -= 2 + ie[1];
		ie += 2 + ie[1];
	}
	return false;
}

/*
 * What security a network asks for, from its RSN element's key
 * management suites (IEEE's OUI 00-0f-ac): 1 or 5 802.1X (enterprise),
 * 2 or 6 a pre-shared key (WPA2), 8 SAE (WPA3), 18 OWE (open, encrypted).
 */
static const char *security(const struct wlan_bss *b, const uint8_t *ie)
{
	size_t len;
	const uint8_t *rsn = find_ie(ie, b->ie_len, WLAN_EID_RSN, &len);
	if (rsn && len >= 8) {
		/* version (2), group cipher (4), pairwise ciphers (2 + 4 each) */
		size_t off = 6, npair = rsn[off] | rsn[off + 1] << 8;
		off += 2 + 4 * npair;
		bool psk = false, sae = false, eap = false, owe = false;
		if (off + 2 <= len) {
			size_t nakm = rsn[off] | rsn[off + 1] << 8;
			off += 2;
			for (size_t i = 0; i < nakm && off + 4 <= len; i++, off += 4) {
				if (rsn[off] != 0x00 || rsn[off + 1] != 0x0f || rsn[off + 2] != 0xac)
					continue;
				switch (rsn[off + 3]) {
				case 1: case 5: eap = true; break;
				case 2: case 6: psk = true; break;
				case 8: sae = true; break;
				case 18: owe = true; break;
				}
			}
		}
		if (psk && sae)
			return "WPA2/WPA3";
		if (sae)
			return "WPA3";
		if (psk)
			return "WPA2";
		if (eap)
			return "WPA2-EAP";
		if (owe)
			return "OWE";
		return "RSN";
	}
	if (has_wpa1(ie, b->ie_len))
		return "WPA";
	return b->capinfo & WLAN_CAPINFO_PRIVACY ? "WEP" : "open";
}

/* The network's name, printable ('?' for what is not), or "(hidden)". */
static void ssid_str(const struct wlan_bss *b, const uint8_t *ie, char *out, size_t max)
{
	size_t len = 0;
	const uint8_t *ssid = find_ie(ie, b->ie_len, WLAN_EID_SSID, &len);
	bool blank = true;
	for (size_t i = 0; ssid && i < len; i++)
		blank &= ssid[i] == 0;
	if (!ssid || len == 0 || blank) {
		snprintf(out, max, "(hidden)");
		return;
	}
	size_t n = len < max - 1 ? len : max - 1;
	for (size_t i = 0; i < n; i++)
		out[i] = ssid[i] >= 0x20 && ssid[i] < 0x7f ? ssid[i] : '?';
	out[n] = 0;
}

static int scan(int wlan)
{
	static uint8_t buf[IPC_MAX_BULK];
	struct ipc_msg m = { .tag = WLAN_SCAN, .rbuf = buf, .rmax = sizeof(buf) };
	long r = ipc_rpc(wlan, &m);
	if (r < 0) {
		fprintf(stderr, "wifi: scan: %s\n", strerror(-r));
		return 1;
	}
	if (m.w[1] == 0) {
		printf("no networks found\n");
		return 0;
	}
	printf("%-32s  %-17s  %3s  %6s  %s\n", "SSID", "BSSID", "CH", "SIGNAL", "SECURITY");
	size_t off = 0;
	for (uint64_t i = 0; i < m.w[1] && off + sizeof(struct wlan_bss) <= m.rlen; i++) {
		struct wlan_bss b;
		memcpy(&b, buf + off, sizeof(b));
		if (off + wlan_bss_size(&b) > m.rlen)
			break;
		const uint8_t *ie = buf + off + sizeof(b);
		char ssid[33];
		ssid_str(&b, ie, ssid, sizeof(ssid));
		const uint8_t *a = b.bssid;
		printf("%-32s  %02x:%02x:%02x:%02x:%02x:%02x  %3u  %3d dBm  %s\n", ssid, a[0], a[1],
		       a[2], a[3], a[4], a[5], b.channel, b.rssi, security(&b, ie));
		off += wlan_bss_size(&b);
	}
	return 0;
}

int wifi_status(int wlan, struct wlan_status *st)
{
	struct ipc_msg m = { .tag = WLAN_STATUS, .rbuf = st, .rmax = sizeof(*st) };
	long r = ipc_rpc(wlan, &m);
	if (r < 0 || m.rlen < sizeof(*st)) {
		fprintf(stderr, "wifi: status: %s\n", strerror(r < 0 ? -r : EIO));
		return -1;
	}
	return 0;
}

static int status(int wlan)
{
	static const char *const states[] = {
		[WLAN_STATE_DOWN] = "down (no firmware yet?)",
		[WLAN_STATE_IDLE] = "in no network",
		[WLAN_STATE_JOINING] = "joining",
		[WLAN_STATE_ASSOCIATED] = "associated, the keys to come",
		[WLAN_STATE_RUNNING] = "running",
	};
	struct wlan_status st;
	if (wifi_status(wlan, &st) < 0)
		return 1;
	const uint8_t *a = st.mac;
	printf("wl0: %s, address %02x:%02x:%02x:%02x:%02x:%02x\n",
	       st.state < sizeof(states) / sizeof(states[0]) ? states[st.state] : "?", a[0], a[1],
	       a[2], a[3], a[4], a[5]);
	if (st.state >= WLAN_STATE_JOINING) {
		char ssid[33];
		size_t n = st.ssid_len < 32 ? st.ssid_len : 32;
		for (size_t i = 0; i < n; i++)
			ssid[i] = st.ssid[i] >= 0x20 && st.ssid[i] < 0x7f ? st.ssid[i] : '?';
		ssid[n] = 0;
		a = st.bssid;
		printf("network \"%s\", access point %02x:%02x:%02x:%02x:%02x:%02x, channel %u\n",
		       ssid, a[0], a[1], a[2], a[3], a[4], a[5], st.channel);
		printf("signal %d dBm", st.rssi);
		if (st.rate)
			printf(", sending at %u%s Mb/s", st.rate / 2, st.rate & 1 ? ".5" : "");
		printf("\n");
		printf("sent %u frames, %u failed, %u dropped, %u in the queue\n",
		       st.tx_frames, st.tx_failed, st.tx_dropped, st.tx_queued);
		printf("received %u frames, %u dropped, %u again\n",
		       st.rx_frames, st.rx_dropped, st.rx_replays);
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2)
		usage();
	const char *cmd = argv[1];
	bool named = strcmp(cmd, "join") == 0 || strcmp(cmd, "forget") == 0;
	if (argc != (named ? 3 : 2))
		usage();
	if (strcmp(cmd, "forget") == 0)
		return wifi_forget(argv[2]);    /* (the file only: no interface needed) */
	if (!named && strcmp(cmd, "scan") != 0 && strcmp(cmd, "status") != 0 &&
	    strcmp(cmd, "networks") != 0)
		usage();
	int wlan = ns_lookup("wlan/wl0", false);
	if (wlan < 0) {
		fprintf(stderr, "wifi: no wireless interface (wlan/wl0): %s\n", strerror(-wlan));
		return 1;
	}
	if (strcmp(cmd, "scan") == 0)
		return scan(wlan);
	if (strcmp(cmd, "status") == 0)
		return status(wlan);
	if (strcmp(cmd, "networks") == 0)
		return wifi_networks(wlan);
	return wifi_join(wlan, argv[2]);
}
