// The instance's sound card (runtime/core/audio/card.h, refactor/62-audio.md) through Linux's own header,
// which so checks the layouts and numbers of runtime/core/audio/snd_abi.h too. Run with
//
//   vmia run --audio --debug audio-file=FILE --root / sound
//
// tests/linux/audio_file.py then finds in FILE the ramp (samples 0, 1, 2, ... of 16 bits) that `written` and
// `mapped` play: in one stream each, whatever the program did meanwhile. Natively it needs a card
// 0 whose device 0 plays: `modprobe snd-dummy` makes one. `sound held` is for a snapshot, below.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sound/asound.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { RATE = 44100, PERIOD = 441, BUFFER = 16 * PERIOD, FRAME = 4, SECOND = RATE };

static int failures;
#define CHECK(condition) \
    do { if (!(condition)) ++failures, printf("sound.c:%d: %s (errno %d)\n", __LINE__, #condition, errno); } while (0)

static double seconds(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec + now.tv_nsec / 1e9;
}

static void nap(int ms) { usleep(ms * 1000); }

static struct snd_interval *interval(struct snd_pcm_hw_params *params, int which) {
    return &params->intervals[which - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

static struct snd_mask *mask(struct snd_pcm_hw_params *params, int which) {
    return &params->masks[which - SNDRV_PCM_HW_PARAM_FIRST_MASK];
}

static void any(struct snd_pcm_hw_params *params) {
    memset(params, 0, sizeof(*params));
    memset(params->masks, 0xff, sizeof(params->masks));
    for (int i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; ++i)
        params->intervals[i].max = UINT32_MAX;
    params->rmask = ~0u;
    params->info = ~0u;
}

static void only(struct snd_pcm_hw_params *params, int which, unsigned value) {
    *interval(params, which) = (struct snd_interval){.min = value, .max = value, .integer = 1};
}

static void access_only(struct snd_pcm_hw_params *params, int value) {
    memset(mask(params, SNDRV_PCM_HW_PARAM_ACCESS), 0, sizeof(struct snd_mask));
    mask(params, SNDRV_PCM_HW_PARAM_ACCESS)->bits[0] = 1u << value;
}

// The device, 44100 Hz, stereo, periods of 10 ms. A buffer of 160: longer than a busy machine stands still.
static int open_playing(int access, int flags) {
    int fd = open("/dev/snd/pcmC0D0p", O_RDWR | flags);
    CHECK(fd >= 0);
    struct snd_pcm_hw_params params;
    any(&params);
    access_only(&params, access);
    only(&params, SNDRV_PCM_HW_PARAM_RATE, RATE);
    only(&params, SNDRV_PCM_HW_PARAM_CHANNELS, 2);
    only(&params, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, PERIOD);
    only(&params, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, BUFFER);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &params));
    struct snd_pcm_sw_params software = {.period_step = 1, .avail_min = PERIOD, .start_threshold = BUFFER,
                                         .stop_threshold = BUFFER, .proto = SNDRV_PCM_VERSION,
                                         .tstamp_mode = SNDRV_PCM_TSTAMP_ENABLE,
                                         .tstamp_type = SNDRV_PCM_TSTAMP_TYPE_MONOTONIC};
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &software));
    CHECK(software.boundary >= BUFFER && software.boundary % BUFFER == 0);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_PREPARE));
    return fd;
}

static void ramp(int16_t *samples, uint32_t from, int frames) {
    for (int i = 0; i < frames * 2; ++i) samples[i] = (int16_t)(from * 2 + i);
}

static long put(int fd, uint32_t from, int frames) {
    static int16_t samples[2 * SECOND];
    ramp(samples, from, frames);
    struct snd_xferi transfer = {.buf = samples, .frames = frames};
    return ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &transfer) ? -errno : transfer.result;
}

static struct snd_pcm_status status(int fd) {
    struct snd_pcm_status out = {0};
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_STATUS, &out));
    return out;
}

