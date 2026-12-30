#include "core/audio/pcm.h"

#include "core/audio/card.h"
#include "core/audio/pcm_params.h"
#include "core/audio/playhead.h"
#include "core/event/park.h"
#include "core/event/waiter.h"
#include "core/fd/fd_events.h"
#include "core/fs/tmpfs.h"
#include "core/guest.h"
#include "core/host_sync.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/task/clock.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

// Frames are counted from the last prepare: `written` by the program, `played` by the clock. The ABI's
// pointers are those past `origin`, round `boundary`.
//
// What a program writes goes to the host at once, however far ahead of the clock (the buffer is only
// a limit), or at the start if it was written before. The host plays all of it `lead` later than
// the clock (HostAudio.lead_ms). So a program that is late by less than the lead is not heard to be,
// and is not told: `played` waits at `written`, no underrun is reported, and as the clock itself went
// on, the program finds the buffer that much emptier and fills the lead up again.
//
// A program that maps the buffer (alsa-lib does so whenever it converts a format) writes its samples there and moves its
// pointer over them, which is when they go to the host as if written. The ring is an unnamed file of the
// instance's tmpfs, as /dev/fb0's pixels are (core/fs/fbdev.c), so its mappings are shared, forked and
// saved by the tmpfs's rules on every host. It is made at the first mapping and lasts as long as the file.
//
// A snapshot keeps the sound where it is against everything else the program shows: the guest's clock
// goes on over it (core/task/clock.h), and so does the device's, from the same start. Rather than move a
// sample in time the device loses it: what was on its way is silence in the restored instance, and what
// the clock passed while the program stood still is left out (`resumed`, `silent`).
typedef struct {
    struct Instance *instance;
    KernelAudio *audio; // the instance's; NULL: gone
    unsigned flags;
    KernelMutex lock;
    KernelWaiterQueue changed; // the state, by a call: what time changes has a deadline (next_deadline)
    SndPcmState state;
    PcmConfig config;
    uint32_t tstamp_type;
    uint64_t avail_min, start_threshold, stop_threshold, boundary;
    Playhead head;
    uint64_t origin, written, played, avail_max;
    uint32_t stream;       // the host's, 0 until it is needed
    int silent;            // the host has nothing left to play: the next samples have to find their place (align)
    int resumed;           // since a snapshot, until the program caught up with the clock: late is no underrun
    unsigned char *staged; // one buffer: what waits for the start, then what passes through
    uint32_t ring_mount;
    uint64_t ring; // the ring's inode in the tmpfs mount, 0 while there is none
} PcmFile;

// How long a program may stand still for a snapshot, or a restore, and still find its sound where it was.
enum { RESUME_SECONDS = 10 };

static uint64_t lead_frames(const PcmFile *file) {
    return (uint64_t)kernel_audio_host(file->audio)->lead_ms * file->config.rate / 1000;
}

// How late the program may be before it is told.
static uint64_t slack_frames(const PcmFile *file) {
    return file->resumed ? (uint64_t)RESUME_SECONDS * file->config.rate : lead_frames(file);
}

static uint64_t pointer(const PcmFile *file, uint64_t frames) {
    return file->boundary ? (file->origin + frames) % file->boundary : 0; // 0: never configured
}

static uint64_t available(const PcmFile *file) {
    return file->config.buffer_size + file->played - file->written; // more than the buffer once it ran dry
}

static int moving(const PcmFile *file) { return file->state == SND_STATE_RUNNING || file->state == SND_STATE_DRAINING; }

// What the program still has to hear, as ALSA's delay: the buffer and the way to the loudspeaker.
static int64_t delay_of(const PcmFile *file) {
    return (int64_t)(file->written - file->played) + (moving(file) ? (int64_t)lead_frames(file) : 0);
}

// Brings `played` and the state up to `now`.
static void advance(PcmFile *file, int64_t now) {
    if (!moving(file)) return;
    uint64_t at = playhead_at(&file->head, now);
    if (file->state == SND_STATE_DRAINING) {
        file->played = at < file->written ? at : file->written;
        if (file->played == file->written) file->state = SND_STATE_SETUP;
        return;
    }
    if (at > file->written) {
        uint64_t late = at - file->written, slack = slack_frames(file);
        if (late > lead_frames(file)) file->silent = 1;
        at = file->written + (late > slack ? late - slack : 0);
    }
    if (at > file->played) file->played = at; // a program that writes again after it ran dry goes on from there
    uint64_t avail = available(file);
    if (avail > file->avail_max) file->avail_max = avail;
    // Dry by less than the slack has avail == buffer_size, but is no underrun: there `late` is not over.
    if (avail >= file->stop_threshold &&
        (avail != file->config.buffer_size || playhead_at(&file->head, now) >= file->written + slack_frames(file)))
        file->state = SND_STATE_XRUN;
}

