/*
 * <sound/asound.h>: ALSA's interface to sound cards, with Linux's
 * numbers and layouts (64-bit), as alsa-lib uses them: the control
 * device (/dev/snd/controlCn: the card, its mixer's elements and their
 * events) and the PCM devices (/dev/snd/pcmCnDmp and ...c: playing and
 * recording).  On Inix a sound driver (drivers/hda) serves them; their
 * ioctls go to it as <inix/ioctl.h> says.  Neither the timer, hwdep nor
 * raw MIDI devices are here: no driver of ours has them.
 */
#ifndef _SOUND_ASOUND_H
#define _SOUND_ASOUND_H

#include <time.h>
#include <asm/ioctl.h>
#include <linux/types.h>

#define SNDRV_PROTOCOL_VERSION(major, minor, subminor) \
	(((major) << 16) | ((minor) << 8) | (subminor))
#define SNDRV_PROTOCOL_MAJOR(v)         (((v) >> 16) & 0xffff)
#define SNDRV_PROTOCOL_MINOR(v)         (((v) >> 8) & 0xff)
#define SNDRV_PROTOCOL_MICRO(v)         ((v) & 0xff)
#define SNDRV_PROTOCOL_INCOMPATIBLE(kv, uv) \
	(SNDRV_PROTOCOL_MAJOR(kv) != SNDRV_PROTOCOL_MAJOR(uv) || \
	 (SNDRV_PROTOCOL_MAJOR(kv) == SNDRV_PROTOCOL_MAJOR(uv) && \
	  SNDRV_PROTOCOL_MINOR(kv) != SNDRV_PROTOCOL_MINOR(uv)))

/* IEC 958 (S/PDIF) channel status, as a control element's value may be. */
struct snd_aes_iec958 {
	unsigned char status[24];
	unsigned char subcode[147];
	unsigned char pad;
	unsigned char dig_subframe[4];
};

/* ------------------------------------------------------------ PCM */

#define SNDRV_PCM_VERSION               SNDRV_PROTOCOL_VERSION(2, 0, 15)

typedef unsigned long snd_pcm_uframes_t;
typedef signed long snd_pcm_sframes_t;

enum {
	SNDRV_PCM_CLASS_GENERIC = 0,
	SNDRV_PCM_CLASS_MULTI,
	SNDRV_PCM_CLASS_MODEM,
	SNDRV_PCM_CLASS_DIGITIZER,
	SNDRV_PCM_CLASS_LAST = SNDRV_PCM_CLASS_DIGITIZER,
};

enum {
	SNDRV_PCM_SUBCLASS_GENERIC_MIX = 0,
	SNDRV_PCM_SUBCLASS_MULTI_MIX,
	SNDRV_PCM_SUBCLASS_LAST = SNDRV_PCM_SUBCLASS_MULTI_MIX,
};

enum {
	SNDRV_PCM_STREAM_PLAYBACK = 0,
	SNDRV_PCM_STREAM_CAPTURE,
	SNDRV_PCM_STREAM_LAST = SNDRV_PCM_STREAM_CAPTURE,
};

typedef int snd_pcm_access_t;
#define SNDRV_PCM_ACCESS_MMAP_INTERLEAVED       ((snd_pcm_access_t)0)
#define SNDRV_PCM_ACCESS_MMAP_NONINTERLEAVED    ((snd_pcm_access_t)1)
#define SNDRV_PCM_ACCESS_MMAP_COMPLEX           ((snd_pcm_access_t)2)
#define SNDRV_PCM_ACCESS_RW_INTERLEAVED         ((snd_pcm_access_t)3)
#define SNDRV_PCM_ACCESS_RW_NONINTERLEAVED      ((snd_pcm_access_t)4)
#define SNDRV_PCM_ACCESS_LAST                   SNDRV_PCM_ACCESS_RW_NONINTERLEAVED

