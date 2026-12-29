#ifndef ELF_RUNTIME_CORE_AUDIO_SND_ABI_H
#define ELF_RUNTIME_CORE_AUDIO_SND_ABI_H

// The ALSA kernel interface a 64-bit guest sees (Linux's include/uapi/sound/asound.h), as far as
// core/audio/pcm.c and control.c answer it. The structures are those of LP64, the same on x86-64 and
// AArch64; tests/core/test_pcm.c holds them to the host's own header.

#include <stdint.h>

#define SND_IOC(direction, type, number, size) \
    (((uint32_t)(direction) << 30) | ((uint32_t)(size) << 16) | ((uint32_t)(type) << 8) | (uint32_t)(number))
#define SND_IO(type, number) SND_IOC(0, type, number, 0)
#define SND_IOW(type, number, size) SND_IOC(1, type, number, size)
#define SND_IOR(type, number, size) SND_IOC(2, type, number, size)
#define SND_IOWR(type, number, size) SND_IOC(3, type, number, size)

enum {
    SND_MAJOR = 116,
    SND_MINOR_CONTROL = 0,   // controlC0
    SND_MINOR_PLAYBACK = 16, // pcmC0D0p
    SND_PCM_VERSION = 0x020011, // 2.0.17
    SND_CTL_VERSION = 0x020009, // 2.0.9
};

// ---- PCM ----------------------------------------------------------------------------------------

typedef enum {
    SND_STATE_OPEN = 0,
    SND_STATE_SETUP,
    SND_STATE_PREPARED,
    SND_STATE_RUNNING,
    SND_STATE_XRUN,
    SND_STATE_DRAINING,
    SND_STATE_PAUSED,
    SND_STATE_SUSPENDED,
    SND_STATE_DISCONNECTED,
} SndPcmState;

enum {
    SND_ACCESS_MMAP_INTERLEAVED = 0, SND_ACCESS_RW_INTERLEAVED = 3,
    SND_FORMAT_S16_LE = 2,
    SND_SUBFORMAT_STD = 0,

    SND_INFO_MMAP = 0x00000001, SND_INFO_MMAP_VALID = 0x00000002,
    SND_INFO_BATCH = 0x00000010,          // the device takes samples ahead of what is heard
    SND_INFO_INTERLEAVED = 0x00000100,
    SND_INFO_BLOCK_TRANSFER = 0x00010000,
    SND_INFO_NO_REWINDS = 0x20000000,     // what was written is the device's: appl_ptr only goes on

    SND_SYNC_PTR_HWSYNC = 1, SND_SYNC_PTR_APPL = 2, SND_SYNC_PTR_AVAIL_MIN = 4,

    SND_CLASS_GENERIC = 0,
    SND_TSTAMP_TYPE_GETTIMEOFDAY = 0, SND_TSTAMP_TYPE_MONOTONIC = 1, SND_TSTAMP_TYPE_MONOTONIC_RAW = 2,
};

// The parameters of a configuration, in the order of SndPcmHwParams.masks and .intervals.
enum { SND_MASK_ACCESS, SND_MASK_FORMAT, SND_MASK_SUBFORMAT, SND_MASKS };
enum {
    SND_INTERVAL_SAMPLE_BITS, SND_INTERVAL_FRAME_BITS, SND_INTERVAL_CHANNELS, SND_INTERVAL_RATE,
    SND_INTERVAL_PERIOD_TIME, SND_INTERVAL_PERIOD_SIZE, SND_INTERVAL_PERIOD_BYTES, SND_INTERVAL_PERIODS,
    SND_INTERVAL_BUFFER_TIME, SND_INTERVAL_BUFFER_SIZE, SND_INTERVAL_BUFFER_BYTES, SND_INTERVAL_TICK_TIME,
    SND_INTERVALS,
    SND_INTERVAL_FIRST = 8, // the first interval's bit in rmask and cmask; the masks' are 0 to 2
};

typedef struct { uint32_t bits[8]; } SndMask;

enum { SND_INTERVAL_OPENMIN = 1, SND_INTERVAL_OPENMAX = 2, SND_INTERVAL_INTEGER = 4, SND_INTERVAL_EMPTY = 8 };
typedef struct { uint32_t min, max, flags; } SndInterval;

typedef struct {
    uint32_t flags;
    SndMask masks[SND_MASKS];
    SndMask reserved_masks[5];
    SndInterval intervals[SND_INTERVALS];
    SndInterval reserved_intervals[9];
    uint32_t rmask, cmask;
    uint32_t info, msbits, rate_num, rate_den;
    uint64_t fifo_size;
    uint8_t reserved[64];
} SndPcmHwParams;

typedef struct {
    int32_t tstamp_mode;
    uint32_t period_step, sleep_min, pad;
    uint64_t avail_min, xfer_align, start_threshold, stop_threshold, silence_threshold, silence_size, boundary;
    uint32_t proto, tstamp_type;
    uint8_t reserved[56];
} SndPcmSwParams;

typedef struct {
    uint32_t device, subdevice;
    int32_t stream, card;
    char id[64], name[80], subname[32];
    int32_t dev_class, dev_subclass;
    uint32_t subdevices_count, subdevices_avail;
    uint8_t sync[16], reserved[64];
} SndPcmInfo;

