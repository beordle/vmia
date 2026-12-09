// The instance's index of shared translations (engine/shadow/share.h), the part of it that needs no
// guest memory: what the persistent cache (share_cache.c) and the translators' tests use too.

#include "share.h"

#include <string.h>

static uint32_t load(const uint32_t *word) { return __atomic_load_n(word, __ATOMIC_ACQUIRE); }
static void publish(uint32_t *word, uint32_t value) { __atomic_store_n(word, value, __ATOMIC_RELEASE); }

// Fibonacci hashing of a 64-bit value into `bits` bits.
static uint32_t hash_bits(uint64_t value, unsigned bits) {
    return (uint32_t)((value * UINT64_C(0x9e3779b97f4a7c15)) >> (64 - bits));
}

static unsigned log2_of(uint32_t power) { return (unsigned)__builtin_ctz(power); }

int shadow_share_attach(ShadowShareArea *area, uint64_t base, uint32_t count, uint64_t token) {
    if (!area->format) {
        area->base = base;
        area->bank_count = count;
        area->token = token;
        publish(&area->format, SHADOW_SHARE_FORMAT);
        return 0;
    }
    return area->format == SHADOW_SHARE_FORMAT && area->base == base && area->bank_count == count &&
                   area->token == token
               ? 0
               : -1;
}

uint32_t shadow_share_fingerprint(ShadowShareArea *area, const ShadowShareFingerprint *fingerprint) {
    uint32_t count = area->fingerprint_count;
    for (uint32_t i = 0; i < count; ++i)
        if (!memcmp(&area->fingerprints[i], fingerprint, sizeof(*fingerprint))) return i + 1;
    if (count == SHADOW_SHARE_FINGERPRINTS) return 0;
    area->fingerprints[count] = *fingerprint;
    publish(&area->fingerprint_count, count + 1);
    return count + 1;
}

static uint32_t region_bucket(const ShadowShareRegionKey *key) {
    uint64_t mix = key->kind;
    for (size_t i = 0; i < sizeof(key->identity) / sizeof(key->identity[0]); ++i)
        mix = (mix ^ key->identity[i]) * UINT64_C(0x100000001b3);
    mix ^= key->origin * 3 ^ key->start * 5 ^ key->end * 7;
    return hash_bits(mix, log2_of(SHADOW_SHARE_REGION_BUCKETS));
}

static int same_region(const ShadowShareRegionKey *a, const ShadowShareRegionKey *b) {
    return a->kind == b->kind && !memcmp(a->identity, b->identity, sizeof(a->identity)) && a->origin == b->origin &&
           a->start == b->start && a->end == b->end;
}

uint32_t shadow_share_find_region(const ShadowShareArea *area, const ShadowShareRegionKey *key) {
    for (uint32_t at = load(&area->region_heads[region_bucket(key)]); at; at = load(&area->regions[at - 1].next))
        if (same_region(&area->regions[at - 1].key, key)) return at;
    return 0;
}

uint32_t shadow_share_add_region(ShadowShareArea *area, const ShadowShareRegionKey *key) {
    uint32_t found = shadow_share_find_region(area, key);
    if (found || area->region_count == SHADOW_SHARE_REGIONS || key->end - key->start > UINT32_MAX) return found;
    uint32_t number = area->region_count + 1, *head = &area->region_heads[region_bucket(key)];
    ShadowShareRegion *region = &area->regions[number - 1];
    region->key = *key;
    region->next = *head;
    region->entry_head = 0;
    // The count first: a holder that dies before the head's store wastes the record, never reuses it.
    area->region_count = number;
    publish(head, number);
    return number;
}

static uint32_t entry_bucket(uint32_t region, uint64_t rip, uint32_t fingerprint) {
    return hash_bits(rip ^ (uint64_t)region << 40 ^ (uint64_t)fingerprint << 56, log2_of(SHADOW_SHARE_ENTRY_BUCKETS));
}

// `rip`, of region `region`, from the region's start.
static uint32_t offset_in(const ShadowShareArea *area, uint32_t region, uint64_t rip) {
    return (uint32_t)(rip - area->regions[region - 1].key.start);
}

uint64_t shadow_share_rip(const ShadowShareArea *area, const ShadowShareEntry *entry) {
    return area->regions[entry->region - 1].key.start + entry->offset;
}

uint32_t shadow_share_region_head(const ShadowShareArea *area, uint32_t region) {
    if (!region || region > SHADOW_SHARE_REGIONS) return 0;
    return load(&area->regions[region - 1].entry_head);
}

