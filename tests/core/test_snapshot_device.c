// Unit tests for the general-purpose virtual device serialization/migration layer
// (core/snapshot/device.h): TLV streams, required vs skippable tags, multi-device dispatch,
// optional skip vs required fail-fast, and KernelSnapshotDeviceInbox.

#include "abi/guest_abi.h"
#include "abi/x86_64/context.h"
#include "check.h"
#include "core/linux_errno.h"
#include "core/snapshot/device.h"
#include "core/snapshot/snapshot.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t rate;
    uint32_t channels;
    char label[32];
    uint16_t seen_version;
    int restored;
    int emit_unknown_required;
    int emit_unknown_skippable;
} FakeAudioDev;

enum {
    AUDIO_TAG_RATE = 1,
    AUDIO_TAG_CHANNELS = 2,
    AUDIO_TAG_LABEL = SNAPSHOT_TLV_SKIPPABLE | 1,
    AUDIO_TAG_FUTURE_REQUIRED = 99,
    AUDIO_TAG_FUTURE_HINT = SNAPSHOT_TLV_SKIPPABLE | 99,
};

static int fake_audio_save(void *ctx, SnapshotWriter *out) {
    FakeAudioDev *d = ctx;
    snapshot_tlv_put_u32(out, AUDIO_TAG_RATE, d->rate);
    snapshot_tlv_put_u32(out, AUDIO_TAG_CHANNELS, d->channels);
    snapshot_tlv_put_string(out, AUDIO_TAG_LABEL, d->label);
    if (d->emit_unknown_skippable) snapshot_tlv_put_u64(out, AUDIO_TAG_FUTURE_HINT, 0x123456789abcdef0ULL);
    if (d->emit_unknown_required) snapshot_tlv_put_u32(out, AUDIO_TAG_FUTURE_REQUIRED, 42);
    snapshot_tlv_end(out);
    return out->error;
}

static int fake_audio_restore(void *ctx, uint16_t format_version, const struct KernelFiles *files,
                              struct KernelSnapshotObject **shared_objects, SnapshotReader *in) {
    (void)files;
    (void)shared_objects;
    FakeAudioDev *d = ctx;
    d->seen_version = format_version;
    uint16_t tag = 0;
    SnapshotReader val;
    int rc;
    while ((rc = snapshot_tlv_next(in, &tag, &val)) > 0) {
        if (tag == AUDIO_TAG_RATE) d->rate = snapshot_get_u32(&val);
        else if (tag == AUDIO_TAG_CHANNELS) d->channels = snapshot_get_u32(&val);
        else if (tag == AUDIO_TAG_LABEL) snapshot_get_string(&val, d->label, sizeof(d->label));
        else {
            int err = snapshot_tlv_unknown(tag);
            if (err) return err;
        }
        if (val.error) return val.error;
    }
    if (rc < 0) return rc;
    d->restored = 1;
    return 0;
}

static void check_tlv_roundtrip(FakeAudioDev *src, FakeAudioDev *dst, int expected) {
    SnapshotBuffer buf = {0};
    SnapshotWriter w;
    snapshot_writer_init(&w, snapshot_collect, &buf);
    snapshot_begin(&w, SNAPSHOT_DEVICE, 0);
    CHECK_EQ(fake_audio_save(src, &w), 0);
    snapshot_end(&w);
    CHECK_EQ(snapshot_writer_finish(&w), 0);
    snapshot_writer_release(&w);

    SnapshotReader reader, body;
    uint32_t type, flags;
    int error = snapshot_reader_init(&reader, buf.data, buf.size);
    CHECK_EQ(error, 0);
    if (!error) {
        int next = snapshot_next(&reader, &type, &flags, &body);
        CHECK_EQ(next, 1);
        if (next == 1) {
            CHECK_EQ(type, SNAPSHOT_DEVICE);
            CHECK_EQ(fake_audio_restore(dst, 1, NULL, NULL, &body), expected);
        }
    }
    free(buf.data);
}

static void test_tlv_roundtrip_and_unknown_policy(void) {
    FakeAudioDev src = {.rate = 48000, .channels = 2, .label = "pulse0", .emit_unknown_skippable = 1};
    FakeAudioDev dst = {0};
    check_tlv_roundtrip(&src, &dst, 0);
    CHECK_EQ(dst.restored, 1);
    CHECK_EQ(dst.rate, 48000);
    CHECK_EQ(dst.channels, 2);
    CHECK(strcmp(dst.label, "pulse0") == 0);

    // Unknown REQUIRED tag must fail fast with -LINUX_ENOTSUP.
    src.emit_unknown_required = 1;
    dst = (FakeAudioDev){0};
    check_tlv_roundtrip(&src, &dst, -LINUX_ENOTSUP);
    CHECK_EQ(dst.restored, 0);
}

static void collect_device_sections(const SnapshotBuffer *buf, KernelSnapshotDeviceInbox *inbox) {
    SnapshotReader reader, body;
    int error = snapshot_reader_init(&reader, buf->data, buf->size);
    CHECK_EQ(error, 0);
    if (error) return;

    uint32_t type, flags;
    int next;
    while ((next = snapshot_next(&reader, &type, &flags, &body)) > 0) {
        if (type == SNAPSHOT_DEVICE) CHECK_EQ(kernel_snapshot_device_inbox_push(inbox, &body), 0);
    }
    CHECK_EQ(next, 0);
}

