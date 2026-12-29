#include "core/audio/pcm_params.h"

#include "core/linux_errno.h"

#include <string.h>

// An interval's bounds are open or closed, as Linux's: a period of 441 frames at 44100 Hz is 10000 us,
// one of 440 is in (9977, 9978).

static const struct { uint32_t min, max; int integer; } hardware[SND_INTERVALS] = {
    [SND_INTERVAL_SAMPLE_BITS] = {PCM_SAMPLE_BITS, PCM_SAMPLE_BITS, 1},
    [SND_INTERVAL_FRAME_BITS] = {PCM_SAMPLE_BITS, PCM_SAMPLE_BITS * PCM_CHANNELS_MAX, 1},
    [SND_INTERVAL_CHANNELS] = {1, PCM_CHANNELS_MAX, 1},
    [SND_INTERVAL_RATE] = {PCM_RATE_MIN, PCM_RATE_MAX, 1},
    [SND_INTERVAL_PERIOD_TIME] = {1, UINT32_MAX, 0},
    [SND_INTERVAL_PERIOD_SIZE] = {1, PCM_PERIOD_BYTES_MAX, 1},
    [SND_INTERVAL_PERIOD_BYTES] = {PCM_PERIOD_BYTES_MIN, PCM_PERIOD_BYTES_MAX, 1},
    [SND_INTERVAL_PERIODS] = {PCM_PERIODS_MIN, PCM_PERIODS_MAX, 1},
    [SND_INTERVAL_BUFFER_TIME] = {1, UINT32_MAX, 0},
    [SND_INTERVAL_BUFFER_SIZE] = {1, PCM_BUFFER_BYTES_MAX, 1},
    [SND_INTERVAL_BUFFER_BYTES] = {PCM_PERIOD_BYTES_MIN * PCM_PERIODS_MIN, PCM_BUFFER_BYTES_MAX, 1},
    [SND_INTERVAL_TICK_TIME] = {0, UINT32_MAX, 0},
};

// target = a * b * multiplier / (over * divisor); NONE is 1.
enum { NONE = SND_INTERVALS };
static const struct { uint8_t target, a, b, over; uint32_t multiplier, divisor; } relations[] = {
    {SND_INTERVAL_FRAME_BITS, SND_INTERVAL_SAMPLE_BITS, SND_INTERVAL_CHANNELS, NONE, 1, 1},
    {SND_INTERVAL_CHANNELS, SND_INTERVAL_FRAME_BITS, NONE, SND_INTERVAL_SAMPLE_BITS, 1, 1},
    {SND_INTERVAL_RATE, SND_INTERVAL_PERIOD_SIZE, NONE, SND_INTERVAL_PERIOD_TIME, 1000000, 1},
    {SND_INTERVAL_RATE, SND_INTERVAL_BUFFER_SIZE, NONE, SND_INTERVAL_BUFFER_TIME, 1000000, 1},
    {SND_INTERVAL_PERIODS, SND_INTERVAL_BUFFER_SIZE, NONE, SND_INTERVAL_PERIOD_SIZE, 1, 1},
    {SND_INTERVAL_PERIOD_SIZE, SND_INTERVAL_BUFFER_SIZE, NONE, SND_INTERVAL_PERIODS, 1, 1},
    {SND_INTERVAL_PERIOD_SIZE, SND_INTERVAL_PERIOD_BYTES, NONE, SND_INTERVAL_FRAME_BITS, 8, 1},
    {SND_INTERVAL_PERIOD_SIZE, SND_INTERVAL_PERIOD_TIME, SND_INTERVAL_RATE, NONE, 1, 1000000},
    {SND_INTERVAL_BUFFER_SIZE, SND_INTERVAL_PERIOD_SIZE, SND_INTERVAL_PERIODS, NONE, 1, 1},
    {SND_INTERVAL_BUFFER_SIZE, SND_INTERVAL_BUFFER_BYTES, NONE, SND_INTERVAL_FRAME_BITS, 8, 1},
    {SND_INTERVAL_BUFFER_SIZE, SND_INTERVAL_BUFFER_TIME, SND_INTERVAL_RATE, NONE, 1, 1000000},
    {SND_INTERVAL_PERIOD_BYTES, SND_INTERVAL_PERIOD_SIZE, SND_INTERVAL_FRAME_BITS, NONE, 1, 8},
    {SND_INTERVAL_BUFFER_BYTES, SND_INTERVAL_BUFFER_SIZE, SND_INTERVAL_FRAME_BITS, NONE, 1, 8},
    {SND_INTERVAL_PERIOD_TIME, SND_INTERVAL_PERIOD_SIZE, NONE, SND_INTERVAL_RATE, 1000000, 1},
    {SND_INTERVAL_BUFFER_TIME, SND_INTERVAL_BUFFER_SIZE, NONE, SND_INTERVAL_RATE, 1000000, 1},
};