// When the clock alone next makes `wanted` frames available, or runs the device dry.
static int64_t available_at(const PcmFile *file, uint64_t wanted) {
    uint64_t size = file->config.buffer_size, slack = slack_frames(file);
    uint64_t dry = file->written + slack + (file->stop_threshold - size);
    if (file->stop_threshold >= file->boundary) dry = UINT64_MAX;
    else if (file->stop_threshold < size)
        dry = file->written + file->stop_threshold > size ? file->written + file->stop_threshold - size : 0;
    uint64_t target = wanted <= size ? (file->written + wanted > size ? file->written + wanted - size : 0)
                      : wanted >= file->boundary ? UINT64_MAX
                                                 : file->written + slack + (wanted - size);
    if (dry < target) target = dry;
    return playhead_when(&file->head, target);
}

static int host_stream(PcmFile *file) {
    if (file->stream) return 0;
    int64_t stream = kernel_audio_play(file->audio, file->config.rate, file->config.channels);
    if (stream < 0) return (int)stream;
    file->stream = (uint32_t)stream;
    return 0;
}

static void stop_host_stream(PcmFile *file) {
    if (file->stream) kernel_audio_stop(file->audio, file->stream);
    file->stream = 0;
}

static int64_t start(PcmFile *file) {
    if (file->state != SND_STATE_PREPARED) return -LINUX_EBADFD;
    if (!file->written) return -LINUX_EPIPE;
    int error = host_stream(file);
    if (!error) error = kernel_audio_write(file->audio, file->stream, file->staged,
                                           (size_t)file->written * file->config.frame_bytes);
    if (error) return error;
    file->head = (Playhead){.rate = file->config.rate, .started_ns = kernel_clock_monotonic_ns()};
    file->state = SND_STATE_RUNNING;
    return 0;
}

static int64_t prepare(PcmFile *file) {
    if (file->state == SND_STATE_OPEN) return -LINUX_EBADFD;
    if (moving(file)) return -LINUX_EBUSY;
    file->origin = pointer(file, file->played) % file->config.buffer_size;
    file->written = file->played = file->avail_max = 0;
    file->silent = file->resumed = 0;
    file->state = SND_STATE_PREPARED;
    return 0;
}

static int64_t drop(PcmFile *file) {
    if (file->state == SND_STATE_OPEN) return -LINUX_EBADFD;
    if (moving(file) && file->stream) kernel_audio_drop(file->audio, file->stream);
    file->state = SND_STATE_SETUP;
    return 0;
}

// What a call that needs a device in use says of one that is not.
static int64_t usable(const PcmFile *file) {
    switch (file->state) {
    case SND_STATE_PREPARED:
    case SND_STATE_RUNNING: return 0;
    case SND_STATE_XRUN: return -LINUX_EPIPE;
    default: return -LINUX_EBADFD;
    }
}

// ---- Waiting ------------------------------------------------------------------------------------

// A call that may wait: one try under the lock, which says it has to with WAIT and until when at the
// latest (*deadline; < 0: until the state changes).
#define WAIT INT64_MIN
typedef struct PcmTry {
    int64_t (*run)(PcmFile *file, struct PcmTry *call);
    const GuestMemory *memory;
    uint64_t buffer, frames, done; // of a write
    int64_t deadline;
    int started; // of a drain
} PcmTry;

static int64_t try_once(PcmFile *file, PcmTry *call) {
    call->deadline = -1;
    kernel_mutex_lock(&file->lock);
    SndPcmState before = file->state;
    advance(file, kernel_clock_monotonic_ns());
    int64_t result = call->run(file, call);
    int changed = file->state != before;
    kernel_mutex_unlock(&file->lock);
    if (changed) kernel_wq_notify(&file->changed, GUEST_EVENT_OUT | GUEST_EVENT_ERR);
    return result;
}

static int64_t run_waiting(PcmFile *file, PcmTry *call) {
    int64_t result = try_once(file, call);
    if (result != WAIT) return result;
    if (file->flags & KOPEN_NONBLOCK) return -LINUX_EAGAIN;
    KernelTask *task = kernel_current;
    const uint32_t interest = GUEST_EVENT_OUT | GUEST_EVENT_ERR;
    if (kernel_park_may(task)) {
        KernelParkWait *slot = kernel_park_reserve(task, 1);
        if (!slot) return -LINUX_ENOMEM;
        slot->queue = &file->changed;
        slot->waiter.interest_mask = interest;
        kernel_wq_add(slot->queue, &slot->waiter);
        result = try_once(file, call);
        if (result != WAIT) {
            kernel_park_drop(slot, 1);
            return result;
        }
        kernel_park_progress(task, (int64_t)call->done);
        return kernel_park_hold(task, 1, 0, NULL, call->deadline);
    }
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    KernelWaiter waiter = {.blocker = &blocker, .interest_mask = interest};
    kernel_wq_add(&file->changed, &waiter);
    for (;;) {
        kernel_blocker_reset(&blocker);
        result = try_once(file, call);
        if (result != WAIT) break;
        kernel_block_begin(task);
        int error = kernel_blocker_wait_interruptible(&blocker, call->deadline);
        kernel_block_end(task);
        if (error && error != -LINUX_ETIMEDOUT) {
            result = error;
            break;
        }
    }
    kernel_wq_remove(&file->changed, &waiter);
    kernel_blocker_destroy(&blocker);
    return result;
}

