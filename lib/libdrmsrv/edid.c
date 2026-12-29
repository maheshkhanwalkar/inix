/*
 * EDID: what a display says of itself (VESA's E-EDID, version 1.3 and
 * 1.4, with CTA-861's extension): its modes, its size, its name.
 *
 * The base block (128 bytes): a header, the maker and product, the size
 * in centimetres, the established timings (bits for a few modes of
 * VESA's DMT), eight standard timings (a width, an aspect and a
 * refresh: their timings are DMT's if it has one, else CVT's), and four
 * descriptors of 18 bytes, each a detailed timing (all of a mode, and
 * its size in millimetres) or a string (the name).  The first detailed
 * timing is the preferred mode, the display's own.  A CTA-861
 * extension (a TV's, or an HDMI monitor's) has more detailed timings,
 * and short video descriptors: codes (VICs) of CTA's table of modes.
 * Interlaced modes are left out.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <inix/drmsrv.h>

/* A mode by its numbers: clock (kHz), the horizontal four, the vertical four, flags. */
struct timing {
	uint16_t w, h, refresh;
	uint32_t clock;
	uint16_t hss, hse, ht, vss, vse, vt;
	uint8_t flags;                  /* P: positive syncs */
};
#define PH 1
#define PV 2

/* VESA's DMT, the modes the established and standard timings name. */
static const struct timing dmt[] = {
	{ 640, 480, 60, 25175, 656, 752, 800, 490, 492, 525, 0 },
	{ 640, 480, 75, 31500, 656, 720, 840, 481, 484, 500, 0 },
	{ 800, 600, 60, 40000, 840, 968, 1056, 601, 605, 628, PH | PV },
	{ 800, 600, 75, 49500, 816, 896, 1056, 601, 604, 625, PH | PV },
	{ 1024, 768, 60, 65000, 1048, 1184, 1344, 771, 777, 806, 0 },
	{ 1024, 768, 75, 78750, 1040, 1136, 1312, 769, 772, 800, PH | PV },
	{ 1280, 720, 60, 74250, 1390, 1430, 1650, 725, 730, 750, PH | PV },
	{ 1280, 800, 60, 83500, 1352, 1480, 1680, 803, 809, 831, PV },
	{ 1280, 1024, 60, 108000, 1328, 1440, 1688, 1025, 1028, 1066, PH | PV },
	{ 1280, 1024, 75, 135000, 1296, 1440, 1688, 1025, 1028, 1066, PH | PV },
	{ 1366, 768, 60, 85500, 1436, 1579, 1792, 771, 774, 798, PH | PV },
	{ 1440, 900, 60, 106500, 1520, 1672, 1904, 903, 909, 934, PV },
	{ 1600, 900, 60, 108000, 1624, 1704, 1800, 901, 904, 1000, PH | PV },
	{ 1680, 1050, 60, 146250, 1784, 1960, 2240, 1053, 1059, 1089, PV },
	{ 1920, 1080, 60, 148500, 2008, 2052, 2200, 1084, 1089, 1125, PH | PV },
	{ 1920, 1200, 60, 154000, 1968, 2000, 2080, 1203, 1209, 1235, PH },
};

