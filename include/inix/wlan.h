/*
 * Wireless (802.11) interfaces as their drivers' protocol describes
 * them (WLAN_* in <inix/proto.h>; Inix specific).
 */
#ifndef _INIX_WLAN_H_
#define _INIX_WLAN_H_

#include <stdint.h>

/*
 * A network a scan found: an access point (a BSS), and the information
 * elements of what it last sent (beacon or probe response), which say
 * the rest: its name (SSID), rates, security (RSN), ...
 */
struct wlan_bss {
	uint8_t bssid[6];               /* the access point's address */
	uint16_t channel;
	int16_t rssi;                   /* signal, dBm */
	uint16_t capinfo;               /* 802.11 capability information */
	uint16_t beacon_int;            /* in TUs (1024 us) */
	uint16_t ie_len;                /* the elements' bytes, which follow */
};

/* The size of a record, its elements and padding. */
static inline unsigned wlan_bss_size(const struct wlan_bss *b)
{
	return (sizeof(*b) + b->ie_len + 3) & ~3u;
}

#define WLAN_CAPINFO_PRIVACY 0x0010     /* encrypted: WEP, or WPA as its elements say */

/* Information elements (each: an ID, a length, and that many bytes). */
#define WLAN_EID_SSID   0
#define WLAN_EID_DS     3               /* the channel */
#define WLAN_EID_RSN    48              /* WPA2 and WPA3 */
#define WLAN_EID_VENDOR 221             /* (WPA's first version, among others) */

#endif