static int same(const SndInterval *a, const SndInterval *b) {
    return a->min == b->min && a->max == b->max && a->flags == b->flags;
}

// `interval` to what it has in common with `with`: 1 when it changed, 0, or -EINVAL when that is nothing.
static int narrow(SndInterval *interval, const SndInterval *with) {
    SndInterval was = *interval;
    if (interval->flags & SND_INTERVAL_EMPTY) return -LINUX_EINVAL;
    if (with->min > interval->min) {
        interval->min = with->min;
        interval->flags = (interval->flags & ~SND_INTERVAL_OPENMIN) | (with->flags & SND_INTERVAL_OPENMIN);
    } else if (with->min == interval->min) {
        interval->flags |= with->flags & SND_INTERVAL_OPENMIN;
    }
    if (with->max < interval->max) {
        interval->max = with->max;
        interval->flags = (interval->flags & ~SND_INTERVAL_OPENMAX) | (with->flags & SND_INTERVAL_OPENMAX);
    } else if (with->max == interval->max) {
        interval->flags |= with->flags & SND_INTERVAL_OPENMAX;
    }
    interval->flags |= with->flags & SND_INTERVAL_INTEGER;
    if (interval->flags & SND_INTERVAL_INTEGER) {
        if ((interval->flags & SND_INTERVAL_OPENMIN) && interval->min < UINT32_MAX) {
            ++interval->min;
            interval->flags &= ~SND_INTERVAL_OPENMIN;
        }
        if ((interval->flags & SND_INTERVAL_OPENMAX) && interval->max) {
            --interval->max;
            interval->flags &= ~SND_INTERVAL_OPENMAX;
        }
    } else if (interval->min == interval->max && !(interval->flags & (SND_INTERVAL_OPENMIN | SND_INTERVAL_OPENMAX))) {
        interval->flags |= SND_INTERVAL_INTEGER;
    }
    if (interval->min > interval->max ||
        (interval->min == interval->max && (interval->flags & (SND_INTERVAL_OPENMIN | SND_INTERVAL_OPENMAX)))) {
        interval->flags |= SND_INTERVAL_EMPTY;
        return -LINUX_EINVAL;
    }
    return !same(&was, interval);
}

// The relation's target as the others leave it. The times are bounded last (refine_intervals starts
// from the sizes), so no product here passes 64 bits: a time of 2^32 us at 96000 Hz is below 2^49.
static SndInterval related(const SndInterval *intervals, size_t relation) {
    static const SndInterval one = {1, 1, SND_INTERVAL_INTEGER};
    const SndInterval *a = &intervals[relations[relation].a];
    const SndInterval *b = relations[relation].b == NONE ? &one : &intervals[relations[relation].b];
    const SndInterval *over = relations[relation].over == NONE ? &one : &intervals[relations[relation].over];
    uint64_t multiplier = relations[relation].multiplier, divisor = relations[relation].divisor;
    SndInterval out = {0, UINT32_MAX, 0};
    uint64_t low = (uint64_t)a->min * b->min * multiplier, under = (uint64_t)over->max * divisor;
    uint64_t min = low / under;
    out.min = min > UINT32_MAX ? UINT32_MAX : (uint32_t)min;
    if (low % under || ((a->flags | b->flags) & SND_INTERVAL_OPENMIN) || (over->flags & SND_INTERVAL_OPENMAX))
        out.flags |= SND_INTERVAL_OPENMIN;
    uint64_t high = (uint64_t)a->max * b->max * multiplier;
    under = (uint64_t)over->min * divisor;
    if (!under) return out; // no upper bound
    uint64_t max = high / under + (high % under != 0);
    if (max > UINT32_MAX) return out;
    out.max = (uint32_t)max;
    if (high % under || ((a->flags | b->flags) & SND_INTERVAL_OPENMAX) || (over->flags & SND_INTERVAL_OPENMIN))
        out.flags |= SND_INTERVAL_OPENMAX;
    return out;
}

static int refine_intervals(SndInterval *intervals) {
    int changed;
    do {
        changed = 0;
        for (size_t i = 0; i < sizeof(relations) / sizeof(relations[0]); ++i) {
            SndInterval with = related(intervals, i);
            int result = narrow(&intervals[relations[i].target], &with);
            if (result < 0) return result;
            changed |= result;
        }
    } while (changed);
    return 0;
}

// `values`: a bit for each the device has, all of them below 32.
static int refine_mask(SndPcmHwParams *params, unsigned which, uint32_t values) {
    SndMask *mask = &params->masks[which], was = *mask;
    uint32_t left = mask->bits[0] & values;
    memset(mask, 0, sizeof(*mask));
    if (!left) return -LINUX_EINVAL;
    mask->bits[0] = left;
    if (memcmp(&was, mask, sizeof(was))) params->cmask |= 1u << which;
    return 0;
}

