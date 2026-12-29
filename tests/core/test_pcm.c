// The sound card's clock (core/audio/pcm.c) over a host that plays 50 ms behind (HostAudio.lead_ms), as
// the browser page does: what tests/linux/sound.c cannot show natively. And the values a guest may ask to
// wait for that no device reaches. And a snapshot: the sound stays where it was against the guest's
// clock, in the restored instance and in the one that goes on.

#include "check.h"
#include "guest_calls.h"
#include "instance.h"
#include "core/audio/card.h"
#include "core/audio/pcm.h"
#include "core/fd/fd_events.h"
#include "core/task/clock.h"

#include <time.h>

enum { RATE = 44100, PERIOD = 441, BUFFER = 4 * PERIOD, LEAD_MS = 50, LEAD = RATE * LEAD_MS / 1000 };

typedef struct {
    unsigned opened, closed, dropped;
    size_t bytes;
    // By the last stream: when it began, how many frames it has, and the first that are not silent.
    int64_t began;
    uint64_t frames, first;
    int32_t sample;
} Played;

static int64_t play_open(void *ctx, uint32_t rate, uint32_t channels, uint32_t bits) {
    CHECK(rate == RATE && channels == 2 && bits == 16);
    Played *played = ctx;
    played->frames = 0;
    played->sample = 0;
    return ++played->opened;
}
static int64_t play_write(void *ctx, uint32_t stream, const void *pcm, size_t bytes) {
    (void)stream;
    Played *played = ctx;
    const int32_t *frames = pcm;
    played->bytes += bytes;
    if (!played->frames) played->began = kernel_clock_monotonic_ns();
    for (size_t i = 0; i < bytes / 4 && !played->sample; ++i)
        if (frames[i]) played->sample = frames[i], played->first = played->frames + i;
    played->frames += bytes / 4;
    return (int64_t)bytes;
}
static void play_drop(void *ctx, uint32_t stream) { (void)stream; ++((Played *)ctx)->dropped; }
static void play_close(void *ctx, uint32_t stream) { (void)stream; ++((Played *)ctx)->closed; }

static GuestFdResource device;

static int64_t control(uint32_t request, uint64_t argument) {
    return device.ops->ioctl_guest(device.metadata, &memory, request, argument);
}

static void interval(SndPcmHwParams *params, int which, uint32_t value) {
    params->intervals[which] = (SndInterval){value, value, SND_INTERVAL_INTEGER};
}

static SndPcmStatus status(void) {
    uint64_t out = guest_alloc(sizeof(SndPcmStatus));
    CHECK_EQ(control(SND_PCM_STATUS, out), 0);
    return *(SndPcmStatus *)host(out);
}

static int64_t put_from(int32_t first, int frames) { // each frame its number, or all silence from 0
    arena_used = 0; // nothing in it is kept from one call to the next
    uint64_t transfer = guest_alloc(sizeof(SndTransfer)), buffer = guest_alloc((size_t)frames * 4);
    for (int i = 0; first && i < frames; ++i) ((int32_t *)host(buffer))[i] = first + i;
    *(SndTransfer *)host(transfer) = (SndTransfer){.buffer = buffer, .frames = (uint64_t)frames};
    int64_t error = control(SND_PCM_WRITEI_FRAMES, transfer);
    return error ? error : ((SndTransfer *)host(transfer))->result;
}

static int64_t put(int frames) { return put_from(0, frames); }

static void software(uint64_t avail_min, uint64_t stop_threshold) {
    uint64_t at = guest_alloc(sizeof(SndPcmSwParams));
    SndPcmSwParams *params = host(at);
    *params = (SndPcmSwParams){.avail_min = avail_min, .start_threshold = BUFFER, .stop_threshold = stop_threshold};
    CHECK_EQ(control(SND_PCM_SW_PARAMS, at), 0);
}