// ---- Writing ------------------------------------------------------------------------------------

// Copies `frames` at the program's pointer out of the ring: silence where nothing ever mapped it.
static int64_t take_from_ring(const PcmFile *file, unsigned char *into, uint64_t frames) {
    size_t frame = file->config.frame_bytes;
    uint64_t size = file->config.buffer_size, at = pointer(file, file->written) % size;
    uint64_t first = frames < size - at ? frames : size - at;
    if (!file->ring) {
        memset(into, 0, (size_t)frames * frame);
        return 0;
    }
    int error = kernel_tmpfs_segment_read(file->instance, file->ring_mount, file->ring, into, first * frame, at * frame);
    if (!error && frames > first)
        error = kernel_tmpfs_segment_read(file->instance, file->ring_mount, file->ring, into + (size_t)first * frame,
                                          (frames - first) * frame, 0);
    return error;
}

// Gives a silent host's stream the place it has by the clock, for a write of `frames`: silence for what
// the clock has yet to pass before it, and *missed of its own first frames that the clock is already past.
static int align(PcmFile *file, uint64_t frames, uint64_t *missed) {
    static const unsigned char silence[4096];
    uint64_t at = playhead_at(&file->head, kernel_clock_monotonic_ns());
    if (at >= file->written + frames) {
        *missed = frames;
        return 0;
    }
    *missed = at > file->written ? at - file->written : 0;
    size_t gap = at < file->written ? (size_t)(file->written - at) * file->config.frame_bytes : 0;
    while (gap) {
        size_t part = gap < sizeof(silence) ? gap : sizeof(silence);
        int error = kernel_audio_write(file->audio, file->stream, silence, part);
        if (error) return error;
        gap -= part;
    }
    file->silent = file->resumed = 0;
    return 0;
}

// Takes `frames` that fit: of the program's memory, or of the ring where `memory` is NULL.
static int64_t take(PcmFile *file, const GuestMemory *memory, uint64_t buffer, uint64_t frames) {
    size_t frame = file->config.frame_bytes, bytes = (size_t)frames * frame;
    int staging = file->state == SND_STATE_PREPARED;
    unsigned char *into = file->staged + (staging ? (size_t)file->written * frame : 0);
    if (!memory) {
        int64_t error = take_from_ring(file, into, frames);
        if (error) return error;
    } else if (guest_copy_in(memory, buffer, into, bytes)) {
        return -LINUX_EFAULT;
    }
    if (!staging) {
        uint64_t missed = 0;
        int error = host_stream(file);
        if (!error && file->silent) error = align(file, frames, &missed);
        if (!error && missed < frames)
            error = kernel_audio_write(file->audio, file->stream, into + (size_t)missed * frame,
                                       bytes - (size_t)missed * frame);
        if (error) return error;
    }
    file->written += frames;
    return staging && file->written >= file->start_threshold ? start(file) : 0;
}

static int64_t try_write(PcmFile *file, PcmTry *call) {
    int64_t error = usable(file);
    if (!error && file->config.access != SND_ACCESS_RW_INTERLEAVED && file->config.channels > 1) error = -LINUX_EINVAL;
    while (!error && call->done < call->frames) {
        uint64_t left = call->frames - call->done, frames = available(file);
        if (!frames) {
            // The device wakes a writer every avail_min frames, or when the rest of the write fits.
            uint64_t wanted = left < file->avail_min ? left : file->avail_min;
            if (wanted > file->config.buffer_size) wanted = file->config.buffer_size;
            if (file->state == SND_STATE_RUNNING) call->deadline = available_at(file, wanted);
            if (call->done && (file->flags & KOPEN_NONBLOCK)) break;
            return WAIT;
        }
        if (frames > left) frames = left;
        if (frames > file->config.buffer_size) frames = file->config.buffer_size;
        error = take(file, call->memory, call->buffer + call->done * file->config.frame_bytes, frames);
        if (!error) call->done += frames;
    }
    return call->done ? (int64_t)call->done : error;
}

static int64_t write_frames(PcmFile *file, const GuestMemory *memory, uint64_t address) {
    SndTransfer transfer;
    if (guest_copy_in(memory, address, &transfer, sizeof(transfer))) return -LINUX_EFAULT;
    if (transfer.frames > INT64_MAX) return -LINUX_EINVAL;
    int64_t before = kernel_park_redo(kernel_current);
    PcmTry call = {.run = try_write, .memory = memory, .buffer = transfer.buffer, .frames = transfer.frames,
                   .done = before > 0 ? (uint64_t)before : 0};
    int64_t result = run_waiting(file, &call);
    if (result == KERNEL_PARK) return result;
    if (result < 0 && call.done) result = (int64_t)call.done; // interrupted after it took some
    transfer.result = result;
    if (guest_copy_out(memory, address, &transfer.result, sizeof(transfer.result))) return -LINUX_EFAULT;
    return result < 0 ? result : 0;
}