static void control(void) {
    int fd = open("/dev/snd/controlC0", O_RDWR), version, device = -1;
    CHECK(fd >= 0 && !ioctl(fd, SNDRV_CTL_IOCTL_PVERSION, &version) && SNDRV_PROTOCOL_MAJOR(version) == 2);
    struct snd_ctl_card_info card = {0};
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_CARD_INFO, &card) && card.card == 0 && card.id[0]);
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, &device) && device == 0);
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, &device) && device == -1);
    struct snd_pcm_info info = {.device = 0, .stream = SNDRV_PCM_STREAM_PLAYBACK};
    CHECK(!ioctl(fd, SNDRV_CTL_IOCTL_PCM_INFO, &info) && info.name[0]);
    info = (struct snd_pcm_info){.device = 7};
    CHECK(ioctl(fd, SNDRV_CTL_IOCTL_PCM_INFO, &info) && errno == ENXIO);
    close(fd);
}

static void configuration(void) {
    int fd = open("/dev/snd/pcmC0D0p", O_RDWR);
    struct snd_pcm_hw_params params, before;
    CHECK(ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) && errno == EBADFD);
    any(&params);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &params));
    CHECK(interval(&params, SNDRV_PCM_HW_PARAM_RATE)->min <= 44100 && interval(&params, SNDRV_PCM_HW_PARAM_RATE)->max >= 48000);
    CHECK(mask(&params, SNDRV_PCM_HW_PARAM_FORMAT)->bits[0] & 1u << SNDRV_PCM_FORMAT_S16_LE);
    // A time names a size, and a size a time.
    only(&params, SNDRV_PCM_HW_PARAM_RATE, 48000);
    only(&params, SNDRV_PCM_HW_PARAM_PERIOD_TIME, 10000);
    params.rmask = ~0u;
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &params));
    CHECK(interval(&params, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->min == 480 && interval(&params, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->max == 480);
    // What it refuses it leaves alone.
    any(&params);
    only(&params, SNDRV_PCM_HW_PARAM_RATE, 1);
    before = params;
    CHECK(ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &params) && errno == EINVAL && !memcmp(&before, &params, sizeof(params)));
    close(fd);
}

// A second of the ramp: the clock takes a second for it, poll wakes for each period, and after it the
// device is as it was before.
static void written(void) {
    int fd = open_playing(SNDRV_PCM_ACCESS_RW_INTERLEAVED, 0);
    CHECK(put(fd, 0, BUFFER - PERIOD) == BUFFER - PERIOD);
    CHECK(status(fd).state == SNDRV_PCM_STATE_PREPARED && status(fd).avail == PERIOD);
    double start = seconds();
    CHECK(put(fd, BUFFER - PERIOD, PERIOD) == PERIOD); // start_threshold
    CHECK(status(fd).state == SNDRV_PCM_STATE_RUNNING);
    for (int at = BUFFER; at < SECOND; at += PERIOD) {
        struct pollfd wait = {fd, POLLOUT, 0};
        CHECK(poll(&wait, 1, 1000) == 1 && wait.revents == POLLOUT);
        CHECK(put(fd, at, PERIOD) == PERIOD);
    }
    snd_pcm_sframes_t delay = -1;
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DELAY, &delay) && delay > 0 && delay <= BUFFER + RATE / 4); // with the way to the loudspeaker
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DRAIN));
    double took = seconds() - start;
    CHECK(took > 0.99 && took < 1.3);
    CHECK(status(fd).state == SNDRV_PCM_STATE_SETUP);
    close(fd);
}

