/*
 * e1000: Intel 8254x and 82574 Gigabit Ethernet.
 *
 * Works with the 82540EM/82545EM (QEMU's "e1000") and the 82574L
 * (QEMU's "e1000e", the default NIC of its q35 machine) through the
 * register set they share, with legacy descriptors.  Each controller
 * found is registered as nic/en<n>, for the switch; see NET_* in
 * <inix/proto.h>.
 *
 * Received frames stay in the receive ring until the client fetches
 * them (NET_RECV), so there is no copy in between: an interrupt only
 * tells the client that there is something to fetch.  Sending copies
 * the frame into a transmit buffer.  Controllers without MSI (the
 * 8254x) are polled at each clock tick instead, which is slower: their
 * legacy interrupt would need the ACPI routing tables.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <inix/ipc.h>
#include <inix/pci.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/thread.h>

/* Registers. */
#define REG_CTRL     0x0000
#define  CTRL_SLU    (1u << 6)          /* set link up */
#define  CTRL_RST    (1u << 26)
#define REG_STATUS   0x0008
#define  STATUS_LU   (1u << 1)          /* link up */
#define REG_ICR      0x00c0             /* interrupt cause, cleared by reading */
#define REG_IMS      0x00d0             /* interrupt mask set */
#define REG_IMC      0x00d8             /* interrupt mask clear */
#define  INT_TXDW    (1u << 0)
#define  INT_LSC     (1u << 2)          /* link status change */
#define  INT_RXDMT0  (1u << 4)          /* receive ring running low */
#define  INT_RXO     (1u << 6)          /* receive overrun */
#define  INT_RXT0    (1u << 7)          /* frame received */
#define REG_RCTL     0x0100
#define  RCTL_EN     (1u << 1)
#define  RCTL_UPE    (1u << 3)          /* accept all unicast */
#define  RCTL_MPE    (1u << 4)          /* accept all multicast */
#define  RCTL_BAM    (1u << 15)         /* accept broadcast */
#define  RCTL_SECRC  (1u << 26)         /* strip the FCS */
#define REG_TCTL     0x0400
#define  TCTL_EN     (1u << 1)
#define  TCTL_PSP    (1u << 3)          /* pad short packets */
#define  TCTL_CT     (0x0fu << 4)       /* collision threshold */
#define  TCTL_COLD   (0x3fu << 12)      /* collision distance (full duplex) */
#define REG_TIPG     0x0410
#define REG_RDBAL    0x2800
#define REG_RDBAH    0x2804
#define REG_RDLEN    0x2808
#define REG_RDH      0x2810
#define REG_RDT      0x2818
#define REG_TDBAL    0x3800
#define REG_TDBAH    0x3804
#define REG_TDLEN    0x3808
#define REG_TDH      0x3810
#define REG_TDT      0x3818
#define REG_MTA      0x5200             /* multicast table, 128 words */
#define REG_RAL0     0x5400
#define REG_RAH0     0x5404

/* Legacy descriptors. */
struct rx_desc {
	uint64_t addr;
	uint16_t length;
	uint16_t csum;
	uint8_t status;
	uint8_t errors;
	uint16_t special;
};
#define RXS_DD  0x01                    /* descriptor done */
#define RXS_EOP 0x02                    /* end of packet */

struct tx_desc {
	uint64_t addr;
	uint16_t length;
	uint8_t cso;
	uint8_t cmd;
	uint8_t status;
	uint8_t css;
	uint16_t special;
};
#define TXC_EOP  0x01
#define TXC_IFCS 0x02                   /* insert the FCS */
#define TXC_RS   0x08                   /* report status (sets DD) */
#define TXS_DD   0x01

#define NRX      256
#define NTX      256
#define BUF_SIZE 2048
#define MTU      1500
#define MAX_NICS 4

#define NOTIFY_IRQ  1                   /* bit n for NIC n (MSI or polling) */

struct nic {
	struct pci_dev pci;
	volatile uint32_t *regs;
	struct rx_desc *rx;
	struct tx_desc *tx;
	uint8_t *rxbuf, *txbuf;
	unsigned rx_next;                   /* next descriptor to look at */
	unsigned tx_next;                   /* next free transmit descriptor */
	uint8_t mac[6];
	bool polled;
	int client;                         /* endpoint to notify (0: none) */
	uint64_t client_bits;
	char name[8];
};

static struct nic nics[MAX_NICS];
static int nnics;
static int endpoint;

static inline uint32_t rd(struct nic *n, unsigned reg) { return n->regs[reg / 4]; }
static inline void wr(struct nic *n, unsigned reg, uint32_t v) { n->regs[reg / 4] = v; }

static const uint16_t supported[] = {
	0x100e,         /* 82540EM (QEMU e1000) */
	0x100f,         /* 82545EM */
	0x1004,         /* 82543GC */
	0x10d3,         /* 82574L (QEMU e1000e) */
};

/* DMA memory for the NIC: returns the virtual address, the physical one in *pa. */
static void *dma(struct nic *n, size_t size, uint64_t *pa)
{
	return pci_dma_alloc(&n->pci, size, pa);
}