typedef struct { int64_t seconds, nanoseconds; } SndTimespec;

typedef struct {
    int32_t state, pad;
    SndTimespec trigger_tstamp, tstamp;
    uint64_t appl_ptr, hw_ptr;
    int64_t delay;
    uint64_t avail, avail_max, overrange;
    int32_t suspended_state;
    uint32_t audio_tstamp_data;
    SndTimespec audio_tstamp, driver_tstamp;
    uint32_t audio_tstamp_accuracy;
    uint8_t reserved[20];
} SndPcmStatus;

typedef struct {
    uint32_t flags, pad;
    union {
        struct {
            int32_t state, pad;
            uint64_t hw_ptr;
            SndTimespec tstamp;
            int32_t suspended_state, pad2;
            SndTimespec audio_tstamp;
        } status;
        uint8_t status_bytes[64];
    };
    union {
        struct { uint64_t appl_ptr, avail_min; } control;
        uint8_t control_bytes[64];
    };
} SndPcmSyncPtr;

typedef struct { int64_t result; uint64_t buffer, frames; } SndTransfer;
typedef struct { uint32_t channel, pad; int64_t offset; uint32_t first, step; } SndPcmChannelInfo;

enum {
    SND_PCM_PVERSION = SND_IOR('A', 0x00, 4),
    SND_PCM_INFO = SND_IOR('A', 0x01, sizeof(SndPcmInfo)),
    SND_PCM_TSTAMP = SND_IOW('A', 0x02, 4),
    SND_PCM_TTSTAMP = SND_IOW('A', 0x03, 4),
    SND_PCM_USER_PVERSION = SND_IOW('A', 0x04, 4),
    SND_PCM_HW_FREE = SND_IO('A', 0x12),
    SND_PCM_HWSYNC = SND_IO('A', 0x22),
    SND_PCM_PREPARE = SND_IO('A', 0x40),
    SND_PCM_RESET = SND_IO('A', 0x41),
    SND_PCM_START = SND_IO('A', 0x42),
    SND_PCM_DROP = SND_IO('A', 0x43),
    SND_PCM_DRAIN = SND_IO('A', 0x44),
    SND_PCM_PAUSE = SND_IOW('A', 0x45, 4),
    SND_PCM_RESUME = SND_IO('A', 0x47),
    SND_PCM_XRUN = SND_IO('A', 0x48),
    SND_PCM_REWIND = SND_IOW('A', 0x46, 8),
    SND_PCM_FORWARD = SND_IOW('A', 0x49, 8),
    SND_PCM_WRITEI_FRAMES = SND_IOW('A', 0x50, sizeof(SndTransfer)),
};
// Past INT_MAX, where an enumerator may not go.
#define SND_PCM_HW_REFINE SND_IOWR('A', 0x10, sizeof(SndPcmHwParams))
#define SND_PCM_HW_PARAMS SND_IOWR('A', 0x11, sizeof(SndPcmHwParams))
#define SND_PCM_SW_PARAMS SND_IOWR('A', 0x13, sizeof(SndPcmSwParams))
#define SND_PCM_STATUS SND_IOR('A', 0x20, sizeof(SndPcmStatus))
#define SND_PCM_DELAY SND_IOR('A', 0x21, 8)
#define SND_PCM_SYNC_PTR SND_IOWR('A', 0x23, sizeof(SndPcmSyncPtr))
#define SND_PCM_STATUS_EXT SND_IOWR('A', 0x24, sizeof(SndPcmStatus))
#define SND_PCM_CHANNEL_INFO SND_IOR('A', 0x32, sizeof(SndPcmChannelInfo))

// ---- Control ------------------------------------------------------------------------------------

typedef struct {
    int32_t card, pad;
    char id[16], driver[16], name[32], longname[80], reserved[16], mixername[80], components[128];
} SndCardInfo;

typedef struct {
    uint32_t offset, space, used, count;
    uint64_t pids;
    uint8_t reserved[56]; // 50 bytes and the structure's padding
} SndElemList;

#define SND_CTL_PVERSION SND_IOR('U', 0x00, 4)
#define SND_CTL_CARD_INFO SND_IOR('U', 0x01, sizeof(SndCardInfo))
#define SND_CTL_ELEM_LIST SND_IOWR('U', 0x10, sizeof(SndElemList))
#define SND_CTL_SUBSCRIBE_EVENTS SND_IOWR('U', 0x16, 4)
#define SND_CTL_HWDEP_NEXT_DEVICE SND_IOWR('U', 0x20, 4)
#define SND_CTL_PCM_NEXT_DEVICE SND_IOR('U', 0x30, 4)
#define SND_CTL_PCM_INFO SND_IOWR('U', 0x31, sizeof(SndPcmInfo))
#define SND_CTL_PCM_PREFER_SUBDEVICE SND_IOW('U', 0x32, 4)
#define SND_CTL_RAWMIDI_NEXT_DEVICE SND_IOWR('U', 0x40, 4)
#define SND_CTL_POWER_STATE SND_IOR('U', 0xd1, 4)

#endif