static int64_t try_drain(PcmFile *file, PcmTry *call) {
    int64_t error;
    switch (file->state) {
    case SND_STATE_OPEN: return -LINUX_EBADFD;
    case SND_STATE_PREPARED:
        if (!file->written) {
            file->state = SND_STATE_SETUP;
            return 0;
        }
        if ((error = start(file))) return error;
        file->state = SND_STATE_DRAINING;
        break;
    case SND_STATE_RUNNING: file->state = SND_STATE_DRAINING; break;
    case SND_STATE_DRAINING: break;
    default: file->state = SND_STATE_SETUP; return 0;
    }
    call->started = 1;
    call->deadline = playhead_when(&file->head, file->written);
    return WAIT;
}

static int64_t drain(PcmFile *file) {
    int again = kernel_park_again(kernel_current);
    PcmTry call = {.run = try_drain};
    int64_t result = run_waiting(file, &call);
    // The clock is through; what is left is the host's own delay, which a program that ends now
    // would take with it.
    if (!result && (again || call.started) && file->stream) kernel_audio_drain(file->audio, file->stream);
    return result;
}

// ---- Configuration ------------------------------------------------------------------------------

// As in Linux, a refused refinement leaves the caller's parameters as they were: alsa-lib's conversion
// asks first for a device it can map, and from the same parameters then for one it can write to.
static int64_t hw_refine(const GuestMemory *memory, uint64_t address) {
    SndPcmHwParams params;
    if (guest_copy_in(memory, address, &params, sizeof(params))) return -LINUX_EFAULT;
    int error = pcm_params_refine(&params);
    if (error) return error;
    return guest_copy_out(memory, address, &params, sizeof(params)) ? -LINUX_EFAULT : 0;
}

static int64_t hw_free(PcmFile *file) {
    if (file->state != SND_STATE_SETUP && file->state != SND_STATE_PREPARED) return -LINUX_EBADFD;
    stop_host_stream(file);
    free(file->staged);
    file->staged = NULL;
    file->state = SND_STATE_OPEN;
    return 0;
}

static int configure(PcmFile *file, const PcmConfig *config) {
    unsigned char *staged = malloc((size_t)config->buffer_size * config->frame_bytes);
    if (!staged) return -LINUX_ENOMEM;
    stop_host_stream(file);
    free(file->staged);
    file->staged = staged;
    file->config = *config;
    file->origin = file->written = file->played = file->avail_max = 0;
    file->silent = file->resumed = 0;
    file->avail_min = config->period_size;
    file->start_threshold = 1;
    file->stop_threshold = config->buffer_size;
    file->boundary = config->buffer_size;
    while (file->boundary * 2 <= (uint64_t)INT64_MAX - config->buffer_size) file->boundary *= 2;
    file->state = SND_STATE_SETUP;
    return 0;
}

static int64_t hw_params(PcmFile *file, const GuestMemory *memory, uint64_t address) {
    SndPcmHwParams params;
    PcmConfig config;
    if (file->state != SND_STATE_OPEN && file->state != SND_STATE_SETUP && file->state != SND_STATE_PREPARED)
        return -LINUX_EBADFD;
    if (guest_copy_in(memory, address, &params, sizeof(params))) return -LINUX_EFAULT;
    int error = pcm_params_choose(&params, &config);
    if (!error) error = configure(file, &config);
    if (!error && (error = host_stream(file))) file->state = SND_STATE_OPEN; // a host that cannot play says so here
    if (error) return error;
    return guest_copy_out(memory, address, &params, sizeof(params)) ? -LINUX_EFAULT : 0;
}

static int64_t sw_params(PcmFile *file, const GuestMemory *memory, uint64_t address) {
    SndPcmSwParams params;
    if (file->state == SND_STATE_OPEN) return -LINUX_EBADFD;
    if (guest_copy_in(memory, address, &params, sizeof(params))) return -LINUX_EFAULT;
    if (params.tstamp_mode < 0 || params.tstamp_mode > 1 || !params.avail_min) return -LINUX_EINVAL;
    if (params.proto >= 0x2000c) { // before 2.0.12 there was no such field
        if (params.tstamp_type > SND_TSTAMP_TYPE_MONOTONIC_RAW) return -LINUX_EINVAL;
        file->tstamp_type = params.tstamp_type;
    }
    file->avail_min = params.avail_min;
    file->start_threshold = params.start_threshold;
    file->stop_threshold = params.stop_threshold;
    // silence_threshold and silence_size: an empty stream is silent here whatever they say.
    params.boundary = file->boundary;
    return guest_copy_out(memory, address, &params, sizeof(params)) ? -LINUX_EFAULT : 0;
}

// ---- What it says of itself ---------------------------------------------------------------------

static SndTimespec timestamp(const PcmFile *file, int64_t monotonic) {
    int64_t now = monotonic;
    if (file->tstamp_type == SND_TSTAMP_TYPE_GETTIMEOFDAY)
        now += kernel_clock_realtime_ns() - kernel_clock_monotonic_ns();
    return (SndTimespec){now / 1000000000, now % 1000000000};
}

