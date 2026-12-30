/*
 * <sound/tlv.h>: the type-length-value data of ALSA's control elements
 * (SNDRV_CTL_IOCTL_TLV_READ), with Linux's numbers: a volume's dB
 * scale, a stream's channel map.  Each item is a type, its length in
 * bytes, and that many bytes, in unsigned ints.
 */
#ifndef _SOUND_TLV_H
#define _SOUND_TLV_H

#define SNDRV_CTL_TLVT_CONTAINER        0       /* items, one after another */
#define SNDRV_CTL_TLVT_DB_SCALE         1       /* min, step (0.01 dB) */
#define SNDRV_CTL_TLVT_DB_LINEAR        2
#define SNDRV_CTL_TLVT_DB_RANGE         3
#define SNDRV_CTL_TLVT_DB_MINMAX        4
#define SNDRV_CTL_TLVT_DB_MINMAX_MUTE   5
#define SNDRV_CTL_TLVT_CHMAP_FIXED      0x101
#define SNDRV_CTL_TLVT_CHMAP_VAR        0x102
#define SNDRV_CTL_TLVT_CHMAP_PAIRED     0x103

#define SNDRV_CTL_TLVO_TYPE             0
#define SNDRV_CTL_TLVO_LEN              1
#define SNDRV_CTL_TLVO_DB_SCALE_MIN     2
#define SNDRV_CTL_TLVO_DB_SCALE_MUTE_AND_STEP 3

#define SNDRV_CTL_TLVD_DB_SCALE_MASK    0xffff
#define SNDRV_CTL_TLVD_DB_SCALE_MUTE    0x10000         /* the lowest step is silence */

/* A dB scale: min and step in 0.01 dB. */
#define SNDRV_CTL_TLVD_ITEM(type, ...) \
	(type), SNDRV_CTL_TLVD_LENGTH(__VA_ARGS__), __VA_ARGS__
#define SNDRV_CTL_TLVD_LENGTH(...) \
	((unsigned int)sizeof((const unsigned int[]){ __VA_ARGS__ }))
#define SNDRV_CTL_TLVD_DB_SCALE_ITEM(min, step, mute) \
	SNDRV_CTL_TLVD_ITEM(SNDRV_CTL_TLVT_DB_SCALE, (min), \
			    ((step) & SNDRV_CTL_TLVD_DB_SCALE_MASK) | \
			    ((mute) ? SNDRV_CTL_TLVD_DB_SCALE_MUTE : 0))

#endif