static void configure(void) {
    uint64_t type = guest_alloc(sizeof(int32_t));
    *(int32_t *)host(type) = SND_TSTAMP_TYPE_MONOTONIC;
    CHECK_EQ(control(SND_PCM_TTSTAMP, type), 0);
    uint64_t at = guest_alloc(sizeof(SndPcmHwParams));
    SndPcmHwParams *params = host(at);
    memset(params->masks, 0xff, sizeof(params->masks));
    params->masks[0] = (SndMask){{1u << SND_ACCESS_RW_INTERLEAVED}};
    for (size_t i = 0; i < sizeof(params->intervals) / sizeof(params->intervals[0]); ++i) params->intervals[i].max = UINT32_MAX;
    interval(params, SND_INTERVAL_RATE, RATE);
    interval(params, SND_INTERVAL_CHANNELS, 2);
    interval(params, SND_INTERVAL_PERIOD_SIZE, PERIOD);
    interval(params, SND_INTERVAL_BUFFER_SIZE, BUFFER);
    CHECK_EQ(control(SND_PCM_HW_PARAMS, at), 0);
    software(PERIOD, BUFFER);
    CHECK_EQ(control(SND_PCM_PREPARE, 0), 0);
}

static void sleep_ms(int ms) { nanosleep(&(struct timespec){ms / 1000, ms % 1000 * 1000000}, NULL); }

typedef struct {
    unsigned char bytes[1024];
    size_t used;
} Saved;

static int collect(void *context, const void *data, size_t size) {
    Saved *saved = context;
    if (size > sizeof(saved->bytes) - saved->used) return -LINUX_ENOSPC;
    memcpy(saved->bytes + saved->used, data, size);
    saved->used += size;
    return 0;
}

static void save(Saved *saved) {
    SnapshotWriter writer;
    snapshot_writer_init(&writer, collect, saved);
    snapshot_begin(&writer, SNAPSHOT_FILE, SNAPSHOT_REQUIRED);
    CHECK_EQ(device.ops->snapshot(device.metadata, &writer), 0);
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);
}

static int restore(Instance *instance, const Saved *saved, GuestFdResource *out) {
    SnapshotReader stream, in;
    uint32_t section, flags;
    CHECK_EQ(snapshot_reader_init(&stream, saved->bytes, saved->used), 0);
    CHECK_EQ(snapshot_next(&stream, &section, &flags, &in), 1);
    CHECK_EQ(snapshot_get_u32(&in), KERNEL_SNAPSHOT_FILE_SOUND);
    CHECK_EQ(snapshot_get_u32(&in), KERNEL_SOUND_PLAYBACK);
    flags = snapshot_get_u32(&in);
    return kernel_pcm_restore(instance, flags, &in, out);
}

// The program writes on after it stood still for `stall` ms: all it has for the time
// since, and 100 ms more. The host then plays each frame at the moment it was to be played before the snapshot.
static void goes_on(const Played *played, int64_t started, int32_t next, int stall) {
    sleep_ms(stall);
    CHECK_EQ(status().state, SND_STATE_RUNNING); // whatever the stall
    unsigned opened = played->opened;
    int32_t end = (int32_t)((kernel_clock_monotonic_ns() - started) * RATE / 1000000000) + RATE / 10;
    while (next < end) {
        int64_t count = put_from(next + 1, end - next); // frame n is n + 1
        if (count == -LINUX_EAGAIN) {
            sleep_ms(1);
            continue;
        }
        CHECK(count > 0);
        if (count <= 0) return;
        next += (int32_t)count;
    }
    CHECK_EQ(played->opened, opened + 1);
    CHECK(played->sample != 0);
    int64_t heard = played->began + (int64_t)played->first * 1000000000 / RATE;
    int64_t due = started + (int64_t)(played->sample - 1) * 1000000000 / RATE;
    int64_t off = heard > due ? heard - due : due - heard;
    if (off >= 2000000) printf("%d ms still: off by %lld us\n", stall, (long long)(heard - due) / 1000);
    CHECK(off < 2000000); // what passes between the clock's reading and the write
    SndPcmStatus now = status();
    CHECK_EQ(now.trigger_tstamp.seconds * 1000000000 + now.trigger_tstamp.nanoseconds, started);
    CHECK_EQ(now.appl_ptr, end);
}