typedef int snd_pcm_format_t;
#define SNDRV_PCM_FORMAT_S8                     ((snd_pcm_format_t)0)
#define SNDRV_PCM_FORMAT_U8                     ((snd_pcm_format_t)1)
#define SNDRV_PCM_FORMAT_S16_LE                 ((snd_pcm_format_t)2)
#define SNDRV_PCM_FORMAT_S16_BE                 ((snd_pcm_format_t)3)
#define SNDRV_PCM_FORMAT_U16_LE                 ((snd_pcm_format_t)4)
#define SNDRV_PCM_FORMAT_U16_BE                 ((snd_pcm_format_t)5)
#define SNDRV_PCM_FORMAT_S24_LE                 ((snd_pcm_format_t)6)   /* low 3 bytes of 4 */
#define SNDRV_PCM_FORMAT_S24_BE                 ((snd_pcm_format_t)7)
#define SNDRV_PCM_FORMAT_U24_LE                 ((snd_pcm_format_t)8)
#define SNDRV_PCM_FORMAT_U24_BE                 ((snd_pcm_format_t)9)
#define SNDRV_PCM_FORMAT_S32_LE                 ((snd_pcm_format_t)10)
#define SNDRV_PCM_FORMAT_S32_BE                 ((snd_pcm_format_t)11)
#define SNDRV_PCM_FORMAT_U32_LE                 ((snd_pcm_format_t)12)
#define SNDRV_PCM_FORMAT_U32_BE                 ((snd_pcm_format_t)13)
#define SNDRV_PCM_FORMAT_FLOAT_LE               ((snd_pcm_format_t)14)
#define SNDRV_PCM_FORMAT_FLOAT_BE               ((snd_pcm_format_t)15)
#define SNDRV_PCM_FORMAT_FLOAT64_LE             ((snd_pcm_format_t)16)
#define SNDRV_PCM_FORMAT_FLOAT64_BE             ((snd_pcm_format_t)17)
#define SNDRV_PCM_FORMAT_IEC958_SUBFRAME_LE     ((snd_pcm_format_t)18)
#define SNDRV_PCM_FORMAT_IEC958_SUBFRAME_BE     ((snd_pcm_format_t)19)
#define SNDRV_PCM_FORMAT_MU_LAW                 ((snd_pcm_format_t)20)
#define SNDRV_PCM_FORMAT_A_LAW                  ((snd_pcm_format_t)21)
#define SNDRV_PCM_FORMAT_IMA_ADPCM              ((snd_pcm_format_t)22)
#define SNDRV_PCM_FORMAT_MPEG                   ((snd_pcm_format_t)23)
#define SNDRV_PCM_FORMAT_GSM                    ((snd_pcm_format_t)24)
#define SNDRV_PCM_FORMAT_S20_LE                 ((snd_pcm_format_t)25)  /* low 20 bits of 32 */
#define SNDRV_PCM_FORMAT_S20_BE                 ((snd_pcm_format_t)26)
#define SNDRV_PCM_FORMAT_U20_LE                 ((snd_pcm_format_t)27)
#define SNDRV_PCM_FORMAT_U20_BE                 ((snd_pcm_format_t)28)
#define SNDRV_PCM_FORMAT_SPECIAL                ((snd_pcm_format_t)31)
#define SNDRV_PCM_FORMAT_S24_3LE                ((snd_pcm_format_t)32)  /* in 3 bytes */
#define SNDRV_PCM_FORMAT_S24_3BE                ((snd_pcm_format_t)33)
#define SNDRV_PCM_FORMAT_U24_3LE                ((snd_pcm_format_t)34)
#define SNDRV_PCM_FORMAT_U24_3BE                ((snd_pcm_format_t)35)
#define SNDRV_PCM_FORMAT_S20_3LE                ((snd_pcm_format_t)36)
#define SNDRV_PCM_FORMAT_S20_3BE                ((snd_pcm_format_t)37)
#define SNDRV_PCM_FORMAT_U20_3LE                ((snd_pcm_format_t)38)
#define SNDRV_PCM_FORMAT_U20_3BE                ((snd_pcm_format_t)39)
#define SNDRV_PCM_FORMAT_S18_3LE                ((snd_pcm_format_t)40)
#define SNDRV_PCM_FORMAT_S18_3BE                ((snd_pcm_format_t)41)
#define SNDRV_PCM_FORMAT_U18_3LE                ((snd_pcm_format_t)42)
#define SNDRV_PCM_FORMAT_U18_3BE                ((snd_pcm_format_t)43)
#define SNDRV_PCM_FORMAT_G723_24                ((snd_pcm_format_t)44)
#define SNDRV_PCM_FORMAT_G723_24_1B             ((snd_pcm_format_t)45)
#define SNDRV_PCM_FORMAT_G723_40                ((snd_pcm_format_t)46)
#define SNDRV_PCM_FORMAT_G723_40_1B             ((snd_pcm_format_t)47)
#define SNDRV_PCM_FORMAT_DSD_U8                 ((snd_pcm_format_t)48)
#define SNDRV_PCM_FORMAT_DSD_U16_LE             ((snd_pcm_format_t)49)
#define SNDRV_PCM_FORMAT_DSD_U32_LE             ((snd_pcm_format_t)50)
#define SNDRV_PCM_FORMAT_DSD_U16_BE             ((snd_pcm_format_t)51)
#define SNDRV_PCM_FORMAT_DSD_U32_BE             ((snd_pcm_format_t)52)
#define SNDRV_PCM_FORMAT_LAST                   SNDRV_PCM_FORMAT_DSD_U32_BE
#define SNDRV_PCM_FORMAT_FIRST                  SNDRV_PCM_FORMAT_S8

