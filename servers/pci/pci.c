/*
 * pci: the PCI server.
 *
 * Owns the PCI configuration space and hands out its functions to
 * drivers, each to one driver (see PCI_* in <inix/proto.h>).  A driver
 * gets device resources for its function's registers (the BARs) and
 * its interrupt through us, so it needs no rights of its own beyond a
 * handle to us; we hold device resources from init:
 *
 *   "config"    configuration space: the ports 0xcf8 to 0xcff, or its
 *               memory (ECAM)
 *   "memory"    physical memory, to make resources for memory BARs
 *   "io"        the I/O ports devices may use, for I/O BARs
 *   "msi"       the right to allocate message signalled interrupts (MSI,
 *               or MSI-X's first vector)
 *   "devices"   PCI functions (segment 0), to name a driver's function
 *               for DMA memory (PCI_DEVICE)
 *
 * Configuration space is what the "config" resource is: memory mapped
 * (ECAM: each function's 4 KiB at bus << 20 | device << 15 | function
 * << 12, from bus 0), or on a PC the legacy mechanism #1 ports:
 * write the function's address to CONFIG_ADDRESS (0xcf8), then access
 * the register through CONFIG_DATA (0xcfc).  Those reach the first 256
 * bytes of every function, which is all the drivers here need.  Only
 * this server uses those ports, one request at a time, so the two steps
 * never mix.
 *
 * A driver keeps its function until it releases it (PCI_RELEASE), or
 * until the last handle for it goes (its badge is watched): when the
 * driver dies, say, so that root may run another by hand.  The device
 * is left as it was; the next driver sets it up.  Badges carry a
 * generation, so a handle from before a release is no good after.
 *
 * Drivers get our service handle from init.  We are also at /srv/pci,
 * so that root may run a driver by hand (or a test aim a device), but
 * through that handle only root of the machine may take a function,
 * and only one whose DMA an IOMMU confines: any other device could be
 * made to write anywhere in memory, which root may not do.  Anyone may
 * list the functions there are (PCI_LIST: pciconf -l), bridges too,
 * which are never given out.
 */
#include <errno.h>
#include <string.h>
#include <syslog.h>
#include <inix/ipc.h>
#include <inix/pci.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/sys/ucred.h>
#if defined(__x86_64__)
#include <machine/pio.h>
#endif

static int memory, io_space, msi, devices;     /* our resources (above) */

#define CONFIG_ADDRESS 0xcf8
#define CONFIG_DATA    0xcfc

#define MAX_FUNCS   256
#define BADGE_FUNC  2                   /* + index, + generation << 16 */
#define BADGE_SRV   (1ull << 63)        /* /srv/pci's */

struct func {
	uint8_t bus, dev, fn;
	uint16_t vendor, device;
	uint8_t class, subclass, progif;
	uint8_t header;                 /* its type: 0, or a bridge's (never given out) */
	bool claimed;
	uint32_t gen;                   /* counts the times it was given out */
};

static struct func funcs[MAX_FUNCS];
static int nfuncs;

/* ------------------------------------------------- configuration space */

static volatile uint8_t *ecam;          /* its memory, mapped; NULL: the ports */
static unsigned nbuses = 256;

/* Where register reg of f is (ECAM). */
static volatile void *ecam_reg(const struct func *f, unsigned reg)
{
	return ecam + ((uint32_t)f->bus << 20 | (uint32_t)f->dev << 15 | (uint32_t)f->fn << 12 |
		       reg);
}

#if defined(__x86_64__)
static void select_reg(const struct func *f, unsigned reg)
{
	outl(CONFIG_ADDRESS, 0x80000000u | (uint32_t)f->bus << 16 | (uint32_t)f->dev << 11 |
			     (uint32_t)f->fn << 8 | (reg & 0xfc));
}
#endif

static uint32_t cfg_read(const struct func *f, unsigned reg, unsigned width)
{
	if (ecam) {
		volatile void *p = ecam_reg(f, reg);
		switch (width) {
		case 1:
			return *(volatile uint8_t *)p;
		case 2:
			return *(volatile uint16_t *)p;
		default:
			return *(volatile uint32_t *)p;
		}
	}
#if defined(__x86_64__)
	select_reg(f, reg);
	switch (width) {
	case 1:
		return inb(CONFIG_DATA + (reg & 3));
	case 2:
		return inw(CONFIG_DATA + (reg & 2));
	default:
		return inl(CONFIG_DATA);
	}
#else
	return ~0u;
#endif
}