static int64_t status(PcmFile *file, const GuestMemory *memory, uint64_t address, int64_t now) {
    SndPcmStatus out = {.state = file->state, .suspended_state = file->state};
    if (file->state != SND_STATE_OPEN) {
        if (file->head.rate) out.trigger_tstamp = timestamp(file, file->head.started_ns);
        out.tstamp = out.driver_tstamp = timestamp(file, now);
        out.appl_ptr = pointer(file, file->written);
        out.hw_ptr = pointer(file, file->played);
        out.delay = delay_of(file);
        out.avail = available(file);
        out.avail_max = file->avail_max > out.avail ? file->avail_max : out.avail;
        file->avail_max = 0;
    }
    return guest_copy_out(memory, address, &out, sizeof(out)) ? -LINUX_EFAULT : 0;
}

// Moves the program's pointer to `target`, over what it put in the ring. -EINVAL for one behind (SND_INFO_NO_REWINDS).
static int64_t move_pointer(PcmFile *file, uint64_t target) {
    if (target >= file->boundary) return -LINUX_EINVAL;
    uint64_t now = pointer(file, file->written);
    uint64_t frames = target >= now ? target - now : target + (file->boundary - now);
    if (!frames) return 0;
    if (frames > available(file) || usable(file)) return -LINUX_EINVAL;
    while (frames) {
        uint64_t part = frames < file->config.buffer_size ? frames : file->config.buffer_size;
        int64_t error = take(file, NULL, 0, part);
        if (error) return error;
        frames -= part;
    }
    return 0;
}

static int64_t sync_pointers(PcmFile *file, const GuestMemory *memory, uint64_t address, int64_t now) {
    SndPcmSyncPtr sync, out = {0};
    if (guest_copy_in(memory, address, &sync, sizeof(sync))) return -LINUX_EFAULT;
    if (sync.flags & SND_SYNC_PTR_HWSYNC) {
        int64_t error = file->state == SND_STATE_DRAINING ? 0 : usable(file);
        if (error) return error;
    }
    // A device not configured yet has a state to tell and no pointers: alsa-lib asks as it opens it.
    if (file->state != SND_STATE_OPEN && !(sync.flags & SND_SYNC_PTR_APPL)) {
        int64_t error = move_pointer(file, sync.control.appl_ptr);
        if (error) return error;
    }
    if (!(sync.flags & SND_SYNC_PTR_AVAIL_MIN) && sync.control.avail_min) file->avail_min = sync.control.avail_min;
    out.flags = sync.flags;
    out.status.state = out.status.suspended_state = file->state;
    out.status.hw_ptr = pointer(file, file->played);
    out.status.tstamp = timestamp(file, now);
    out.control.appl_ptr = pointer(file, file->written);
    out.control.avail_min = file->avail_min;
    return guest_copy_out(memory, address, &out, sizeof(out)) ? -LINUX_EFAULT : 0;
}

static int64_t forward(PcmFile *file, const GuestMemory *memory, uint64_t address) {
    uint64_t frames;
    if (guest_copy_in(memory, address, &frames, sizeof(frames))) return -LINUX_EFAULT;
    int64_t error = usable(file);
    if (error) return error;
    if (frames > available(file)) frames = available(file);
    if (frames && (error = move_pointer(file, pointer(file, file->written + frames)))) return error;
    return guest_copy_out(memory, address, &frames, sizeof(frames)) ? -LINUX_EFAULT : 0;
}

static int64_t channel_info(const PcmFile *file, const GuestMemory *memory, uint64_t address) {
    SndPcmChannelInfo info;
    if (guest_copy_in(memory, address, &info, sizeof(info))) return -LINUX_EFAULT;
    if (file->state == SND_STATE_OPEN) return -LINUX_EBADFD;
    if (info.channel >= file->config.channels) return -LINUX_EINVAL;
    info.offset = 0;
    info.first = info.channel * PCM_SAMPLE_BITS;
    info.step = file->config.frame_bytes * 8;
    return guest_copy_out(memory, address, &info, sizeof(info)) ? -LINUX_EFAULT : 0;
}

void kernel_pcm_info(SndPcmInfo *info) {
    *info = (SndPcmInfo){.device = 0, .subdevice = 0, .stream = 0, .card = 0, .id = "vmia", .name = "vmia playback",
                         .subname = "subdevice #0", .dev_class = SND_CLASS_GENERIC, .subdevices_count = 1,
                         .subdevices_avail = 1};
}

// ---- The file -----------------------------------------------------------------------------------