typedef int snd_pcm_subformat_t;
#define SNDRV_PCM_SUBFORMAT_STD                 ((snd_pcm_subformat_t)0)
#define SNDRV_PCM_SUBFORMAT_LAST                SNDRV_PCM_SUBFORMAT_STD

/* What a stream can do (hw_params' info). */
#define SNDRV_PCM_INFO_MMAP                     0x00000001
#define SNDRV_PCM_INFO_MMAP_VALID               0x00000002
#define SNDRV_PCM_INFO_DOUBLE                   0x00000004
#define SNDRV_PCM_INFO_BATCH                    0x00000010
#define SNDRV_PCM_INFO_SYNC_APPLPTR             0x00000020
#define SNDRV_PCM_INFO_PERFECT_DRAIN            0x00000040
#define SNDRV_PCM_INFO_INTERLEAVED              0x00000100
#define SNDRV_PCM_INFO_NONINTERLEAVED           0x00000200
#define SNDRV_PCM_INFO_COMPLEX                  0x00000400
#define SNDRV_PCM_INFO_BLOCK_TRANSFER           0x00010000
#define SNDRV_PCM_INFO_OVERRANGE                0x00020000
#define SNDRV_PCM_INFO_RESUME                   0x00040000
#define SNDRV_PCM_INFO_PAUSE                    0x00080000
#define SNDRV_PCM_INFO_HALF_DUPLEX              0x00100000
#define SNDRV_PCM_INFO_JOINT_DUPLEX             0x00200000
#define SNDRV_PCM_INFO_SYNC_START               0x00400000
#define SNDRV_PCM_INFO_NO_PERIOD_WAKEUP         0x00800000
#define SNDRV_PCM_INFO_HAS_WALL_CLOCK           0x01000000
#define SNDRV_PCM_INFO_HAS_LINK_ATIME           0x01000000
#define SNDRV_PCM_INFO_HAS_LINK_ABSOLUTE_ATIME  0x02000000
#define SNDRV_PCM_INFO_HAS_LINK_ESTIMATED_ATIME 0x04000000
#define SNDRV_PCM_INFO_HAS_LINK_SYNCHRONIZED_ATIME 0x08000000
#define SNDRV_PCM_INFO_EXPLICIT_SYNC            0x10000000
#define SNDRV_PCM_INFO_NO_REWINDS               0x20000000
#define SNDRV_PCM_INFO_DRAIN_TRIGGER            0x40000000
#define SNDRV_PCM_INFO_FIFO_IN_FRAMES           0x80000000

typedef int snd_pcm_state_t;
#define SNDRV_PCM_STATE_OPEN                    ((snd_pcm_state_t)0)
#define SNDRV_PCM_STATE_SETUP                   ((snd_pcm_state_t)1)
#define SNDRV_PCM_STATE_PREPARED                ((snd_pcm_state_t)2)
#define SNDRV_PCM_STATE_RUNNING                 ((snd_pcm_state_t)3)
#define SNDRV_PCM_STATE_XRUN                    ((snd_pcm_state_t)4)
#define SNDRV_PCM_STATE_DRAINING                ((snd_pcm_state_t)5)
#define SNDRV_PCM_STATE_PAUSED                  ((snd_pcm_state_t)6)
#define SNDRV_PCM_STATE_SUSPENDED               ((snd_pcm_state_t)7)
#define SNDRV_PCM_STATE_DISCONNECTED            ((snd_pcm_state_t)8)
#define SNDRV_PCM_STATE_LAST                    SNDRV_PCM_STATE_DISCONNECTED

/* mmap's offsets: the samples, and the status and control pages (none here: SYNC_PTR instead). */
#define SNDRV_PCM_MMAP_OFFSET_DATA              0x00000000
#define SNDRV_PCM_MMAP_OFFSET_STATUS_OLD        0x80000000
#define SNDRV_PCM_MMAP_OFFSET_CONTROL_OLD       0x81000000
#define SNDRV_PCM_MMAP_OFFSET_STATUS_NEW        0x82000000
#define SNDRV_PCM_MMAP_OFFSET_CONTROL_NEW       0x83000000
#define SNDRV_PCM_MMAP_OFFSET_STATUS            SNDRV_PCM_MMAP_OFFSET_STATUS_NEW
#define SNDRV_PCM_MMAP_OFFSET_CONTROL           SNDRV_PCM_MMAP_OFFSET_CONTROL_NEW