/* CTA-861's modes, by their codes (VICs): those of TVs and HDMI monitors. */
static const struct { uint8_t vic; struct timing t; } cta[] = {
	{ 1, { 640, 480, 60, 25175, 656, 752, 800, 490, 492, 525, 0 } },
	{ 2, { 720, 480, 60, 27000, 736, 798, 858, 489, 495, 525, 0 } },
	{ 3, { 720, 480, 60, 27000, 736, 798, 858, 489, 495, 525, 0 } },
	{ 4, { 1280, 720, 60, 74250, 1390, 1430, 1650, 725, 730, 750, PH | PV } },
	{ 16, { 1920, 1080, 60, 148500, 2008, 2052, 2200, 1084, 1089, 1125, PH | PV } },
	{ 17, { 720, 576, 50, 27000, 732, 796, 864, 581, 586, 625, 0 } },
	{ 18, { 720, 576, 50, 27000, 732, 796, 864, 581, 586, 625, 0 } },
	{ 19, { 1280, 720, 50, 74250, 1720, 1760, 1980, 725, 730, 750, PH | PV } },
	{ 31, { 1920, 1080, 50, 148500, 2448, 2492, 2640, 1084, 1089, 1125, PH | PV } },
	{ 32, { 1920, 1080, 24, 74250, 2558, 2602, 2750, 1084, 1089, 1125, PH | PV } },
	{ 33, { 1920, 1080, 25, 74250, 2448, 2492, 2640, 1084, 1089, 1125, PH | PV } },
	{ 34, { 1920, 1080, 30, 74250, 2008, 2052, 2200, 1084, 1089, 1125, PH | PV } },
	{ 93, { 3840, 2160, 24, 297000, 5116, 5204, 5500, 2168, 2178, 2250, PH | PV } },
	{ 94, { 3840, 2160, 25, 297000, 4896, 4984, 5280, 2168, 2178, 2250, PH | PV } },
	{ 95, { 3840, 2160, 30, 297000, 4016, 4104, 4400, 2168, 2178, 2250, PH | PV } },
	{ 96, { 3840, 2160, 50, 594000, 4896, 4984, 5280, 2168, 2178, 2250, PH | PV } },
	{ 97, { 3840, 2160, 60, 594000, 4016, 4104, 4400, 2168, 2178, 2250, PH | PV } },
};

static void set_refresh(struct drm_mode_modeinfo *m)
{
	uint64_t frame = (uint64_t)m->htotal * m->vtotal;
	m->vrefresh = frame ? (uint32_t)(((uint64_t)m->clock * 1000 + frame / 2) / frame) : 0;
	snprintf(m->name, sizeof(m->name), "%ux%u", m->hdisplay, m->vdisplay);
}

static void from_timing(struct drm_mode_modeinfo *m, const struct timing *t)
{
	*m = (struct drm_mode_modeinfo){
		.clock = t->clock,
		.hdisplay = t->w, .hsync_start = t->hss, .hsync_end = t->hse, .htotal = t->ht,
		.vdisplay = t->h, .vsync_start = t->vss, .vsync_end = t->vse, .vtotal = t->vt,
		.flags = (t->flags & PH ? DRM_MODE_FLAG_PHSYNC : DRM_MODE_FLAG_NHSYNC) |
			 (t->flags & PV ? DRM_MODE_FLAG_PVSYNC : DRM_MODE_FLAG_NVSYNC),
		.type = DRM_MODE_TYPE_DRIVER,
	};
	set_refresh(m);
}

/* Add m, unless it is there (the same timings): false if there is no room. */
static bool add(struct drm_edid *e, const struct drm_mode_modeinfo *m)
{
	for (unsigned i = 0; i < e->nmodes; i++) {
		const struct drm_mode_modeinfo *o = &e->modes[i];
		if (o->clock == m->clock && o->hdisplay == m->hdisplay &&
		    o->vdisplay == m->vdisplay && o->htotal == m->htotal && o->vtotal == m->vtotal)
			return true;
	}
	if (e->nmodes == DRM_MAX_MODES)
		return false;
	e->modes[e->nmodes++] = *m;
	return true;
}

static void add_timing(struct drm_edid *e, const struct timing *t)
{
	struct drm_mode_modeinfo m;
	from_timing(&m, t);
	add(e, &m);
}

/* A mode of w by h at refresh Hz: DMT's, else CVT's (reduced blanking). */
static void add_size(struct drm_edid *e, uint32_t w, uint32_t h, uint32_t refresh)
{
	for (size_t i = 0; i < sizeof(dmt) / sizeof(dmt[0]); i++)
		if (dmt[i].w == w && dmt[i].h == h && dmt[i].refresh == refresh) {
			add_timing(e, &dmt[i]);
			return;
		}
	struct drm_mode_modeinfo m;
	drm_mode_make(&m, w, h, refresh);
	m.type = DRM_MODE_TYPE_DRIVER;
	add(e, &m);
}

