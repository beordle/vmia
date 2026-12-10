// General-purpose virtual device serialization/migration layer (core/snapshot/device.h).

#include "core/snapshot/device.h"

#include "core/linux_errno.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int snapshot_tlv_next(SnapshotReader *in, uint16_t *tag, SnapshotReader *value) {
    if (!in || !tag || !value) return -LINUX_EINVAL;
    if (in->error) return in->error;
    if (!snapshot_more(in)) return 0;
    uint16_t t = snapshot_get_u16(in);
    if (in->error) return in->error;
    if (t == SNAPSHOT_TLV_END) return 0;
    *tag = t;
    int err = snapshot_get_record(in, value);
    return err ? err : (in->error ? in->error : 1);
}

int snapshot_tlv_unknown(uint16_t tag) {
    return (tag & SNAPSHOT_TLV_SKIPPABLE) ? 0 : -LINUX_ENOTSUP;
}

void kernel_snapshot_devices_init(KernelSnapshotDevices *devs) {
    if (!devs) return;
    memset(devs, 0, sizeof(*devs));
}

void kernel_snapshot_devices_destroy(KernelSnapshotDevices *devs) {
    if (!devs) return;
    free(devs->items);
    memset(devs, 0, sizeof(*devs));
}

int kernel_snapshot_devices_add(KernelSnapshotDevices *devs, const KernelSnapshotDevice *dev) {
    if (!devs || !dev || !dev->device_type || !dev->device_type[0]) return -LINUX_EINVAL;
    if (devs->count == devs->capacity) {
        size_t next_cap = devs->capacity ? devs->capacity * 2 : 4;
        KernelSnapshotDevice *grown = realloc(devs->items, next_cap * sizeof(*grown));
        if (!grown) return -LINUX_ENOMEM;
        devs->items = grown;
        devs->capacity = next_cap;
    }
    devs->items[devs->count++] = *dev;
    return 0;
}

int kernel_snapshot_devices_save(const KernelSnapshotDevices *devs, SnapshotWriter *out) {
    if (!out) return -LINUX_EINVAL;
    if (!devs || !devs->count) return 0;
    for (size_t i = 0; i < devs->count; ++i) {
        const KernelSnapshotDevice *d = &devs->items[i];
        if (!d->save) continue;
        uint32_t sec_flags = (d->flags & SNAPSHOT_DEV_REQUIRED) ? SNAPSHOT_REQUIRED : 0;
        snapshot_begin(out, SNAPSHOT_DEVICE, sec_flags);
        snapshot_put_string(out, d->device_type);
        snapshot_put_string(out, d->instance_name ? d->instance_name : "");
        snapshot_put_u16(out, d->format_version);
        snapshot_put_u16(out, d->flags);
        size_t payload = snapshot_open_record(out);
        int err = d->save(d->ctx, out);
        snapshot_close_record(out, payload);
        if (err) {
            snapshot_cancel(out);
            return err;
        }
        snapshot_end(out);
        if (out->error) return out->error;
    }
    return 0;
}

static const KernelSnapshotDevice *find_device(const KernelSnapshotDevices *devs, const char *device_type,
                                               const char *instance_name) {
    if (!devs || !devs->count) return NULL;
    const KernelSnapshotDevice *type_fallback = NULL;
    size_t type_matches = 0;
    for (size_t i = 0; i < devs->count; ++i) {
        const KernelSnapshotDevice *d = &devs->items[i];
        if (!d->device_type || strcmp(d->device_type, device_type) != 0) continue;
        const char *di = d->instance_name ? d->instance_name : "";
        if (strcmp(di, instance_name) == 0) return d;
        type_fallback = d;
        ++type_matches;
    }
    // If no exact instance_name match, allow a unique device_type fallback (e.g. single display).
    return type_matches == 1 ? type_fallback : NULL;
}

