#ifndef ELF_RUNTIME_CORE_SNAPSHOT_DEVICE_H
#define ELF_RUNTIME_CORE_SNAPSHOT_DEVICE_H

// General-purpose virtual device serialization/migration layer (SNAPSHOT_DEVICE).
//
// Any virtual device ("display.wayland", "gpu.virgl", "audio.pcm", "serial.uart", ...) plugs into
// this layer without core/snapshot/ knowing device internals.
//
// Section payload format (inside SNAPSHOT_DEVICE):
//   device_type:    string  (e.g. "display.wayland")
//   instance_name:  string  (e.g. "wayland-0", or "")
//   format_version: u16
//   flags:          u16     (SNAPSHOT_DEV_REQUIRED / SNAPSHOT_DEV_OPTIONAL)
//   payload:        TLV stream of [ tag(u16) | len(u32) | value(len bytes) ]* + SNAPSHOT_TLV_END (0)
//
// TLV tag contract:
//   tag == 0             : SNAPSHOT_TLV_END (stream terminator; no len/value follows)
//   (tag & 0x8000) == 0  : REQUIRED field — unknown tag fails fast with -LINUX_ENOTSUP
//   (tag & 0x8000) != 0  : OPTIONAL/SKIPPABLE field — unknown tag is safely skipped

#include "core/snapshot/snapshot.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SNAPSHOT_DEV_OPTIONAL = 0,
    SNAPSHOT_DEV_REQUIRED = 1,
    SNAPSHOT_TLV_END = 0,
    SNAPSHOT_TLV_SKIPPABLE = 0x8000u,
    SNAPSHOT_DEV_TYPE_MAX = 64,
    SNAPSHOT_DEV_INSTANCE_MAX = 64,
};

// ---- Generic TLV helpers -------------------------------------------------------------------------

static inline size_t snapshot_tlv_open(SnapshotWriter *out, uint16_t tag) {
    snapshot_put_u16(out, tag);
    return snapshot_open_record(out);
}

static inline void snapshot_tlv_close(SnapshotWriter *out, size_t opened) {
    snapshot_close_record(out, opened);
}

static inline void snapshot_tlv_end(SnapshotWriter *out) {
    snapshot_put_u16(out, SNAPSHOT_TLV_END);
}

static inline void snapshot_tlv_put_u32(SnapshotWriter *out, uint16_t tag, uint32_t value) {
    size_t opened = snapshot_tlv_open(out, tag);
    snapshot_put_u32(out, value);
    snapshot_tlv_close(out, opened);
}

static inline void snapshot_tlv_put_u64(SnapshotWriter *out, uint16_t tag, uint64_t value) {
    size_t opened = snapshot_tlv_open(out, tag);
    snapshot_put_u64(out, value);
    snapshot_tlv_close(out, opened);
}

static inline void snapshot_tlv_put_string(SnapshotWriter *out, uint16_t tag, const char *text) {
    size_t opened = snapshot_tlv_open(out, tag);
    snapshot_put_string(out, text);
    snapshot_tlv_close(out, opened);
}

static inline void snapshot_tlv_put_bytes(SnapshotWriter *out, uint16_t tag, const void *data, size_t len) {
    size_t opened = snapshot_tlv_open(out, tag);
    if (len) snapshot_put_bytes(out, data, len);
    snapshot_tlv_close(out, opened);
}

// Reads the next TLV record from `in`. Returns 1 with `*tag` and `*value` populated, 0 at
// SNAPSHOT_TLV_END or end of stream, or a negative Linux errno on truncation/error.
int snapshot_tlv_next(SnapshotReader *in, uint16_t *tag, SnapshotReader *value);

// Policy check for an unrecognized TLV tag: returns 0 if SNAPSHOT_TLV_SKIPPABLE is set,
// else -LINUX_ENOTSUP (fail-fast for required fields).
int snapshot_tlv_unknown(uint16_t tag);

// ---- Device registry (per-instance, no globals) --------------------------------------------------

struct KernelFiles;
struct KernelSnapshotObject;

typedef struct KernelSnapshotDevice {
    const char *device_type;   // stable device class name, e.g. "display.wayland"
    const char *instance_name; // optional instance name, e.g. "wayland-0" (NULL treated as "")
    uint16_t format_version;   // device's own payload format version
    uint16_t flags;            // SNAPSHOT_DEV_REQUIRED or SNAPSHOT_DEV_OPTIONAL
    void *ctx;
    // Writes the device's TLV payload into `out` (caller frames the SNAPSHOT_DEVICE section header).
    int (*save)(void *ctx, SnapshotWriter *out);
    // Restores the device's TLV payload from `in`.
    int (*restore)(void *ctx, uint16_t format_version, const struct KernelFiles *files,
                   struct KernelSnapshotObject **shared_objects, SnapshotReader *in);
} KernelSnapshotDevice;

typedef struct KernelSnapshotDevices {
    KernelSnapshotDevice *items;
    size_t count;
    size_t capacity;
} KernelSnapshotDevices;

void kernel_snapshot_devices_init(KernelSnapshotDevices *devs);
void kernel_snapshot_devices_destroy(KernelSnapshotDevices *devs);
int kernel_snapshot_devices_add(KernelSnapshotDevices *devs, const KernelSnapshotDevice *dev);

// Writes one SNAPSHOT_DEVICE section per registered device. Returns 0 or a negative Linux errno.
int kernel_snapshot_devices_save(const KernelSnapshotDevices *devs, SnapshotWriter *out);

// Restores one SNAPSHOT_DEVICE section payload `in` by dispatching to the matching registered
// device (exact device_type + instance_name match, or unique device_type fallback).
// Unregistered OPTIONAL devices are skipped (returns 0); unregistered REQUIRED devices fail with
// -LINUX_ENOTSUP and write a diagnostic message to `err_msg` when provided.
int kernel_snapshot_devices_restore_one(const KernelSnapshotDevices *devs, const struct KernelFiles *files,
                                        struct KernelSnapshotObject **shared_objects, SnapshotReader *in,
                                        char *err_msg, size_t err_cap);

// Buffers SNAPSHOT_DEVICE sections encountered during member restore so they can be restored
// together once all session members, memory, tmpfs, and AF_UNIX sockets are in place.
typedef struct KernelSnapshotDeviceInbox {
    unsigned char **blobs;
    size_t *sizes;
    size_t count;
    size_t capacity;
} KernelSnapshotDeviceInbox;

void kernel_snapshot_device_inbox_init(KernelSnapshotDeviceInbox *inbox);
void kernel_snapshot_device_inbox_destroy(KernelSnapshotDeviceInbox *inbox);
int kernel_snapshot_device_inbox_push(KernelSnapshotDeviceInbox *inbox, const SnapshotReader *in);
int kernel_snapshot_device_inbox_has_type(const KernelSnapshotDeviceInbox *inbox, const char *device_type);
int kernel_snapshot_device_inbox_restore_all(const KernelSnapshotDeviceInbox *inbox,
                                             const KernelSnapshotDevices *devs,
                                             const struct KernelFiles *files,
                                             struct KernelSnapshotObject **shared_objects,
                                             char *err_msg, size_t err_cap);

#ifdef __cplusplus
}
#endif

#endif
