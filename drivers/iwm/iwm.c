/*
 * iwm: Intel Wireless 3165 cards (7000 family): finding the card, and
 * starting it once its firmware can be read.
 *
 * The firmware comes from the iwm-firmware package (ports/net), in
 * /local, which /etc/rc mounts after the drivers have started: so the
 * driver announces itself at once, for the boot to go on, and waits for
 * the file to appear.
 *
 * It runs the init firmware (the card's configuration, and calibrating
 * the radio), then the runtime firmware, and registers the card as
 * wlan/wl0 for scanning; joining networks and sending frames are still
 * to come.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <inix/ipc.h>
#include <inix/pci.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/wlan.h>
#include "iwm.h"

#define FW_WAIT_S 60    /* for the firmware file to appear, at most */
#define IDLE_NS   100000000ull  /* the card serviced between requests, this often */

static const struct {
	uint16_t device;
	const char *name, *fw;
} cards[] = {
	{ 0x3165, "Intel Wireless 3165", "iwlwifi-7265D-29.ucode" },
	{ 0x3166, "Intel Wireless 3165", "iwlwifi-7265D-29.ucode" },
};

static struct iwm_softc softc;
static bool running;    /* the runtime firmware is */

static int attach(struct iwm_softc *sc, const struct pci_dev *dev, const char *fw)
{
	sc->pci = *dev;
	sc->name = "iwm0";
	sc->fw_name = fw;
	if (!(sc->regs = pci_map_bar(dev, 0, MAP_UNCACHED, NULL))) {
		printf("%s: cannot map its registers\n", sc->name);
		return -ENOMEM;
	}
	/* (No PCI retry timeout: its retries would hold the CPU out of C3.) */
	pci_write32(dev, 0x40, pci_read32(dev, 0x40) & ~0xff00u);
	pci_write16(dev, PCI_COMMAND, pci_read16(dev, PCI_COMMAND) | PCI_CMD_MEMORY |
					      PCI_CMD_MASTER | PCI_CMD_INTX_OFF);
	sc->irq_ep = sys_endpoint_create();
	if (sc->irq_ep < 0)
		return sc->irq_ep;
	/* (Without MSI, iwm_wait polls.) */
	sc->msi = pci_enable_msi(dev, sc->irq_ep, 1) >= 0;
	sc->hw_rev = iwm_read(sc, IWM_CSR_HW_REV);
	return iwm_hw_attach(sc);
}

/* Wait (up to FW_WAIT_S) for the firmware file: until /local is mounted. */
static bool wait_firmware(struct iwm_softc *sc)
{
	char path[128];
	snprintf(path, sizeof(path), "%s/%s", IWM_FW_DIR, sc->fw_name);
	for (int s = 0; s < FW_WAIT_S; s++) {
		if (access(path, R_OK) == 0)
			return true;
		sys_sleep(1000000000ull);
	}
	printf("%s: no firmware (%s): the iwm-firmware package installs it\n", sc->name,
	       path);
	return false;
}

/*
 * Start the card: the init firmware (configuration, calibration), then
 * the runtime firmware.
 */
static int start(struct iwm_softc *sc, const char *what)
{
	int err = iwm_start_hw(sc);
	if (err) {
		printf("%s: the card does not come up (%s)\n", sc->name, strerror(-err));
		return err;
	}
	err = iwm_run_init_ucode(sc);
	iwm_stop_device(sc);
	if (err) {
		printf("%s: the init firmware failed (%s)\n", sc->name, strerror(-err));
		return err;
	}
	const struct iwm_nvm *n = &sc->nvm;
	const uint8_t *a = n->hw_addr;
	printf("%s: %s, rev %#x, firmware %s, address %02x:%02x:%02x:%02x:%02x:%02x\n",
	       sc->name, what, sc->hw_rev, sc->fw_ver, a[0], a[1], a[2], a[3], a[4], a[5]);
	printf("%s: NVM version %#x, %s%s%s%s%s\n", sc->name, n->version,
	       n->band_24ghz ? "2.4 GHz" : "", n->band_24ghz && n->band_52ghz ? " and " : "",
	       n->band_52ghz ? "5 GHz" : "", n->ht ? ", 802.11n" : "", n->vht ? ", 802.11ac" : "");
	if (sc->rfkill) {
		printf("%s: the radio is switched off\n", sc->name);
		return -ENETDOWN;
	}
	if ((err = iwm_init_hw(sc))) {
		iwm_stop_device(sc);
		return err;
	}
	printf("%s: %u channels, ready to scan\n", sc->name, sc->nvm.n_channels);
	return 0;
}

#define BADGE_WLAN 2    /* (the handle registered as wlan/wl0) */

/* Between requests: what the firmware says (notifications, errors), taken in. */
static uint64_t tick(uint64_t now)
{
	if (!running)
		return 0;
	iwm_service(&softc);
	return now + IDLE_NS;
}

static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	static uint8_t results[IPC_MAX_BULK];
	(void)buf;

	if (req->badge != BADGE_WLAN)
		return -EBADF;
	switch (IPC_LABEL(req->tag)) {
	case WLAN_SCAN: {
		int err = iwm_scan(&softc);
		if (err)
			return err;
		unsigned count;
		reply->slen = iwm_scan_results(&softc, results, sizeof(results), &count);
		reply->sbuf = results;
		reply->w[1] = count;
		return 0;
	}
	default:
		return -ENOSYS;
	}
}

int main(void)
{
	static uint8_t buf[256];
	struct pci_dev dev = { 0 };
	const char *what = NULL;
	int ep = sys_endpoint_create();

	if (ep < 0)
		return 1;
	/* Network controllers (class 2), "other" (0x80), that we know. */
	while (!what && pci_find_class(2, 0x80, -1, &dev)) {
		for (size_t i = 0; i < sizeof(cards) / sizeof(cards[0]); i++) {
			if (dev.vendor == 0x8086 && dev.device == cards[i].device &&
			    attach(&softc, &dev, cards[i].fw) == 0) {
				what = cards[i].name;
				break;
			}
		}
		if (!what)
			pci_release(&dev);      /* for some other driver */
	}
	if (!what)
		return 0;               /* nothing to drive: not an error */
	if (server_announce(ep) < 0)
		return 1;

	if (wait_firmware(&softc) && start(&softc, what) == 0) {
		running = true;
		int h = sys_handle_dup(ep, BADGE_WLAN);
		if (h < 0 || ns_register("wlan/wl0", h) < 0)
			printf("%s: cannot register wlan/wl0\n", softc.name);
		if (h >= 0)
			sys_handle_close(h);
	}
	server_run_timer(ep, buf, sizeof(buf), request, tick);
}
