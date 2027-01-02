#ifndef VMIA_DARWIN_SHARED_H
#define VMIA_DARWIN_SHARED_H

// What an instance that runs Darwin programs keeps in the memory its processes share, beside
// core/'s own (KernelInstanceShared): the process table's Darwin part, the display and its input,
// the clipboard, launch services, host ports, virtual devices, fileports and verified signers. A
// host that runs Darwin programs maps KERNEL_DARWIN_INSTANCE_BYTES where another maps
// sizeof(KernelInstanceShared). Zeroed is empty. Transient but for what the snapshot's table says
// (personality/darwin/snapshot.c).

#include "core/instance/instance.h"
#include "personality/darwin/ptable.h"

typedef struct {
    _Atomic uint32_t lock;
    KernelObjectId surface; // An instance-owned reference keeps the last frame after the publisher exits.
    uint64_t publisher;
    uint64_t pixel_offset;
    uint32_t width, height, stride;
} KernelDarwinScanout;

enum { KERNEL_DARWIN_CLIPBOARD_MAX = 16384 };
typedef struct {
    _Atomic uint32_t lock;
    uint32_t length;
    uint32_t origin; // 1 = host, 2 = guest
    uint32_t reserved;
    _Atomic uint64_t serial;
    char text[KERNEL_DARWIN_CLIPBOARD_MAX];
} KernelDarwinClipboard;

enum {
    KERNEL_DARWIN_OPEN_URL_MAX = 2048,
    KERNEL_DARWIN_URL_SCHEMES_MAX = 16,
};
typedef struct {
    _Atomic uint32_t lock;
    uint32_t length;
    uint32_t scheme_count;
    uint32_t reserved;
    _Atomic uint64_t serial;
    char url[KERNEL_DARWIN_OPEN_URL_MAX];
    struct {
        char scheme[32];
        char bundle_id[96];
    } schemes[KERNEL_DARWIN_URL_SCHEMES_MAX];
} KernelDarwinLaunchServices;

enum { KERNEL_DARWIN_HOST_PORTS = 36, KERNEL_DARWIN_CALENDAR_WATCHES = 256 };
typedef struct {
    _Atomic uint32_t channels[KERNEL_DARWIN_HOST_PORTS];
    _Atomic uint32_t calendar_mask;
    // One send-once right per receive channel, protected by the instance channel lock.
    struct { uint32_t channel, type; } calendar[KERNEL_DARWIN_CALENDAR_WATCHES];
} KernelDarwinHostPorts;

enum {
    KERNEL_DARWIN_NVRAM_MAX = 32,
    KERNEL_DARWIN_NVRAM_KEY_MAX = 64,
    KERNEL_DARWIN_NVRAM_VAL_MAX = 256,
    KERNEL_DARWIN_SMC_KEYS_MAX = 24,
    KERNEL_DARWIN_VSND_STREAMS = 2,
    KERNEL_DARWIN_POINTER_HISTORY = 64,
};

typedef struct {
    uint8_t used;
    uint8_t pad[3];
    uint32_t type;
    uint32_t size;
    char key[KERNEL_DARWIN_NVRAM_KEY_MAX];
    uint8_t value[KERNEL_DARWIN_NVRAM_VAL_MAX];
} KernelDarwinNvramEntry;

typedef struct {
    uint32_t sample_rate; // 0 = default (48000)
    uint32_t channels;    // 0 = default (2)
    uint32_t host_stream;
    int32_t running;
} KernelDarwinVsndStream;

// Published by the supervisor before the first worker attaches. Immutable until shutdown.
typedef struct KernelDarwinIdentity {
    uint8_t platform[16];
    char platform_string[37];
    char boot_session[37];
} KernelDarwinIdentity;

enum {
    KERNEL_DARWIN_HID_RING_SIZE = 64,
    KERNEL_DARWIN_HID_EV_SCROLL = 1,       // High-precision smooth trackpad scroll (x/y = 16.16 fixed px, flags = phase|(momentum<<8)|(is_pixel<<16))
    KERNEL_DARWIN_HID_EV_SCALE = 2,        // Pinch zoom (x = 16.16 fixed magnification, flags = phase)
    KERNEL_DARWIN_HID_EV_ROTATION = 3,     // Two-finger rotation (y = 16.16 fixed degrees, flags = phase)
    KERNEL_DARWIN_HID_EV_SWIPE = 4,        // 3/4-finger swipe (z = swipeMask, x = 16.16 fixed progress, flags = phase|(is_dock<<16))
    KERNEL_DARWIN_HID_EV_ZOOM_TOGGLE = 5,  // Smart magnify (two-finger double-tap)
    KERNEL_DARWIN_HID_EV_CONSUMER_KEY = 6, // Media / consumer key (x = usage_page, y = usage, flags = down)
};