// Everything that does not wait, under the lock.
static int64_t pcm_command(PcmFile *file, const GuestMemory *memory, uint32_t request, uint64_t argument, int64_t now) {
    int64_t error;
    int32_t number;
    uint64_t frames = 0;
    switch (request) {
    case SND_PCM_TTSTAMP:
        if (guest_copy_in(memory, argument, &number, sizeof(number))) return -LINUX_EFAULT;
        if (number < 0 || number > SND_TSTAMP_TYPE_MONOTONIC_RAW) return -LINUX_EINVAL;
        file->tstamp_type = (uint32_t)number;
        return 0;
    case SND_PCM_HW_PARAMS: return hw_params(file, memory, argument);
    case SND_PCM_HW_FREE: return hw_free(file);
    case SND_PCM_SW_PARAMS: return sw_params(file, memory, argument);
    case SND_PCM_STATUS:
    case SND_PCM_STATUS_EXT: return status(file, memory, argument, now);
    case SND_PCM_SYNC_PTR: return sync_pointers(file, memory, argument, now);
    case SND_PCM_CHANNEL_INFO: return channel_info(file, memory, argument);
    case SND_PCM_HWSYNC: return file->state == SND_STATE_DRAINING ? 0 : usable(file);
    case SND_PCM_DELAY: {
        if (file->state != SND_STATE_DRAINING && (error = usable(file))) return error;
        int64_t delay = delay_of(file);
        return guest_copy_out(memory, argument, &delay, sizeof(delay)) ? -LINUX_EFAULT : 0;
    }
    case SND_PCM_PREPARE: return prepare(file);
    case SND_PCM_START: return start(file);
    case SND_PCM_DROP: return drop(file);
    case SND_PCM_RESET:
        if ((error = usable(file))) return error;
        if (file->state == SND_STATE_PREPARED) {
            file->written = 0;
        } else if (file->written > file->played) { // the clock goes on, from here
            file->origin = pointer(file, file->played);
            file->written = file->played = 0;
            file->resumed = 0;
            file->head.started_ns = now;
            if (file->stream) kernel_audio_drop(file->audio, file->stream);
        }
        return 0;
    case SND_PCM_XRUN:
        if (file->state == SND_STATE_XRUN) return 0;
        if (file->state != SND_STATE_RUNNING) return -LINUX_EBADFD;
        if (file->stream) kernel_audio_drop(file->audio, file->stream);
        file->state = SND_STATE_XRUN;
        return 0;
    case SND_PCM_FORWARD: return forward(file, memory, argument);
    case SND_PCM_REWIND: // 0 frames: a device that cannot (SND_INFO_NO_REWINDS)
        if ((error = usable(file))) return error;
        return guest_copy_out(memory, argument, &frames, sizeof(frames)) ? -LINUX_EFAULT : 0;
    case SND_PCM_PAUSE:
    case SND_PCM_RESUME: return -LINUX_ENOSYS; // as Linux, of a device whose info lacks them
    default: return -LINUX_ENOTTY;
    }
}

static int64_t pcm_ioctl(void *object, const GuestMemory *memory, uint32_t request, uint64_t argument) {
    PcmFile *file = object;
    if (!file->audio) return -LINUX_ENODEV;
    int32_t number;
    switch (request) {
    case SND_PCM_PVERSION:
        number = SND_PCM_VERSION;
        return guest_copy_out(memory, argument, &number, sizeof(number)) ? -LINUX_EFAULT : 0;
    case SND_PCM_INFO: {
        SndPcmInfo info;
        kernel_pcm_info(&info);
        return guest_copy_out(memory, argument, &info, sizeof(info)) ? -LINUX_EFAULT : 0;
    }
    case SND_PCM_TSTAMP: // the oldest of its kind, which chooses nothing any more
    case SND_PCM_USER_PVERSION:
        return guest_copy_in(memory, argument, &number, sizeof(number)) ? -LINUX_EFAULT : 0;
    case SND_PCM_HW_REFINE: return hw_refine(memory, argument);
    case SND_PCM_WRITEI_FRAMES: return write_frames(file, memory, argument);
    case SND_PCM_DRAIN: return drain(file);
    default: break;
    }
    kernel_mutex_lock(&file->lock);
    int64_t now = kernel_clock_monotonic_ns();
    SndPcmState before = file->state;
    advance(file, now);
    int64_t result = pcm_command(file, memory, request, argument, now);
    int changed = file->state != before;
    kernel_mutex_unlock(&file->lock);
    if (changed) kernel_wq_notify(&file->changed, GUEST_EVENT_OUT | GUEST_EVENT_ERR);
    return result;
}

// mmap: the ring at offset 0. The status and control pages, at SNDRV_PCM_MMAP_OFFSET_*, are not to be
// had, as of a Linux device whose memory is not coherent: alsa-lib asks SND_PCM_SYNC_PTR instead.
static int pcm_memory_object(void *object, uint64_t end, uint64_t *offset, int64_t *handle, uint64_t *capacity,
                             uint64_t *inode) {
    PcmFile *file = object;
    if (!file->audio) return -LINUX_ENODEV;
    if (*offset >= 0x80000000u) return -LINUX_ENXIO;
    kernel_mutex_lock(&file->lock);
    int error = 0;
    uint64_t identity;
    if (file->state == SND_STATE_OPEN) error = -LINUX_EBADFD;
    else if (file->config.access != SND_ACCESS_MMAP_INTERLEAVED || end > PCM_BUFFER_BYTES_MAX || end < *offset)
        error = -LINUX_EINVAL;
    else if (!file->ring)
        error = kernel_tmpfs_segment_create(file->instance, PCM_BUFFER_BYTES_MAX, 0, &file->ring_mount, &file->ring,
                                            &identity);
    if (!error)
        error = kernel_tmpfs_segment_object(file->instance, file->ring_mount, file->ring, PCM_BUFFER_BYTES_MAX, handle,
                                            capacity, inode);
    kernel_mutex_unlock(&file->lock);
    return error;
}