union snd_pcm_sync_id {
	unsigned char id[16];
	unsigned short id16[8];
	unsigned int id32[4];
};

struct snd_pcm_info {
	unsigned int device;
	unsigned int subdevice;
	int stream;                     /* SNDRV_PCM_STREAM_* */
	int card;
	unsigned char id[64];
	unsigned char name[80];
	unsigned char subname[32];
	int dev_class;                  /* SNDRV_PCM_CLASS_* */
	int dev_subclass;
	unsigned int subdevices_count;
	unsigned int subdevices_avail;
	union snd_pcm_sync_id sync;
	unsigned char reserved[64];
};

/*
 * A stream's hardware parameters, which the program and the driver
 * narrow together (HW_REFINE) until each is one value (HW_PARAMS):
 * masks of the accesses, formats and subformats, and intervals of the
 * rest.
 */
typedef int snd_pcm_hw_param_t;
#define SNDRV_PCM_HW_PARAM_ACCESS               0
#define SNDRV_PCM_HW_PARAM_FORMAT               1
#define SNDRV_PCM_HW_PARAM_SUBFORMAT            2
#define SNDRV_PCM_HW_PARAM_FIRST_MASK           SNDRV_PCM_HW_PARAM_ACCESS
#define SNDRV_PCM_HW_PARAM_LAST_MASK            SNDRV_PCM_HW_PARAM_SUBFORMAT
#define SNDRV_PCM_HW_PARAM_SAMPLE_BITS          8
#define SNDRV_PCM_HW_PARAM_FRAME_BITS           9
#define SNDRV_PCM_HW_PARAM_CHANNELS             10
#define SNDRV_PCM_HW_PARAM_RATE                 11
#define SNDRV_PCM_HW_PARAM_PERIOD_TIME          12      /* us */
#define SNDRV_PCM_HW_PARAM_PERIOD_SIZE          13      /* frames */
#define SNDRV_PCM_HW_PARAM_PERIOD_BYTES         14
#define SNDRV_PCM_HW_PARAM_PERIODS              15
#define SNDRV_PCM_HW_PARAM_BUFFER_TIME          16      /* us */
#define SNDRV_PCM_HW_PARAM_BUFFER_SIZE          17      /* frames */
#define SNDRV_PCM_HW_PARAM_BUFFER_BYTES         18
#define SNDRV_PCM_HW_PARAM_TICK_TIME            19      /* us */
#define SNDRV_PCM_HW_PARAM_FIRST_INTERVAL       SNDRV_PCM_HW_PARAM_SAMPLE_BITS
#define SNDRV_PCM_HW_PARAM_LAST_INTERVAL        SNDRV_PCM_HW_PARAM_TICK_TIME

#define SNDRV_PCM_HW_PARAMS_NORESAMPLE          (1 << 0)
#define SNDRV_PCM_HW_PARAMS_EXPORT_BUFFER       (1 << 1)
#define SNDRV_PCM_HW_PARAMS_NO_PERIOD_WAKEUP    (1 << 2)
#define SNDRV_PCM_HW_PARAMS_NO_DRAIN_SILENCE    (1 << 3)

struct snd_interval {
	unsigned int min, max;
	unsigned int openmin:1, openmax:1, integer:1, empty:1;
};

#define SNDRV_MASK_MAX 256

struct snd_mask {
	__u32 bits[(SNDRV_MASK_MAX + 31) / 32];
};

struct snd_pcm_hw_params {
	unsigned int flags;             /* SNDRV_PCM_HW_PARAMS_* */
	struct snd_mask masks[SNDRV_PCM_HW_PARAM_LAST_MASK - SNDRV_PCM_HW_PARAM_FIRST_MASK + 1];
	struct snd_mask mres[5];
	struct snd_interval intervals[SNDRV_PCM_HW_PARAM_LAST_INTERVAL -
				      SNDRV_PCM_HW_PARAM_FIRST_INTERVAL + 1];
	struct snd_interval ires[9];
	unsigned int rmask;             /* those to refine */
	unsigned int cmask;             /* those changed */
	unsigned int info;              /* SNDRV_PCM_INFO_* */
	unsigned int msbits;            /* significant bits of a sample */
	unsigned int rate_num, rate_den;
	snd_pcm_uframes_t fifo_size;
	unsigned char sync[16];
	unsigned char reserved[48];
};