static bool nic_init(struct nic *n, const struct pci_dev *dev)
{
	uint64_t pa;

	n->pci = *dev;
	n->regs = pci_map_bar(dev, 0, MAP_UNCACHED, NULL);
	if (!n->regs)
		return false;
	pci_write16(dev, PCI_COMMAND, pci_read16(dev, PCI_COMMAND) | PCI_CMD_MEMORY | PCI_CMD_MASTER);

	/* Reset, then bring the link up (autonegotiation does the rest). */
	wr(n, REG_IMC, ~0u);
	wr(n, REG_CTRL, rd(n, REG_CTRL) | CTRL_RST);
	for (int i = 0; i < 1000 && (rd(n, REG_CTRL) & CTRL_RST); i++)
		sys_sleep(100000);
	wr(n, REG_IMC, ~0u);
	rd(n, REG_ICR);
	wr(n, REG_CTRL, rd(n, REG_CTRL) | CTRL_SLU);

	/* The MAC address, which the controller loaded from its EEPROM. */
	uint32_t lo = rd(n, REG_RAL0), hi = rd(n, REG_RAH0);
	for (int i = 0; i < 4; i++)
		n->mac[i] = lo >> (8 * i);
	n->mac[4] = hi;
	n->mac[5] = hi >> 8;
	wr(n, REG_RAH0, hi | (1u << 31));       /* address valid */
	for (int i = 0; i < 128; i++)
		wr(n, REG_MTA + 4 * i, 0);

	/* Receive ring, with a buffer for every descriptor. */
	if (!(n->rx = dma(n, NRX * sizeof(struct rx_desc), &pa)))
		return false;
	wr(n, REG_RDBAL, pa);
	wr(n, REG_RDBAH, pa >> 32);
	wr(n, REG_RDLEN, NRX * sizeof(struct rx_desc));
	uint64_t bufpa;
	if (!(n->rxbuf = dma(n, NRX * BUF_SIZE, &bufpa)))
		return false;
	for (int i = 0; i < NRX; i++)
		n->rx[i] = (struct rx_desc){ .addr = bufpa + (uint64_t)i * BUF_SIZE };
	wr(n, REG_RDH, 0);
	wr(n, REG_RDT, NRX - 1);
	/*
	 * 2048-byte buffers.  Multicast frames all come in (IPv6 neighbour
	 * discovery needs them); inet keeps those for groups it is in.
	 */
	wr(n, REG_RCTL, RCTL_EN | RCTL_MPE | RCTL_BAM | RCTL_SECRC);

	/* Transmit ring. */
	if (!(n->tx = dma(n, NTX * sizeof(struct tx_desc), &pa)))
		return false;
	wr(n, REG_TDBAL, pa);
	wr(n, REG_TDBAH, pa >> 32);
	wr(n, REG_TDLEN, NTX * sizeof(struct tx_desc));
	if (!(n->txbuf = dma(n, NTX * BUF_SIZE, &bufpa)))
		return false;
	for (int i = 0; i < NTX; i++)
		n->tx[i] = (struct tx_desc){ .addr = bufpa + (uint64_t)i * BUF_SIZE,
					     .status = TXS_DD };
	wr(n, REG_TDH, 0);
	wr(n, REG_TDT, 0);
	wr(n, REG_TIPG, 10 | 8 << 10 | 6 << 20);
	wr(n, REG_TCTL, TCTL_EN | TCTL_PSP | TCTL_CT | TCTL_COLD);

	/* Interrupts: by MSI if there is one, else we poll. */
	int bit = NOTIFY_IRQ << nnics;
	n->polled = pci_enable_msi(dev, endpoint, bit) < 0;
	wr(n, REG_IMS, INT_RXT0 | INT_RXO | INT_RXDMT0 | INT_LSC);
	return true;
}

/* Copy the frames received so far into buf (see NET_RECV). */
static size_t receive(struct nic *n, uint8_t *buf, size_t max, uint64_t *count)
{
	size_t len = 0;
	unsigned last = NRX;

	*count = 0;
	for (;;) {
		struct rx_desc *d = &n->rx[n->rx_next];
		if (!(d->status & RXS_DD))
			break;
		size_t fl = d->length;
		bool ok = (d->status & RXS_EOP) && !d->errors && fl <= BUF_SIZE;
		if (ok && len + 2 + ((fl + 1) & ~1ul) > max)
			break;                  /* the next batch takes it */
		if (ok) {
			buf[len] = fl;
			buf[len + 1] = fl >> 8;
			memcpy(buf + len + 2, n->rxbuf + (size_t)n->rx_next * BUF_SIZE, fl);
			len += 2 + ((fl + 1) & ~1ul);
			(*count)++;
		}
		d->status = 0;
		last = n->rx_next;
		n->rx_next = (n->rx_next + 1) % NRX;
	}
	if (last != NRX)
		wr(n, REG_RDT, last);           /* hand the buffers back */
	return len;
}