// The same ramp through the mapped ring, as alsa-lib's conversions play.
static void mapped(void) {
    int fd = open_playing(SNDRV_PCM_ACCESS_MMAP_INTERLEAVED, 0);
    CHECK(mmap(NULL, BUFFER * FRAME, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 1 << 20) == MAP_FAILED);
    int16_t *ring = mmap(NULL, BUFFER * FRAME, PROT_READ | PROT_WRITE, MAP_SHARED, fd, SNDRV_PCM_MMAP_OFFSET_DATA);
    CHECK(ring != MAP_FAILED);
    if (ring == MAP_FAILED) return;
    CHECK(put(fd, 0, PERIOD) == -EINVAL); // it is mapped, not written
    struct snd_pcm_sync_ptr sync = {.flags = SNDRV_PCM_SYNC_PTR_APPL | SNDRV_PCM_SYNC_PTR_AVAIL_MIN};
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_SYNC_PTR, &sync));
    unsigned long pointer = sync.c.control.appl_ptr;
    // Steps that do not divide the ring, so that one goes round its end.
    for (int at = 0, step = 500; at < SECOND; at += step, pointer += step) {
        if (step > SECOND - at) step = SECOND - at;
        while (status(fd).avail < (unsigned)step) {
            struct pollfd wait = {fd, POLLOUT, 0};
            CHECK(poll(&wait, 1, 1000) == 1);
            nap(1);
        }
        for (int i = 0; i < step; ++i) {
            ring[(pointer + i) % BUFFER * 2] = (int16_t)((at + i) * 2);
            ring[(pointer + i) % BUFFER * 2 + 1] = (int16_t)((at + i) * 2 + 1);
        }
        sync = (struct snd_pcm_sync_ptr){.flags = SNDRV_PCM_SYNC_PTR_AVAIL_MIN, .c.control.appl_ptr = pointer + step};
        CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_SYNC_PTR, &sync));
        if (status(fd).state == SNDRV_PCM_STATE_PREPARED && at + step >= BUFFER - step) CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_START));
    }
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DRAIN));
    munmap(ring, BUFFER * FRAME);
    close(fd);
}

static void broken_off(void) {
    int fd = open_playing(SNDRV_PCM_ACCESS_RW_INTERLEAVED, O_NONBLOCK);
    CHECK(put(fd, 0, BUFFER) == BUFFER);
    long more;
    while ((more = put(fd, 0, PERIOD)) > 0) CHECK(more < PERIOD); // what was played since: a frame or so
    CHECK(more == -EAGAIN);
    nap(300);
    struct pollfd wait = {fd, POLLOUT, 0};
    CHECK(poll(&wait, 1, 0) == 1 && (wait.revents & POLLERR));
    CHECK(status(fd).state == SNDRV_PCM_STATE_XRUN && put(fd, 0, PERIOD) == -EPIPE);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) && put(fd, 0, BUFFER) == BUFFER);
    CHECK(status(fd).state == SNDRV_PCM_STATE_RUNNING);
    CHECK(ioctl(fd, SNDRV_PCM_IOCTL_DRAIN) && errno == EAGAIN);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DROP) && status(fd).state == SNDRV_PCM_STATE_SETUP);
    close(fd);
}

static void on_alarm(int number) { (void)number; }

// A signal ends a write that waits, with what it took; and a child of a fork does not disturb the sound.
static void interrupted(void) {
    int fd = open_playing(SNDRV_PCM_ACCESS_RW_INTERLEAVED, 0);
    struct sigaction action = {.sa_handler = on_alarm};
    sigaction(SIGALRM, &action, NULL);
    pid_t child = fork();
    if (!child) _exit(0);
    ualarm(100000, 0);
    long took = put(fd, 0, SECOND);
    CHECK(took >= BUFFER && took < SECOND / 2);
    CHECK(status(fd).state == SNDRV_PCM_STATE_RUNNING);
    int ended;
    CHECK(waitpid(child, &ended, 0) == child && ended == 0);
    CHECK(put(fd, 0, PERIOD) == PERIOD);
    close(fd);
}

