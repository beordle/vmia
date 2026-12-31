// What an engine keeps of the instance's shared translations (engine/shadow/share.h, "What an engine
// keeps"): the regions it may share, joining them, the fingerprint's number, and looking translations
// up in the sources.

#include "share.h"
#include "share_aot.h"
#include "../../core/util/sha256.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

int shadow_share_attach_banks(ShadowShare *share, const ShadowSharedBanks *banks, int position_independent) {
    if (!banks->count || banks->count > SHADOW_SHARED_MAX_BANKS || banks->area_bytes < sizeof(ShadowShareArea))
        return -1;
    // A view of the banks elsewhere runs only position-independent code.
    uintptr_t base = banks->view ? banks->view : banks->base;
    if (base != banks->base && !position_independent) return -1;
    banks->lock();
    int attached = !shadow_share_attach(banks->area, banks->base, (uint32_t)banks->count, banks->token);
    banks->unlock();
    if (!attached) return -1;
    share->banks = banks;
    share->base = base;
    share->shift = banks->base - base;
    share->area = banks->area;
    return 0;
}

void shadow_share_records_clear(ShadowShare *share) { share->record_count = 0; }

void shadow_share_reset(ShadowShare *share) {
    share->record_count = 0;
    share->scan_images = 1;
}

void shadow_share_destroy(ShadowShare *share) {
    free(share->records);
    share->records = NULL;
    share->record_count = share->record_capacity = 0;
}

// The index of the first record that ends after `address`.
static size_t record_after(const ShadowShare *share, uint64_t address) {
    size_t low = 0, high = share->record_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (share->records[middle].key.end <= address) low = middle + 1;
        else high = middle;
    }
    return low;
}

ShadowShareRecord *shadow_share_record_at(ShadowShare *share, uint64_t address) {
    size_t at = record_after(share, address);
    ShadowShareRecord *record = at < share->record_count ? &share->records[at] : NULL;
    return record && record->key.start <= address ? record : NULL;
}

// Whether two records are of the same bytes at the same place (their extents aside).
static int same_content(const ShadowShareRegionKey *a, const ShadowShareRegionKey *b) {
    return a->kind == b->kind && !memcmp(a->identity, b->identity, sizeof(a->identity)) && a->origin == b->origin;
}

// Whether `record`, which the process has not joined, may grow by `key`, of the same bytes next to it.
static int joins(const ShadowShareRecord *record, const ShadowShareRegionKey *key) {
    return !record->region && !record->refused && same_content(&record->key, key);
}

// Records `key`, which no record overlaps. A record of the same bytes at the same place right before
// or after it, which the process has not joined, takes it in: one region, as two mappings of
// neighbouring parts of a file, or a mapping split by a change elsewhere, are where the guest's
// memory is one region, which a translation may span. Without memory for it, its code is not shared.
static void add_record(ShadowShare *share, const ShadowShareRegionKey *key) {
    if (key->start >= key->end) return;
    size_t next = record_after(share, key->start);
    ShadowShareRecord *before = next ? &share->records[next - 1] : NULL;
    ShadowShareRecord *after = next < share->record_count ? &share->records[next] : NULL;
    if (before && before->key.end == key->start && joins(before, key)) {
        before->key.end = key->end;
        if (after && after->key.start == key->end && joins(after, key)) {
            before->key.end = after->key.end;
            memmove(after, after + 1, (share->record_count - next - 1) * sizeof(ShadowShareRecord));
            --share->record_count;
        }
        return;
    }
    if (after && after->key.start == key->end && joins(after, key)) {
        after->key.start = key->start;
        return;
    }
    if (share->record_count == share->record_capacity) {
        size_t capacity = share->record_capacity ? 2 * share->record_capacity : 64;
        ShadowShareRecord *records = realloc(share->records, capacity * sizeof(*records));
        if (!records) return;
        if (share->metadata_bytes) *share->metadata_bytes += (capacity - share->record_capacity) * sizeof(*records);
        share->records = records;
        share->record_capacity = capacity;
    }
    size_t at = record_after(share, key->start);
    assert(share->records); // room for one more was made above
    memmove(&share->records[at + 1], &share->records[at], (share->record_count - at) * sizeof(ShadowShareRecord));
    share->records[at] = (ShadowShareRecord){.key = *key};
    ++share->record_count;
}

