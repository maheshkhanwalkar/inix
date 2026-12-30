/*
 * DisplayPort's AUX channel: the side channel of each DDI's port, on
 * which the source asks the display things (DisplayPort's spec, 2.7).
 *
 * A transaction is a request of at most 20 bytes, a header and data,
 * and a reply of at most 20: the header is the command (4 bits), the
 * address (20 bits) and the length less one.  Native commands read and
 * write the display's DPCD registers (what the display can do, and how
 * the link is set up); I2C ones carry an I2C bus's, on which the
 * display's EDID is (at 0x50, as on VGA's and HDMI's DDC).  The reply's
 * first byte says ACK, NACK or DEFER (ask again).
 *
 * The DDI's AUX registers (DP_AUX_CH_CTL, DP_AUX_CH_DATA): the request
 * is written to the data registers, four bytes to each, the first in
 * the top byte; then the control register, with its length, starts it;
 * when it is done the reply is in the data registers likewise.
 */
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <inix/sys.h>
#include "i915.h"
#include "i915reg.h"

/* One transaction: the reply's length, or -errno. */
static int xfer(int port, const uint8_t *req, int len, uint8_t *reply, int max)
{
	uint32_t ctl = DP_AUX_CH_CTL(port), data = DP_AUX_CH_DATA(port, 0);
	uint64_t deadline = sys_clock() + 10000000;     /* 10 ms */
	while (rd(ctl) & AUX_SEND_BUSY)
		if (sys_clock() > deadline)
			return -EBUSY;
	for (int i = 0; i < len; i += 4) {
		uint32_t v = 0;
		for (int j = 0; j < 4; j++)
			v |= (uint32_t)(i + j < len ? req[i + j] : 0) << (24 - 8 * j);
		wr(data + i, v);
	}
	wr(ctl, AUX_SEND_BUSY | AUX_DONE | AUX_TIME_OUT_ERROR | AUX_TIME_OUT_MAX |
		AUX_RECEIVE_ERROR | AUX_MESSAGE_SIZE(len) | AUX_FW_SYNC_PULSE(32) |
		AUX_SYNC_PULSE(32));
	uint32_t status;
	deadline = sys_clock() + 10000000;
	while ((status = rd(ctl)) & AUX_SEND_BUSY)
		if (sys_clock() > deadline)
			return -ETIMEDOUT;
	wr(ctl, status | AUX_DONE | AUX_TIME_OUT_ERROR | AUX_RECEIVE_ERROR);     /* (cleared) */
	if (status & AUX_TIME_OUT_ERROR)
		return -ETIMEDOUT;      /* (nobody there) */
	if (status & AUX_RECEIVE_ERROR)
		return -EIO;
	int n = AUX_MESSAGE_SIZE_GOT(status);
	if (n == 0 || n > 20)
		return -EIO;
	if (n > max)
		n = max;
	for (int i = 0; i < n; i += 4) {
		uint32_t v = rd(data + i);
		for (int j = 0; j < 4 && i + j < n; j++)
			reply[i + j] = v >> (24 - 8 * j);
	}
	return n;
}

/*
 * AUX A works in power well 1, but not in a DC state; the others need
 * power well 2 (Linux's AUX domains).
 */
static void aux_power(int port, bool on)
{
	if (port == 0)
		on ? dc_off_get() : dc_off_put();
	else
		on ? pw2_get() : pw2_put();
}

int dp_aux(int port, unsigned cmd, uint32_t addr, void *buf, size_t len)
{
	uint8_t req[20], reply[20];
	bool write = !(cmd & DP_AUX_READ), i2c = !(cmd & DP_AUX_NATIVE);
	if (len > 16)
		return -EINVAL;
	req[0] = cmd << 4 | ((addr >> 16) & 0xf);
	req[1] = addr >> 8;
	req[2] = addr;
	req[3] = len - 1;
	int rlen = len ? 4 : 3;         /* (no length: an I2C address only, to stop) */
	if (write && len) {
		memcpy(req + 4, buf, len);
		rlen += len;
	}
	/* Asked again while it defers (DisplayPort allows it 7 times; more is kind), or on errors. */
	aux_power(port, true);
	int err = -EIO;
	for (int tries = 0; tries < 32; tries++) {
		int n = xfer(port, req, rlen, reply, sizeof(reply));
		if (n < 0) {
			err = n;
			if (n == -ETIMEDOUT && tries >= 4)
				break;
			usleep(400);
			continue;
		}
		unsigned ack = i2c ? (reply[0] >> 6) & 3 : (reply[0] >> 4) & 3;
		if (ack == 2 || (i2c && ((reply[0] >> 4) & 3) == 2)) {
			usleep(500);    /* DEFER (of the AUX, or of the I2C bus behind it) */
			continue;
		}
		if (ack != 0) {
			err = -ENXIO;           /* NACK */
		} else if (write) {
			err = len;
		} else {
			if ((size_t)(n - 1) > len)
				n = len + 1;
			memcpy(buf, reply + 1, n - 1);
			err = n - 1;            /* (an I2C read may give fewer) */
		}
		break;
	}
	aux_power(port, false);
	return err;
}

int dp_dpcd_read(int port, uint32_t addr, void *buf, size_t len)
{
	for (size_t done = 0; done < len;) {
		size_t n = len - done > 16 ? 16 : len - done;
		int r = dp_aux(port, DP_AUX_NATIVE | DP_AUX_READ, addr + done, (uint8_t *)buf + done, n);
		if (r <= 0)
			return r < 0 ? r : -EIO;
		done += r;
	}
	return len;
}

int dp_dpcd_write(int port, uint32_t addr, const void *buf, size_t len)
{
	return dp_aux(port, DP_AUX_NATIVE, addr, (void *)buf, len);
}

/*
 * The EDID, on the I2C bus at 0x50 (VESA's E-DDC): the offset 0
 * written, then read 16 bytes at a time, the bus kept between (MOT,
 * "middle of transaction"), and stopped with an address-only read.  The
 * base block and up to max / 128 - 1 of its extensions (those of the
 * first 256 bytes, which need no segment).  Its length, or -errno.
 */
int dp_edid(int port, uint8_t *edid, size_t max)
{
	uint8_t zero = 0;
	int r = dp_aux(port, DP_AUX_I2C_MOT, 0x50, &zero, 1);
	size_t want = 128, got = 0;
	if (max > 256)
		max = 256;
	while (r >= 0 && got < want) {
		size_t n = want - got > 16 ? 16 : want - got;
		r = dp_aux(port, DP_AUX_I2C_MOT | DP_AUX_READ, 0x50, edid + got, n);
		if (r == 0)
			r = -EIO;               /* (nothing given: none to give) */
		if (r > 0)
			got += r;
		if (got == 128 && edid[126] && max >= 256)
			want = 256;
	}
	dp_aux(port, DP_AUX_READ, 0x50, NULL, 0);       /* (stop) */
	return r < 0 ? r : (int)got;
}