enum {
	SNDRV_PCM_TSTAMP_NONE = 0,
	SNDRV_PCM_TSTAMP_ENABLE,
	SNDRV_PCM_TSTAMP_LAST = SNDRV_PCM_TSTAMP_ENABLE,
};

enum {
	SNDRV_PCM_TSTAMP_TYPE_GETTIMEOFDAY = 0,
	SNDRV_PCM_TSTAMP_TYPE_MONOTONIC,
	SNDRV_PCM_TSTAMP_TYPE_MONOTONIC_RAW,
	SNDRV_PCM_TSTAMP_TYPE_LAST = SNDRV_PCM_TSTAMP_TYPE_MONOTONIC_RAW,
};

struct snd_pcm_sw_params {
	int tstamp_mode;                /* SNDRV_PCM_TSTAMP_* */
	unsigned int period_step;
	unsigned int sleep_min;
	snd_pcm_uframes_t avail_min;    /* ready (poll) with this much room or data */
	snd_pcm_uframes_t xfer_align;
	snd_pcm_uframes_t start_threshold;
	snd_pcm_uframes_t stop_threshold;
	snd_pcm_uframes_t silence_threshold;
	snd_pcm_uframes_t silence_size;
	snd_pcm_uframes_t boundary;     /* where the pointers wrap */
	unsigned int proto;             /* the program's protocol version */
	unsigned int tstamp_type;       /* SNDRV_PCM_TSTAMP_TYPE_* */
	unsigned char reserved[56];
};

struct snd_pcm_channel_info {
	unsigned int channel;
	__kernel_off_t offset;          /* of its samples, in the mmapped buffer */
	unsigned int first;             /* bits */
	unsigned int step;              /* bits */
};

enum {
	SNDRV_PCM_AUDIO_TSTAMP_TYPE_COMPAT = 0,
	SNDRV_PCM_AUDIO_TSTAMP_TYPE_DEFAULT = 1,
	SNDRV_PCM_AUDIO_TSTAMP_TYPE_LINK = 2,
	SNDRV_PCM_AUDIO_TSTAMP_TYPE_LINK_ABSOLUTE = 3,
	SNDRV_PCM_AUDIO_TSTAMP_TYPE_LINK_ESTIMATED = 4,
	SNDRV_PCM_AUDIO_TSTAMP_TYPE_LINK_SYNCHRONIZED = 5,
	SNDRV_PCM_AUDIO_TSTAMP_TYPE_LAST = SNDRV_PCM_AUDIO_TSTAMP_TYPE_LINK_SYNCHRONIZED,
};

struct snd_pcm_status {
	snd_pcm_state_t state;
	struct timespec trigger_tstamp;
	struct timespec tstamp;
	snd_pcm_uframes_t appl_ptr;     /* the program's position */
	snd_pcm_uframes_t hw_ptr;       /* the hardware's */
	snd_pcm_sframes_t delay;        /* until a sample written now is heard */
	snd_pcm_uframes_t avail;
	snd_pcm_uframes_t avail_max;
	snd_pcm_uframes_t overrange;
	snd_pcm_state_t suspended_state;
	__u32 audio_tstamp_data;
	struct timespec audio_tstamp;
	struct timespec driver_tstamp;
	__u32 audio_tstamp_accuracy;
	unsigned char reserved[52 - 2 * sizeof(struct timespec)];
};

struct snd_pcm_mmap_status {
	snd_pcm_state_t state;
	int pad1;
	snd_pcm_uframes_t hw_ptr;
	struct timespec tstamp;
	snd_pcm_state_t suspended_state;
	struct timespec audio_tstamp;
};

struct snd_pcm_mmap_control {
	snd_pcm_uframes_t appl_ptr;
	snd_pcm_uframes_t avail_min;
};

#define SNDRV_PCM_SYNC_PTR_HWSYNC       (1 << 0)        /* the hardware's position, now */
#define SNDRV_PCM_SYNC_PTR_APPL         (1 << 1)        /* get appl_ptr (else set it) */
#define SNDRV_PCM_SYNC_PTR_AVAIL_MIN    (1 << 2)        /* get avail_min (else set it) */

struct snd_pcm_sync_ptr {
	unsigned int flags;
	union {
		struct snd_pcm_mmap_status status;
		unsigned char reserved[64];
	} s;
	union {
		struct snd_pcm_mmap_control control;
		unsigned char reserved[64];
	} c;
};

struct snd_xferi {
	snd_pcm_sframes_t result;
	void *buf;
	snd_pcm_uframes_t frames;
};

struct snd_xfern {
	snd_pcm_sframes_t result;
	void **bufs;
	snd_pcm_uframes_t frames;
};