static void test_devices_registry_dispatch_and_policies(void) {
    FakeAudioDev audio_src = {.rate = 44100, .channels = 2, .label = "pcm0"};
    FakeAudioDev hint_src = {.rate = 96000, .channels = 6, .label = "opt"};

    KernelSnapshotDevices save_devs;
    kernel_snapshot_devices_init(&save_devs);
    KernelSnapshotDevice d_req = {
        .device_type = "audio.pcm",
        .instance_name = "pcm0",
        .format_version = 2,
        .flags = SNAPSHOT_DEV_REQUIRED,
        .ctx = &audio_src,
        .save = fake_audio_save,
        .restore = fake_audio_restore,
    };
    KernelSnapshotDevice d_opt = {
        .device_type = "telemetry.hint",
        .instance_name = "default",
        .format_version = 1,
        .flags = SNAPSHOT_DEV_OPTIONAL,
        .ctx = &hint_src,
        .save = fake_audio_save,
        .restore = fake_audio_restore,
    };
    CHECK_EQ(kernel_snapshot_devices_add(&save_devs, &d_req), 0);
    CHECK_EQ(kernel_snapshot_devices_add(&save_devs, &d_opt), 0);

    SnapshotBuffer buf = {0};
    SnapshotWriter w;
    snapshot_writer_init(&w, snapshot_collect, &buf);
    CHECK_EQ(kernel_snapshot_devices_save(&save_devs, &w), 0);
    CHECK_EQ(snapshot_writer_finish(&w), 0);
    snapshot_writer_release(&w);
    kernel_snapshot_devices_destroy(&save_devs);

    KernelSnapshotDeviceInbox inbox;
    kernel_snapshot_device_inbox_init(&inbox);
    collect_device_sections(&buf, &inbox);
    CHECK_EQ(inbox.count, 2);
    CHECK_EQ(kernel_snapshot_device_inbox_has_type(&inbox, "audio.pcm"), 1);
    CHECK_EQ(kernel_snapshot_device_inbox_has_type(&inbox, "display.wayland"), 0);

    // 1. Restore on a host that has ONLY audio.pcm (and different instance name -> unique type fallback)
    //    and lacks OPTIONAL telemetry.hint -> succeeds!
    FakeAudioDev audio_dst = {0};
    KernelSnapshotDevices restore_devs;
    kernel_snapshot_devices_init(&restore_devs);
    KernelSnapshotDevice d_restore = {
        .device_type = "audio.pcm",
        .instance_name = "primary",
        .format_version = 2,
        .flags = SNAPSHOT_DEV_REQUIRED,
        .ctx = &audio_dst,
        .restore = fake_audio_restore,
    };
    CHECK_EQ(kernel_snapshot_devices_add(&restore_devs, &d_restore), 0);
    char err_msg[128] = {0};
    CHECK_EQ(kernel_snapshot_device_inbox_restore_all(&inbox, &restore_devs, NULL, NULL, err_msg, sizeof(err_msg)), 0);
    CHECK_EQ(audio_dst.restored, 1);
    CHECK_EQ(audio_dst.seen_version, 2);
    CHECK_EQ(audio_dst.rate, 44100);
    CHECK_EQ(audio_dst.channels, 2);
    CHECK(strcmp(audio_dst.label, "pcm0") == 0);
    kernel_snapshot_devices_destroy(&restore_devs);

    // 2. Restore on a host with NO audio.pcm -> REQUIRED device fails fast with -LINUX_ENOTSUP.
    kernel_snapshot_devices_init(&restore_devs);
    err_msg[0] = '\0';
    CHECK_EQ(kernel_snapshot_device_inbox_restore_all(&inbox, &restore_devs, NULL, NULL, err_msg, sizeof(err_msg)),
             -LINUX_ENOTSUP);
    CHECK(strstr(err_msg, "audio.pcm") != NULL);
    kernel_snapshot_devices_destroy(&restore_devs);

    kernel_snapshot_device_inbox_destroy(&inbox);
    free(buf.data);
}

static void test_x86_64_wow64_context_roundtrip(void) {
    unsigned char xsave_src[576] = {0};
    unsigned char xsave_dst[576] = {0};
    GuestContext src = {
        .rax = 0x11223344,
        .rsp = 0x0012ff00,
        .rip = 0x00401000,
        .rflags = 0x246,
        .cs = 0x23,
        .ss = 0x2b,
        .fs = 0x63,
        .gs = 0x6b,
        .compat_tls = {{0x7efdd000u, 0xfffu, 0x51u}, {0x7efde000u, 0xfffffu, 0x51u}, {0, 0, 0}},
        .xsave = xsave_src,
        .xsave_size = sizeof(xsave_src),
        .xsave_features = 0x3,
    };
    unsigned char encoded[1024];
    size_t len = guest_abi_x86_64.context_encode(&src, encoded, sizeof(encoded));
    CHECK(len > 0 && len <= sizeof(encoded));

    GuestContext dst = {.xsave = xsave_dst, .xsave_size = sizeof(xsave_dst), .xsave_features = 0x3};
    CHECK_EQ(guest_abi_x86_64.context_decode(&dst, encoded, len), 0);
    CHECK_EQ(dst.rip, src.rip);
    CHECK_EQ(dst.rsp, src.rsp);
    CHECK_EQ(dst.cs, 0x23);
    CHECK_EQ(dst.ss, 0x2b);
    CHECK_EQ(dst.fs, 0x63);
    CHECK_EQ(dst.gs, 0x6b);
    CHECK_EQ(dst.compat_tls[0][0], 0x7efdd000u);
    CHECK_EQ(dst.compat_tls[0][1], 0xfffu);
    CHECK_EQ(dst.compat_tls[0][2], 0x51u);
    CHECK_EQ(dst.compat_tls[1][0], 0x7efde000u);
}

int main(void) {
    test_tlv_roundtrip_and_unknown_policy();
    test_devices_registry_dispatch_and_policies();
    test_x86_64_wow64_context_roundtrip();
    return check_result();
}