// Two devices in use when a snapshot is taken, and three seconds on from there: what the device has played,
// against the clock, is what it was, and nothing tells the program that it stood still.
static void held(void) {
    int fd = open_playing(SNDRV_PCM_ACCESS_RW_INTERLEAVED, O_NONBLOCK);
    int other = open_playing(SNDRV_PCM_ACCESS_MMAP_INTERLEAVED, 0);
    int16_t *ring = mmap(NULL, BUFFER * FRAME, PROT_READ | PROT_WRITE, MAP_SHARED, other, SNDRV_PCM_MMAP_OFFSET_DATA);
    CHECK(ring != MAP_FAILED);
    ring[7] = 1234;
    uint32_t at = 0;
    long result;
    CHECK(put(fd, 0, BUFFER) == BUFFER);
    struct snd_pcm_status first = status(fd), now;
    printf("sound: holding\n");
    do {
        nap(2);
        while ((result = put(fd, at, PERIOD)) > 0) at += result;
        if (result == -ENODEV) { // restored where there is no sound
            printf("sound: no card\n");
            return;
        }
        now = status(fd);
        CHECK(result == -EAGAIN && now.state == SNDRV_PCM_STATE_RUNNING);
        CHECK(now.trigger_tstamp.tv_sec == first.trigger_tstamp.tv_sec && now.trigger_tstamp.tv_nsec == first.trigger_tstamp.tv_nsec);
        if (failures) return;
    } while (now.tstamp.tv_sec < first.tstamp.tv_sec + 3);
    double passed = now.tstamp.tv_sec - now.trigger_tstamp.tv_sec + (now.tstamp.tv_nsec - now.trigger_tstamp.tv_nsec) / 1e9;
    double off = now.hw_ptr - passed * RATE;
    if (off < -2 || off > 2) printf("sound: off by %.1f frames\n", off);
    CHECK(off >= -2 && off <= 2);
    // The ring is what it was, and still the device's.
    CHECK(ring[7] == 1234 && status(other).state == SNDRV_PCM_STATE_PREPARED);
    memset(ring, 0, BUFFER * FRAME);
    ring[0] = 4321;
    struct snd_pcm_sync_ptr sync = {.flags = SNDRV_PCM_SYNC_PTR_APPL | SNDRV_PCM_SYNC_PTR_AVAIL_MIN};
    CHECK(!ioctl(other, SNDRV_PCM_IOCTL_SYNC_PTR, &sync) && sync.c.control.appl_ptr % BUFFER == 0);
    sync.flags = 0;
    sync.c.control.appl_ptr += PERIOD;
    CHECK(!ioctl(other, SNDRV_PCM_IOCTL_SYNC_PTR, &sync) && !ioctl(other, SNDRV_PCM_IOCTL_START));
    CHECK(!ioctl(other, SNDRV_PCM_IOCTL_DRAIN));
}

// Two seconds of a tone of 440 Hz, for the checks that listen (tests/web/sound.mjs).
static void tone(void) {
    int fd = open_playing(SNDRV_PCM_ACCESS_RW_INTERLEAVED, 0);
    static int16_t samples[2 * 2 * SECOND];
    double sine = 0.0626524, cosine = 0.9980354; // of 2 pi 440 / 44100
    double y = 0, x = 12000;
    for (int i = 0; i < 2 * SECOND; ++i) {
        samples[2 * i] = samples[2 * i + 1] = (int16_t)y;
        double next = y * cosine + x * sine;
        x = x * cosine - y * sine;
        y = next;
    }
    struct snd_xferi transfer = {.buf = samples, .frames = 2 * SECOND};
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &transfer) && transfer.result == 2 * SECOND);
    CHECK(!ioctl(fd, SNDRV_PCM_IOCTL_DRAIN));
    close(fd);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && !strcmp(argv[1], "held")) {
        held();
        printf(failures ? "sound: held: %d FAILED\n" : "sound: held: ok\n", failures);
        return failures != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "tone")) {
        tone();
        return failures != 0;
    }
    control();
    configuration();
    written();
    mapped();
    broken_off();
    interrupted();
    printf(failures ? "sound: %d FAILED\n" : "sound: ok\n", failures);
    return failures != 0;
}
