/*
 * iwm: the card itself: its registers, power, DMA rings, interrupts,
 * firmware loading, and commands to the firmware.
 *
 * Following OpenBSD's iwm(4) (ISC licence) for the 7000 family, step by
 * step: the card's quirks are known only from what works there.
 *
 * One thread does everything.  Where OpenBSD sleeps until its interrupt
 * handler wakes it, iwm_wait runs the handler itself, on each interrupt
 * (an MSI notification) and every 10 ms, until what it waits for is so;
 * between requests, iwm_service runs it every 100 ms (iwm.c), so that
 * what the firmware says meanwhile never backs up.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <inix/ipc.h>
#include <inix/sys.h>
#include <inix/thread.h>
#include "iwm.h"

#define POLL_NS 10000000ull             /* the handler runs at least this often */

/* ------------------------------------------------------------ registers */

uint32_t iwm_read(struct iwm_softc *sc, unsigned reg)
{
	return *(volatile uint32_t *)(sc->regs + reg);
}

void iwm_write(struct iwm_softc *sc, unsigned reg, uint32_t v)
{
	*(volatile uint32_t *)(sc->regs + reg) = v;
}

static void iwm_write8(struct iwm_softc *sc, unsigned reg, uint8_t v)
{
	*(volatile uint8_t *)(sc->regs + reg) = v;
}

static void setbits(struct iwm_softc *sc, unsigned reg, uint32_t bits)
{
	iwm_write(sc, reg, iwm_read(sc, reg) | bits);
}

static void clrbits(struct iwm_softc *sc, unsigned reg, uint32_t bits)
{
	iwm_write(sc, reg, iwm_read(sc, reg) & ~bits);
}

static inline void barrier(void)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

/* Wait us microseconds: spinning when short, sleeping when not. */
void iwm_delay(unsigned us)
{
	if (us >= 1000) {
		sys_sleep(us * 1000ull);
		return;
	}
	uint64_t end = sys_clock() + us * 1000ull;
	while (sys_clock() < end)
		;
}

/* Wait (up to timo us) until (reg & mask) == (bits & mask). */
static bool poll_bit(struct iwm_softc *sc, unsigned reg, uint32_t bits, uint32_t mask,
		     unsigned timo)
{
	uint64_t end = sys_clock() + timo * 1000ull;
	for (;;) {
		if ((iwm_read(sc, reg) & mask) == (bits & mask))
			return true;
		if (sys_clock() > end)
			return false;
		iwm_delay(10);
	}
}

/*
 * The "NIC lock": keep the card awake, so that its internal registers
 * (periphery, "prph") and memory can be reached.  Nested.
 */