static void cfg_write(const struct func *f, unsigned reg, unsigned width, uint32_t v)
{
	if (ecam) {
		volatile void *p = ecam_reg(f, reg);
		switch (width) {
		case 1:
			*(volatile uint8_t *)p = v;
			break;
		case 2:
			*(volatile uint16_t *)p = v;
			break;
		default:
			*(volatile uint32_t *)p = v;
			break;
		}
		return;
	}
#if defined(__x86_64__)
	select_reg(f, reg);
	switch (width) {
	case 1:
		outb(CONFIG_DATA + (reg & 3), v);
		break;
	case 2:
		outw(CONFIG_DATA + (reg & 2), v);
		break;
	default:
		outl(CONFIG_DATA, v);
		break;
	}
#endif
}

/* Reach configuration space (the "config" resource); false if we cannot. */
static bool config_init(void)
{
	int config = startup_handle("config");
	struct devres_info di;
	if (sys_devres_info(config, &di) < 0)
		return false;
	if (di.type == DEVRES_MEM) {
		nbuses = di.size >> 20 < 256 ? di.size >> 20 : 256;
		long va = sys_vm_map_phys(config, di.base, (uint64_t)nbuses << 20, MAP_UNCACHED);
		ecam = (volatile uint8_t *)va;
		return va >= 0 && nbuses > 0;
	}
#if defined(__x86_64__)
	return sys_ioport_enable(config) == 0;
#else
	return false;
#endif
}

/* Note every function there is. */
static void scan(void)
{
	for (unsigned bus = 0; bus < nbuses; bus++) {
		for (unsigned dev = 0; dev < 32; dev++) {
			for (unsigned fn = 0; fn < 8 && nfuncs < MAX_FUNCS; fn++) {
				struct func f = { .bus = bus, .dev = dev, .fn = fn };
				uint32_t id = cfg_read(&f, 0, 4);
				if ((id & 0xffff) == 0xffff) {
					if (fn == 0)
						break;          /* no device */
					continue;
				}
				uint32_t cls = cfg_read(&f, 0x08, 4);
				uint8_t hdr = cfg_read(&f, 0x0e, 1);
				f.vendor = id & 0xffff;
				f.device = id >> 16;
				f.class = cls >> 24;
				f.subclass = cls >> 16;
				f.progif = cls >> 8;
				f.header = hdr & 0x7f;
				funcs[nfuncs++] = f;
				/* Single-function devices answer for every function. */
				if (fn == 0 && !(hdr & 0x80))
					break;
			}
		}
	}
}

/* --------------------------------------------------------------- requests */

static bool matches(const struct func *f, int64_t class, int64_t subclass, int64_t progif)
{
	return (class < 0 || f->class == class) && (subclass < 0 || f->subclass == subclass) &&
	       (progif < 0 || f->progif == progif);
}

/* Does an IOMMU confine the function's DMA? */
static bool confined(const struct func *f)
{
	struct devres_info di;
	long h = sys_devres_create(devices, (uint32_t)f->bus << 8 | f->dev << 3 | f->fn, 1);
	bool yes = h >= 0 && sys_devres_info(h, &di) == 0 && (di.flags & DEVRES_CONFINED);
	if (h >= 0)
		sys_handle_close(h);
	return yes;
}

/*
 * Give the first unclaimed function from w[3] on that matches, as a
 * handle in w[3]; only one whose DMA is confined, if 'confined_only'.
 */
static long find(int ep, const struct ipc_msg *req, struct ipc_msg *reply, bool confined_only)
{
	for (uint64_t i = req->w[3]; i < (uint64_t)nfuncs; i++) {
		struct func *f = &funcs[i];
		if (f->claimed || f->header != 0 || !matches(f, req->w[0], req->w[1], req->w[2]))
			continue;
		if (confined_only && !confined(f))
			continue;
		long h = sys_handle_dup_watched(ep, BADGE_FUNC + i + ((uint64_t)++f->gen << 16));
		if (h < 0)
			return h;
		f->claimed = true;
		reply->tag = IPC_TAG_HANDLE;
		reply->w[1] = f->vendor | (uint64_t)f->device << 16 | (uint64_t)f->class << 32 |
			      (uint64_t)f->subclass << 40 | (uint64_t)f->progif << 48;
		reply->w[2] = (uint64_t)f->bus << 16 | f->dev << 8 | f->fn | i << 32;
		reply->w[3] = h;
		return 0;
	}
	return -ENOENT;
}

