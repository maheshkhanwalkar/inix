/*
 * 802.11 (Wi-Fi) frames: what the driver needs of the standard.
 */
#ifndef IEEE80211_H
#define IEEE80211_H

#include <stdint.h>

#define IEEE80211_ADDR_LEN 6
#define IEEE80211_NWID_LEN 32           /* an SSID, at most */

/* A frame's header (three addresses: not between access points). */
struct ieee80211_frame {
	uint8_t fc[2];                  /* frame control: type, flags */
	uint8_t dur[2];
	uint8_t addr1[IEEE80211_ADDR_LEN];
	uint8_t addr2[IEEE80211_ADDR_LEN];
	uint8_t addr3[IEEE80211_ADDR_LEN];
	uint8_t seq[2];
} __attribute__((packed));

#endif