typedef struct KernelDarwinHidEvent {
    uint32_t kind;
    uint32_t flags;
    int32_t x;
    int32_t y;
    int32_t z;
    uint32_t reserved;
} KernelDarwinHidEvent;

// Pointer-free, zero-initialized = default mutable state for virtual Darwin IOKit devices
// (AppleARMBacklight, AppleVirtIOSound, IODTNVRAM, AppleSMC), shared across all guest processes.
typedef struct KernelDarwinDevices {
    KernelDarwinIdentity identity;
    _Atomic uint32_t lock;
    uint32_t bl_initialized; // 0 = defaults (brightness=512, nits=300)
    uint64_t bl_brightness;
    uint64_t bl_nits_current;
    KernelDarwinVsndStream vsnd_streams[KERNEL_DARWIN_VSND_STREAMS];
    KernelDarwinNvramEntry nvram[KERNEL_DARWIN_NVRAM_MAX];
    uint8_t smc_override_valid[KERNEL_DARWIN_SMC_KEYS_MAX];
    uint8_t smc_override_value[KERNEL_DARWIN_SMC_KEYS_MAX][8];
    // Transient. The display control loop is the sole producer.
    _Atomic uint64_t pointer_sequence;
    _Atomic uint64_t pointer_reports[KERNEL_DARWIN_POINTER_HISTORY];
    _Atomic uint64_t hid_event_seq;
    KernelDarwinHidEvent hid_events[KERNEL_DARWIN_HID_RING_SIZE];
} KernelDarwinDevices;

enum { KERNEL_DARWIN_FILEPORTS = 256, KERNEL_DARWIN_FILEPORT_PATH = 1024 };
// Path-describable kernel files (e.g. merged overlayfs directories) serialized into fileports.
typedef struct {
    _Atomic uint32_t lock;
    uint32_t next_seq;
    struct {
        uint32_t seq;
        uint32_t open_flags;
        KernelObjectId object;
        char path[KERNEL_DARWIN_FILEPORT_PATH];
    } slots[KERNEL_DARWIN_FILEPORTS];
} KernelDarwinFileports;

// The last code signatures verified, by their files (kernel_image_table_lock).
enum { KERNEL_DARWIN_SIGNERS = 32 };
typedef struct {
    uint32_t valid;
    uint32_t verified_ok;
    uint32_t apple_platform;
    uint32_t reserved;
    KernelImageKey key;
    uint8_t signer[32];
    uint8_t cdhash[20];
    char identifier[128];
} KernelDarwinSignerSlot;

typedef struct {
    KernelDarwinScanout scanout;
    _Atomic uint64_t pointer;      // x, y, buttons and scroll deltas
    _Atomic uint64_t keyboard;     // 8-byte standard USB HID Boot Keyboard report
    _Atomic uint64_t display_mode; // width | (height << 16) | (scale << 32)
    KernelDarwinClipboard clipboard;
    KernelDarwinLaunchServices lsd;
    KernelDarwinHostPorts host_ports;
    KernelDarwinDevices devices;
    KernelDarwinFileports fileports;
    _Atomic uint32_t next_surface_id;
    uint32_t signer_next;
    KernelDarwinSignerSlot signers[KERNEL_DARWIN_SIGNERS];
    // Last, and by far the largest: committed page by page as Darwin processes come.
    KernelDarwinProcessArea processes;
} KernelDarwinShared;

typedef struct {
    KernelInstanceShared instance;
    KernelDarwinShared darwin;
} KernelDarwinInstanceShared;

enum { KERNEL_DARWIN_INSTANCE_BYTES = sizeof(KernelDarwinInstanceShared) };

// Of memory that holds KERNEL_DARWIN_INSTANCE_BYTES.
static inline KernelDarwinShared *kernel_darwin_shared_of(const KernelInstanceShared *shared) {
    return &((KernelDarwinInstanceShared *)(uintptr_t)shared)->darwin;
}

// The instance's Darwin part: NULL without an instance, or in one that runs no Darwin programs.
static inline KernelDarwinShared *kernel_darwin_shared(const Instance *instance) {
    return instance ? instance->personality : NULL;
}
static inline KernelDarwinDevices *kernel_darwin_devices(const Instance *instance) {
    KernelDarwinShared *shared = kernel_darwin_shared(instance);
    return shared ? &shared->devices : NULL;
}

// Gives the instance that `local` has just formatted, in memory of KERNEL_DARWIN_INSTANCE_BYTES, its
// Darwin part: before the first process is added.
void kernel_darwin_instance_add(KernelLocalInstance *local);
// Finds it in a view that did not format the instance; nothing where the instance has none.
void kernel_darwin_instance_attach(KernelLocalInstance *local);

#endif