const ShadowShareEntry *shadow_share_find(const ShadowShareArea *area, uint32_t region, uint64_t rip, uint32_t fingerprint,
                                    uint32_t *head) {
    uint32_t first = load(&area->entry_heads[entry_bucket(region, rip, fingerprint)]);
    if (head) *head = first;
    if (!first) return NULL; // most often, as a process translates code no other has yet
    uint32_t offset = offset_in(area, region, rip);
    for (uint32_t at = first; at; at = area->entries[at - 1].next) {
        const ShadowShareEntry *entry = &area->entries[at - 1];
        if (entry->offset == offset && entry->region == region && entry->fingerprint == fingerprint) return entry;
    }
    return NULL;
}

int shadow_share_unchanged(const ShadowShareArea *area, uint32_t region, uint64_t rip, uint32_t fingerprint, uint32_t head) {
    return load(&area->entry_heads[entry_bucket(region, rip, fingerprint)]) == head;
}

const ShadowShareEntry *shadow_share_publish(ShadowShareArea *area, uint64_t rip, const ShadowShareEntry *entry) {
    if (area->entry_count == SHADOW_SHARE_ENTRIES) return NULL;
    uint32_t number = area->entry_count + 1, page = entry->code / SHADOW_SHARE_PAGE;
    uint32_t *head = &area->entry_heads[entry_bucket(entry->region, rip, entry->fingerprint)];
    ShadowShareEntry *record = &area->entries[number - 1];
    *record = *entry;
    record->offset = offset_in(area, entry->region, rip);
    record->next = *head;
    record->next_on_page = area->page_heads[page];
    area->region_next[number - 1] = area->regions[entry->region - 1].entry_head;
    area->entry_count = number;
    // Its page's list first: a reader that finds the block by its bucket may fault in it at once.
    publish(&area->page_heads[page], number);
    publish(head, number);
    publish(&area->regions[entry->region - 1].entry_head, number);
    return record;
}

const ShadowShareEntry *shadow_share_entry_at(const ShadowShareArea *area, uint32_t offset, uint32_t max_code_bytes) {
    // A translation starts on its page or on one of the pages before it, at most its largest size
    // back.
    uint32_t page = offset / SHADOW_SHARE_PAGE;
    if (page >= SHADOW_SHARE_PAGES) return NULL;
    for (uint32_t back = 0; back <= max_code_bytes / SHADOW_SHARE_PAGE && back <= page; ++back)
        for (uint32_t at = load(&area->page_heads[page - back]); at; at = area->entries[at - 1].next_on_page) {
            const ShadowShareEntry *entry = &area->entries[at - 1];
            if (offset - entry->code < entry->code_bytes) return entry;
        }
    return NULL;
}

int shadow_share_room(const ShadowShareArea *area, uint32_t bank, const ShadowShareLayout *layout, size_t code,
                      size_t cells, size_t *code_at, size_t *cells_at) {
    size_t from = area->banks[bank].code, handed = area->banks[bank].cells;
    if (from < SHADOW_SHARED_HEADER_BYTES) from = SHADOW_SHARED_HEADER_BYTES;
    if (from + code > layout->code_end || handed + cells > layout->cell_bytes) return 0;
    *code_at = from;
    *cells_at = handed;
    return 1;
}

void shadow_share_hand_out(ShadowShareArea *area, uint32_t bank, size_t code_end, size_t cells) {
    __atomic_store_n(&area->banks[bank].code, (uint32_t)code_end, __ATOMIC_RELAXED);
    __atomic_store_n(&area->banks[bank].cells, (uint32_t)cells, __ATOMIC_RELAXED);
}

int shadow_share_full(const ShadowShareArea *area) { return __atomic_load_n(&area->full, __ATOMIC_ACQUIRE) != 0; }

void shadow_share_set_full(ShadowShareArea *area) { __atomic_store_n(&area->full, 1, __ATOMIC_RELEASE); }

// ---- Kept for later instances (refactor/30-persistent-translations.md) ----------------------------

