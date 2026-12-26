/* wifi(8): what its two files share. */
#ifndef WIFI_H
#define WIFI_H
#include <inix/wlan.h>

/* The interface's state (WLAN_STATUS); 0, or -1 having said why not. */
int wifi_status(int wlan, struct wlan_status *st);

/* networks.c: the networks kept for wpa_supplicant. */
int wifi_join(int wlan, const char *ssid);
int wifi_forget(const char *ssid);
int wifi_networks(int wlan);
#endif