int kernel_snapshot_devices_restore_one(const KernelSnapshotDevices *devs, const struct KernelFiles *files,
                                        struct KernelSnapshotObject **shared_objects, SnapshotReader *in,
                                        char *err_msg, size_t err_cap) {
    if (!in) return -LINUX_EINVAL;
    char device_type[SNAPSHOT_DEV_TYPE_MAX] = {0};
    char instance_name[SNAPSHOT_DEV_INSTANCE_MAX] = {0};
    snapshot_get_string(in, device_type, sizeof(device_type));
    snapshot_get_string(in, instance_name, sizeof(instance_name));
    uint16_t format_version = snapshot_get_u16(in);
    uint16_t flags = snapshot_get_u16(in);
    SnapshotReader payload = {0};
    int rec_err = snapshot_get_record(in, &payload);
    if (rec_err || in->error) {
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "snapshot device header is damaged");
        return rec_err ? rec_err : in->error;
    }
    const KernelSnapshotDevice *d = find_device(devs, device_type, instance_name);
    if (!d || !d->restore) {
        if (flags & SNAPSHOT_DEV_REQUIRED) {
            if (err_msg && err_cap)
                snprintf(err_msg, err_cap, "snapshot requires device '%s' (instance '%s'), not provided by this host",
                         device_type, instance_name);
            return -LINUX_ENOTSUP;
        }
        return 0; // optional device not present on this host: skip cleanly
    }
    int err = d->restore(d->ctx, format_version, files, shared_objects, &payload);
    if (err && err_msg && err_cap && !err_msg[0])
        snprintf(err_msg, err_cap, "failed to restore device '%s' (v%u): %d", device_type,
                 (unsigned)format_version, err);
    return err;
}

void kernel_snapshot_device_inbox_init(KernelSnapshotDeviceInbox *inbox) {
    if (!inbox) return;
    memset(inbox, 0, sizeof(*inbox));
}

void kernel_snapshot_device_inbox_destroy(KernelSnapshotDeviceInbox *inbox) {
    if (!inbox) return;
    for (size_t i = 0; i < inbox->count; ++i) free(inbox->blobs[i]);
    free(inbox->blobs);
    free(inbox->sizes);
    memset(inbox, 0, sizeof(*inbox));
}

int kernel_snapshot_device_inbox_push(KernelSnapshotDeviceInbox *inbox, const SnapshotReader *in) {
    if (!inbox || !in || !in->data || !in->size) return -LINUX_EINVAL;
    if (inbox->count == inbox->capacity) {
        size_t next_cap = inbox->capacity ? inbox->capacity * 2 : 4;
        unsigned char **blobs = realloc(inbox->blobs, next_cap * sizeof(*blobs));
        if (!blobs) return -LINUX_ENOMEM;
        inbox->blobs = blobs;
        size_t *sizes = realloc(inbox->sizes, next_cap * sizeof(*sizes));
        if (!sizes) return -LINUX_ENOMEM;
        inbox->sizes = sizes;
        inbox->capacity = next_cap;
    }
    unsigned char *copy = malloc(in->size);
    if (!copy) return -LINUX_ENOMEM;
    memcpy(copy, in->data, in->size);
    inbox->blobs[inbox->count] = copy;
    inbox->sizes[inbox->count] = in->size;
    ++inbox->count;
    return 0;
}

int kernel_snapshot_device_inbox_has_type(const KernelSnapshotDeviceInbox *inbox, const char *device_type) {
    if (!inbox || !device_type || !device_type[0]) return 0;
    for (size_t i = 0; i < inbox->count; ++i) {
        SnapshotReader r = {.data = inbox->blobs[i], .size = inbox->sizes[i]};
        char dtype[SNAPSHOT_DEV_TYPE_MAX] = {0};
        snapshot_get_string(&r, dtype, sizeof(dtype));
        if (!r.error && strcmp(dtype, device_type) == 0) return 1;
    }
    return 0;
}

int kernel_snapshot_device_inbox_restore_all(const KernelSnapshotDeviceInbox *inbox,
                                             const KernelSnapshotDevices *devs,
                                             const struct KernelFiles *files,
                                             struct KernelSnapshotObject **shared_objects,
                                             char *err_msg, size_t err_cap) {
    if (!inbox) return 0;
    for (size_t i = 0; i < inbox->count; ++i) {
        SnapshotReader r = {.data = inbox->blobs[i], .size = inbox->sizes[i]};
        int err = kernel_snapshot_devices_restore_one(devs, files, shared_objects, &r, err_msg, err_cap);
        if (err) return err;
    }
    return 0;
}