/* Every function, as struct pci_info (<inix/pci.h>). */
static long list(struct ipc_msg *reply)
{
	static struct pci_info out[MAX_FUNCS];
	for (int i = 0; i < nfuncs; i++) {
		const struct func *f = &funcs[i];
		uint32_t sub = f->header == 0 ? cfg_read(f, 0x2c, 4) : 0;
		out[i] = (struct pci_info){
			.bus = f->bus, .dev = f->dev, .fn = f->fn, .header = f->header,
			.vendor = f->vendor, .device = f->device,
			.subvendor = sub & 0xffff, .subdevice = sub >> 16,
			.class = f->class, .subclass = f->subclass, .progif = f->progif,
			.revision = cfg_read(f, 0x08, 1), .claimed = f->claimed,
		};
	}
	reply->sbuf = out;
	reply->slen = nfuncs * sizeof(out[0]);
	return nfuncs;
}

/*
 * An Intel GPU's VBT (Video BIOS Table): the firmware leaves its
 * OpRegion (Intel's "IGD OpRegion" spec) at the address in config
 * register 0xfc (ASLS), 8 KiB: a header, then mailboxes; the fourth
 * (at 0x400, 6 KiB) has the VBT, or, from version 2.0, the third says
 * where a bigger one is (RVDA, RVDS: an address, relative to the
 * OpRegion from 2.1).  The table begins "$VBT".  Firmware's memory, not
 * RAM (nor page aligned): mapped for the copy, and unmapped.
 */
#define OPREGION_SIZE   8192
#define VBT_MAX         (60 * 1024)     /* (what a reply carries, with room) */

/* Copy len bytes of firmware's memory at physical address pa (any alignment). */
static long copy_phys(uint64_t pa, void *out, size_t len)
{
	uint64_t page = pa & ~0xfffull, in = pa - page, size = (in + len + 4095) & ~0xfffull;
	long va = sys_vm_map_phys(memory, page, size, MAP_CACHED);
	if (va < 0)
		return va;
	memcpy(out, (const uint8_t *)va + in, len);
	sys_vm_free((void *)va, size);
	return 0;
}

static long vbt(const struct func *f, struct ipc_msg *reply)
{
	static uint8_t out[VBT_MAX], op[OPREGION_SIZE];
	uint32_t asls = cfg_read(f, 0xfc, 4);
	long err;
	if (f->vendor != 0x8086 || f->class != 0x03 || !asls)
		return -ENODEV;
	if ((err = copy_phys(asls, op, sizeof(op))) < 0)
		return err;
	uint64_t at = 0, len = 0;
	if (memcmp(op, "IntelGraphicsMem", 16) == 0) {
		uint8_t major = op[0x17], minor = op[0x16];
		uint64_t rvda;
		uint32_t rvds;
		memcpy(&rvda, op + 0x3ba, 8);
		memcpy(&rvds, op + 0x3c2, 4);
		if (major >= 2 && rvda && rvds) {
			at = major > 2 || minor >= 1 ? asls + rvda : rvda;
			len = rvds;
		} else if (memcmp(op + 0x400, "$VBT", 4) == 0) {
			at = asls + 0x400;
			len = 0x1800;
		}
	}
	if (!len || len > VBT_MAX)
		return -ENODEV;
	if ((err = copy_phys(at, out, len)) < 0)
		return err;
	if (memcmp(out, "$VBT", 4) != 0)
		return -ENODEV;
	reply->sbuf = out;
	reply->slen = len;
	return len;
}

static bool valid_reg(uint64_t reg, uint64_t width)
{
	return (width == 1 || width == 2 || width == 4) && reg < 256 && reg % width == 0;
}

/* Writes may reach the command register and the function specific part. */
static bool writable(uint64_t reg)
{
	return reg == PCI_COMMAND || reg >= 0x40;
}

/*
 * Find out where BAR i is and how big, by writing all ones to it and
 * reading back which address bits stick.  Decoding is off meanwhile, so
 * the function does not answer at a half-written address.
 */
static int bar(const struct func *f, unsigned i, bool *io, uint64_t *base, uint64_t *size)
{
	unsigned reg = PCI_BAR0 + 4 * i;
	if (i >= 6)
		return -EINVAL;

	uint16_t cmd = cfg_read(f, PCI_COMMAND, 2);
	cfg_write(f, PCI_COMMAND, 2, cmd & ~(PCI_CMD_IO | PCI_CMD_MEMORY));
	uint32_t lo = cfg_read(f, reg, 4);
	cfg_write(f, reg, 4, ~0u);
	uint32_t lo_mask = cfg_read(f, reg, 4);
	cfg_write(f, reg, 4, lo);
	uint64_t mask;
	*io = lo & 1;
	if (*io) {
		*base = lo & ~3u;
		mask = 0xffffffffffff0000ull | (lo_mask & ~3u);  /* 16 bit ports */
	} else if (((lo >> 1) & 3) == 2 && i < 5) {     /* 64 bits: two registers */
		uint32_t hi = cfg_read(f, reg + 4, 4);
		cfg_write(f, reg + 4, 4, ~0u);
		uint32_t hi_mask = cfg_read(f, reg + 4, 4);
		cfg_write(f, reg + 4, 4, hi);
		*base = (uint64_t)hi << 32 | (lo & ~0xfu);
		mask = (uint64_t)hi_mask << 32 | (lo_mask & ~0xfu);
	} else {
		*base = lo & ~0xfu;
		mask = 0xffffffff00000000ull | (lo_mask & ~0xfu);
	}
	cfg_write(f, PCI_COMMAND, 2, cmd);
	*size = ~mask + 1;
	return (lo_mask & ~0xfu) && *base ? 0 : -ENOENT;   /* none, or not placed */
}