int pcm_params_refine(SndPcmHwParams *params) {
    params->cmask = 0;
    params->rmask = 0;
    params->info = SND_INFO_MMAP | SND_INFO_MMAP_VALID | SND_INFO_BATCH | SND_INFO_INTERLEAVED |
                   SND_INFO_BLOCK_TRANSFER | SND_INFO_NO_REWINDS;
    params->fifo_size = 0;
    int error;
    if ((error = refine_mask(params, SND_MASK_ACCESS,
                             1u << SND_ACCESS_MMAP_INTERLEAVED | 1u << SND_ACCESS_RW_INTERLEAVED)) ||
        (error = refine_mask(params, SND_MASK_FORMAT, 1u << SND_FORMAT_S16_LE)) ||
        (error = refine_mask(params, SND_MASK_SUBFORMAT, 1u << SND_SUBFORMAT_STD)))
        return error;
    SndInterval was[SND_INTERVALS];
    memcpy(was, params->intervals, sizeof(was));
    for (unsigned i = 0; i < SND_INTERVALS; ++i) {
        const SndInterval bounds = {hardware[i].min, hardware[i].max, hardware[i].integer ? SND_INTERVAL_INTEGER : 0};
        if ((error = narrow(&params->intervals[i], &bounds)) < 0) return error;
    }
    if ((error = refine_intervals(params->intervals))) return error;
    for (unsigned i = 0; i < SND_INTERVALS; ++i)
        if (!same(&was[i], &params->intervals[i])) params->cmask |= 1u << (SND_INTERVAL_FIRST + i);
    const SndInterval *rate = &params->intervals[SND_INTERVAL_RATE];
    params->msbits = PCM_SAMPLE_BITS;
    params->rate_num = rate->min == rate->max ? rate->min : 0;
    params->rate_den = rate->min == rate->max;
    return 0;
}

static int settle(SndPcmHwParams *params, unsigned which, int largest) {
    SndInterval *interval = &params->intervals[which], only = *interval;
    // The end of an open bound is the interval next to it: (9977, 9978) stays that.
    if (largest) {
        only.min = only.max - ((only.flags & SND_INTERVAL_OPENMAX) != 0);
        if (only.min != interval->min) only.flags &= ~SND_INTERVAL_OPENMIN;
    } else {
        only.max = only.min + ((only.flags & SND_INTERVAL_OPENMIN) != 0);
        if (only.max != interval->max) only.flags &= ~SND_INTERVAL_OPENMAX;
        if (only.flags & SND_INTERVAL_OPENMIN) only.flags |= SND_INTERVAL_OPENMAX;
    }
    int result = narrow(interval, &only);
    return result < 0 ? result : refine_intervals(params->intervals);
}

int pcm_params_choose(SndPcmHwParams *params, PcmConfig *config) {
    int error = pcm_params_refine(params);
    if (error) return error;
    SndMask *access = &params->masks[SND_MASK_ACCESS];
    uint32_t first = access->bits[0] & -access->bits[0];
    if (first != access->bits[0]) params->cmask |= 1u << SND_MASK_ACCESS;
    access->bits[0] = first;
    SndInterval was[SND_INTERVALS];
    memcpy(was, params->intervals, sizeof(was));
    // Linux's order. A period's time leaves one size of it at these rates; the size settles it anyway.
    static const struct { uint8_t which, largest; } order[] = {
        {SND_INTERVAL_CHANNELS, 0}, {SND_INTERVAL_RATE, 0}, {SND_INTERVAL_PERIOD_TIME, 0},
        {SND_INTERVAL_PERIOD_SIZE, 0}, {SND_INTERVAL_BUFFER_SIZE, 1}, {SND_INTERVAL_TICK_TIME, 0},
    };
    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); ++i)
        if ((error = settle(params, order[i].which, order[i].largest))) return error;
    for (unsigned i = 0; i < SND_INTERVALS; ++i)
        if (!same(&was[i], &params->intervals[i])) params->cmask |= 1u << (SND_INTERVAL_FIRST + i);
    params->rate_num = params->intervals[SND_INTERVAL_RATE].min;
    params->rate_den = 1;
    *config = (PcmConfig){
        .access = first == 1u << SND_ACCESS_MMAP_INTERLEAVED ? SND_ACCESS_MMAP_INTERLEAVED : SND_ACCESS_RW_INTERLEAVED,
        .rate = params->intervals[SND_INTERVAL_RATE].min,
        .channels = params->intervals[SND_INTERVAL_CHANNELS].min,
        .frame_bytes = params->intervals[SND_INTERVAL_FRAME_BITS].min / 8,
        .period_size = params->intervals[SND_INTERVAL_PERIOD_SIZE].min,
        .buffer_size = params->intervals[SND_INTERVAL_BUFFER_SIZE].min,
    };
    return 0;
}