/* A detailed timing descriptor (18 bytes): false if it is not one (a string, say). */
static bool detailed(struct drm_edid *e, const uint8_t *d, bool preferred)
{
	uint32_t clock = (d[0] | d[1] << 8) * 10;
	if (clock == 0)
		return false;
	uint32_t ha = d[2] | (d[4] >> 4) << 8, hb = d[3] | (d[4] & 0xf) << 8;
	uint32_t va = d[5] | (d[7] >> 4) << 8, vb = d[6] | (d[7] & 0xf) << 8;
	uint32_t hso = d[8] | ((d[11] >> 6) & 3) << 8, hsw = d[9] | ((d[11] >> 4) & 3) << 8;
	uint32_t vso = (d[10] >> 4) | ((d[11] >> 2) & 3) << 4, vsw = (d[10] & 0xf) | (d[11] & 3) << 4;
	if (d[17] & 0x80 || !ha || !va)
		return true;            /* (interlaced: left out) */
	struct drm_mode_modeinfo m = {
		.clock = clock,
		.hdisplay = ha, .hsync_start = ha + hso, .hsync_end = ha + hso + hsw, .htotal = ha + hb,
		.vdisplay = va, .vsync_start = va + vso, .vsync_end = va + vso + vsw, .vtotal = va + vb,
		.type = DRM_MODE_TYPE_DRIVER | (preferred ? DRM_MODE_TYPE_PREFERRED : 0),
	};
	/* (Digital separate syncs give their polarities; the others, negative.) */
	bool separate = (d[17] & 0x18) == 0x18;
	m.flags = (separate && (d[17] & 0x02) ? DRM_MODE_FLAG_PHSYNC : DRM_MODE_FLAG_NHSYNC) |
		  (separate && (d[17] & 0x04) ? DRM_MODE_FLAG_PVSYNC : DRM_MODE_FLAG_NVSYNC);
	set_refresh(&m);
	add(e, &m);
	if (preferred) {
		e->mm_width = d[12] | (d[14] >> 4) << 8;
		e->mm_height = d[13] | (d[14] & 0xf) << 8;
	}
	return true;
}

/* A descriptor that is a string: the name's (0xfc), its 13 characters to the newline. */
static void descriptor(struct drm_edid *e, const uint8_t *d)
{
	if (d[3] != 0xfc)
		return;
	size_t n = 0;
	while (n < 13 && d[5 + n] != '\n')
		n++;
	while (n > 0 && d[5 + n - 1] == ' ')
		n--;
	memcpy(e->name, d + 5, n);
	e->name[n] = '\0';
}

/* The established timings' bits (bytes 35 and 36), for the modes DMT has. */
static const struct { uint8_t byte, bit; uint16_t w, h, refresh; } established[] = {
	{ 35, 5, 640, 480, 60 }, { 35, 2, 640, 480, 75 }, { 35, 0, 800, 600, 60 },
	{ 36, 6, 800, 600, 75 }, { 36, 3, 1024, 768, 60 }, { 36, 1, 1024, 768, 75 },
	{ 36, 0, 1280, 1024, 75 },
};

/* A CTA-861 extension: its detailed timings, and its codes' modes. */
static void cta_block(struct drm_edid *e, const uint8_t *b)
{
	uint8_t dtds = b[2];
	if (b[1] >= 3 && dtds >= 4) {
		/* Data blocks, [4, dtds): a tag (7:5) and a length (4:0) each; 2 is video's. */
		for (unsigned i = 4; i < dtds && i < 127; i += 1 + (b[i] & 0x1f)) {
			if (b[i] >> 5 != 2)
				continue;
			for (unsigned j = 1; j <= (b[i] & 0x1fu) && i + j < dtds; j++) {
				uint8_t vic = b[i + j];
				if (vic >= 129 && vic <= 192)
					vic &= 0x7f;            /* (the native bit, of a code below 65) */
				for (size_t k = 0; k < sizeof(cta) / sizeof(cta[0]); k++)
					if (cta[k].vic == vic)
						add_timing(e, &cta[k].t);
			}
		}
	}
	for (unsigned off = dtds; dtds >= 4 && off + 18 <= 127; off += 18)
		if (!detailed(e, b + off, false))
			break;                  /* (the rest is padding) */
}

