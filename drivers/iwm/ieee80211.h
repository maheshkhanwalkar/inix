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

/* Frame control: the type and subtype (fc[0]), and flags (fc[1]). */
#define FC0_TYPE_MASK           0x0c
#define FC0_TYPE_MGT            0x00
#define FC0_TYPE_CTL            0x04
#define FC0_TYPE_DATA           0x08
#define FC0_SUBTYPE_MASK        0xf0
#define FC0_SUBTYPE_ASSOC_REQ   0x00
#define FC0_SUBTYPE_ASSOC_RESP  0x10
#define FC0_SUBTYPE_REASSOC_RESP 0x30
#define FC0_SUBTYPE_PROBE_REQ   0x40
#define FC0_SUBTYPE_PROBE_RESP  0x50
#define FC0_SUBTYPE_BEACON      0x80
#define FC0_SUBTYPE_DISASSOC    0xa0
#define FC0_SUBTYPE_AUTH        0xb0
#define FC0_SUBTYPE_DEAUTH      0xc0
#define FC0_SUBTYPE_QOS         0x80    /* (data) a QoS frame: 2 bytes more header */
#define FC0_SUBTYPE_NODATA      0x40    /* (data) null frames */

#define FC1_TO_DS               0x01
#define FC1_FROM_DS             0x02
#define FC1_PROTECTED           0x40

#define IEEE80211_CAPINFO_ESS   0x0001
#define IEEE80211_CAPINFO_PRIVACY 0x0010
#define IEEE80211_CAPINFO_SHORT_PREAMBLE 0x0020
#define IEEE80211_CAPINFO_SHORT_SLOTTIME 0x0400

#define IEEE80211_ELEMID_SSID   0
#define IEEE80211_ELEMID_RATES  1
#define IEEE80211_ELEMID_DS     3
#define IEEE80211_ELEMID_TIM    5
#define IEEE80211_ELEMID_XRATES 50

#define IEEE80211_CCMP_HDRLEN   8
#define IEEE80211_CCMP_MICLEN   8
#define IEEE80211_WEP_EXTIV     0x20    /* (the CCMP header's key ID byte) */

#define IEEE80211_STATUS_SUCCESS 0
#define IEEE80211_REASON_UNSPECIFIED 1
#define IEEE80211_REASON_INACTIVE 4     /* (no beacons heard: gone) */
#define IEEE80211_REASON_ASSOC_LEAVE 8  /* (we are leaving) */

/* 802.2 LLC and SNAP, before the payload of a data frame: then the Ethernet type. */
static const uint8_t ieee80211_llc_snap[6] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };
#define ETHERTYPE_EAPOL 0x888e

#endif