#define SNDRV_PCM_IOCTL_PVERSION        _IOR('A', 0x00, int)
#define SNDRV_PCM_IOCTL_INFO            _IOR('A', 0x01, struct snd_pcm_info)
#define SNDRV_PCM_IOCTL_TSTAMP          _IOW('A', 0x02, int)
#define SNDRV_PCM_IOCTL_TTSTAMP         _IOW('A', 0x03, int)
#define SNDRV_PCM_IOCTL_USER_PVERSION   _IOW('A', 0x04, int)
#define SNDRV_PCM_IOCTL_HW_REFINE       _IOWR('A', 0x10, struct snd_pcm_hw_params)
#define SNDRV_PCM_IOCTL_HW_PARAMS       _IOWR('A', 0x11, struct snd_pcm_hw_params)
#define SNDRV_PCM_IOCTL_HW_FREE         _IO('A', 0x12)
#define SNDRV_PCM_IOCTL_SW_PARAMS       _IOWR('A', 0x13, struct snd_pcm_sw_params)
#define SNDRV_PCM_IOCTL_STATUS          _IOR('A', 0x20, struct snd_pcm_status)
#define SNDRV_PCM_IOCTL_DELAY           _IOR('A', 0x21, snd_pcm_sframes_t)
#define SNDRV_PCM_IOCTL_HWSYNC          _IO('A', 0x22)
#define SNDRV_PCM_IOCTL_SYNC_PTR        _IOWR('A', 0x23, struct snd_pcm_sync_ptr)
#define SNDRV_PCM_IOCTL_STATUS_EXT      _IOWR('A', 0x24, struct snd_pcm_status)
#define SNDRV_PCM_IOCTL_CHANNEL_INFO    _IOR('A', 0x32, struct snd_pcm_channel_info)
#define SNDRV_PCM_IOCTL_PREPARE         _IO('A', 0x40)
#define SNDRV_PCM_IOCTL_RESET           _IO('A', 0x41)
#define SNDRV_PCM_IOCTL_START           _IO('A', 0x42)
#define SNDRV_PCM_IOCTL_DROP            _IO('A', 0x43)
#define SNDRV_PCM_IOCTL_DRAIN           _IO('A', 0x44)
#define SNDRV_PCM_IOCTL_PAUSE           _IOW('A', 0x45, int)    /* (the int is the argument) */
#define SNDRV_PCM_IOCTL_REWIND          _IOW('A', 0x46, snd_pcm_uframes_t)
#define SNDRV_PCM_IOCTL_RESUME          _IO('A', 0x47)
#define SNDRV_PCM_IOCTL_XRUN            _IO('A', 0x48)
#define SNDRV_PCM_IOCTL_FORWARD         _IOW('A', 0x49, snd_pcm_uframes_t)
#define SNDRV_PCM_IOCTL_WRITEI_FRAMES   _IOW('A', 0x50, struct snd_xferi)
#define SNDRV_PCM_IOCTL_READI_FRAMES    _IOR('A', 0x51, struct snd_xferi)
#define SNDRV_PCM_IOCTL_WRITEN_FRAMES   _IOW('A', 0x52, struct snd_xfern)
#define SNDRV_PCM_IOCTL_READN_FRAMES    _IOR('A', 0x53, struct snd_xfern)
#define SNDRV_PCM_IOCTL_LINK            _IOW('A', 0x60, int)    /* (the int is the argument) */
#define SNDRV_PCM_IOCTL_UNLINK          _IO('A', 0x61)

/* ------------------------------------------------------------ control */

#define SNDRV_CTL_VERSION               SNDRV_PROTOCOL_VERSION(2, 0, 8)

struct snd_ctl_card_info {
	int card;
	int pad;
	unsigned char id[16];
	unsigned char driver[16];
	unsigned char name[32];
	unsigned char longname[80];
	unsigned char reserved_[16];
	unsigned char mixername[80];
	unsigned char components[128];
};

typedef int snd_ctl_elem_type_t;
#define SNDRV_CTL_ELEM_TYPE_NONE        ((snd_ctl_elem_type_t)0)
#define SNDRV_CTL_ELEM_TYPE_BOOLEAN     ((snd_ctl_elem_type_t)1)
#define SNDRV_CTL_ELEM_TYPE_INTEGER     ((snd_ctl_elem_type_t)2)
#define SNDRV_CTL_ELEM_TYPE_ENUMERATED  ((snd_ctl_elem_type_t)3)
#define SNDRV_CTL_ELEM_TYPE_BYTES       ((snd_ctl_elem_type_t)4)
#define SNDRV_CTL_ELEM_TYPE_IEC958      ((snd_ctl_elem_type_t)5)
#define SNDRV_CTL_ELEM_TYPE_INTEGER64   ((snd_ctl_elem_type_t)6)
#define SNDRV_CTL_ELEM_TYPE_LAST        SNDRV_CTL_ELEM_TYPE_INTEGER64