// What of the records lies in [start, end) goes. A record that straddles a bound keeps its part
// outside, a region of its own: the same bytes, mapped where they were.
static void trim_records(ShadowShare *share, uint64_t start, uint64_t end) {
    size_t first = record_after(share, start), last = first;
    while (last < share->record_count && share->records[last].key.start < end) ++last;
    if (first == last) return;
    ShadowShareRegionKey left = share->records[first].key, right = share->records[last - 1].key;
    memmove(&share->records[first], &share->records[last], (share->record_count - last) * sizeof(ShadowShareRecord));
    share->record_count -= last - first;
    left.end = start;
    right.start = end;
    if (left.start < left.end) add_record(share, &left);
    if (right.start < right.end) add_record(share, &right);
}

// The images in [start, end) as the loader laid them out, which nothing has changed since: each
// region of a private mapping of an image that is executable and not writable.
static void add_images(ShadowShare *share, const GuestMemory *memory, uint64_t start, uint64_t end) {
    for (const GuestRegion *r = memory->objects ? guest_region_overlapping(memory, start, end, NULL) : NULL; r;
         r = guest_region_overlapping(memory, start, end, r)) {
        uint64_t image[2];
        if (!(r->permissions & GUEST_EXEC) || (r->permissions & (GUEST_WRITE | GUEST_SHARED)) ||
            !guest_region_image(memory, r, image))
            continue;
        ShadowShareRegionKey key = {.kind = SHADOW_SHARE_IMAGE, .origin = r->start.value - r->offset,
                                    .start = r->start.value, .end = r->start.value + r->size};
        int persistent = 0;
        if (!share->banks->image_identity || share->banks->image_identity(image[0], image[1], key.identity, &persistent))
            continue;
        if (persistent) key.flags = SHADOW_SHARE_PERSISTENT;
        // Recorded already (a mapping of a library's segment where its loader had it: no change):
        // the record stays as it is, joined or not.
        const ShadowShareRecord *recorded = shadow_share_record_at(share, key.start);
        if (recorded && recorded->key.end >= key.end && same_content(&recorded->key, &key)) continue;
        trim_records(share, key.start, key.end);
        add_record(share, &key);
    }
}

void shadow_share_mapped_images(ShadowShare *share, const GuestMemory *memory, uint64_t start, uint64_t size) {
    if (!share->count || !size || start + size < start) return;
    // Before the first scan, that scan finds them.
    if (!share->out && !share->scan_images) add_images(share, memory, start, start + size);
}

void shadow_share_mapped_file(ShadowShare *share, uint64_t start, uint64_t size, uint64_t offset,
                              const ShadowFileIdentity *file) {
    if (!share->count || !size || start + size < start || share->out) return;
    // The worker reports private mappings of host files only: their stat is the host's.
    ShadowShareRegionKey key = {
        .kind = SHADOW_SHARE_FILE,
        .flags = SHADOW_SHARE_PERSISTENT,
        .identity = {file->dev, file->ino, file->size, (uint64_t)file->mtime_sec, (uint64_t)file->mtime_nsec,
                     (uint64_t)file->ctime_sec, (uint64_t)file->ctime_nsec},
        .origin = start - offset, .start = start, .end = start + size,
    };
    trim_records(share, key.start, key.end);
    add_record(share, &key);
}

void shadow_share_mapped_content(ShadowShare *share, uint64_t start, uint64_t size, uint64_t offset,
                                 const ShadowContentIdentity *content) {
    if (!share->count || !size || start + size < start || share->out) return;
    ShadowShareRegionKey key = shadow_share_content_key(content, start, size, offset);
    trim_records(share, key.start, key.end);
    add_record(share, &key);
}

int shadow_share_changed(ShadowShare *share, uint64_t start, uint64_t size) {
    uint64_t end = start + size < start ? UINT64_MAX : start + size;
    for (size_t at = record_after(share, start); at < share->record_count && share->records[at].key.start < end; ++at)
        if (share->records[at].region) return 1;
    trim_records(share, start, end);
    return 0;
}

