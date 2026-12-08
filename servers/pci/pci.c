/*
 * pci: the PCI server.
 *
 * Owns the PCI configuration space and hands out its functions to
 * drivers, each to one driver (see PCI_* in <inix/proto.h>).  A driver
 * gets device resources for its function's registers (the BARs) and
 * its interrupt through us, so it needs no rights of its own beyond a
 * handle to us; we hold, from init (in our handles 1 to 4):
 *
 *   CFG_PORTS   the configuration ports, 0xcf8 to 0xcff
 *   MEM         physical memory, to make resources for memory BARs
 *   IO_SPACE    the I/O ports devices may use, for I/O BARs
 *   MSI         the right to allocate message signalled interrupts
 *
 * Configuration space goes through the legacy mechanism #1 ports: write
 * the function's address to CONFIG_ADDRESS (0xcf8), then access the
 * register through CONFIG_DATA (0xcfc).  It reaches the first 256 bytes
 * of every function, which is all the drivers here need.  Only this
 * server uses those ports, one request at a time, so the two steps never
 * mix.
 *
 * A driver keeps its function until it releases it (PCI_RELEASE), and
 * a driver that dies keeps it: drivers are not restarted.  Badges carry
 * a generation, so a handle from before a release is no good after.
 */
#include <errno.h>
#include <stdio.h>
#include <inix/ipc.h>
#include <inix/pci.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <machine/pio.h>

#define CFG_PORTS   1                   /* handles from init */
#define MEM         2
#define IO_SPACE    3
#define MSI         4

#define CONFIG_ADDRESS 0xcf8
#define CONFIG_DATA    0xcfc

#define MAX_FUNCS   64
#define BADGE_FUNC  2                   /* + index, + generation << 16 */

struct func {
	uint8_t bus, dev, fn;
	uint16_t vendor, device;
	uint8_t class, subclass, progif;
	bool claimed;
	uint32_t gen;                   /* counts the times it was given out */
};

static struct func funcs[MAX_FUNCS];
static int nfuncs;

/* ------------------------------------------------- configuration space */

static void select_reg(const struct func *f, unsigned reg)
{
	outl(CONFIG_ADDRESS, 0x80000000u | (uint32_t)f->bus << 16 | (uint32_t)f->dev << 11 |
			     (uint32_t)f->fn << 8 | (reg & 0xfc));
}

static uint32_t cfg_read(const struct func *f, unsigned reg, unsigned width)
{
	select_reg(f, reg);
	switch (width) {
	case 1:
		return inb(CONFIG_DATA + (reg & 3));
	case 2:
		return inw(CONFIG_DATA + (reg & 2));
	default:
		return inl(CONFIG_DATA);
	}
}

static void cfg_write(const struct func *f, unsigned reg, unsigned width, uint32_t v)
{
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
}

/* Note every function there is (header type 0 only: no bridges). */
static void scan(void)
{
	for (unsigned bus = 0; bus < 256; bus++) {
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
				if ((hdr & 0x7f) == 0)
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

/* Give the first unclaimed function from w[3] on that matches, as a handle in w[3]. */
static long find(int ep, const struct ipc_msg *req, struct ipc_msg *reply)
{
	for (uint64_t i = req->w[3]; i < (uint64_t)nfuncs; i++) {
		struct func *f = &funcs[i];
		if (f->claimed || !matches(f, req->w[0], req->w[1], req->w[2]))
			continue;
		long h = sys_handle_dup(ep, BADGE_FUNC + i + ((uint64_t)++f->gen << 16));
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
	long h = sys_devres_create(io ? IO_SPACE : MEM, base, size);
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

/* Route the function's interrupt to (ep, bits) through MSI. */
static long enable_msi(const struct func *f, int ep, uint64_t bits)
{
	unsigned cap = find_cap(f, PCI_CAP_MSI);
	if (!cap)
		return -ENODEV;

	uint64_t msg[2];
	long r = sys_irq_bind_msi(MSI, ep, bits, msg);
	if (r < 0)
		return r;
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

static long request(int ep, const struct ipc_msg *req, struct ipc_msg *reply)
{
	uint64_t i = (req->badge & 0xffff) - BADGE_FUNC;

	if (req->badge == BADGE_SERVICE)
		return IPC_LABEL(req->tag) == PCI_FIND ? find(ep, req, reply) : -ENOSYS;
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
		return enable_msi(f, req->w[3], req->w[0]);
	case PCI_RELEASE:
		f->claimed = false;
		return 0;
	default:
		return -ENOSYS;
	}
}

int main(void)
{
	struct ipc_msg m = { 0 };
	uint64_t token = 0;

	if (sys_ioport_enable(CFG_PORTS) < 0) {
		printf("pci: no access to the configuration space\n");
		return 1;
	}
	scan();
	int ep = sys_endpoint_create();
	if (ep < 0 || server_announce(ep) < 0)
		return 1;
	for (;;) {
		if (server_reply_recv(token, ep, &m, NULL, 0) < 0) {
			token = 0;
			m = (struct ipc_msg){ 0 };
			continue;
		}
		struct ipc_msg req = m;
		token = req.token;
		m = (struct ipc_msg){ 0 };
		m.w[0] = request(ep, &req, &m);
		if (req.tag & IPC_TAG_HANDLE)
			sys_handle_close(req.w[3]);
	}
}