size_t shadow_share_export(const ShadowShareArea *area, unsigned char *out, size_t size) {
    ShadowShareCounts counts = {.fingerprint_count = area->fingerprint_count, .bank_count = area->bank_count};
    for (uint32_t i = 0; i < area->bank_count && i < SHADOW_SHARED_MAX_BANKS; ++i) {
        counts.banks[i].code = area->banks[i].code;
        counts.banks[i].cells = area->banks[i].cells;
    }
    // A region's number in the export, 0 for one that stays behind.
    static uint32_t renumbered[SHADOW_SHARE_REGIONS];
    for (uint32_t r = 0; r < area->region_count; ++r)
        renumbered[r] = area->regions[r].key.flags & SHADOW_SHARE_PERSISTENT ? ++counts.region_count : 0;
    for (uint32_t e = 0; e < area->entry_count; ++e)
        if (renumbered[area->entries[e].region - 1]) ++counts.entry_count;
    size_t total = sizeof(counts) + counts.fingerprint_count * sizeof(ShadowShareFingerprint) +
                   counts.region_count * sizeof(ShadowShareRegionKey) + counts.entry_count * sizeof(ShadowShareEntry);
    if (!out || size < total) return total;
    unsigned char *at = out;
    memcpy(at, &counts, sizeof(counts));
    at += sizeof(counts);
    memcpy(at, area->fingerprints, counts.fingerprint_count * sizeof(ShadowShareFingerprint));
    at += counts.fingerprint_count * sizeof(ShadowShareFingerprint);
    for (uint32_t r = 0; r < area->region_count; ++r) {
        if (!renumbered[r]) continue;
        memcpy(at, &area->regions[r].key, sizeof(ShadowShareRegionKey));
        at += sizeof(ShadowShareRegionKey);
    }
    for (uint32_t e = 0; e < area->entry_count; ++e) {
        ShadowShareEntry entry = area->entries[e];
        if (!renumbered[entry.region - 1]) continue;
        entry.region = renumbered[entry.region - 1];
        entry.next = entry.next_on_page = 0;
        memcpy(at, &entry, sizeof(entry));
        at += sizeof(entry);
    }
    return total;
}

int shadow_share_import(ShadowShareArea *area, const unsigned char *in, size_t size, uint32_t bank_count,
                        const ShadowShareLayout *layout) {
    ShadowShareCounts counts;
    if (size < sizeof(counts)) return -1;
    memcpy(&counts, in, sizeof(counts));
    if (counts.bank_count != bank_count || bank_count > SHADOW_SHARED_MAX_BANKS ||
        counts.fingerprint_count > SHADOW_SHARE_FINGERPRINTS || counts.region_count > SHADOW_SHARE_REGIONS ||
        counts.entry_count > SHADOW_SHARE_ENTRIES ||
        size != sizeof(counts) + counts.fingerprint_count * sizeof(ShadowShareFingerprint) +
                    counts.region_count * sizeof(ShadowShareRegionKey) + counts.entry_count * sizeof(ShadowShareEntry))
        return -1;
    for (uint32_t i = 0; i < bank_count; ++i)
        if (counts.banks[i].code > layout->code_end || counts.banks[i].cells > layout->cell_bytes) return -1;
    const unsigned char *at = in + sizeof(counts);
    for (uint32_t f = 0; f < counts.fingerprint_count; ++f, at += sizeof(ShadowShareFingerprint)) {
        memcpy(&area->fingerprints[f], at, sizeof(ShadowShareFingerprint));
        if (area->fingerprints[f].format != SHADOW_SHARE_FORMAT) return -1;
    }
    area->fingerprint_count = counts.fingerprint_count;
    for (uint32_t r = 0; r < counts.region_count; ++r, at += sizeof(ShadowShareRegionKey)) {
        ShadowShareRegionKey key;
        memcpy(&key, at, sizeof(key));
        // Each region once, of less than 4 GiB: as shadow_share_add_region numbers them.
        if (key.end < key.start || key.end - key.start > UINT32_MAX || shadow_share_find_region(area, &key) ||
            shadow_share_add_region(area, &key) != r + 1)
            return -1;
    }
    for (uint32_t e = 0; e < counts.entry_count; ++e, at += sizeof(ShadowShareEntry)) {
        ShadowShareEntry entry;
        memcpy(&entry, at, sizeof(entry));
        if (!entry.region || entry.region > counts.region_count || !entry.fingerprint ||
            entry.fingerprint > counts.fingerprint_count || !entry.code_bytes || !entry.guest_bytes)
            return -1;
        const ShadowShareRegionKey *key = &area->regions[entry.region - 1].key;
        uint64_t rip = key->start + entry.offset;
        // The code lies in its region, and its translation in what its bank handed out.
        uint32_t bank = entry.code / SHADOW_SHARED_BANK_BYTES, in_bank = entry.code % SHADOW_SHARED_BANK_BYTES;
        if (rip < key->start || rip + entry.guest_bytes > key->end || bank >= bank_count ||
            in_bank < SHADOW_SHARED_HEADER_BYTES || in_bank + entry.code_bytes > counts.banks[bank].code ||
            shadow_share_find(area, entry.region, rip, entry.fingerprint, NULL) || !shadow_share_publish(area, rip, &entry))
            return -1;
    }
    for (uint32_t i = 0; i < bank_count; ++i) {
        area->banks[i].code = counts.banks[i].code;
        area->banks[i].cells = counts.banks[i].cells;
    }
    return 0;
}
