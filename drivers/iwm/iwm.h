/*
 * iwm: Intel 7000-series wireless cards (the 3165): the driver's own
 * state, and what its files share.
 *
 * Modelled closely on OpenBSD's iwm(4) (ISC licence), whose register and
 * firmware interface definitions iwmreg.h takes, under the BSD side of
 * Intel's dual licence.  Intel documents neither: open drivers are the
 * only description there is.
 *
 * The card runs Intel's firmware, loaded at start: an "init" image that
 * calibrates the radio and reads the card's configuration memory (NVM),
 * then the runtime image.  The driver talks to it with commands on a
 * command queue, and it answers, and tells of events (frames received,
 * scans done), in a receive ring.
 *
 * The machines are little-endian (amd64, arm64), as the card is: its
 * structures are used as they are, without byte swapping.
 */
#ifndef IWM_H
#define IWM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <inix/pci.h>
#include "iwmreg.h"

#define IWM_UCODE_SECT_MAX 16             /* sections in an image, at most */
enum { IWM_UCODE_TYPE_REGULAR, IWM_UCODE_TYPE_INIT, IWM_UCODE_TYPE_WOW,
       IWM_UCODE_TYPE_REGULAR_USNIFFER, IWM_UCODE_TYPE_MAX };

#define IWM_TX_RING_COUNT  256
#define IWM_RX_RING_COUNT  256
#define IWM_RBUF_SIZE      4096
#define IWM_ICT_SIZE       4096
#define IWM_ICT_COUNT      (IWM_ICT_SIZE / sizeof(uint32_t))
#define IWM_ICT_PADDR_SHIFT 12
#define IWM_FWDMASEGSZ     (192 * 1024)   /* the largest firmware section */
#define IWM_CMD_RESP_MAX   4096
#define IWM_NVM_MAX_SECTION 16384         /* (7000 family) */

/* Physically contiguous memory the card reaches. */
struct iwm_dma {
	void *va;
	uint64_t pa;
	size_t size;
};

struct iwm_rx_ring {
	struct iwm_dma desc;            /* a buffer's address >> 8, each */
	struct iwm_dma stat;            /* struct iwm_rb_status: how far the card is */
	struct iwm_dma bufs;            /* IWM_RX_RING_COUNT buffers of IWM_RBUF_SIZE */
	int cur;                        /* the next buffer to look at */
};

struct iwm_tx_ring {
	struct iwm_dma desc;            /* struct iwm_tfd, each */
	struct iwm_dma cmd;             /* struct iwm_device_cmd, each (command queue) */
	int qid;
	int queued;                     /* sent, not answered yet */
	int cur;                        /* the next free entry */
};

/* One section of a firmware image: where it goes in the card, and its bytes. */
struct iwm_fw_sect {
	uint32_t devoff;
	const uint8_t *data;
	uint32_t len;
};

struct iwm_fw_image {
	struct iwm_fw_sect sect[IWM_UCODE_SECT_MAX];
	int count;
};

/* What the card's configuration memory says. */
struct iwm_nvm {
	uint16_t version;
	uint8_t hw_addr[6];
	bool band_24ghz, band_52ghz, ht, vht, mimo_disabled;
	unsigned n_hw_addrs;
	uint8_t radio_cfg_type, radio_cfg_step, radio_cfg_dash, radio_cfg_pnum;
};

struct iwm_softc {
	const char *name;               /* "iwm0" */
	struct pci_dev pci;
	volatile uint8_t *regs;
	int irq_ep;                     /* MSI notifications */
	bool msi;
	uint32_t hw_rev;
	const char *fw_name;            /* the file, in IWM_FW_DIR */

	struct iwm_dma fw_dma, kw_dma, ict_dma, sched_dma;
	struct iwm_tx_ring txq[IWM_MAX_QUEUES];
	struct iwm_rx_ring rxq;
	int cmdqid;                     /* the command queue (DQA or not) */
	int nic_locks;                  /* (iwm_nic_lock) */
	uint32_t intmask;
	bool use_ict;
	unsigned ict_cur;
	bool rfkill;                    /* the radio is switched off */

	/* The firmware file, and what it says of the firmware. */
	uint8_t *fw_raw;
	size_t fw_size;
	struct iwm_fw_image fw[IWM_UCODE_TYPE_MAX];
	char fw_ver[32];
	uint32_t capa_flags;
	uint8_t ucode_api[(IWM_NUM_UCODE_TLV_API + 7) / 8];
	uint8_t enabled_capa[(IWM_NUM_UCODE_TLV_CAPA + 7) / 8];
	uint32_t phy_config;
	struct iwm_tlv_calib_ctrl default_calib[IWM_UCODE_TYPE_MAX];
	uint32_t max_probe_len;
	unsigned n_scan_channels;
	int ucode_current;              /* the image running */

	/* What the interrupt handler tells the waiting code. */
	bool fw_chunk_done;
	bool alive, alive_ok;
	uint32_t sched_base;            /* the scheduler's memory in the card */
	uint32_t error_event_table, log_event_table, umac_error_event_table;
	bool cmd_done[IWM_TX_RING_COUNT];
	uint8_t *cmd_resp[IWM_TX_RING_COUNT]; /* for commands that want an answer */
	size_t cmd_resp_len[IWM_TX_RING_COUNT];
	bool hw_error;

	struct iwm_nvm nvm;
};

#define IWM_FW_DIR "/local/lib/firmware/iwm"

/* A command for the firmware: up to two pieces of data, put together. */
struct iwm_host_cmd {
	uint32_t id;                    /* code, or iwm_cmd_id(code, group, version) */
	unsigned flags;                 /* IWM_CMD_* */
	const void *data[2];
	uint16_t len[2];
	struct iwm_rx_packet *resp;     /* the answer (IWM_CMD_WANT_RESP): iwm_free_resp */
	size_t resp_len;                /* its room, at most IWM_CMD_RESP_MAX */
};

#define IWM_CMD_WANT_RESP  0x01
#define IWM_CMD_ASYNC      0x02

/* trans.c: the card itself */
uint32_t iwm_read(struct iwm_softc *sc, unsigned reg);
void iwm_write(struct iwm_softc *sc, unsigned reg, uint32_t v);
void iwm_delay(unsigned us);
int iwm_hw_attach(struct iwm_softc *sc);
int iwm_prepare_card_hw(struct iwm_softc *sc);
int iwm_start_hw(struct iwm_softc *sc);
void iwm_stop_device(struct iwm_softc *sc);
int iwm_load_ucode_wait_alive(struct iwm_softc *sc, int type);
bool iwm_wait(struct iwm_softc *sc, volatile bool *cond, uint64_t ns);
int iwm_send_cmd(struct iwm_softc *sc, struct iwm_host_cmd *cmd);
int iwm_send_cmd_pdu(struct iwm_softc *sc, uint32_t id, unsigned flags, uint16_t len,
		     const void *data);
void iwm_free_resp(struct iwm_softc *sc, struct iwm_host_cmd *cmd);

/* fw.c: the firmware file, and the configuration memory */
int iwm_read_firmware(struct iwm_softc *sc);
int iwm_nvm_init(struct iwm_softc *sc);
int iwm_run_init_ucode(struct iwm_softc *sc);

static inline bool iwm_isset(const uint8_t *bits, unsigned i)
{
	return bits[i / 8] & (1u << (i % 8));
}

#endif