/* A device resource for BAR i in w[3], with its address and size. */
static long get_bar(const struct func *f, unsigned i, struct ipc_msg *reply)
{
	bool io;
	uint64_t base, size;
	int r = bar(f, i, &io, &base, &size);
	if (r < 0)
		return r;
	long h = sys_devres_create(io ? io_space : memory, base, size);
	if (h < 0)
		return h;
	reply->tag = IPC_TAG_HANDLE;
	reply->w[1] = base;
	reply->w[2] = size;
	reply->w[3] = h;
	return 0;
}

/* Offset of capability 'id' in configuration space, 0 if absent. */
static unsigned find_cap(const struct func *f, uint8_t id)
{
	if (!(cfg_read(f, PCI_STATUS, 2) & PCI_STATUS_CAPS))
		return 0;
	unsigned off = cfg_read(f, PCI_CAP_PTR, 1) & 0xfc;
	for (int limit = 48; off && limit > 0; limit--) {
		if (cfg_read(f, off, 1) == id)
			return off;
		off = cfg_read(f, off + 1, 1) & 0xfc;
	}
	return 0;
}

/*
 * MSI-X: the messages are in a table in one of the function's memory
 * BARs.  We program its first entry and leave the others masked, as
 * they are from reset: the driver gets one interrupt, as with MSI.  (The
 * driver maps that BAR too, and could rewrite the entry: making the
 * device write elsewhere, which it can do anyway with its DMA.)
 */
#define MSIX_ENABLE     0x8000          /* (message control) */
#define MSIX_MASK_ALL   0x4000

static long enable_msix(const struct func *f, unsigned cap, const uint64_t msg[2])
{
	uint16_t ctl = cfg_read(f, cap + 2, 2);
	uint32_t where = cfg_read(f, cap + 4, 4);       /* BIR in bits 2:0, offset above */
	bool io;
	uint64_t base, size, off = where & ~7u;
	if (bar(f, where & 7, &io, &base, &size) < 0 || io || off + 16 > size)
		return -ENODEV;

	/* The entry's page (two, if it straddles them). */
	uint64_t page = (base + off) & ~0xfffull, in = (base + off) & 0xfff;
	size_t len = in + 16 > 4096 ? 8192 : 4096;
	long va = sys_vm_map_phys(memory, page, len, MAP_UNCACHED);
	if (va < 0)
		return va;
	volatile uint32_t *entry = (volatile uint32_t *)(va + in);

	/* Enabled, with the function's vectors masked while the entry changes. */
	cfg_write(f, PCI_COMMAND, 2, cfg_read(f, PCI_COMMAND, 2) | PCI_CMD_MEMORY);
	cfg_write(f, cap + 2, 2, ctl | MSIX_ENABLE | MSIX_MASK_ALL);
	entry[0] = (uint32_t)msg[0];
	entry[1] = msg[0] >> 32;
	entry[2] = msg[1];
	entry[3] = 0;                           /* vector control: unmasked */
	(void)entry[3];                         /* (written before the mask goes) */
	cfg_write(f, cap + 2, 2, (ctl | MSIX_ENABLE) & ~MSIX_MASK_ALL);
	sys_vm_free((void *)va, len);
	return 0;
}