static uint32_t pcm_poll(void *object) {
    PcmFile *file = object;
    const uint32_t broken = GUEST_EVENT_OUT | GUEST_EVENT_WRNORM | GUEST_EVENT_ERR;
    if (!file->audio) return broken;
    uint32_t mask = 0;
    kernel_mutex_lock(&file->lock);
    advance(file, kernel_clock_monotonic_ns());
    switch (file->state) {
    case SND_STATE_PREPARED:
    case SND_STATE_RUNNING:
        if (available(file) >= file->avail_min) mask = GUEST_EVENT_OUT | GUEST_EVENT_WRNORM;
        break;
    case SND_STATE_DRAINING: break;
    default: mask = broken; break;
    }
    kernel_mutex_unlock(&file->lock);
    return mask;
}

static int64_t pcm_next_deadline(void *object, uint32_t interest) {
    (void)interest; // an error comes unasked
    PcmFile *file = object;
    if (!file->audio) return -1;
    int64_t deadline = -1;
    kernel_mutex_lock(&file->lock);
    if (file->state == SND_STATE_RUNNING) deadline = available_at(file, file->avail_min);
    else if (file->state == SND_STATE_DRAINING) deadline = playhead_when(&file->head, file->written);
    kernel_mutex_unlock(&file->lock);
    return deadline;
}

static KernelWaiterQueue *pcm_wait_queue(void *object, int for_write) {
    (void)for_write;
    return &((PcmFile *)object)->changed;
}

static int pcm_stat(void *object, KernelStat *out) {
    (void)object;
    kernel_sound_stat(KERNEL_SOUND_PLAYBACK, out);
    return 0;
}

static int pcm_get_flags(void *object) { return (int)((PcmFile *)object)->flags; }

static int pcm_set_flags(void *object, unsigned flags) {
    PcmFile *file = object;
    file->flags = (file->flags & KOPEN_ACCMODE) | (flags & (KOPEN_NONBLOCK | KOPEN_APPEND));
    return 0;
}

static int pcm_describe(void *object, char *out, size_t capacity) {
    (void)object;
    static const char path[] = "/dev/snd/pcmC0D0p";
    if (capacity < sizeof(path)) return -LINUX_ENAMETOOLONG;
    memcpy(out, path, sizeof(path));
    return 0;
}

// The child has no part in the parent's sound: the host's connection, its threads and locks are the
// parent's (refactor/62-audio.md, section 5).
static int pcm_after_fork(void *object, int in_child) {
    PcmFile *file = object;
    if (!in_child) return 0;
    file->audio = NULL;
    file->stream = 0;
    file->ring = 0;
    kernel_mutex_init(&file->lock);
    kernel_wq_forked(&file->changed);
    return 0;
}

// The restored device plays on from here, and so does this one if its instance goes on: both stood still
// meanwhile, and both begin a stream of the host's anew, at the place the clock gives it. The state
// is the last the program saw: how long the saving took so far is no underrun of its.
static int pcm_snapshot(void *object, SnapshotWriter *out) {
    PcmFile *file = object;
    kernel_mutex_lock(&file->lock);
    snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_SOUND);
    snapshot_put_u32(out, KERNEL_SOUND_PLAYBACK);
    snapshot_put_u32(out, file->flags);
    snapshot_put_u32(out, file->state);
    snapshot_put_u32(out, file->tstamp_type);
    snapshot_put_u32(out, file->config.access);
    snapshot_put_u32(out, file->config.rate);
    snapshot_put_u32(out, file->config.channels);
    snapshot_put_u32(out, file->config.period_size);
    snapshot_put_u32(out, file->config.buffer_size);
    snapshot_put_u64(out, file->avail_min);
    snapshot_put_u64(out, file->start_threshold);
    snapshot_put_u64(out, file->stop_threshold);
    snapshot_put_u64(out, file->origin);
    snapshot_put_u64(out, file->written);
    snapshot_put_u64(out, file->played);
    snapshot_put_u64(out, (uint64_t)file->head.started_ns);
    const char *mount = file->ring ? kernel_tmpfs_segment_mount(file->instance, file->ring_mount) : NULL;
    snapshot_put_u64(out, mount ? file->ring : 0);
    snapshot_put_string(out, mount ? mount : "");
    if (file->audio && moving(file)) {
        stop_host_stream(file); // which still plays what it has
        file->silent = file->resumed = 1;
    }
    kernel_mutex_unlock(&file->lock);
    return 0;
}