size_t shadow_share_evict_joined(ShadowShare *share, uint64_t start, uint64_t size, uint32_t *evicted, size_t cap) {
    uint64_t end = start + size < start ? UINT64_MAX : start + size;
    size_t first = record_after(share, start), last = first;
    size_t count = 0;
    while (last < share->record_count && share->records[last].key.start < end) {
        uint32_t reg = share->records[last].region;
        if (reg) {
            if (share->records[last].key.kind != SHADOW_SHARE_ANON) return cap + 1;
            if (count < cap) evicted[count] = reg;
            ++count;
        }
        ++last;
    }
    if (!count) {
        trim_records(share, start, end);
        return 0;
    }
    if (count > cap) return count;
    // Drop the overlapping records completely (never split a joined or content-hashed record).
    memmove(&share->records[first], &share->records[last], (share->record_count - last) * sizeof(ShadowShareRecord));
    share->record_count -= last - first;
    for (size_t i = 0; i < share->record_count; ++i) {
        share->records[i].prefilled = 0;
        share->records[i].adopt_hits = 0;
    }
    return count;
}

// Joins the region of `record`: all of it is mapped as it was recorded, and it gets its number in
// the index. 1, or 0 when it cannot be shared.
static int join(ShadowShare *share, const GuestMemory *memory, size_t index, ShadowShareRecord *record) {
    for (uint64_t at = record->key.start; at < record->key.end;) {
        if (!guest_memory_region_near(memory, at, &index)) return 0;
        const GuestRegion *r = guest_region_at(memory, index);
        if (!(r->permissions & GUEST_EXEC) || (r->permissions & (GUEST_WRITE | GUEST_SHARED))) return 0;
        at = r->start.value + r->size;
    }
    uint32_t number = shadow_share_find_region(share->area, &record->key);
    if (!number) {
        share->banks->lock();
        number = shadow_share_add_region(share->area, &record->key);
        share->banks->unlock();
    }
    record->region = number;
    // The image made ahead of time has translations only of regions known by their content.
    record->aot_region = number && share->aot ? shadow_aot_region(share->aot, &record->key) : 0;
    return number != 0;
}

// Content-addressed sharing for large immutable anonymous executable mappings (e.g. loaders that
// read code into private anonymous memory and flip it R-X, rather than mmap'ing a host file).
// Keeps regions up to 256 MiB whole so intra-binary direct branches (call/jmp rel32) can all be
// direct-patched in shared code without hitting x86_64_shadow_direct_trampoline across windows.
enum {
    SHADOW_SHARE_ANON_MIN_BYTES = 1u << 20,          // skip small mutable JIT buffers (< 1 MiB)
    SHADOW_SHARE_ANON_WINDOW_BYTES = 64u << 20,      // 64 MiB fallback window for huge (>256 MiB) regions
    SHADOW_SHARE_ANON_WINDOW_THRESHOLD = 256u << 20, // keep whole region up to 256 MiB for full direct linking
};