typedef int snd_ctl_elem_iface_t;
#define SNDRV_CTL_ELEM_IFACE_CARD       ((snd_ctl_elem_iface_t)0)
#define SNDRV_CTL_ELEM_IFACE_HWDEP      ((snd_ctl_elem_iface_t)1)
#define SNDRV_CTL_ELEM_IFACE_MIXER      ((snd_ctl_elem_iface_t)2)
#define SNDRV_CTL_ELEM_IFACE_PCM        ((snd_ctl_elem_iface_t)3)
#define SNDRV_CTL_ELEM_IFACE_RAWMIDI    ((snd_ctl_elem_iface_t)4)
#define SNDRV_CTL_ELEM_IFACE_TIMER      ((snd_ctl_elem_iface_t)5)
#define SNDRV_CTL_ELEM_IFACE_SEQUENCER  ((snd_ctl_elem_iface_t)6)
#define SNDRV_CTL_ELEM_IFACE_LAST       SNDRV_CTL_ELEM_IFACE_SEQUENCER

#define SNDRV_CTL_ELEM_ACCESS_READ              (1 << 0)
#define SNDRV_CTL_ELEM_ACCESS_WRITE             (1 << 1)
#define SNDRV_CTL_ELEM_ACCESS_READWRITE         (SNDRV_CTL_ELEM_ACCESS_READ | SNDRV_CTL_ELEM_ACCESS_WRITE)
#define SNDRV_CTL_ELEM_ACCESS_VOLATILE          (1 << 2)
#define SNDRV_CTL_ELEM_ACCESS_TLV_READ          (1 << 4)
#define SNDRV_CTL_ELEM_ACCESS_TLV_WRITE         (1 << 5)
#define SNDRV_CTL_ELEM_ACCESS_TLV_READWRITE     (SNDRV_CTL_ELEM_ACCESS_TLV_READ | SNDRV_CTL_ELEM_ACCESS_TLV_WRITE)
#define SNDRV_CTL_ELEM_ACCESS_TLV_COMMAND       (1 << 6)
#define SNDRV_CTL_ELEM_ACCESS_INACTIVE          (1 << 8)
#define SNDRV_CTL_ELEM_ACCESS_LOCK              (1 << 9)
#define SNDRV_CTL_ELEM_ACCESS_OWNER             (1 << 10)
#define SNDRV_CTL_ELEM_ACCESS_TLV_CALLBACK      (1 << 28)
#define SNDRV_CTL_ELEM_ACCESS_USER              (1 << 29)

#define SNDRV_CTL_POWER_D0              0x0000
#define SNDRV_CTL_POWER_D1              0x0100
#define SNDRV_CTL_POWER_D2              0x0200
#define SNDRV_CTL_POWER_D3              0x0300
#define SNDRV_CTL_POWER_D3hot           (SNDRV_CTL_POWER_D3 | 0x0000)
#define SNDRV_CTL_POWER_D3cold          (SNDRV_CTL_POWER_D3 | 0x0001)

#define SNDRV_CTL_ELEM_ID_NAME_MAXLEN   44

struct snd_ctl_elem_id {
	unsigned int numid;             /* the card's number for it (0: find it by the rest) */
	snd_ctl_elem_iface_t iface;
	unsigned int device;
	unsigned int subdevice;
	unsigned char name[SNDRV_CTL_ELEM_ID_NAME_MAXLEN];      /* "Master Playback Volume" */
	unsigned int index;
};

struct snd_ctl_elem_list {
	unsigned int offset;            /* the first wanted */
	unsigned int space;             /* room at pids */
	unsigned int used;              /* how many put there */
	unsigned int count;             /* how many there are */
	struct snd_ctl_elem_id *pids;
	unsigned char reserved[50];
};

struct snd_ctl_elem_info {
	struct snd_ctl_elem_id id;
	snd_ctl_elem_type_t type;
	unsigned int access;            /* SNDRV_CTL_ELEM_ACCESS_* */
	unsigned int count;             /* values: channels */
	__kernel_pid_t owner;
	union {
		struct {
			long min, max, step;
		} integer;
		struct {
			long long min, max, step;
		} integer64;
		struct {
			unsigned int items;
			unsigned int item;      /* the one asked of */
			char name[64];          /* its name */
			__u64 names_ptr;
			unsigned int names_length;
		} enumerated;
		unsigned char reserved[128];
	} value;
	unsigned char reserved[64];
};

