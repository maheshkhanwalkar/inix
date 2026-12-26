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

/* What the interface is doing (WLAN_STATUS). */
enum {
	WLAN_STATE_DOWN,                /* not started (no firmware, say) */
	WLAN_STATE_IDLE,                /* in no network */
	WLAN_STATE_JOINING,             /* authenticating, associating */
	WLAN_STATE_ASSOCIATED,          /* in one, the port closed (keys to come) */
	WLAN_STATE_RUNNING,             /* in one, the port open: the link is up */
};

struct wlan_status {
	uint8_t state;                  /* WLAN_STATE_* */
	uint8_t channel;
	int16_t rssi;                   /* the access point's signal, dBm */
	uint8_t bssid[6];
	uint8_t ssid_len;
	uint8_t ssid[32];
	uint8_t pad;
	uint8_t mac[6];                 /* our own address */
	uint16_t rate;                  /* the transmit rate, in 500 kb/s */
	/* Data frames since we joined: what went, and what did not. */
	uint32_t tx_frames;             /* sent, and acknowledged */
	uint32_t tx_failed;             /* not acknowledged, after the retries */
	uint32_t tx_dropped;            /* not sent: the card's queue was full */
	uint32_t tx_queued;             /* in the card's queue now */
	uint32_t rx_frames;             /* received, for nic/ */
	uint32_t rx_dropped;            /* received, but nic/'s client is behind */
	uint32_t rx_replays;            /* received again (dropped) */
};

/* Join a network (WLAN_ASSOC), with elements for the request (RSN: the keys' kind). */
struct wlan_assoc {
	uint8_t bssid[6];
	uint8_t channel;
	uint8_t ssid_len;
	uint8_t ssid[32];
	uint16_t ie_len;                /* the elements' bytes, which follow */
	uint16_t pad;
};

/* A key (WLAN_SETKEY): pairwise, for frames with the access point, or group. */
#define WLAN_CIPHER_NONE 0              /* (deletes the key) */
#define WLAN_CIPHER_CCMP 4              /* AES-CCMP (WPA2) */

struct wlan_key {
	uint8_t cipher;                 /* WLAN_CIPHER_* */
	uint8_t index;                  /* 0-3 */
	uint8_t pairwise;               /* or group */
	uint8_t len;                    /* of key: 16 for CCMP */
	uint8_t rsc[8];                 /* receive sequence counter, little-endian (group) */
	uint8_t key[32];
};

#define WLAN_TX_NO_ENCRYPT 1            /* (WLAN_EAPOL) unencrypted, even with keys */

/*
 * Events (WLAN_EVENTS), each a header and its data: the driver keeps
 * them until fetched, and notifies whoever attached when there are some.
 */
struct wlan_event {
	uint16_t type;                  /* WLAN_EV_* */
	uint16_t len;                   /* the data's bytes, which follow */
};

static inline unsigned wlan_event_size(const struct wlan_event *e)
{
	return (sizeof(*e) + e->len + 3) & ~3u;
}

/* Associated: then the request's elements and the response's. */
#define WLAN_EV_ASSOC 1
struct wlan_ev_assoc {
	uint8_t bssid[6];
	uint8_t channel;
	uint8_t pad;
	uint16_t req_ie_len, resp_ie_len;
};

/* Refused (or no answer: timed_out), or out of the network. */
#define WLAN_EV_REJECT     2
#define WLAN_EV_DISCONNECT 3
struct wlan_ev_status {
	uint8_t bssid[6];
	uint16_t code;                  /* 802.11 status (refused) or reason (out) */
	uint8_t timed_out;              /* (refused) no answer */
	uint8_t local;                  /* (out) our doing, not the access point's */
	uint16_t pad;
};

/* An EAPOL frame came: then the frame (after the Ethernet header). */
#define WLAN_EV_EAPOL 4
struct wlan_ev_eapol {
	uint8_t src[6];
	uint16_t pad;
};

#endif