static long transmit(struct nic *n, const uint8_t *frame, size_t len)
{
	struct tx_desc *d = &n->tx[n->tx_next];

	if (len < 14 || len > MTU + 14)
		return -EINVAL;
	if (!(d->status & TXS_DD))
		return -ENOBUFS;                /* ring full: the frame is dropped */
	memcpy(n->txbuf + (size_t)n->tx_next * BUF_SIZE, frame, len);
	d->length = len;
	d->cmd = TXC_EOP | TXC_IFCS | TXC_RS;
	d->status = 0;
	n->tx_next = (n->tx_next + 1) % NTX;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	wr(n, REG_TDT, n->tx_next);
	return 0;
}

/* Interrupt (or poll): tell the client if there is something to fetch. */
static void service(struct nic *n)
{
	uint32_t cause = n->polled ? 0 : rd(n, REG_ICR);
	bool ready = n->rx[n->rx_next].status & RXS_DD;
	if (n->client && (ready || (cause & INT_LSC)))
		ipc_notify(n->client, n->client_bits);
}

/* Anyone may ask about a controller; the rest is root's (the switch's). */
static long nic_request(struct nic *n, struct ipc_msg *req, uint8_t *buf,
			struct ipc_msg *reply)
{
	struct cred cr;
	uint32_t label = IPC_LABEL(req->tag);
	if (label != NET_INFO && (sys_ipc_cred(req->token, &cr) < 0 || !cred_is_root(&cr)))
		return -EPERM;
	switch (label) {
	case NET_INFO: {
		uint64_t mac = 0;
		for (int i = 5; i >= 0; i--)
			mac = mac << 8 | n->mac[i];
		reply->w[1] = MTU;
		reply->w[2] = mac;
		return (rd(n, REG_STATUS) & STATUS_LU) != 0;
	}
	case NET_ATTACH: {
		if (!(req->tag & IPC_TAG_HANDLE))
			return -EINVAL;
		if (n->client)
			sys_handle_close(n->client);
		n->client = server_take_handle(req);
		n->client_bits = req->w[0];
		wr(n, REG_RCTL, RCTL_EN | RCTL_MPE | RCTL_BAM | RCTL_SECRC |
				(req->w[1] & NET_PROMISC ? RCTL_UPE : 0));
		service(n);
		return 0;
	}
	case NET_SEND:
		return transmit(n, buf, req->rlen);
	case NET_RECV: {
		size_t len = receive(n, buf, IPC_MAX_BULK, &reply->w[1]);
		reply->sbuf = buf;
		reply->slen = len;
		return 0;
	}
	default:
		return -ENOSYS;
	}
}

/* Interrupts (one notification bit per controller) and requests (badge 2 + its index). */
static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY) {
		for (int i = 0; i < nnics; i++)
			if (req->w[0] & (NOTIFY_IRQ << i))
				service(&nics[i]);
		return 0;
	}
	if (req->badge < 2 || req->badge - 2 >= (uint64_t)nnics)
		return -EBADF;
	return nic_request(&nics[req->badge - 2], req, buf, reply);
}

/* Controllers without MSI: look at every clock tick. */
static void poller(void *arg)
{
	(void)arg;
	for (;;) {
		sys_sleep(1000000);
		for (int i = 0; i < nnics; i++)
			if (nics[i].polled)
				ipc_notify(endpoint, NOTIFY_IRQ << i);
	}
}

int main(void)
{
	static uint8_t buf[IPC_MAX_BULK];
	struct pci_dev dev = { 0 };
	bool any_polled = false;

	openlog(NULL, 0, LOG_KERN);
	if ((endpoint = sys_endpoint_create()) < 0)
		return 1;
	/* Network controllers (class 2, Ethernet 0) from Intel that we know. */
	while (nnics < MAX_NICS && pci_find_class(2, 0, -1, &dev)) {
		bool known = false;
		for (size_t j = 0; j < sizeof(supported) / sizeof(supported[0]); j++)
			known |= dev.vendor == 0x8086 && dev.device == supported[j];
		struct nic *n = &nics[nnics];
		if (!known) {
			pci_release(&dev);      /* for some other driver */
			continue;
		}
		if (!nic_init(n, &dev))
			continue;
		snprintf(n->name, sizeof(n->name), "en%d", nnics);
		syslog(LOG_INFO, "%s: %04x:%04x, %02x:%02x:%02x:%02x:%02x:%02x%s", n->name,
		       dev.vendor, dev.device, n->mac[0], n->mac[1], n->mac[2], n->mac[3],
		       n->mac[4], n->mac[5], n->polled ? ", polled" : "");
		any_polled |= n->polled;
		nnics++;
	}
	if (nnics == 0) {               /* nothing to drive: not an error */
		server_announce(endpoint);
		return 0;
	}
	for (int i = 0; i < nnics; i++) {
		char name[16];
		snprintf(name, sizeof(name), "nic/%s", nics[i].name);
		int h = sys_handle_dup(endpoint, i + 2);
		if (h >= 0) {
			ns_register(name, h);
			sys_handle_close(h);
		}
	}
	if (any_polled && thread_create(poller, NULL, 16384) < 0)
		return 1;
	if (server_announce(endpoint) < 0)
		return 1;

	server_run(endpoint, buf, sizeof(buf), request);
}