struct snd_ctl_elem_value {
	struct snd_ctl_elem_id id;
	unsigned int indirect:1;        /* (not used) */
	union {
		union {
			long value[128];
			long *value_ptr;
		} integer;
		union {
			long long value[64];
			long long *value_ptr;
		} integer64;
		union {
			unsigned int item[128];
			unsigned int *item_ptr;
		} enumerated;
		union {
			unsigned char data[512];
			unsigned char *data_ptr;
		} bytes;
		struct snd_aes_iec958 iec958;
	} value;
	unsigned char reserved[128];
};

/* A control element's TLV data (its dB scale, say): length bytes of it follow. */
struct snd_ctl_tlv {
	unsigned int numid;
	unsigned int length;
	unsigned int tlv[];
};

#define SNDRV_CTL_IOCTL_PVERSION        _IOR('U', 0x00, int)
#define SNDRV_CTL_IOCTL_CARD_INFO       _IOR('U', 0x01, struct snd_ctl_card_info)
#define SNDRV_CTL_IOCTL_ELEM_LIST       _IOWR('U', 0x10, struct snd_ctl_elem_list)
#define SNDRV_CTL_IOCTL_ELEM_INFO       _IOWR('U', 0x11, struct snd_ctl_elem_info)
#define SNDRV_CTL_IOCTL_ELEM_READ       _IOWR('U', 0x12, struct snd_ctl_elem_value)
#define SNDRV_CTL_IOCTL_ELEM_WRITE      _IOWR('U', 0x13, struct snd_ctl_elem_value)
#define SNDRV_CTL_IOCTL_ELEM_LOCK       _IOW('U', 0x14, struct snd_ctl_elem_id)
#define SNDRV_CTL_IOCTL_ELEM_UNLOCK     _IOW('U', 0x15, struct snd_ctl_elem_id)
#define SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS _IOWR('U', 0x16, int)
#define SNDRV_CTL_IOCTL_ELEM_ADD        _IOWR('U', 0x17, struct snd_ctl_elem_info)
#define SNDRV_CTL_IOCTL_ELEM_REPLACE    _IOWR('U', 0x18, struct snd_ctl_elem_info)
#define SNDRV_CTL_IOCTL_ELEM_REMOVE     _IOWR('U', 0x19, struct snd_ctl_elem_id)
#define SNDRV_CTL_IOCTL_TLV_READ        _IOWR('U', 0x1a, struct snd_ctl_tlv)
#define SNDRV_CTL_IOCTL_TLV_WRITE       _IOWR('U', 0x1b, struct snd_ctl_tlv)
#define SNDRV_CTL_IOCTL_TLV_COMMAND     _IOWR('U', 0x1c, struct snd_ctl_tlv)
#define SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE _IOR('U', 0x30, int)    /* (reads the int too) */
#define SNDRV_CTL_IOCTL_PCM_INFO        _IOWR('U', 0x31, struct snd_pcm_info)
#define SNDRV_CTL_IOCTL_PCM_PREFER_SUBDEVICE _IOW('U', 0x32, int)
#define SNDRV_CTL_IOCTL_POWER           _IOWR('U', 0xd0, int)
#define SNDRV_CTL_IOCTL_POWER_STATE     _IOR('U', 0xd1, int)

/* Events, read from the control device once subscribed. */
enum sndrv_ctl_event_type {
	SNDRV_CTL_EVENT_ELEM = 0,
	SNDRV_CTL_EVENT_LAST = SNDRV_CTL_EVENT_ELEM,
};

#define SNDRV_CTL_EVENT_MASK_VALUE      (1 << 0)
#define SNDRV_CTL_EVENT_MASK_INFO       (1 << 1)
#define SNDRV_CTL_EVENT_MASK_ADD        (1 << 2)
#define SNDRV_CTL_EVENT_MASK_TLV        (1 << 3)
#define SNDRV_CTL_EVENT_MASK_REMOVE     (~0U)

struct snd_ctl_event {
	int type;                       /* SNDRV_CTL_EVENT_* */
	union {
		struct {
			unsigned int mask;
			struct snd_ctl_elem_id id;
		} elem;
		unsigned char data8[60];
	} data;
};

/* Common element names. */
#define SNDRV_CTL_NAME_NONE                     ""
#define SNDRV_CTL_NAME_PLAYBACK                 "Playback "
#define SNDRV_CTL_NAME_CAPTURE                  "Capture "

#endif