// Fast 4-lane 256-bit content digest for large anonymous executable VMAs (when not matching a
// pre-built SHA-256 AOT image). Memory-bandwidth bound (~20+ GB/s vs ~1.7 GB/s for SHA-NI) while
// providing 256-bit collision resistance across processes and persistent caches.
static inline uint64_t anon_mix64(uint64_t x) {
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

static void anon_hash256_update(uint64_t s[4], const unsigned char *data, size_t size) {
    uint64_t a = s[0], b = s[1], c = s[2], d = s[3];
    const uint64_t p0 = UINT64_C(0x9e3779b185ebca87);
    const uint64_t p1 = UINT64_C(0xc2b2ae3d27d4eb4f);
    const uint64_t p2 = UINT64_C(0x165667b19e3779f9);
    const uint64_t p3 = UINT64_C(0x85ebca77c2b2ae63);
    size_t i = 0;
    for (; i + 32 <= size; i += 32) {
        uint64_t v0, v1, v2, v3;
        memcpy(&v0, data + i, 8);
        memcpy(&v1, data + i + 8, 8);
        memcpy(&v2, data + i + 16, 8);
        memcpy(&v3, data + i + 24, 8);
        a = (a ^ v0) * p0;
        b = (b ^ v1) * p1;
        c = (c ^ v2) * p2;
        d = (d ^ v3) * p3;
        a = (a << 31) | (a >> 33);
        b = (b << 29) | (b >> 35);
        c = (c << 27) | (c >> 37);
        d = (d << 23) | (d >> 41);
    }
    for (; i < size; ++i) {
        a = (a ^ data[i]) * p0;
        a = (a << 13) | (a >> 51);
    }
    s[0] = a;
    s[1] = b;
    s[2] = c;
    s[3] = d;
}

static ShadowShareRecord *add_anon_content(ShadowShare *share, const GuestMemory *memory, size_t hint, uint64_t rip) {
    if (memory->lazy || (shadow_share_full(share->area) && !share->aot)) return NULL;
    if (!guest_memory_region_near(memory, rip, &hint)) return NULL;
    const GuestRegion *r = guest_region_at(memory, hint);
    uint64_t image[2];
    if (!(r->permissions & GUEST_EXEC) || (r->permissions & (GUEST_WRITE | GUEST_SHARED)) ||
        r->size < SHADOW_SHARE_ANON_MIN_BYTES || guest_region_image(memory, r, image))
        return NULL;
    uint64_t offset = 0, size = r->size;
    if (size > SHADOW_SHARE_ANON_WINDOW_THRESHOLD) {
        offset = ((rip - r->start.value) / SHADOW_SHARE_ANON_WINDOW_BYTES) * SHADOW_SHARE_ANON_WINDOW_BYTES;
        size -= offset;
        if (size > SHADOW_SHARE_ANON_WINDOW_BYTES) size = SHADOW_SHARE_ANON_WINDOW_BYTES;
    }
    uint64_t win_start = r->start.value + offset, win_end = win_start + size;
    // Do not overlap or trim an already recorded file/image region.
    size_t next = record_after(share, win_start);
    if (next < share->record_count && share->records[next].key.start < win_end) return NULL;
    ShadowShareRegionKey key;
    if (share->aot) {
        Sha256 hash;
        sha256_init(&hash);
        for (uint64_t done = 0; done < size;) {
            size_t piece = guest_memory_piece(memory, win_start + done, (size_t)(size - done));
            if (!piece) return NULL;
            sha256_update(&hash, guest_memory_data(memory, win_start + done), piece);
            done += piece;
        }
        ShadowContentIdentity content = {.size = size};
        sha256_final(&hash, content.sha256);
        key = shadow_share_content_key(&content, win_start, size, 0);
    } else {
        uint64_t s[4] = {
            UINT64_C(0x243f6a8885a308d3) ^ size,
            UINT64_C(0x13198a2e03707344) ^ (size << 17),
            UINT64_C(0xa4093822299f31d0) ^ (size >> 7),
            UINT64_C(0x082efa98ec4e6c89) ^ (size * UINT64_C(0x9e3779b185ebca87)),
        };
        for (uint64_t done = 0; done < size;) {
            size_t piece = guest_memory_piece(memory, win_start + done, (size_t)(size - done));
            if (!piece) return NULL;
            anon_hash256_update(s, (const unsigned char *)guest_memory_data(memory, win_start + done), piece);
            done += piece;
        }
        uint64_t m0 = anon_mix64(s[0] ^ s[2] ^ size);
        uint64_t m1 = anon_mix64(s[1] ^ s[3] ^ m0);
        uint64_t m2 = anon_mix64(s[2] ^ s[0] ^ m1);
        uint64_t m3 = anon_mix64(s[3] ^ s[1] ^ m2);
        key = (ShadowShareRegionKey){
            .kind = SHADOW_SHARE_ANON,
            .flags = SHADOW_SHARE_PERSISTENT,
            .identity = {size, m0, m1, m2, m3, 0, 0},
            .origin = win_start,
            .start = win_start,
            .end = win_end,
        };
    }
    add_record(share, &key);
    return shadow_share_record_at(share, rip);
}

int shadow_share_target(ShadowShare *share, const GuestMemory *memory, size_t hint, uint64_t rip, uint32_t *region,
                        uint64_t *end) {
    if (!share->count || share->out) return 0;
    if (share->scan_images) {
        share->scan_images = 0;
        add_images(share, memory, 0, UINT64_MAX);
    }
    ShadowShareRecord *record = shadow_share_record_at(share, rip);
    if (!record) record = add_anon_content(share, memory, hint, rip);
    if (!record || record->refused) return 0;
    if (!record->region && !join(share, memory, hint, record)) {
        record->refused = 1;
        return 0;
    }
    if (!share->fingerprint_number) {
        if (share->fingerprint_refused) return 0;
        share->banks->lock();
        share->fingerprint_number = shadow_share_fingerprint(share->area, &share->fingerprint);
        share->banks->unlock();
        share->fingerprint_refused = !share->fingerprint_number;
        // The same translator's, made ahead of time: what the image's translations were made by.
        share->aot_fingerprint = 0;
        if (share->aot) {
            ShadowShareFingerprint ahead = share->fingerprint;
            ahead.ahead_of_time = 1;
            share->aot_fingerprint = shadow_aot_fingerprint(share->aot, &ahead);
        }
        if (!share->fingerprint_number) return 0;
    }
    *region = record->region;
    *end = record->key.end;
    return 1;
}

enum { SHADOW_SHARE_PREFILL_THRESHOLD = 32 };
// Regions larger than the 64 MiB direct-mapped lookup table (e.g. a ~1.2 GiB dyld shared cache)
// would thrash engine->table and copy tens of MiB of unused compact offset tables on every app
// launch; let them adopt only executed units on demand via O(1) shadow_share_adopt instead.
enum { SHADOW_SHARE_PREFILL_MAX_SPAN = 64u << 20 };

size_t shadow_share_prefill_region(ShadowShare *share, uint64_t rip, ShadowSharePrefillFn fn, void *context) {
    if (!share->count || share->out || !share->fingerprint_number || !fn) return 0;
    ShadowShareRecord *record = shadow_share_record_at(share, rip);
    if (!record || !record->region || record->prefilled) return 0;
    uint64_t start = record->key.start, span = record->key.end - start;
    if (span > SHADOW_SHARE_PREFILL_MAX_SPAN) {
        record->prefilled = 1;
        return 0;
    }
    if (++record->adopt_hits < SHADOW_SHARE_PREFILL_THRESHOLD) return 0;
    record->prefilled = 1;
    const ShadowShareArea *area = share->area;
    uint32_t region = record->region;
    uint32_t fp = share->fingerprint_number;
    size_t visited = 0;
    uint32_t loaded = area->loaded_entries, loaded_hits = 0;
    for (uint32_t at = shadow_share_region_head(area, region); at; at = shadow_share_region_next(area, at)) {
        const ShadowShareEntry *e = &area->entries[at - 1];
        if (e->fingerprint != fp || (uint64_t)e->offset + e->guest_bytes > span) continue;
        if (at - 1 < loaded) ++loaded_hits;
        ShadowShareHit hit = {.entry = e, .code = share->base + e->code, .rip = start + e->offset};
        fn(context, region, &hit);
        ++visited;
    }
    if (loaded_hits) __atomic_add_fetch(&share->area->adopted_loaded, loaded_hits, __ATOMIC_RELAXED);
    return visited;
}

int shadow_share_in_region(ShadowShare *share, uint64_t rip, uint32_t region) {
    const ShadowShareRecord *record = shadow_share_record_at(share, rip);
    return record && record->region == region;
}

// The image made ahead of time's translation of the code at `rip`, of a region the engine joined.
static const ShadowShareEntry *aot_find(const ShadowShare *share, uint64_t rip) {
    if (!share->aot_fingerprint) return NULL;
    size_t at = record_after(share, rip);
    const ShadowShareRecord *record = at < share->record_count ? &share->records[at] : NULL;
    if (!record || record->key.start > rip || !record->aot_region) return NULL;
    return shadow_aot_find(share->aot, record->aot_region, rip, share->aot_fingerprint);
}

int shadow_share_adopt(const ShadowShare *share, uint32_t region, uint64_t rip, uint32_t *head, ShadowShareHit *hit) {
    const ShadowShareEntry *entry = aot_find(share, rip);
    if (entry) {
        *hit = (ShadowShareHit){.entry = entry, .code = share->aot_bank + entry->code, .rip = rip, .fixed = 1};
        if (head) *head = 0;
        return 1;
    }
    entry = shadow_share_find(share->area, region, rip, share->fingerprint_number, head);
    if (!entry) return 0;
    uint32_t loaded = share->area->loaded_entries;
    if (loaded && (uint32_t)(entry - share->area->entries) < loaded)
        __atomic_add_fetch(&share->area->adopted_loaded, 1, __ATOMIC_RELAXED);
    *hit = (ShadowShareHit){.entry = entry, .code = share->base + entry->code, .rip = rip};
    return 1;
}

int shadow_share_locate(const ShadowShare *share, uintptr_t pc, uint32_t max_code_bytes, ShadowShareHit *hit) {
    if (share->aot && pc - share->aot_bank < shadow_aot_bank_bytes(share->aot)) {
        const ShadowShareEntry *entry = shadow_aot_entry_at(share->aot, pc - share->aot_bank);
        if (!entry) return 0;
        *hit = (ShadowShareHit){.entry = entry, .code = share->aot_bank + entry->code,
                                .rip = shadow_aot_rip(share->aot, entry), .fixed = 1};
        return 1;
    }
    if (!shadow_share_holds(share, pc)) return 0;
    const ShadowShareEntry *entry = shadow_share_entry_at(share->area, (uint32_t)(pc - share->base), max_code_bytes);
    if (!entry) return 0;
    *hit = (ShadowShareHit){.entry = entry, .code = share->base + entry->code, .rip = shadow_share_rip(share->area, entry)};
    return 1;
}

const ShadowShareEntry *shadow_share_publish_entry(ShadowShare *share, uint64_t rip, ShadowShareEntry *entry,
                                                   uint32_t head, void (*write)(void *context), void *context) {
    share->banks->lock();
    const ShadowShareEntry *found = NULL;
    if (!shadow_share_unchanged(share->area, entry->region, rip, entry->fingerprint, head))
        found = shadow_share_find(share->area, entry->region, rip, entry->fingerprint, NULL);
    if (!found) {
        // The code first: a process may run it as soon as it finds the entry.
        write(context);
        found = shadow_share_publish(share->area, rip, entry);
        if (!found) shadow_share_set_full(share->area);
    }
    share->banks->unlock();
    return found;
}

int shadow_share_fork(ShadowShare *child, const ShadowShare *parent) {
    int shares = parent->count && !parent->out && !child->out &&
                 !memcmp(&parent->fingerprint, &child->fingerprint, sizeof(ShadowShareFingerprint));
    size_t count = parent->record_count;
    if (shares && count > child->record_capacity) {
        ShadowShareRecord *records = realloc(child->records, count * sizeof(*records));
        if (records) {
            if (child->metadata_bytes) *child->metadata_bytes += (count - child->record_capacity) * sizeof(*records);
            child->records = records;
            child->record_capacity = count;
        } else {
            shares = 0;
        }
    }
    if (!shares) {
        child->out = 1;
        child->record_count = 0;
        child->scan_images = 0;
        return -1;
    }
    if (count) memcpy(child->records, parent->records, count * sizeof(ShadowShareRecord));
    child->record_count = count;
    child->scan_images = parent->scan_images;
    child->fingerprint_number = parent->fingerprint_number;
    child->fingerprint_refused = parent->fingerprint_refused;
    child->aot_fingerprint = child->aot == parent->aot ? parent->aot_fingerprint : 0;
    if (child->aot != parent->aot)
        for (size_t i = 0; i < count; ++i) child->records[i].aot_region = 0;
    return 0;
}