static int cmp_modes(const struct drm_mode_modeinfo *a, const struct drm_mode_modeinfo *b)
{
	bool pa = a->type & DRM_MODE_TYPE_PREFERRED, pb = b->type & DRM_MODE_TYPE_PREFERRED;
	if (pa != pb)
		return pa ? -1 : 1;
	uint64_t sa = (uint64_t)a->hdisplay * a->vdisplay, sb = (uint64_t)b->hdisplay * b->vdisplay;
	if (sa != sb)
		return sa > sb ? -1 : 1;
	if (a->vrefresh != b->vrefresh)
		return a->vrefresh > b->vrefresh ? -1 : 1;
	return 0;
}

int drm_edid_parse(const void *edid, size_t len, struct drm_edid *e)
{
	static const uint8_t header[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
	const uint8_t *b = edid;
	memset(e, 0, sizeof(*e));
	if (len < 128 || memcmp(b, header, 8) != 0 || b[18] != 1)
		return -EINVAL;
	uint8_t sum = 0;
	for (int i = 0; i < 128; i++)
		sum += b[i];
	if (sum != 0)
		return -EINVAL;

	/* The maker: three letters, five bits each ('A' is 1); the product's code. */
	uint16_t mfg = b[8] << 8 | b[9];
	e->maker[0] = '@' + ((mfg >> 10) & 0x1f);
	e->maker[1] = '@' + ((mfg >> 5) & 0x1f);
	e->maker[2] = '@' + (mfg & 0x1f);
	e->product = b[10] | b[11] << 8;
	e->mm_width = b[21] * 10;       /* (the detailed timing's, if it has one) */
	e->mm_height = b[22] * 10;

	for (int i = 0; i < 4; i++) {
		const uint8_t *d = b + 54 + i * 18;
		if (!detailed(e, d, i == 0))
			descriptor(e, d);
	}
	for (size_t i = 0; i < sizeof(established) / sizeof(established[0]); i++)
		if (b[established[i].byte] & (1u << established[i].bit))
			add_size(e, established[i].w, established[i].h, established[i].refresh);
	for (int i = 0; i < 8; i++) {
		uint8_t x = b[38 + i * 2], a = b[39 + i * 2];
		if (x <= 1)
			continue;                       /* (unused: 1, 1) */
		uint32_t w = (x + 31) * 8, h;
		switch (a >> 6) {
		case 0: h = b[19] >= 3 ? w * 10 / 16 : w; break;       /* 16:10 (1:1 before 1.3) */
		case 1: h = w * 3 / 4; break;
		case 2: h = w * 4 / 5; break;
		default: h = w * 9 / 16; break;
		}
		add_size(e, w, h, (a & 0x3f) + 60);
	}
	for (unsigned x = 1; x <= b[126] && (x + 1) * 128 <= len; x++)
		if (b[x * 128] == 0x02)
			cta_block(e, b + x * 128);

	/* The preferred first, then the biggest, then the fastest. */
	for (unsigned i = 1; i < e->nmodes; i++)
		for (unsigned j = i; j > 0 && cmp_modes(&e->modes[j], &e->modes[j - 1]) < 0; j--) {
			struct drm_mode_modeinfo t = e->modes[j];
			e->modes[j] = e->modes[j - 1];
			e->modes[j - 1] = t;
		}
	return e->nmodes ? 0 : -EINVAL;
}