bool iwm_nic_lock(struct iwm_softc *sc)
{
	if (sc->nic_locks > 0) {
		sc->nic_locks++;
		return true;
	}
	setbits(sc, IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
	if (poll_bit(sc, IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_VAL_MAC_ACCESS_EN,
		     IWM_CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY |
		     IWM_CSR_GP_CNTRL_REG_FLAG_GOING_TO_SLEEP, 150000)) {
		sc->nic_locks++;
		return true;
	}
	syslog(LOG_ERR, "%s: the card does not wake up", sc->name);
	return false;
}

void iwm_nic_unlock(struct iwm_softc *sc)
{
	if (sc->nic_locks > 0 && --sc->nic_locks == 0)
		clrbits(sc, IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
}

static uint32_t read_prph(struct iwm_softc *sc, uint32_t addr)
{
	iwm_write(sc, IWM_HBUS_TARG_PRPH_RADDR, (addr & 0x000fffff) | (3 << 24));
	barrier();
	return iwm_read(sc, IWM_HBUS_TARG_PRPH_RDAT);
}

static void write_prph(struct iwm_softc *sc, uint32_t addr, uint32_t v)
{
	iwm_write(sc, IWM_HBUS_TARG_PRPH_WADDR, (addr & 0x000fffff) | (3 << 24));
	barrier();
	iwm_write(sc, IWM_HBUS_TARG_PRPH_WDAT, v);
}

static int set_bits_mask_prph(struct iwm_softc *sc, uint32_t reg, uint32_t bits,
			      uint32_t mask)
{
	if (!iwm_nic_lock(sc))
		return -EBUSY;
	write_prph(sc, reg, (read_prph(sc, reg) & mask) | bits);
	iwm_nic_unlock(sc);
	return 0;
}

static int set_bits_prph(struct iwm_softc *sc, uint32_t reg, uint32_t bits)
{
	return set_bits_mask_prph(sc, reg, bits, ~0u);
}

static int clear_bits_prph(struct iwm_softc *sc, uint32_t reg, uint32_t bits)
{
	return set_bits_mask_prph(sc, reg, 0, ~bits);
}

/* Write dwords words (zeros, if vals is NULL) into the card's memory. */
static int write_mem(struct iwm_softc *sc, uint32_t addr, const uint32_t *vals, int dwords)
{
	if (!iwm_nic_lock(sc))
		return -EBUSY;
	iwm_write(sc, IWM_HBUS_TARG_MEM_WADDR, addr);
	for (int i = 0; i < dwords; i++)          /* (the address goes on by itself) */
		iwm_write(sc, IWM_HBUS_TARG_MEM_WDAT, vals ? vals[i] : 0);
	iwm_nic_unlock(sc);
	return 0;
}

static int write_mem32(struct iwm_softc *sc, uint32_t addr, uint32_t v)
{
	return write_mem(sc, addr, &v, 1);
}

/* ------------------------------------------------------------- memory */

static int dma_alloc(struct iwm_softc *sc, struct iwm_dma *d, size_t size)
{
	d->size = size;
	d->va = pci_dma_alloc(&sc->pci, size, &d->pa);     /* (page-aligned, zeroed) */
	if (!d->va)
		return -ENOMEM;
	if (d->pa + size > 1ull << 36) {
		syslog(LOG_ERR, "%s: DMA memory above 64 GiB, out of the card's reach", sc->name);
		return -ENOMEM;
	}
	return 0;
}

static int alloc_rx_ring(struct iwm_softc *sc, struct iwm_rx_ring *ring)
{
	int err = dma_alloc(sc, &ring->desc, IWM_RX_RING_COUNT * sizeof(uint32_t));
	if (!err)
		err = dma_alloc(sc, &ring->stat, sizeof(struct iwm_rb_status));
	if (!err)
		err = dma_alloc(sc, &ring->bufs, (size_t)IWM_RX_RING_COUNT * IWM_RBUF_SIZE);
	if (err)
		return err;
	uint32_t *desc = ring->desc.va;
	for (int i = 0; i < IWM_RX_RING_COUNT; i++)
		desc[i] = (uint32_t)((ring->bufs.pa + (uint64_t)i * IWM_RBUF_SIZE) >> 8);
	return 0;
}

static int alloc_tx_ring(struct iwm_softc *sc, struct iwm_tx_ring *ring, int qid)
{
	ring->qid = qid;
	int err = dma_alloc(sc, &ring->desc, IWM_TX_RING_COUNT * sizeof(struct iwm_tfd));
	if (err)
		return err;
	/* Commands' room, for the queues commands may go on (DQA or not). */
	if (qid == IWM_DQA_CMD_QUEUE || qid == IWM_CMD_QUEUE)
		err = dma_alloc(sc, &ring->cmd,
				IWM_TX_RING_COUNT * sizeof(struct iwm_device_cmd));
	/* (and frames', for the queue they go on) */
	if (!err && qid == IWM_TXQ_DATA)
		err = dma_alloc(sc, &ring->bufs, (size_t)IWM_TX_RING_COUNT * IWM_TXBUF_SIZE);
	return err;
}

static void reset_tx_ring(struct iwm_softc *sc, struct iwm_tx_ring *ring)
{
	memset(ring->desc.va, 0, ring->desc.size);
	/* (7000 family: locked while commands are out; see iwm_send_cmd.) */
	if (ring->qid == sc->cmdqid && ring->queued > 0)
		iwm_nic_unlock(sc);
	if (ring->qid == sc->cmdqid)
		memset(sc->cmd_pending, 0, sizeof(sc->cmd_pending));
	ring->queued = 0;
	ring->cur = 0;
}

/* The memory the card needs, once: firmware chunks, rings, tables. */
static struct iwm_dma big_cmd;          /* a command too big for its slot */

int iwm_hw_attach(struct iwm_softc *sc)
{
	int err = dma_alloc(sc, &sc->fw_dma, IWM_FWDMASEGSZ);
	if (!err)
		err = dma_alloc(sc, &sc->kw_dma, 4096);          /* "keep warm" */
	if (!err)
		err = dma_alloc(sc, &sc->ict_dma, IWM_ICT_SIZE);
	if (!err)
		err = dma_alloc(sc, &sc->sched_dma,
				IWM_MAX_QUEUES * sizeof(struct iwm_agn_scd_bc_tbl));
	if (!err)
		err = dma_alloc(sc, &big_cmd, IWM_CMD_RESP_MAX);
	for (int q = 0; !err && q < IWM_MAX_QUEUES; q++)
		err = alloc_tx_ring(sc, &sc->txq[q], q);
	if (!err)
		err = alloc_rx_ring(sc, &sc->rxq);
	if (err) {
		syslog(LOG_ERR, "%s: no DMA memory", sc->name);
		return err;
	}
	iwm_write(sc, IWM_CSR_INT, 0xffffffff);         /* nothing pending */
	return 0;
}

/* ---------------------------------------------------------- interrupts */

static void enable_rfkill_int(struct iwm_softc *sc)
{
	sc->intmask = IWM_CSR_INT_BIT_RF_KILL;
	iwm_write(sc, IWM_CSR_INT_MASK, sc->intmask);
}

/* Is the radio switched off?  (The bit is set when it is on.) */
static bool check_rfkill(struct iwm_softc *sc)
{
	sc->rfkill = !(iwm_read(sc, IWM_CSR_GP_CNTRL) & IWM_CSR_GP_CNTRL_REG_FLAG_HW_RF_KILL_SW);
	return sc->rfkill;
}

static void enable_interrupts(struct iwm_softc *sc)
{
	sc->intmask = IWM_CSR_INI_SET_MASK;
	iwm_write(sc, IWM_CSR_INT_MASK, sc->intmask);
}

static void enable_fwload_interrupt(struct iwm_softc *sc)
{
	sc->intmask = IWM_CSR_INT_BIT_FH_TX;
	iwm_write(sc, IWM_CSR_INT_MASK, sc->intmask);
}

static void disable_interrupts(struct iwm_softc *sc)
{
	iwm_write(sc, IWM_CSR_INT_MASK, 0);
	iwm_write(sc, IWM_CSR_INT, ~0u);                /* (acknowledge them all) */
	iwm_write(sc, IWM_CSR_FH_INT_STATUS, ~0u);
}

/*
 * The interrupt cause table (ICT): the card writes its causes into our
 * memory, where they are read without a register read across the bus.
 */
static void ict_reset(struct iwm_softc *sc)
{
	disable_interrupts(sc);
	memset(sc->ict_dma.va, 0, IWM_ICT_SIZE);
	sc->ict_cur = 0;
	iwm_write(sc, IWM_CSR_DRAM_INT_TBL_REG,
		  IWM_CSR_DRAM_INT_TBL_ENABLE | IWM_CSR_DRAM_INIT_TBL_WRAP_CHECK |
		  IWM_CSR_DRAM_INIT_TBL_WRITE_POINTER |
		  (uint32_t)(sc->ict_dma.pa >> IWM_ICT_PADDR_SHIFT));
	sc->use_ict = true;
	iwm_write(sc, IWM_CSR_INT, ~0u);
	enable_interrupts(sc);
}

static void notif_intr(struct iwm_softc *sc);

static int read_mem(struct iwm_softc *sc, uint32_t addr, uint32_t *vals, int dwords)
{
	if (!iwm_nic_lock(sc))
		return -EBUSY;
	iwm_write(sc, IWM_HBUS_TARG_MEM_RADDR, addr);
	for (int i = 0; i < dwords; i++)        /* (the address goes on by itself) */
		vals[i] = iwm_read(sc, IWM_HBUS_TARG_MEM_RDAT);
	iwm_nic_unlock(sc);
	return 0;
}

/*
 * What the firmware says went wrong: the start of its error log (in its
 * memory, where the alive message said), as one line for a photo.
 */
static void error_log(struct iwm_softc *sc)
{
	static const struct {
		uint32_t id;
		const char *name;
	} names[] = {
		{ 0x34, "NMI_INTERRUPT_WDG" }, { 0x35, "SYSASSERT" },
		{ 0x37, "UCODE_VERSION_MISMATCH" }, { 0x38, "BAD_COMMAND" },
		{ 0x39, "BAD_COMMAND" }, { 0x3c, "NMI_INTERRUPT_DATA_ACTION_PT" },
		{ 0x3d, "FATAL_ERROR" }, { 0x46, "NMI_TRM_HW_ERR" },
		{ 0x4c, "NMI_INTERRUPT_TRM" }, { 0x54, "NMI_INTERRUPT_BREAK_POINT" },
		{ 0x5c, "NMI_INTERRUPT_WDG_RXF_FULL" }, { 0x64, "NMI_INTERRUPT_WDG_NO_RBD_RXF_FULL" },
		{ 0x66, "NMI_INTERRUPT_HOST" }, { 0x70, "NMI_INTERRUPT_LMAC_FATAL" },
		{ 0x71, "NMI_INTERRUPT_UMAC_FATAL" }, { 0x73, "NMI_INTERRUPT_OTHER_LMAC_FATAL" },
		{ 0x7c, "NMI_INTERRUPT_ACTION_PT" }, { 0x84, "NMI_INTERRUPT_UNKNOWN" },
		{ 0x86, "NMI_INTERRUPT_INST_ACTION_PT" },
	};
	/* (valid, error_id, ..., data1-3 at 7-9, log_pc at 20, last_cmd_id at 29) */
	uint32_t t[30];
	if (sc->error_event_table < 0x800000 || read_mem(sc, sc->error_event_table, t, 30) ||
	    !t[0]) {
		syslog(LOG_ERR, "%s: firmware error, no error log", sc->name);
		return;
	}
	const char *name = "ADVANCED_SYSASSERT";
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if (names[i].id == (t[1] & 0x0fffffff))
			name = names[i].name;
	syslog(LOG_ERR, "%s: firmware error %#x (%s), pc %#x, data %#x %#x %#x, last command %#x",
	       sc->name, t[1], name, t[20], t[7], t[8], t[9], t[29]);
}

/* What the card has to say: the interrupt handler (see iwm_wait). */
static void iwm_intr(struct iwm_softc *sc)
{
	uint32_t r1, r2 = 0;

	iwm_write(sc, IWM_CSR_INT_MASK, 0);
	if (sc->use_ict) {
		volatile uint32_t *ict = sc->ict_dma.va;
		uint32_t t = ict[sc->ict_cur];
		if (!t)
			goto out;
		r1 = 0;
		while (t) {
			r1 |= t;
			ict[sc->ict_cur] = 0;
			sc->ict_cur = (sc->ict_cur + 1) % IWM_ICT_COUNT;
			t = ict[sc->ict_cur];
		}
		if (r1 == 0xffffffff)
			r1 = 0;
		/* (Bit 15 is lost with coalescing: it goes with 18 and 19.) */
		if (r1 & 0xc0000)
			r1 |= 0x8000;
		r1 = (0xff & r1) | ((0xff00 & r1) << 16);
	} else {
		r1 = iwm_read(sc, IWM_CSR_INT);
		r2 = iwm_read(sc, IWM_CSR_FH_INT_STATUS);
	}
	if (r1 == 0 && r2 == 0)
		goto out;
	if (r1 == 0xffffffff || (r1 & 0xfffffff0) == 0xa5a5a5a0)
		return;                         /* (the card is gone, or asleep) */

	iwm_write(sc, IWM_CSR_INT, r1 | ~sc->intmask);

	if (r1 & IWM_CSR_INT_BIT_RF_KILL) {
		if (check_rfkill(sc))
			syslog(LOG_NOTICE, "%s: the radio is switched off", sc->name);
	}
	if (r1 & IWM_CSR_INT_BIT_SW_ERR) {
		error_log(sc);
		sc->hw_error = true;
		return;
	}
	if (r1 & IWM_CSR_INT_BIT_HW_ERR) {
		syslog(LOG_ERR, "%s: hardware error", sc->name);
		sc->hw_error = true;
		return;
	}
	if (r1 & IWM_CSR_INT_BIT_FH_TX) {               /* a firmware chunk is in */
		iwm_write(sc, IWM_CSR_FH_INT_STATUS, IWM_CSR_FH_INT_TX_MASK);
		sc->fw_chunk_done = true;
	}
	if (r1 & (IWM_CSR_INT_BIT_FH_RX | IWM_CSR_INT_BIT_SW_RX | IWM_CSR_INT_BIT_RX_PERIODIC)) {
		if (r1 & (IWM_CSR_INT_BIT_FH_RX | IWM_CSR_INT_BIT_SW_RX))
			iwm_write(sc, IWM_CSR_FH_INT_STATUS, IWM_CSR_FH_INT_RX_MASK);
		if (r1 & IWM_CSR_INT_BIT_RX_PERIODIC)
			iwm_write(sc, IWM_CSR_INT, IWM_CSR_INT_BIT_RX_PERIODIC);
		/*
		 * The periodic interrupt, once, in 8 ms, after a real one:
		 * for what came in meanwhile without an interrupt.
		 */
		iwm_write8(sc, IWM_CSR_INT_PERIODIC_REG, IWM_CSR_INT_PERIODIC_DIS);
		if (r1 & (IWM_CSR_INT_BIT_FH_RX | IWM_CSR_INT_BIT_SW_RX))
			iwm_write8(sc, IWM_CSR_INT_PERIODIC_REG, IWM_CSR_INT_PERIODIC_ENA);
		notif_intr(sc);
	}
out:
	iwm_write(sc, IWM_CSR_INT_MASK, sc->intmask);
}

/*
 * What the card has to say: interrupts, and (whether or not one was
 * seen) packets received, which the card counts in our memory.
 */
void iwm_service(struct iwm_softc *sc)
{
	iwm_intr(sc);
	barrier();
	const struct iwm_rb_status *stat = sc->rxq.stat.va;
	if ((stat->closed_rb_num & (IWM_RX_RING_COUNT - 1)) != sc->rxq.cur)
		notif_intr(sc);
}

/*
 * Interrupts (MSI notifications on irq_ep) come to a thread of their own,
 * which only counts them, for iwm_wait, and passes them on to the
 * driver's endpoint, for between requests: the card is the main
 * thread's alone.
 */
static volatile uint32_t irq_count;
static int irq_notify_ep;
static uint64_t irq_notify_bit;

static void irq_thread(void *arg)
{
	struct iwm_softc *sc = arg;
	for (;;) {
		struct ipc_msg m = { 0 };
		if (ipc_recv(sc->irq_ep, &m) < 0)
			continue;
		__atomic_add_fetch(&irq_count, 1, __ATOMIC_SEQ_CST);
		sys_futex(&irq_count, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, 0, NULL, 0);
		ipc_notify(irq_notify_ep, irq_notify_bit);
	}
}

/* From now on, interrupts notify ep with bit too (and iwm_wait waits by the count). */
int iwm_irq_thread(struct iwm_softc *sc, int ep, uint64_t bit)
{
	if (!sc->msi)
		return 0;               /* (polled) */
	irq_notify_ep = ep;
	irq_notify_bit = bit;
	long r = thread_create(irq_thread, sc, 16384);
	if (r >= 0)
		sc->irq_thread = true;
	return r < 0 ? (int)r : 0;
}

/*
 * Wait (up to ns) for *cond, which the interrupt handler sets: running
 * it on each interrupt, and every POLL_NS (without MSI, or should an
 * interrupt not come).
 */
bool iwm_wait(struct iwm_softc *sc, volatile bool *cond, uint64_t ns)
{
	uint64_t end = sys_clock() + ns;
	for (;;) {
		uint32_t seen = __atomic_load_n(&irq_count, __ATOMIC_SEQ_CST);
		iwm_service(sc);
		if (*cond)
			return true;
		if (sc->hw_error)
			return false;
		uint64_t now = sys_clock();
		if (now >= end)
			return false;
		uint64_t until = now + POLL_NS < end ? now + POLL_NS : end;
		if (sc->irq_thread) {
			struct timespec ts = { 0, (long)(until - now) };
			sys_futex(&irq_count, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, seen, (long)&ts, NULL, 0);
		} else {
			struct ipc_msg m = { 0 };
			ipc_recv_until(sc->irq_ep, until, &m);
		}
	}
}

/* ------------------------------------------------------------ power */

static bool set_hw_ready(struct iwm_softc *sc)
{
	setbits(sc, IWM_CSR_HW_IF_CONFIG_REG, IWM_CSR_HW_IF_CONFIG_REG_BIT_NIC_READY);
	bool ready = poll_bit(sc, IWM_CSR_HW_IF_CONFIG_REG,
			      IWM_CSR_HW_IF_CONFIG_REG_BIT_NIC_READY,
			      IWM_CSR_HW_IF_CONFIG_REG_BIT_NIC_READY, 50);
	if (ready)
		setbits(sc, IWM_CSR_MBOX_SET_REG, IWM_CSR_MBOX_SET_REG_OS_ALIVE);
	return ready;
}

int iwm_prepare_card_hw(struct iwm_softc *sc)
{
	if (set_hw_ready(sc))
		return 0;
	setbits(sc, IWM_CSR_DBG_LINK_PWR_MGMT_REG, IWM_CSR_RESET_LINK_PWR_MGMT_DISABLED);
	iwm_delay(1000);
	for (int tries = 0; tries < 10; tries++) {
		/* Not ready: ask the card to get ready, and look again. */
		setbits(sc, IWM_CSR_HW_IF_CONFIG_REG, IWM_CSR_HW_IF_CONFIG_REG_PREPARE);
		for (unsigned t = 0; t < 150000; t += 200) {
			if (set_hw_ready(sc))
				return 0;
			iwm_delay(200);
		}
		iwm_delay(25000);
	}
	return -ETIMEDOUT;
}

/* The PCI Express capability's offset in configuration space, or 0. */
static unsigned pcie_cap(struct iwm_softc *sc)
{
	if (!(pci_read16(&sc->pci, PCI_STATUS) & PCI_STATUS_CAPS))
		return 0;
	unsigned off = pci_read8(&sc->pci, PCI_CAP_PTR) & ~3u;
	for (int n = 0; off && n < 48; n++) {
		if (pci_read8(&sc->pci, off) == 0x10)
			return off;
		off = pci_read8(&sc->pci, off + 1) & ~3u;
	}
	return 0;
}

static void apm_config(struct iwm_softc *sc)
{
	/*
	 * (A hardware bug in L0s->L1: where the firmware enabled L1 ASPM,
	 * as it mostly does, L0s goes, so the link goes straight to L1.)
	 */
	unsigned cap = pcie_cap(sc);
	uint16_t lctl = cap ? pci_read16(&sc->pci, cap + 0x10) : 0;
	if (lctl & 0x2)                                 /* ASPM L1 */
		setbits(sc, IWM_CSR_GIO_REG, IWM_CSR_GIO_REG_VAL_L0S_ENABLED);
	else
		clrbits(sc, IWM_CSR_GIO_REG, IWM_CSR_GIO_REG_VAL_L0S_ENABLED);
}

/* Bring the card's basic functions up (no firmware yet). */
static int apm_init(struct iwm_softc *sc)
{
	/* No L0s exit timer (a platform NMI workaround); L0s off, L1 kept. */
	setbits(sc, IWM_CSR_GIO_CHICKEN_BITS, IWM_CSR_GIO_CHICKEN_BITS_REG_BIT_DIS_L0S_EXIT_TIMER);
	setbits(sc, IWM_CSR_GIO_CHICKEN_BITS, IWM_CSR_GIO_CHICKEN_BITS_REG_BIT_L1A_NO_L0S_RX);
	/* The FH wait threshold at its most (a hardware error under stress). */
	setbits(sc, IWM_CSR_DBG_HPET_MEM_REG, IWM_CSR_DBG_HPET_MEM_REG_VAL);
	/* Management bus interrupts wake the link (L1a -> L0s). */
	setbits(sc, IWM_CSR_HW_IF_CONFIG_REG, IWM_CSR_HW_IF_CONFIG_REG_BIT_HAP_WAKE_L1A);
	apm_config(sc);

	/* Powered up and active, once its clock is stable. */
	setbits(sc, IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_FLAG_INIT_DONE);
	if (!poll_bit(sc, IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY,
		      IWM_CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY, 25000)) {
		syslog(LOG_ERR, "%s: the card's clock does not come up", sc->name);
		return -ETIMEDOUT;
	}

	/* The DMA clock; L1-Active off; the radio switch's interrupt cleared. */
	if (iwm_nic_lock(sc)) {
		write_prph(sc, IWM_APMG_CLK_EN_REG, IWM_APMG_CLK_VAL_DMA_CLK_RQT);
		iwm_nic_unlock(sc);
	}
	iwm_delay(20);
	int err = set_bits_prph(sc, IWM_APMG_PCIDEV_STT_REG, IWM_APMG_PCIDEV_STT_VAL_L1_ACT_DIS);
	if (err)
		return err;
	if (iwm_nic_lock(sc)) {
		write_prph(sc, IWM_APMG_RTC_INT_STT_REG, IWM_APMG_RTC_INT_STT_RFKILL);
		iwm_nic_unlock(sc);
	}
	return 0;
}

static void apm_stop(struct iwm_softc *sc)
{
	setbits(sc, IWM_CSR_DBG_LINK_PWR_MGMT_REG, IWM_CSR_RESET_LINK_PWR_MGMT_DISABLED);
	setbits(sc, IWM_CSR_HW_IF_CONFIG_REG,
		IWM_CSR_HW_IF_CONFIG_REG_PREPARE | IWM_CSR_HW_IF_CONFIG_REG_ENABLE_PME);
	iwm_delay(1000);
	clrbits(sc, IWM_CSR_DBG_LINK_PWR_MGMT_REG, IWM_CSR_RESET_LINK_PWR_MGMT_DISABLED);
	iwm_delay(5000);
	/* No more DMA, then down to uninitialised. */
	setbits(sc, IWM_CSR_RESET, IWM_CSR_RESET_REG_FLAG_STOP_MASTER);
	if (!poll_bit(sc, IWM_CSR_RESET, IWM_CSR_RESET_REG_FLAG_MASTER_DISABLED,
		      IWM_CSR_RESET_REG_FLAG_MASTER_DISABLED, 100))
		syslog(LOG_ERR, "%s: DMA does not stop", sc->name);
	clrbits(sc, IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_FLAG_INIT_DONE);
}

int iwm_start_hw(struct iwm_softc *sc)
{
	int err = iwm_prepare_card_hw(sc);
	if (err)
		return err;
	iwm_write(sc, IWM_CSR_RESET, IWM_CSR_RESET_REG_FLAG_SW_RESET);
	iwm_delay(5000);
	err = apm_init(sc);
	if (err)
		return err;
	enable_rfkill_int(sc);
	check_rfkill(sc);
	return 0;
}

static void disable_rx_dma(struct iwm_softc *sc)
{
	if (!iwm_nic_lock(sc))
		return;
	iwm_write(sc, IWM_FH_MEM_RCSR_CHNL0_CONFIG_REG, 0);
	for (int i = 0; i < 1000; i++) {
		if (iwm_read(sc, IWM_FH_MEM_RSSR_RX_STATUS_REG) &
		    IWM_FH_RSSR_CHNL0_RX_STATUS_CHNL_IDLE)
			break;
		iwm_delay(10);
	}
	iwm_nic_unlock(sc);
}

void iwm_stop_device(struct iwm_softc *sc)
{
	disable_interrupts(sc);
	sc->use_ict = false;

	/* Every DMA channel stopped, and the scheduler. */
	if (iwm_nic_lock(sc)) {
		write_prph(sc, IWM_SCD_TXFACT, 0);
		for (int ch = 0; ch < IWM_FH_TCSR_CHNL_NUM; ch++) {
			iwm_write(sc, IWM_FH_TCSR_CHNL_TX_CONFIG_REG(ch), 0);
			for (int i = 0; i < 200; i++) {
				if (iwm_read(sc, IWM_FH_TSSR_TX_STATUS_REG) &
				    IWM_FH_TSSR_TX_STATUS_REG_MSK_CHNL_IDLE(ch))
					break;
				iwm_delay(20);
			}
		}
		iwm_nic_unlock(sc);
	}
	disable_rx_dma(sc);
	sc->rxq.cur = 0;
	memset(sc->rxq.stat.va, 0, sizeof(struct iwm_rb_status));
	for (int q = 0; q < IWM_MAX_QUEUES; q++)
		reset_tx_ring(sc, &sc->txq[q]);

	/* The DMA clocks off. */
	if (iwm_nic_lock(sc)) {
		write_prph(sc, IWM_APMG_CLK_DIS_REG, IWM_APMG_CLK_VAL_DMA_CLK_RQT);
		iwm_nic_unlock(sc);
	}
	iwm_delay(5);
	clrbits(sc, IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
	sc->nic_locks = 0;

	/* Low power, and the card's processor reset. */
	apm_stop(sc);
	iwm_write(sc, IWM_CSR_RESET, IWM_CSR_RESET_REG_FLAG_SW_RESET);
	iwm_delay(5000);

	/* (Stopping interrupts if the radio is off: cleared again.) */
	disable_interrupts(sc);
	enable_rfkill_int(sc);
	check_rfkill(sc);
	iwm_prepare_card_hw(sc);
}

/* Tell the card its own revision and its radio's (from the firmware file). */
static void nic_config(struct iwm_softc *sc)
{
	uint32_t type = (sc->phy_config & IWM_FW_PHY_CFG_RADIO_TYPE) >>
			IWM_FW_PHY_CFG_RADIO_TYPE_POS;
	uint32_t step = (sc->phy_config & IWM_FW_PHY_CFG_RADIO_STEP) >>
			IWM_FW_PHY_CFG_RADIO_STEP_POS;
	uint32_t dash = (sc->phy_config & IWM_FW_PHY_CFG_RADIO_DASH) >>
			IWM_FW_PHY_CFG_RADIO_DASH_POS;
	uint32_t v = IWM_CSR_HW_REV_STEP(sc->hw_rev) << IWM_CSR_HW_IF_CONFIG_REG_POS_MAC_STEP |
		     IWM_CSR_HW_REV_DASH(sc->hw_rev) << IWM_CSR_HW_IF_CONFIG_REG_POS_MAC_DASH |
		     type << IWM_CSR_HW_IF_CONFIG_REG_POS_PHY_TYPE |
		     step << IWM_CSR_HW_IF_CONFIG_REG_POS_PHY_STEP |
		     dash << IWM_CSR_HW_IF_CONFIG_REG_POS_PHY_DASH;
	uint32_t mask = IWM_CSR_HW_IF_CONFIG_REG_MSK_MAC_DASH |
			IWM_CSR_HW_IF_CONFIG_REG_MSK_MAC_STEP |
			IWM_CSR_HW_IF_CONFIG_REG_MSK_PHY_STEP |
			IWM_CSR_HW_IF_CONFIG_REG_MSK_PHY_DASH |
			IWM_CSR_HW_IF_CONFIG_REG_MSK_PHY_TYPE |
			IWM_CSR_HW_IF_CONFIG_REG_BIT_RADIO_SI | IWM_CSR_HW_IF_CONFIG_REG_BIT_MAC_SI;
	iwm_write(sc, IWM_CSR_HW_IF_CONFIG_REG,
		  (iwm_read(sc, IWM_CSR_HW_IF_CONFIG_REG) & ~mask) | v);

	/*
	 * (A card stuck in reset after an early PCIe power off, the
	 * management engine's firmware no longer its owner: not that.)
	 */
	set_bits_mask_prph(sc, IWM_APMG_PS_CTRL_REG, IWM_APMG_PS_CTRL_EARLY_PWR_OFF_RESET_DIS,
			   ~IWM_APMG_PS_CTRL_EARLY_PWR_OFF_RESET_DIS);
}

static int nic_rx_init(struct iwm_softc *sc)
{
	memset(sc->rxq.stat.va, 0, sizeof(struct iwm_rb_status));
	disable_rx_dma(sc);
	if (!iwm_nic_lock(sc))
		return -EBUSY;
	iwm_write(sc, IWM_FH_MEM_RCSR_CHNL0_RBDCB_WPTR, 0);
	iwm_write(sc, IWM_FH_MEM_RCSR_CHNL0_FLUSH_RB_REQ, 0);
	iwm_write(sc, IWM_FH_RSCSR_CHNL0_RDPTR, 0);
	iwm_write(sc, IWM_FH_RSCSR_CHNL0_RBDCB_WPTR_REG, 0);
	iwm_write(sc, IWM_FH_RSCSR_CHNL0_RBDCB_BASE_REG, (uint32_t)(sc->rxq.desc.pa >> 8));
	iwm_write(sc, IWM_FH_RSCSR_CHNL0_STTS_WPTR_REG, (uint32_t)(sc->rxq.stat.pa >> 4));
	iwm_write(sc, IWM_FH_MEM_RCSR_CHNL0_CONFIG_REG,
		  IWM_FH_RCSR_RX_CONFIG_CHNL_EN_ENABLE_VAL |
		  IWM_FH_RCSR_CHNL0_RX_IGNORE_RXF_EMPTY |          /* (a hardware bug) */
		  IWM_FH_RCSR_CHNL0_RX_CONFIG_IRQ_DEST_INT_HOST_VAL |
		  IWM_RX_RB_TIMEOUT << IWM_FH_RCSR_RX_CONFIG_REG_IRQ_RBTH_POS |
		  IWM_FH_RCSR_RX_CONFIG_REG_VAL_RB_SIZE_4K |
		  IWM_RX_QUEUE_SIZE_LOG << IWM_FH_RCSR_RX_CONFIG_RBDCB_SIZE_POS);
	iwm_write8(sc, IWM_CSR_INT_COALESCING, IWM_HOST_INT_TIMEOUT_DEF);
	iwm_nic_unlock(sc);
	/* (0 before any buffer is ready; 8 once the first 8 are.) */
	iwm_write(sc, IWM_FH_RSCSR_CHNL0_WPTR, 8);
	return 0;
}

static int nic_tx_init(struct iwm_softc *sc)
{
	if (!iwm_nic_lock(sc))
		return -EBUSY;
	write_prph(sc, IWM_SCD_TXFACT, 0);
	iwm_write(sc, IWM_FH_KW_MEM_ADDR_REG, (uint32_t)(sc->kw_dma.pa >> 4));
	for (int q = 0; q < IWM_MAX_QUEUES; q++)
		iwm_write(sc, IWM_FH_MEM_CBBC_QUEUE(q), (uint32_t)(sc->txq[q].desc.pa >> 8));
	int err = set_bits_prph(sc, IWM_SCD_GP_CTRL,
				IWM_SCD_GP_CTRL_AUTO_ACTIVE_MODE | IWM_SCD_GP_CTRL_ENABLE_31_QUEUES);
	iwm_nic_unlock(sc);
	return err;
}

static int nic_init(struct iwm_softc *sc)
{
	apm_init(sc);
	set_bits_mask_prph(sc, IWM_APMG_PS_CTRL_REG, IWM_APMG_PS_CTRL_VAL_PWR_SRC_VMAIN,
			   ~IWM_APMG_PS_CTRL_MSK_PWR_SRC);
	nic_config(sc);
	int err = nic_rx_init(sc);
	if (!err)
		err = nic_tx_init(sc);
	if (!err)
		setbits(sc, IWM_CSR_MAC_SHADOW_REG_CTRL, 0x800fffff);
	return err;
}

/* A queue on, in the scheduler, for a FIFO (the command queue's, here). */
static int enable_ac_txq(struct iwm_softc *sc, int qid, int fifo)
{
	iwm_write(sc, IWM_HBUS_TARG_WRPTR, qid << 8 | 0);
	write_prph(sc, IWM_SCD_QUEUE_STATUS_BITS(qid),
		   0 << IWM_SCD_QUEUE_STTS_REG_POS_ACTIVE |
		   1 << IWM_SCD_QUEUE_STTS_REG_POS_SCD_ACT_EN);
	int err = clear_bits_prph(sc, IWM_SCD_AGGR_SEL, 1u << qid);
	if (err)
		return err;
	write_prph(sc, IWM_SCD_QUEUE_RDPTR(qid), 0);
	write_mem32(sc, sc->sched_base + IWM_SCD_CONTEXT_QUEUE_OFFSET(qid), 0);
	write_mem32(sc, sc->sched_base + IWM_SCD_CONTEXT_QUEUE_OFFSET(qid) + 4,
		    ((IWM_FRAME_LIMIT << IWM_SCD_QUEUE_CTX_REG2_WIN_SIZE_POS) &
		     IWM_SCD_QUEUE_CTX_REG2_WIN_SIZE_MSK) |
		    ((IWM_FRAME_LIMIT << IWM_SCD_QUEUE_CTX_REG2_FRAME_LIMIT_POS) &
		     IWM_SCD_QUEUE_CTX_REG2_FRAME_LIMIT_MSK));
	write_prph(sc, IWM_SCD_QUEUE_STATUS_BITS(qid),
		   1 << IWM_SCD_QUEUE_STTS_REG_POS_ACTIVE |
		   fifo << IWM_SCD_QUEUE_STTS_REG_POS_TXF |
		   1 << IWM_SCD_QUEUE_STTS_REG_POS_WSL | IWM_SCD_QUEUE_STTS_REG_MSK);
	if (qid == sc->cmdqid)
		write_prph(sc, IWM_SCD_EN_CTRL, read_prph(sc, IWM_SCD_EN_CTRL) | (1u << qid));
	return 0;
}

/* Once the firmware is alive: interrupts by table, the scheduler, the command queue. */
static int post_alive(struct iwm_softc *sc)
{
	if (!iwm_nic_lock(sc))
		return -EBUSY;
	(void)read_prph(sc, IWM_SCD_SRAM_BASE_ADDR);
	ict_reset(sc);
	iwm_nic_unlock(sc);

	/* The scheduler's state in the card's memory, cleared. */
	int nwords = (IWM_SCD_TRANS_TBL_MEM_UPPER_BOUND - IWM_SCD_CONTEXT_MEM_LOWER_BOUND) / 4;
	int err = write_mem(sc, sc->sched_base + IWM_SCD_CONTEXT_MEM_LOWER_BOUND, NULL, nwords);
	if (err)
		return err;

	if (!iwm_nic_lock(sc))
		return -EBUSY;
	write_prph(sc, IWM_SCD_DRAM_BASE_ADDR, (uint32_t)(sc->sched_dma.pa >> 10));
	write_prph(sc, IWM_SCD_CHAINEXT_EN, 0);
	err = enable_ac_txq(sc, sc->cmdqid, IWM_TX_FIFO_CMD);
	if (err) {
		iwm_nic_unlock(sc);
		return err;
	}
	write_prph(sc, IWM_SCD_TXFACT, 0xff);           /* the scheduler on */
	for (int ch = 0; ch < IWM_FH_TCSR_CHNL_NUM; ch++)
		iwm_write(sc, IWM_FH_TCSR_CHNL_TX_CONFIG_REG(ch),
			  IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE |
			  IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_ENABLE);
	setbits(sc, IWM_FH_TX_CHICKEN_BITS_REG, IWM_FH_TX_CHICKEN_BITS_SCD_AUTO_RETRY_EN);
	iwm_nic_unlock(sc);
	/* L1-Active on again. */
	return clear_bits_prph(sc, IWM_APMG_PCIDEV_STT_REG, IWM_APMG_PCIDEV_STT_VAL_L1_ACT_DIS);
}

/* ------------------------------------------------------------ firmware */

/* One chunk of a firmware section into the card, by its service DMA channel. */
static int load_chunk(struct iwm_softc *sc, uint32_t dst, const uint8_t *chunk, uint32_t len)
{
	memcpy(sc->fw_dma.va, chunk, len);
	barrier();
	bool extended = dst >= IWM_FW_MEM_EXTENDED_START && dst <= IWM_FW_MEM_EXTENDED_END;
	if (extended) {
		int err = set_bits_prph(sc, IWM_LMPM_CHICK, IWM_LMPM_CHICK_EXTENDED_ADDR_SPACE);
		if (err)
			return err;
	}
	sc->fw_chunk_done = false;
	if (!iwm_nic_lock(sc))
		return -EBUSY;
	iwm_write(sc, IWM_FH_TCSR_CHNL_TX_CONFIG_REG(IWM_FH_SRVC_CHNL),
		  IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_PAUSE);
	iwm_write(sc, IWM_FH_SRVC_CHNL_SRAM_ADDR_REG(IWM_FH_SRVC_CHNL), dst);
	iwm_write(sc, IWM_FH_TFDIB_CTRL0_REG(IWM_FH_SRVC_CHNL),
		  (uint32_t)sc->fw_dma.pa & IWM_FH_MEM_TFDIB_DRAM_ADDR_LSB_MSK);
	iwm_write(sc, IWM_FH_TFDIB_CTRL1_REG(IWM_FH_SRVC_CHNL),
		  (uint32_t)iwm_get_dma_hi_addr(sc->fw_dma.pa) << IWM_FH_MEM_TFDIB_REG1_ADDR_BITSHIFT | len);
	iwm_write(sc, IWM_FH_TCSR_CHNL_TX_BUF_STS_REG(IWM_FH_SRVC_CHNL),
		  1 << IWM_FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_NUM |
		  1 << IWM_FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_IDX |
		  IWM_FH_TCSR_CHNL_TX_BUF_STS_REG_VAL_TFDB_VALID);
	iwm_write(sc, IWM_FH_TCSR_CHNL_TX_CONFIG_REG(IWM_FH_SRVC_CHNL),
		  IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE |
		  IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_DISABLE |
		  IWM_FH_TCSR_TX_CONFIG_REG_VAL_CIRQ_HOST_ENDTFD);
	iwm_nic_unlock(sc);

	int err = iwm_wait(sc, &sc->fw_chunk_done, 1000000000ull) ? 0 : -ETIMEDOUT;
	if (err)
		syslog(LOG_ERR, "%s: firmware chunk at %#x (%u bytes) did not load", sc->name, dst, len);
	if (extended) {
		int err2 = clear_bits_prph(sc, IWM_LMPM_CHICK, IWM_LMPM_CHICK_EXTENDED_ADDR_SPACE);
		if (!err)
			err = err2;
	}
	return err;
}

static int load_firmware(struct iwm_softc *sc, int type)
{
	const struct iwm_fw_image *img = &sc->fw[type];
	for (int i = 0; i < img->count; i++) {
		const struct iwm_fw_sect *s = &img->sect[i];
		/*
		 * (A marker, not code: what follows is for a second CPU,
		 * which these cards do not have, or for paging.  OpenBSD
		 * loads it as a section; Linux stops, as here.)
		 */
		if (s->devoff == IWM_CPU1_CPU2_SEPARATOR_SECTION ||
		    s->devoff == IWM_PAGING_SEPARATOR_SECTION)
			break;
		if (s->len > IWM_FWDMASEGSZ)
			return -EFBIG;
		for (uint32_t off = 0; off < s->len; off += IWM_FH_MEM_TB_MAX_LENGTH) {
			uint32_t n = s->len - off < IWM_FH_MEM_TB_MAX_LENGTH ?
				     s->len - off : IWM_FH_MEM_TB_MAX_LENGTH;
			int err = load_chunk(sc, s->devoff + off, s->data + off, n);
			if (err) {
				syslog(LOG_ERR, "%s: firmware section %d of %d did not load", sc->name,
				       i, img->count);
				return err;
			}
		}
	}
	sc->alive = sc->alive_ok = false;
	enable_interrupts(sc);
	iwm_write(sc, IWM_CSR_RESET, 0);                /* go */

	if (!iwm_wait(sc, &sc->alive, 1000000000ull) || !sc->alive_ok) {
		syslog(LOG_ERR, "%s: the firmware did not start%s", sc->name,
		       sc->alive ? " (it said it failed)" : "");
		return -EIO;
	}
	return 0;
}

static int start_fw(struct iwm_softc *sc, int type)
{
	iwm_write(sc, IWM_CSR_INT, ~0u);
	int err = nic_init(sc);
	if (err) {
		syslog(LOG_ERR, "%s: the card does not initialise", sc->name);
		return err;
	}
	/* The radio switch's handshake bits clear; the load interrupt only. */
	iwm_write(sc, IWM_CSR_UCODE_DRV_GP1_CLR, IWM_CSR_UCODE_SW_BIT_RFKILL);
	iwm_write(sc, IWM_CSR_UCODE_DRV_GP1_CLR, IWM_CSR_UCODE_DRV_GP1_BIT_CMD_BLOCKED);
	iwm_write(sc, IWM_CSR_INT, ~0u);
	enable_fwload_interrupt(sc);
	iwm_write(sc, IWM_CSR_UCODE_DRV_GP1_CLR, IWM_CSR_UCODE_SW_BIT_RFKILL);
	iwm_write(sc, IWM_CSR_UCODE_DRV_GP1_CLR, IWM_CSR_UCODE_SW_BIT_RFKILL);
	return load_firmware(sc, type);
}

int iwm_load_ucode_wait_alive(struct iwm_softc *sc, int type)
{
	int err = iwm_read_firmware(sc);
	if (err)
		return err;
	sc->cmdqid = iwm_isset(sc->enabled_capa, IWM_UCODE_TLV_CAPA_DQA_SUPPORT) ?
		     IWM_DQA_CMD_QUEUE : IWM_CMD_QUEUE;
	sc->ucode_current = type;
	err = start_fw(sc, type);
	if (!err)
		err = post_alive(sc);
	return err;
}

/* ------------------------------------------------------------ commands */

/* The scheduler's byte count for the entry idx of queue qid. */
static void update_sched(struct iwm_softc *sc, int qid, int idx, uint8_t sta_id, uint16_t len)
{
	struct iwm_agn_scd_bc_tbl *tbl = sc->sched_dma.va;
	len += IWM_TX_CRC_SIZE + IWM_TX_DELIMITER_SIZE;
	if (sc->capa_flags & IWM_UCODE_TLV_FLAGS_DW_BC_TABLE)
		len = (len + 3) / 4;
	uint16_t v = sta_id << 12 | len;
	tbl[qid].tfd_offset[idx] = v;
	if (idx < IWM_TFD_QUEUE_SIZE_BC_DUP)
		tbl[qid].tfd_offset[IWM_TFD_QUEUE_SIZE_MAX + idx] = v;
	barrier();
}

int iwm_send_cmd(struct iwm_softc *sc, struct iwm_host_cmd *hcmd)
{
	struct iwm_tx_ring *ring = &sc->txq[sc->cmdqid];
	int idx = ring->cur;
	uint8_t group = (hcmd->id >> 8) & 0xff;
	size_t paylen = hcmd->len[0] + hcmd->len[1];

	if (sc->hw_error)
		return -EIO;
	if (ring->queued >= IWM_TX_RING_COUNT - 1)
		return -ENOSPC;

	free(sc->cmd_resp[idx]);
	sc->cmd_resp[idx] = NULL;
	hcmd->resp = NULL;
	if (hcmd->flags & IWM_CMD_WANT_RESP) {
		size_t n = hcmd->resp_len ? hcmd->resp_len : IWM_CMD_RESP_MAX;
		if (n > IWM_CMD_RESP_MAX || !(sc->cmd_resp[idx] = calloc(1, n)))
			return -ENOMEM;
		sc->cmd_resp_len[idx] = n;
	}

	/* Its slot, or (too big for it) the one big command's room. */
	struct iwm_device_cmd *cmd = (struct iwm_device_cmd *)ring->cmd.va + idx;
	uint64_t pa = ring->cmd.pa + (uint64_t)idx * sizeof(*cmd);
	size_t hdrlen = group ? sizeof(cmd->hdr_wide) : sizeof(cmd->hdr);
	size_t room = group ? sizeof(cmd->data_wide) : sizeof(cmd->data);
	if (paylen > room) {
		/* (One such room: such a command waits for its answer.) */
		if (paylen > IWM_MAX_CMD_PAYLOAD_SIZE || hcmd->flags & IWM_CMD_ASYNC) {
			syslog(LOG_ERR, "%s: command %#x too long (%zu bytes)", sc->name, hcmd->id, paylen);
			return -EINVAL;
		}
		cmd = big_cmd.va;
		pa = big_cmd.pa;
	}

	uint8_t *data;
	if (group) {
		cmd->hdr_wide.opcode = hcmd->id & 0xff;
		cmd->hdr_wide.group_id = group;
		cmd->hdr_wide.qid = ring->qid;
		cmd->hdr_wide.idx = idx;
		cmd->hdr_wide.length = paylen;
		cmd->hdr_wide.reserved = 0;
		cmd->hdr_wide.version = hcmd->id >> 16;
		data = cmd->data_wide;
	} else {
		cmd->hdr.code = hcmd->id & 0xff;
		cmd->hdr.flags = 0;
		cmd->hdr.qid = ring->qid;
		cmd->hdr.idx = idx;
		data = cmd->data;
	}
	memcpy(data, hcmd->data[0], hcmd->len[0]);
	if (hcmd->len[1])
		memcpy(data + hcmd->len[0], hcmd->data[1], hcmd->len[1]);

	struct iwm_tfd *desc = (struct iwm_tfd *)ring->desc.va + idx;
	memset(desc, 0, sizeof(*desc));
	uint32_t lo = (uint32_t)pa;
	memcpy(&desc->tbs[0].lo, &lo, sizeof(lo));      /* (not aligned) */
	desc->tbs[0].hi_n_len = iwm_get_dma_hi_addr(pa) | (uint16_t)((hdrlen + paylen) << 4);
	desc->num_tbs = 1;
	barrier();

	/* The card awake while commands are out (7000 family). */
	if (ring->queued == 0 && !iwm_nic_lock(sc)) {
		free(sc->cmd_resp[idx]);
		sc->cmd_resp[idx] = NULL;
		return -EBUSY;
	}
	sc->cmd_done[idx] = false;
	sc->cmd_pending[idx] = true;
	update_sched(sc, ring->qid, ring->cur, 0, 0);
	ring->queued++;
	ring->cur = (ring->cur + 1) % IWM_TX_RING_COUNT;
	iwm_write(sc, IWM_HBUS_TARG_WRPTR, ring->qid << 8 | ring->cur);

	if (hcmd->flags & IWM_CMD_ASYNC)
		return 0;
	if (!iwm_wait(sc, &sc->cmd_done[idx], 1000000000ull)) {
		/* (What the card and our rings look like, for a report.) */
		const struct iwm_rb_status *stat = sc->rxq.stat.va;
		const uint32_t *ict = sc->ict_dma.va;
		syslog(LOG_ERR, "%s: no answer to command %#x (%zu bytes): INT %#x mask %#x FH %#x "
		       "GP %#x, ICT %u %#x, rx %u/%u, queued %d", sc->name, hcmd->id, paylen,
		       iwm_read(sc, IWM_CSR_INT), iwm_read(sc, IWM_CSR_INT_MASK),
		       iwm_read(sc, IWM_CSR_FH_INT_STATUS), iwm_read(sc, IWM_CSR_GP_CNTRL),
		       sc->ict_cur, ict[sc->ict_cur], stat->closed_rb_num & 0xfff, sc->rxq.cur,
		       ring->queued);
		free(sc->cmd_resp[idx]);
		sc->cmd_resp[idx] = NULL;
		return -ETIMEDOUT;
	}
	if (hcmd->flags & IWM_CMD_WANT_RESP) {
		hcmd->resp = (struct iwm_rx_packet *)sc->cmd_resp[idx];
		hcmd->resp_len = sc->cmd_resp_len[idx];
		sc->cmd_resp[idx] = NULL;
		if (!hcmd->resp)
			return -EIO;            /* (it failed, or did not fit) */
	}
	return 0;
}

int iwm_send_cmd_pdu(struct iwm_softc *sc, uint32_t id, unsigned flags, uint16_t len,
		     const void *data)
{
	struct iwm_host_cmd cmd = { .id = id, .flags = flags, .data = { data }, .len = { len } };
	return iwm_send_cmd(sc, &cmd);
}

/* A command whose answer is a status word (ADD_STA's): it, in *status. */
int iwm_send_cmd_status(struct iwm_softc *sc, uint32_t id, uint16_t len, const void *data,
			uint32_t *status)
{
	struct iwm_host_cmd cmd = {
		.id = id,
		.flags = IWM_CMD_WANT_RESP,
		.data = { data },
		.len = { len },
		.resp_len = sizeof(struct iwm_rx_packet) + sizeof(struct iwm_cmd_response),
	};
	int err = iwm_send_cmd(sc, &cmd);
	if (err)
		return err;
	if (iwm_rx_packet_payload_len(cmd.resp) != sizeof(struct iwm_cmd_response))
		err = -EIO;
	else
		*status = ((const struct iwm_cmd_response *)cmd.resp->data)->status;
	iwm_free_resp(sc, &cmd);
	return err;
}

/*
 * A transmit queue on, for a station (DQA: the firmware's scheduler
 * is told by command, not by our writing its registers).
 */
/* Queue qid, for station sta_id's frames of TID tid (IWM_MAX_TID_COUNT: management). */
int iwm_enable_txq(struct iwm_softc *sc, int sta_id, int qid, int fifo, int tid)
{
	struct iwm_tx_ring *ring = &sc->txq[qid];
	struct iwm_scd_txq_cfg_cmd cmd = {
		.sta_id = sta_id,
		.tid = tid,
		.scd_queue = qid,
		.enable = 1,
		.tx_fifo = fifo,
		.window = IWM_FRAME_LIMIT,
		.ssn = 0,
	};

	if (!iwm_nic_lock(sc))
		return -EBUSY;
	ring->cur = 0;
	iwm_write(sc, IWM_HBUS_TARG_WRPTR, qid << 8 | 0);
	int err = iwm_send_cmd_pdu(sc, IWM_SCD_QUEUE_CFG, 0, sizeof(cmd), &cmd);
	iwm_nic_unlock(sc);
	return err;
}

/* ------------------------------------------------------------ sending */

/*
 * Send an 802.11 frame (a 24-byte header: management, or data without
 * QoS) to the access point, as OpenBSD's iwm_tx does: a TX command with
 * the header in it, then the body.  With key k, CCMP: we write its
 * header (the packet number), and the card encrypts and adds the MIC.
 * Data frames go at the rates of the station's table (once it has one);
 * the rest at the lowest rate.
 */
int iwm_tx(struct iwm_softc *sc, const uint8_t *frame, size_t len, const struct iwm_key *k)
{
	struct iwm_tx_ring *ring = &sc->txq[IWM_TXQ_DATA];
	const size_t hdrlen = sizeof(struct ieee80211_frame);
	const struct ieee80211_frame *wh = (const void *)frame;
	uint8_t type = wh->fc[0] & FC0_TYPE_MASK, subtype = wh->fc[0] & FC0_SUBTYPE_MASK;
	size_t bodylen = len - hdrlen + (k ? IEEE80211_CCMP_HDRLEN : 0);

	if (sc->hw_error)
		return -EIO;
	if (len < hdrlen || bodylen > IWM_TXBUF_SIZE - IWM_TXBUF_PAYLOAD)
		return -EINVAL;
	if (ring->queued >= IWM_TX_RING_COUNT - 8) {
		if (type == FC0_TYPE_DATA)
			sc->stats.tx_dropped++;
		return -ENOBUFS;        /* (the frame is dropped, as by a full ring) */
	}

	int idx = ring->cur;
	uint8_t *buf = (uint8_t *)ring->bufs.va + (size_t)idx * IWM_TXBUF_SIZE;
	uint64_t pa = ring->bufs.pa + (uint64_t)idx * IWM_TXBUF_SIZE;
	struct iwm_cmd_header *ch = (void *)buf;
	struct iwm_tx_cmd *tx = (void *)(ch + 1);
	memset(buf, 0, IWM_TXBUF_PAYLOAD);
	ch->code = IWM_TX_CMD;
	ch->qid = ring->qid;
	ch->idx = idx;

	uint32_t flags = IWM_TX_CMD_FLG_BT_DIS | IWM_TX_CMD_FLG_SEQ_CTL;
	if (!(wh->addr1[0] & 1))
		flags |= IWM_TX_CMD_FLG_ACK;
	tx->sta_id = IWM_STATION_ID;
	tx->rts_retry_limit = IWM_RTS_DFAULT_RETRY_LIMIT;
	tx->life_time = IWM_TX_CMD_LIFE_TIME_INFINITE;
	uint64_t scratch = pa + sizeof(*ch) + offsetof(struct iwm_tx_cmd, scratch);
	tx->dram_lsb_ptr = (uint32_t)scratch;
	tx->dram_msb_ptr = iwm_get_dma_hi_addr(scratch);
	if (type == FC0_TYPE_DATA && sc->lq_set && (flags & IWM_TX_CMD_FLG_ACK)) {
		flags |= IWM_TX_CMD_FLG_STA_RATE;       /* (from the table's first) */
		tx->data_retry_limit = IWM_LOW_RETRY_LIMIT;
		tx->tid_tspec = IWM_TID_NON_QOS;
	} else {
		/* The lowest rate: 1 Mb/s (CCK) at 2.4 GHz, 6 (OFDM) at 5. */
		bool cck = sc->ni.channel <= 14;
		unsigned ant = 0;
		while (ant < 2 && !(iwm_valid_tx_ant(sc) & (1u << ant)))
			ant++;
		tx->rate_n_flags = (cck ? IWM_RATE_1M_PLCP | IWM_RATE_MCS_CCK_MSK : IWM_RATE_6M_PLCP) |
				   (1u << ant) << IWM_RATE_MCS_ANT_POS;
		tx->data_retry_limit = IWM_MGMT_DFAULT_RETRY_LIMIT;
		tx->tid_tspec = type == FC0_TYPE_DATA ? IWM_TID_NON_QOS : IWM_MAX_TID_COUNT;
	}
	if (type == FC0_TYPE_MGT)
		tx->pm_frame_timeout = subtype == FC0_SUBTYPE_ASSOC_REQ ? 3 : 2;
	tx->tx_flags = flags;
	tx->len = len + (k ? IEEE80211_CCMP_HDRLEN : 0);
	memcpy(tx + 1, frame, hdrlen);
	/*
	 * Our sequence number, which the firmware sends (SEQ_CTL): one
	 * counter for all our frames.  The access point drops a retry
	 * whose number is the last frame's, as a duplicate.
	 */
	struct ieee80211_frame *h = (void *)(tx + 1);
	uint16_t seq = (uint16_t)((sc->tx_seq++ & 0xfff) << 4);
	h->seq[0] = seq;
	h->seq[1] = seq >> 8;

	/* The body, after the CCMP header if encrypted. */
	uint8_t *body = buf + IWM_TXBUF_PAYLOAD;
	size_t totlen = tx->len;
	if (k) {
		struct iwm_key *kk = (struct iwm_key *)k;
		uint64_t pn = ++kk->tsc;
		((struct ieee80211_frame *)(tx + 1))->fc[1] |= FC1_PROTECTED;
		uint8_t iv[IEEE80211_CCMP_HDRLEN] = { pn, pn >> 8, 0, k->index << 6 | IEEE80211_WEP_EXTIV,
						      pn >> 16, pn >> 24, pn >> 32, pn >> 40 };
		memcpy(body, iv, sizeof(iv));
		memcpy(body + sizeof(iv), frame + hdrlen, len - hdrlen);
		tx->sec_ctl = IWM_TX_CMD_SEC_CCM;
		memcpy(tx->key, k->key, sizeof(tx->key));
		totlen += IEEE80211_CCMP_MICLEN;        /* (the scheduler counts the MIC) */
	} else {
		memcpy(body, frame + hdrlen, len - hdrlen);
	}

	struct iwm_tfd *desc = (struct iwm_tfd *)ring->desc.va + idx;
	memset(desc, 0, sizeof(*desc));
	size_t cmdlen = sizeof(*ch) + sizeof(*tx) + hdrlen;
	uint64_t tb[3] = { pa, pa + IWM_TB0_SIZE, pa + IWM_TXBUF_PAYLOAD };
	uint16_t tblen[3] = { IWM_TB0_SIZE, cmdlen - IWM_TB0_SIZE, bodylen };
	for (int i = 0; i < 3; i++) {
		uint32_t lo = (uint32_t)tb[i];
		memcpy(&desc->tbs[i].lo, &lo, sizeof(lo));      /* (not aligned) */
		desc->tbs[i].hi_n_len = iwm_get_dma_hi_addr(tb[i]) | (uint16_t)(tblen[i] << 4);
	}
	desc->num_tbs = 3;
	barrier();

	update_sched(sc, ring->qid, idx, tx->sta_id, totlen);
	ring->queued++;
	ring->cur = (ring->cur + 1) % IWM_TX_RING_COUNT;
	iwm_write(sc, IWM_HBUS_TARG_WRPTR, ring->qid << 8 | ring->cur);
	return 0;
}

/*
 * A frame of ours went (or did not, after its retries): its slot, and
 * those of any before it, are free.  (By the slot the firmware names,
 * as OpenBSD does, not by counting answers: a lost one would leave
 * the queue fuller than it is, until it seemed full for good.)  Only
 * management frames' failures are said: they are few, and matter
 * (joining).
 */
static void tx_done(struct iwm_softc *sc, const struct iwm_rx_packet *pkt)
{
	struct iwm_tx_ring *ring = &sc->txq[IWM_TXQ_DATA];
	const struct iwm_tx_resp *r = (const void *)pkt->data;
	if (iwm_rx_packet_payload_len(pkt) < sizeof(*r) || pkt->hdr.qid != IWM_TXQ_DATA)
		return;
	unsigned first = (ring->cur + IWM_TX_RING_COUNT - ring->queued) % IWM_TX_RING_COUNT;
	unsigned n = (pkt->hdr.idx + IWM_TX_RING_COUNT - first) % IWM_TX_RING_COUNT;
	if (n >= (unsigned)ring->queued)
		return;                 /* (not one in the queue) */
	ring->queued -= n + 1;
	uint32_t status = r->status.status & IWM_TX_STATUS_MSK;
	bool ok = status == IWM_TX_STATUS_SUCCESS || status == IWM_TX_STATUS_DIRECT_DONE;
	if (!ok && (r->frame_ctrl & FC0_TYPE_MASK) == FC0_TYPE_MGT)
		syslog(LOG_WARNING, "%s: a frame (%#x) was not acknowledged (status %#x)", sc->name,
		       r->frame_ctrl & 0xff, status);
	if ((r->frame_ctrl & FC0_TYPE_MASK) == FC0_TYPE_DATA) {
		if (ok) {
			sc->ni.txrate = iwm_rate_500k(r->initial_rate); /* (for wifi status) */
			sc->stats.tx_frames++;
		} else {
			sc->stats.tx_failed++;
		}
		iwm_tx_feedback(sc, ok, r->failure_frame);
	}
}

void iwm_free_resp(struct iwm_softc *sc, struct iwm_host_cmd *hcmd)
{
	(void)sc;
	free(hcmd->resp);
	hcmd->resp = NULL;
}

/* A command of ours is answered. */
static void cmd_done(struct iwm_softc *sc, int qid, int idx)
{
	struct iwm_tx_ring *ring = &sc->txq[sc->cmdqid];
	if (qid != sc->cmdqid || idx < 0 || idx >= IWM_TX_RING_COUNT || !sc->cmd_pending[idx])
		return;
	sc->cmd_pending[idx] = false;
	sc->cmd_done[idx] = true;
	if (ring->queued > 0 && --ring->queued == 0)
		iwm_nic_unlock(sc);
}

/* ------------------------------------------------------------ receiving */

static bool pkt_valid(const struct iwm_rx_packet *pkt)
{
	return !(pkt->hdr.qid == 0 && pkt->hdr.idx == 0 && pkt->hdr.code == 0) &&
	       pkt->len_n_flags != IWM_FH_RSCSR_FRAME_INVALID;
}

static void alive(struct iwm_softc *sc, const struct iwm_rx_packet *pkt)
{
	uint32_t n = iwm_rx_packet_payload_len(pkt);
	if (n == sizeof(struct iwm_alive_resp_v3)) {
		const struct iwm_alive_resp_v3 *r = (const void *)pkt->data;
		sc->error_event_table = r->error_event_table_ptr;
		sc->log_event_table = r->log_event_table_ptr;
		sc->sched_base = r->scd_base_ptr;
		sc->umac_error_event_table = r->error_info_addr;
		sc->alive_ok = r->status == IWM_ALIVE_STATUS_OK;
	} else if (n == sizeof(struct iwm_alive_resp_v2)) {
		const struct iwm_alive_resp_v2 *r = (const void *)pkt->data;
		sc->error_event_table = r->error_event_table_ptr;
		sc->log_event_table = r->log_event_table_ptr;
		sc->sched_base = r->scd_base_ptr;
		sc->umac_error_event_table = r->error_info_addr;
		sc->alive_ok = r->status == IWM_ALIVE_STATUS_OK;
	} else if (n == sizeof(struct iwm_alive_resp_v1)) {
		const struct iwm_alive_resp_v1 *r = (const void *)pkt->data;
		sc->error_event_table = r->error_event_table_ptr;
		sc->log_event_table = r->log_event_table_ptr;
		sc->sched_base = r->scd_base_ptr;
		sc->alive_ok = r->status == IWM_ALIVE_STATUS_OK;
	} else {
		syslog(LOG_ERR, "%s: alive message of %u bytes, not understood", sc->name, n);
		sc->alive_ok = false;
	}
	sc->alive = true;
}

/* The packets in one receive buffer: answers, and the firmware's notifications. */
static void rx_pkt(struct iwm_softc *sc, uint8_t *buf)
{
	const size_t minsz = sizeof(uint32_t) + sizeof(struct iwm_cmd_header);
	uint32_t offset = 0;

	while (offset + minsz < IWM_RBUF_SIZE) {
		struct iwm_rx_packet *pkt = (struct iwm_rx_packet *)(buf + offset);
		if (!pkt_valid(pkt))
			break;
		uint32_t len = sizeof(pkt->len_n_flags) + iwm_rx_packet_len(pkt);
		if (len < minsz || len > IWM_RBUF_SIZE - offset)
			break;
		int qid = pkt->hdr.qid, idx = pkt->hdr.idx;
		uint32_t code = IWM_WIDE_ID(pkt->hdr.flags, pkt->hdr.code);

		switch (code) {
		case IWM_ALIVE:
			alive(sc, pkt);
			break;
		case IWM_CALIB_RES_NOTIF_PHY_DB:
			iwm_phy_db_set(sc, pkt);
			sc->calib_complete = true;
			break;
		case IWM_INIT_COMPLETE_NOTIF:
			sc->init_complete = true;
			break;
		case IWM_REPLY_RX_PHY_CMD:
			/* What the frame that follows came with: channel, signal. */
			if (iwm_rx_packet_payload_len(pkt) >= sizeof(sc->last_phy_info))
				memcpy(&sc->last_phy_info, pkt->data, sizeof(sc->last_phy_info));
			break;
		case IWM_REPLY_RX_MPDU_CMD:
			iwm_rx_mpdu(sc, pkt, IWM_RBUF_SIZE - offset - minsz);
			break;
		case IWM_SCAN_ITERATION_COMPLETE:
			sc->scan_done = true;
			break;
		case IWM_TX_CMD:
			tx_done(sc, pkt);
			break;
		case IWM_TIME_EVENT_NOTIFICATION:
			if (iwm_rx_packet_payload_len(pkt) >= sizeof(struct iwm_time_event_notif))
				iwm_time_event_notif(sc, (const void *)pkt->data);
			break;
		case IWM_MISSED_BEACONS_NOTIFICATION:
			if (iwm_rx_packet_payload_len(pkt) >= sizeof(struct iwm_missed_beacons_notif)) {
				const struct iwm_missed_beacons_notif *n = (const void *)pkt->data;
				iwm_missed_beacons(sc, n->consec_missed_beacons_since_last_rx);
			}
			break;
		case IWM_REPLY_ERROR: {
			const struct iwm_error_resp *r = (const void *)pkt->data;
			syslog(LOG_ERR, "%s: firmware error %#x, command %#x", sc->name, r->error_type,
			       r->cmd_id);
			break;
		}
		default:
			/*
			 * Bit 7 of the queue: the firmware's own notification
			 * (none that matters yet); otherwise an answer to one
			 * of our commands, kept for it if it wants it.
			 */
			if (qid & 0x80 || qid != sc->cmdqid || !sc->cmd_resp[idx])
				break;
			if ((pkt->hdr.flags & IWM_CMD_FAILED_MSK) || len > sc->cmd_resp_len[idx]) {
				free(sc->cmd_resp[idx]);
				sc->cmd_resp[idx] = NULL;
			} else {
				memcpy(sc->cmd_resp[idx], pkt, len);
			}
			break;
		}
		if (!(qid & 0x80))
			cmd_done(sc, qid, idx);
		offset += (len + IWM_FH_RSCSR_FRAME_ALIGN - 1) & ~(IWM_FH_RSCSR_FRAME_ALIGN - 1);
	}
}

static void notif_intr(struct iwm_softc *sc)
{
	barrier();
	struct iwm_rb_status *stat = sc->rxq.stat.va;
	uint16_t hw = (stat->closed_rb_num & 0xfff) & (IWM_RX_RING_COUNT - 1);
	while (sc->rxq.cur != hw) {
		rx_pkt(sc, (uint8_t *)sc->rxq.bufs.va + (size_t)sc->rxq.cur * IWM_RBUF_SIZE);
		sc->rxq.cur = (sc->rxq.cur + 1) % IWM_RX_RING_COUNT;
	}
	/* What we have done with, back to the card (a multiple of 8, it wants). */
	hw = hw == 0 ? IWM_RX_RING_COUNT - 1 : hw - 1;
	iwm_write(sc, IWM_FH_RSCSR_CHNL0_WPTR, hw & ~7u);
}