/* Route the function's interrupt to (ep, bits) through MSI, or MSI-X. */
static long enable_msi(const struct func *f, int ep, uint64_t bits)
{
	unsigned cap = find_cap(f, PCI_CAP_MSI);
	unsigned xcap = cap ? 0 : find_cap(f, PCI_CAP_MSIX);
	if (!cap && !xcap)
		return -ENODEV;

	uint64_t msg[2];
	long r = sys_irq_bind_msi(msi, ep, bits, msg);
	if (r < 0)
		return r;
	if (xcap) {
		if ((r = enable_msix(f, xcap, msg)) < 0)
			return r;
		cfg_write(f, PCI_COMMAND, 2, cfg_read(f, PCI_COMMAND, 2) | PCI_CMD_INTX_OFF);
		return 0;
	}
	/* Message address and data; the layout depends on 64-bit support. */
	uint16_t ctl = cfg_read(f, cap + 2, 2);
	cfg_write(f, cap + 4, 4, (uint32_t)msg[0]);
	if (ctl & 0x80) {
		cfg_write(f, cap + 8, 4, msg[0] >> 32);
		cfg_write(f, cap + 12, 2, msg[1]);
	} else {
		cfg_write(f, cap + 8, 2, msg[1]);
	}
	/* One vector (MME = 0), enabled; legacy INTx off. */
	cfg_write(f, cap + 2, 2, (ctl & ~0x70) | 1);
	cfg_write(f, PCI_COMMAND, 2, cfg_read(f, PCI_COMMAND, 2) | PCI_CMD_INTX_OFF);
	return 0;
}

static int endpoint;

/* Functions whose last handle went (their drivers died, say): given back. */
static void released(void)
{
	uint64_t b;
	while (sys_badge_released(endpoint, &b) == 0) {
		uint64_t i = (b & 0xffff) - BADGE_FUNC;
		if (b >= BADGE_FUNC && i < (uint64_t)nfuncs && b >> 16 == funcs[i].gen)
			funcs[i].claimed = false;       /* (else given back already) */
	}
}

static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	(void)buf;
	uint64_t i = (req->badge & 0xffff) - BADGE_FUNC;

	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY) {
		if (req->w[0] & IPC_NOTIFY_RELEASED)
			released();
		return 0;
	}

	if ((req->badge == BADGE_SERVICE || req->badge == BADGE_SRV) &&
	    IPC_LABEL(req->tag) == PCI_LIST)
		return list(reply);
	if (req->badge == BADGE_SERVICE)
		return IPC_LABEL(req->tag) == PCI_FIND ? find(endpoint, req, reply, false) : -ENOSYS;
	if (req->badge == BADGE_SRV) {
		struct cred cr;
		if (IPC_LABEL(req->tag) != PCI_FIND)
			return -ENOSYS;
		if (sys_ipc_cred(req->token, &cr) < 0 || !cred_is_root(&cr))
			return -EPERM;
		return find(endpoint, req, reply, true);
	}
	if (req->badge < BADGE_FUNC || i >= (uint64_t)nfuncs)
		return -EBADF;
	struct func *f = &funcs[i];
	if (!f->claimed || req->badge >> 16 != f->gen)
		return -EBADF;                  /* released */
	switch (IPC_LABEL(req->tag)) {
	case PCI_READ:
		if (!valid_reg(req->w[0], req->w[1]))
			return -EINVAL;
		reply->w[1] = cfg_read(f, req->w[0], req->w[1]);
		return 0;
	case PCI_WRITE:
		if (!valid_reg(req->w[0], req->w[1]))
			return -EINVAL;
		if (!writable(req->w[0]))
			return -EPERM;
		cfg_write(f, req->w[0], req->w[1], req->w[2]);
		return 0;
	case PCI_BAR:
		return get_bar(f, req->w[0], reply);
	case PCI_MSI:
		if (!(req->tag & IPC_TAG_HANDLE))
			return -EINVAL;
		return enable_msi(f, req->w[3], req->w[0]);  /* (the loop closes w[3]) */
	case PCI_DEVICE: {
		long h = sys_devres_create(devices, (uint32_t)f->bus << 8 | f->dev << 3 | f->fn, 1);
		if (h < 0)
			return h;
		reply->tag = IPC_TAG_HANDLE;
		reply->w[3] = h;
		return 0;
	}
	case PCI_RELEASE:
		f->claimed = false;
		return 0;
	case PCI_VBT:
		return vbt(f, reply);
	default:
		return -ENOSYS;
	}
}

int main(void)
{
	openlog(NULL, 0, LOG_DAEMON);
	memory = startup_handle("memory");
	io_space = startup_handle("io");
	msi = startup_handle("msi");
	devices = startup_handle("devices");
	if (!config_init()) {
		syslog(LOG_ERR, "no access to the configuration space");
		return 1;
	}
	scan();
	endpoint = sys_endpoint_create();
	if (endpoint < 0 || server_announce(endpoint) < 0)
		return 1;
	long srv = sys_handle_dup(endpoint, BADGE_SRV);
	if (srv >= 0) {
		ns_register("pci", srv);
		sys_handle_close(srv);
	}
	server_run(endpoint, NULL, 0, request);
}