static void check_snapshot(Instance *instance, Played *played) {
    configure();
    CHECK_EQ(put_from(1, BUFFER), BUFFER);
    SndPcmStatus now = status();
    int64_t started = now.trigger_tstamp.seconds * 1000000000 + now.trigger_tstamp.nanoseconds;
    for (int stall = 0; stall <= 300; stall += 150) { // none; both longer than the buffer and the lead
        Saved saved = {.used = 0};
        now = status();
        int32_t written = (int32_t)now.appl_ptr;
        save(&saved);
        GuestFdResource source = device;
        CHECK_EQ(restore(instance, &saved, &device), 0);
        goes_on(played, started, written, stall);
        device.ops->close(device.metadata);
        device = source;
        goes_on(played, started, written, 0); // which stood still longer yet
    }
    // Once it caught up, late is late.
    sleep_ms(200);
    CHECK_EQ(status().state, SND_STATE_XRUN);
    // What is not a device's state is refused.
    Saved saved = {.used = 0};
    save(&saved);
    GuestFdResource restored;
    for (size_t at = 16; at < saved.used; ++at) {
        Saved broken = saved;
        broken.bytes[at] ^= 0x80;
        SnapshotReader stream, in;
        uint32_t section, flags;
        if (snapshot_reader_init(&stream, broken.bytes, broken.used) || snapshot_next(&stream, &section, &flags, &in) != 1) continue;
        for (int i = 0; i < 3; ++i) snapshot_get_u32(&in);
        if (kernel_pcm_restore(instance, KOPEN_RDWR | KOPEN_NONBLOCK, &in, &restored)) continue;
        device.ops->poll_mask(restored.metadata);
        device.ops->next_deadline_ns(restored.metadata, GUEST_EVENT_OUT);
        device.ops->close(restored.metadata);
    }
    CHECK_EQ(control(SND_PCM_PREPARE, 0), 0);
}

int main(void) {
    TestInstance test;
    test_instance_start(&test, 42);
    guest_calls_init();
    Played played = {0};
    const HostAudio host_audio = {.ctx = &played, .open = play_open, .write = play_write, .drop = play_drop,
                                  .close = play_close, .lead_ms = LEAD_MS};
    test.local.instance.audio = kernel_audio_new(&host_audio);
    CHECK_EQ(kernel_pcm_open(&test.local.instance, KOPEN_RDWR | KOPEN_NONBLOCK, &device), 0);
    configure();
    CHECK_EQ(put(BUFFER), BUFFER); // 40 ms, which starts it
    SndPcmStatus now = status();
    CHECK(now.state == SND_STATE_RUNNING && now.delay > LEAD && now.delay <= BUFFER + LEAD);
    CHECK_EQ(played.bytes, BUFFER * 4);

    // 60 ms on, 20 ms past the end of what it wrote and 30 ms before that is heard: the program is told
    // of an empty buffer, not of an underrun, and what it writes now is all heard.
    sleep_ms(60);
    now = status();
    if (now.state == SND_STATE_RUNNING) { // unless this machine slept past the lead too
        CHECK_EQ(now.avail, BUFFER);
        CHECK_EQ(put(BUFFER), BUFFER);
        CHECK_EQ(played.bytes, 2 * BUFFER * 4);
        // The clock went on meanwhile, so the lead fills up again: at once there is room for the 20 ms.
        CHECK(status().avail >= RATE * 15 / 1000);
    }
    // Late by more than the lead is an underrun.
    sleep_ms(150);
    CHECK_EQ(status().state, SND_STATE_XRUN);
    CHECK(device.ops->poll_mask(device.metadata) & GUEST_EVENT_ERR);
    CHECK_EQ(put(PERIOD), -LINUX_EPIPE);
    CHECK_EQ(control(SND_PCM_PREPARE, 0), 0);

    check_snapshot(&test.local.instance, &played);

    // A program that never stops the device and waits for more room than there will be waits for good.
    software(UINT64_MAX, INT64_MAX);
    CHECK_EQ(put(BUFFER), BUFFER);
    CHECK_EQ(device.ops->next_deadline_ns(device.metadata, GUEST_EVENT_OUT), INT64_MAX);
    CHECK_EQ(device.ops->poll_mask(device.metadata), 0);
    CHECK_EQ(control(SND_PCM_DROP, 0), 0);
    CHECK(played.dropped >= 1);

    device.ops->close(device.metadata);
    CHECK_EQ(played.closed, played.opened);
    kernel_audio_free(test.local.instance.audio);
    return check_result();
}