static void pcm_close(void *object) {
    PcmFile *file = object;
    if (file->audio && file->stream) {
        if (file->state == SND_STATE_RUNNING) kernel_audio_drop(file->audio, file->stream);
        stop_host_stream(file);
    }
    if (file->ring) kernel_tmpfs_segment_release(file->instance, file->ring_mount, file->ring); // its mappings keep it
    free(file->staged);
    kernel_wq_destroy(&file->changed);
    kernel_mutex_destroy(&file->lock);
    free(file);
}

static const KernelFileOps pcm_ops = {
    .scope = KSCOPE_PROCESS,
    .after_fork = pcm_after_fork,
    .ioctl_guest = pcm_ioctl,
    .concurrent_ioctl = 1, // the stream is under the file's lock
    .memory_object = pcm_memory_object,
    .poll_mask = pcm_poll,
    .wait_queue = pcm_wait_queue,
    .next_deadline_ns = pcm_next_deadline,
    .get_flags = pcm_get_flags,
    .set_flags = pcm_set_flags,
    .stat = pcm_stat,
    .describe = pcm_describe,
    .snapshot = pcm_snapshot,
    .close = pcm_close,
};

int kernel_pcm_open(Instance *instance, unsigned flags, GuestFdResource *out) {
    PcmFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    file->instance = instance;
    file->audio = instance ? instance->audio : NULL;
    file->flags = flags & (KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_APPEND);
    file->state = SND_STATE_OPEN;
    kernel_mutex_init(&file->lock);
    kernel_wq_init(&file->changed);
    *out = (GuestFdResource){.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &pcm_ops};
    return 0;
}

int kernel_pcm_restore(Instance *instance, unsigned flags, SnapshotReader *in, GuestFdResource *out) {
    uint32_t state = snapshot_get_u32(in), tstamp_type = snapshot_get_u32(in);
    PcmConfig config = {.access = snapshot_get_u32(in)};
    config.rate = snapshot_get_u32(in);
    config.channels = snapshot_get_u32(in);
    config.period_size = snapshot_get_u32(in);
    config.buffer_size = snapshot_get_u32(in);
    config.frame_bytes = config.channels * (PCM_SAMPLE_BITS / 8);
    uint64_t avail_min = snapshot_get_u64(in), start_threshold = snapshot_get_u64(in);
    uint64_t stop_threshold = snapshot_get_u64(in), origin = snapshot_get_u64(in);
    uint64_t written = snapshot_get_u64(in), played = snapshot_get_u64(in);
    int64_t started_ns = (int64_t)snapshot_get_u64(in);
    uint64_t ring = snapshot_get_u64(in);
    char mount[64];
    snapshot_get_string(in, mount, sizeof(mount));
    if (in->error) return in->error;
    const uint64_t frames_max = (uint64_t)1 << 62; // what no device plays
    if (state > SND_STATE_DRAINING || written > frames_max || played > frames_max || started_ns < 0 || tstamp_type > SND_TSTAMP_TYPE_MONOTONIC_RAW)
        return -LINUX_EINVAL;
    if (state != SND_STATE_OPEN &&
        ((config.access != SND_ACCESS_MMAP_INTERLEAVED && config.access != SND_ACCESS_RW_INTERLEAVED) ||
         config.rate < PCM_RATE_MIN || config.rate > PCM_RATE_MAX || !config.channels ||
         config.channels > PCM_CHANNELS_MAX || !config.period_size || !config.buffer_size || !avail_min ||
         config.buffer_size > PCM_BUFFER_BYTES_MAX / config.frame_bytes || config.period_size > config.buffer_size ||
         (written > played && written - played > config.buffer_size)))
        return -LINUX_EINVAL;
    int error = kernel_pcm_open(instance, flags, out);
    if (error) return error;
    PcmFile *file = out->metadata;
    file->tstamp_type = tstamp_type;
    if (state == SND_STATE_OPEN) return 0;
    error = configure(file, &config);
    // The restored tmpfs brought the ring back, by its inode number, and this file holds it again.
    uint64_t identity;
    if (!error && ring && file->audio) {
        error = kernel_tmpfs_segment_adopt(instance, mount, ring, 0, 1, &file->ring_mount, &identity);
        if (!error) file->ring = ring;
    }
    if (error) {
        pcm_close(file);
        return error;
    }
    file->state = (SndPcmState)state;
    file->avail_min = avail_min;
    file->start_threshold = start_threshold;
    file->stop_threshold = stop_threshold;
    file->origin = origin % file->boundary;
    file->written = written;
    file->played = played;
    file->head = (Playhead){.rate = config.rate, .started_ns = started_ns};
    if (moving(file)) file->silent = file->resumed = 1;
    // What was written before the start is silence too.
    if (state == SND_STATE_PREPARED) memset(file->staged, 0, (size_t)config.buffer_size * config.frame_bytes);
    return 0;
}
