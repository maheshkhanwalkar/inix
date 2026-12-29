/*
 * GMBUS: the PCH's I2C controller, on the pins of HDMI's DDC (the
 * display's EDID at 0x50), as Intel's manuals ("GMBUS Controller
 * Programming Interface") and Linux's intel_gmbus.c have it.
 *
 * GMBUS0 picks the pins (the VBT's DDC pin of a port: 5 for DDI B's,
 * 4 C's, 6 D's) and the rate; GMBUS1 starts a cycle: the device's
 * address, a byte count, and whether an index (the register to start
 * at) comes first; the data then come four bytes at a time in GMBUS3,
 * each when GMBUS2 says it is ready.  A STOP cycle ends it.
 */
#include <errno.h>
#include <string.h>
#include <inix/sys.h>
#include "i915.h"
#include "i915reg.h"

/* Wait for one of bits in GMBUS2 (or a NAK): 0, -ENXIO (NAK), -ETIMEDOUT. */
static int gmbus_wait(uint32_t bits)
{
	uint64_t deadline = sys_clock() + 50000000;     /* 50 ms */
	for (;;) {
		uint32_t st = rd(GMBUS2);
		if (st & GMBUS_SATOER)
			return -ENXIO;
		if (st & bits)
			return 0;
		if (sys_clock() > deadline)
			return -ETIMEDOUT;
	}
}

/*
 * After a NAK: the controller cleared, for the next.  The bus must be
 * idle first (as Linux's intel_gmbus.c says): cleared while it is
 * active, it stays so, and the transactions after it fail.
 */
static bool gmbus_idle(void)
{
	uint64_t deadline = sys_clock() + 10000000;     /* 10 ms */
	while (rd(GMBUS2) & GMBUS_ACTIVE)
		if (sys_clock() > deadline)
			return false;
	return true;
}

static void gmbus_reset(void)
{
	/* (Still active, waiting for us: a STOP ends what it was doing.) */
	if (!gmbus_idle()) {
		wr(GMBUS1, GMBUS_SW_RDY | GMBUS_CYCLE_STOP);
		gmbus_idle();
	}
	wr(GMBUS1, GMBUS_SW_CLR_INT);
	wr(GMBUS1, 0);
	wr(GMBUS0, 0);
}

int gmbus_read(int pin, uint8_t addr, uint8_t index, void *buf, size_t len)
{
	uint8_t *out = buf;
	if (len == 0 || len > GMBUS_MAX)
		return -EINVAL;
	if (rd(GMBUS2) & (GMBUS_ACTIVE | GMBUS_SATOER))
		gmbus_reset();                  /* (left so: by us, or the firmware) */
	wr(GMBUS0, GMBUS_RATE_100KHZ | pin);
	wr(GMBUS1, GMBUS_SW_RDY | GMBUS_CYCLE_INDEX | GMBUS_CYCLE_WAIT | GMBUS_INDEX(index) |
		   GMBUS_COUNT(len) | (uint32_t)addr << 1 | GMBUS_READ);
	for (size_t i = 0; i < len; i += 4) {
		int err = gmbus_wait(GMBUS_HW_RDY);
		if (err) {
			gmbus_reset();
			return err;
		}
		uint32_t v = rd(GMBUS3);
		for (size_t j = 0; j < 4 && i + j < len; j++)
			out[i + j] = v >> (8 * j);
	}
	int err = gmbus_wait(GMBUS_HW_WAIT_PHASE);
	wr(GMBUS1, GMBUS_SW_RDY | GMBUS_CYCLE_STOP);
	uint64_t deadline = sys_clock() + 10000000;
	while ((rd(GMBUS2) & GMBUS_ACTIVE) && sys_clock() < deadline)
		;
	wr(GMBUS0, 0);
	if (err)
		gmbus_reset();
	return err ? err : (int)len;
}

int hdmi_edid(int pin, uint8_t *edid, size_t max)
{
	if (max < 128)
		return -EINVAL;
	int n = gmbus_read(pin, 0x50, 0, edid, 128);
	if (n < 0)
		return n;
	size_t len = 128 + (size_t)edid[126] * 128;
	if (len > max)
		len = max - max % 128;
	for (size_t at = 128; at < len; at += 128)
		if ((n = gmbus_read(pin, 0x50, (uint8_t)at, edid + at, 128)) < 0)
			return at;      /* (the first blocks, at least) */
	return len;
}
