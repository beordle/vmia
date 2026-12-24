// Images of translations made ahead of time (share_aot.h): opening one, looking in it, making one,
// and the profiles they are made from. No guest memory, no host: the engines, the build tool and the
// translators' tests all link it.

#include "share_aot.h"
#include "../../core/util/sha256.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- Reading ------------------------------------------------------------------------------------

static int same_region(const ShadowShareRegionKey *a, const ShadowShareRegionKey *b) {
    return a->kind == b->kind && !memcmp(a->identity, b->identity, sizeof(a->identity)) && a->origin == b->origin &&
           a->start == b->start && a->end == b->end;
}

// Whether entry `a` comes before entry `b`, in the order of (fingerprint, region, offset).
static int entry_before(uint32_t fa, uint32_t ra, uint32_t oa, uint32_t fb, uint32_t rb, uint32_t ob) {
    if (fa != fb) return fa < fb;
    if (ra != rb) return ra < rb;
    return oa < ob;
}

int shadow_aot_open(ShadowAotImage *image, const void *bytes, size_t size, const char **why) {
    const char *wrong = NULL;
    memset(image, 0, sizeof(*image));
    const ShadowAotHeader *header = bytes;
    if (size < sizeof(*header) || memcmp(header->magic, SHADOW_AOT_MAGIC, sizeof(header->magic))) {
        wrong = "not an image of translations";
        goto out;
    }
    if (header->format != SHADOW_AOT_FORMAT && header->format != SHADOW_AOT_FORMAT_CHUNKS) {
        wrong = "an image of another format";
        goto out;
    }
    int has_chunks = header->format == SHADOW_AOT_FORMAT_CHUNKS;
    uint64_t base_index = sizeof(*header) + (uint64_t)header->fingerprint_count * sizeof(ShadowShareFingerprint) +
                          (uint64_t)header->region_count * sizeof(ShadowShareRegionKey) +
                          (uint64_t)header->entry_count * sizeof(ShadowShareEntry) +
                          (uint64_t)header->module_count * sizeof(ShadowAotModule);
    int modules = header->module_count != 0;
    if (header->total_bytes != size || header->code_offset + header->code_bytes != size ||
        header->fingerprint_count > 255 || header->region_count >= 1u << 24 || base_index > size) {
        wrong = "an image whose parts are not where its header says";
        goto out;
    }
    const unsigned char *at = (const unsigned char *)bytes + sizeof(*header);
    image->fingerprints = (const ShadowShareFingerprint *)at;
    at += header->fingerprint_count * sizeof(ShadowShareFingerprint);
    image->regions = (const ShadowShareRegionKey *)at;
    at += header->region_count * sizeof(ShadowShareRegionKey);
    image->entries = (const ShadowShareEntry *)at;
    at += header->entry_count * sizeof(ShadowShareEntry);
    image->modules = modules ? (const ShadowAotModule *)at : NULL;
    at += header->module_count * sizeof(ShadowAotModule);
    image->header = header;
    uint64_t total_chunks = 0;
    for (uint32_t r = 0; r < header->region_count; ++r) {
        const ShadowShareRegionKey *key = &image->regions[r];
        if (key->kind != SHADOW_SHARE_CONTENT || key->end <= key->start || key->end - key->start > UINT32_MAX) {
            wrong = "a region not known by its content";
            goto out;
        }
        if (has_chunks) {
            uint64_t rchunks = ((key->end - key->start) + SHADOW_AOT_CHUNK_BYTES - 1ull) / SHADOW_AOT_CHUNK_BYTES;
            if (total_chunks + rchunks > UINT32_MAX) {
                wrong = "too many chunk digests";
                goto out;
            }
            total_chunks += rchunks;
        }
    }
    uint64_t index = base_index;
    if (has_chunks) {
        uint64_t chunk_bytes = (uint64_t)header->region_count * sizeof(uint32_t) + total_chunks * 32ull;
        if (chunk_bytes > size - base_index) {
            wrong = "an image whose chunk table is truncated";
            goto out;
        }
        index += chunk_bytes;
        image->chunk_offsets = (const uint32_t *)at;
        at += (uint64_t)header->region_count * sizeof(uint32_t);
        image->chunk_digests = at;
        image->total_chunks = (uint32_t)total_chunks;
        uint32_t expect_off = 0;
        for (uint32_t r = 0; r < header->region_count; ++r) {
            const ShadowShareRegionKey *key = &image->regions[r];
            uint32_t rchunks = (uint32_t)(((key->end - key->start) + SHADOW_AOT_CHUNK_BYTES - 1ull) / SHADOW_AOT_CHUNK_BYTES);
            if (image->chunk_offsets[r] != expect_off) {
                wrong = "chunk offset table is inconsistent";
                goto out;
            }
            expect_off += rchunks;
        }
    }
    if (modules ? (header->code_bytes || header->code_offset != index)
                : (header->code_offset % SHADOW_AOT_ALIGN || header->code_offset < index ||
                   header->code_bytes > SHADOW_AOT_MAX_CODE)) {
        wrong = "an image whose parts are not where its header says";
        goto out;
    }
    image->code = (const unsigned char *)bytes + header->code_offset;
    // Modules hold the entries in their order, each entry in one.
    uint64_t next_entry = 0;
    for (uint32_t m = 0; m < header->module_count; ++m) {
        const ShadowAotModule *module = &image->modules[m];
        if (module->first_entry != next_entry || !module->entry_count || !module->bytes ||
            (uint64_t)module->first_entry + module->entry_count > header->entry_count) {
            wrong = "a module whose entries are not the image's next";
            goto out;
        }
        next_entry += module->entry_count;
    }
    if (modules && next_entry != header->entry_count) {
        wrong = "an entry in no module";
        goto out;
    }
    uint64_t code_end = SHADOW_SHARED_HEADER_BYTES;
    for (uint32_t e = 0; e < header->entry_count; ++e) {
        const ShadowShareEntry *entry = &image->entries[e];
        const ShadowShareEntry *before = e ? &image->entries[e - 1] : NULL;
        int in_code;
        if (modules) {
            in_code = entry->code < header->module_count && entry->code_bytes < image->modules[entry->code].entry_count;
        } else {
            in_code = entry->code_bytes && entry->code >= code_end &&
                      (uint64_t)entry->code + entry->code_bytes <= SHADOW_SHARED_HEADER_BYTES + header->code_bytes;
        }
        if (!entry->region || entry->region > header->region_count || !entry->fingerprint ||
            entry->fingerprint > header->fingerprint_count || !entry->guest_bytes || !in_code ||
            (uint64_t)entry->offset + entry->guest_bytes > image->regions[entry->region - 1].end -
                                                                image->regions[entry->region - 1].start ||
            (before && !entry_before(before->fingerprint, before->region, before->offset, entry->fingerprint,
                                     entry->region, entry->offset))) {
            wrong = "an entry out of its region, its code or its order";
            goto out;
        }
        if (!modules) code_end = (uint64_t)entry->code + entry->code_bytes;
    }
out:
    if (wrong) memset(image, 0, sizeof(*image));
    if (why) *why = wrong;
    return wrong ? -1 : 0;
}

size_t shadow_aot_bank_bytes(const ShadowAotImage *image) {
    return SHADOW_SHARED_HEADER_BYTES + (size_t)image->header->code_bytes;
}

uint32_t shadow_aot_fingerprint(const ShadowAotImage *image, const ShadowShareFingerprint *fingerprint) {
    for (uint32_t f = 0; f < image->header->fingerprint_count; ++f)
        if (!memcmp(&image->fingerprints[f], fingerprint, sizeof(*fingerprint))) return f + 1;
    return 0;
}

uint32_t shadow_aot_region(const ShadowAotImage *image, const ShadowShareRegionKey *key) {
    for (uint32_t r = 0; r < image->header->region_count; ++r)
        if (same_region(&image->regions[r], key)) return r + 1;
    return 0;
}

uint32_t shadow_aot_region_content(const ShadowAotImage *image, const ShadowShareRegionKey *key) {
    for (uint32_t r = 0; r < image->header->region_count; ++r) {
        const ShadowShareRegionKey *a = &image->regions[r];
        if (a->kind == key->kind && !memcmp(a->identity, key->identity, sizeof(a->identity)) &&
            (a->end - a->start) == (key->end - key->start))
            return r + 1;
    }
    return 0;
}

const ShadowShareEntry *shadow_aot_find_offset(const ShadowAotImage *image, uint32_t region, uint32_t offset,
                                               uint32_t fingerprint) {
    if (!region || region > image->header->region_count) return NULL;
    const ShadowShareRegionKey *key = &image->regions[region - 1];
    if (offset >= key->end - key->start) return NULL;
    size_t low = 0, high = image->header->entry_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        const ShadowShareEntry *entry = &image->entries[middle];
        if (entry_before(entry->fingerprint, entry->region, entry->offset, fingerprint, region, offset)) low = middle + 1;
        else high = middle;
    }
    const ShadowShareEntry *entry = low < image->header->entry_count ? &image->entries[low] : NULL;
    return entry && entry->fingerprint == fingerprint && entry->region == region && entry->offset == offset ? entry
                                                                                                          : NULL;
}

const ShadowShareEntry *shadow_aot_find(const ShadowAotImage *image, uint32_t region, uint64_t rip,
                                        uint32_t fingerprint) {
    if (!region || region > image->header->region_count) return NULL;
    const ShadowShareRegionKey *key = &image->regions[region - 1];
    if (rip < key->start || rip >= key->end) return NULL;
    return shadow_aot_find_offset(image, region, (uint32_t)(rip - key->start), fingerprint);
}

const ShadowShareEntry *shadow_aot_entry_at(const ShadowAotImage *image, uint64_t offset) {
    if (image->modules) return NULL;
    // The code is in the entries' order: the last entry that starts at or before `offset`.
    size_t low = 0, high = image->header->entry_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (image->entries[middle].code <= offset) low = middle + 1;
        else high = middle;
    }
    if (!low) return NULL;
    const ShadowShareEntry *entry = &image->entries[low - 1];
    return offset - entry->code < entry->code_bytes ? entry : NULL;
}

uint64_t shadow_aot_rip(const ShadowAotImage *image, const ShadowShareEntry *entry) {
    return image->regions[entry->region - 1].start + entry->offset;
}

// ---- Writing ------------------------------------------------------------------------------------

void shadow_aot_writer_init(ShadowAotWriter *writer, uint32_t translator_id, const unsigned char translator[32]) {
    memset(writer, 0, sizeof(*writer));
    writer->translator_id = translator_id;
    memcpy(writer->translator, translator, sizeof(writer->translator));
    writer->code_end = SHADOW_SHARED_HEADER_BYTES;
}

uint32_t shadow_aot_writer_fingerprint(ShadowAotWriter *writer, const ShadowShareFingerprint *fingerprint) {
    for (size_t f = 0; f < writer->fingerprint_count; ++f)
        if (!memcmp(&writer->fingerprints[f], fingerprint, sizeof(*fingerprint))) return (uint32_t)f + 1;
    ShadowShareFingerprint *grown = writer->fingerprint_count < 255
                                        ? realloc(writer->fingerprints, (writer->fingerprint_count + 1) * sizeof(*grown))
                                        : NULL;
    if (!grown) {
        writer->failed = 1;
        return 0;
    }
    writer->fingerprints = grown;
    grown[writer->fingerprint_count] = *fingerprint;
    return (uint32_t)++writer->fingerprint_count;
}

uint32_t shadow_aot_region_chunks(const ShadowAotImage *image, uint32_t region) {
    if (!image || !image->header || !region || region > image->header->region_count) return 0;
    const ShadowShareRegionKey *key = &image->regions[region - 1];
    return (uint32_t)(((key->end - key->start) + SHADOW_AOT_CHUNK_BYTES - 1ull) / SHADOW_AOT_CHUNK_BYTES);
}

const unsigned char *shadow_aot_chunk_digest(const ShadowAotImage *image, uint32_t region, uint32_t chunk) {
    if (!image || !image->chunk_digests || !image->chunk_offsets || !region || region > image->header->region_count)
        return NULL;
    uint32_t n = shadow_aot_region_chunks(image, region);
    if (chunk >= n) return NULL;
    return image->chunk_digests + ((size_t)image->chunk_offsets[region - 1] + chunk) * 32u;
}

uint32_t shadow_aot_find_region_by_chunk(const ShadowAotImage *image, uint64_t region_size, uint32_t chunk,
                                         const unsigned char digest[32], uint32_t compat) {
    if (!image || !image->chunk_digests || !image->chunk_offsets || !region_size) return 0;
    uint64_t want_compat = compat ? 1 : 0;
    for (uint32_t r = 0; r < image->header->region_count; ++r) {
        const ShadowShareRegionKey *key = &image->regions[r];
        if (key->end - key->start != region_size || key->identity[5] != want_compat) continue;
        const unsigned char *d = shadow_aot_chunk_digest(image, r + 1, chunk);
        if (d && !memcmp(d, digest, 32)) return r + 1;
    }
    return 0;
}

uint32_t shadow_aot_writer_region(ShadowAotWriter *writer, const ShadowShareRegionKey *key) {
    for (size_t r = 0; r < writer->region_count; ++r)
        if (same_region(&writer->regions[r], key)) return (uint32_t)r + 1;
    ShadowShareRegionKey *grown = key->kind == SHADOW_SHARE_CONTENT && key->end > key->start &&
                                          key->end - key->start <= UINT32_MAX
                                      ? realloc(writer->regions, (writer->region_count + 1) * sizeof(*grown))
                                      : NULL;
    if (!grown) {
        writer->failed = 1;
        return 0;
    }
    writer->regions = grown;
    if (writer->region_chunks) {
        unsigned char **cg = realloc(writer->region_chunks, (writer->region_count + 1) * sizeof(*cg));
        if (!cg) {
            writer->failed = 1;
            return 0;
        }
        cg[writer->region_count] = NULL;
        writer->region_chunks = cg;
    }
    grown[writer->region_count] = *key;
    grown[writer->region_count].flags = SHADOW_SHARE_PERSISTENT;
    return (uint32_t)++writer->region_count;
}

int shadow_aot_writer_region_chunks(ShadowAotWriter *writer, uint32_t region, const unsigned char *bytes, size_t size) {
    if (writer->failed || !region || region > writer->region_count || !bytes) return -1;
    const ShadowShareRegionKey *key = &writer->regions[region - 1];
    uint64_t rsize = key->end - key->start;
    if (size < rsize) return -1;
    if (!writer->region_chunks) {
        writer->region_chunks = calloc(writer->region_count, sizeof(*writer->region_chunks));
        if (!writer->region_chunks) {
            writer->failed = 1;
            return -1;
        }
    }
    if (writer->region_chunks[region - 1]) return 0; // already hashed
    uint32_t nchunks = (uint32_t)((rsize + SHADOW_AOT_CHUNK_BYTES - 1ull) / SHADOW_AOT_CHUNK_BYTES);
    unsigned char *digests = malloc((size_t)nchunks * 32u);
    if (!digests) {
        writer->failed = 1;
        return -1;
    }
    for (uint32_t c = 0; c < nchunks; ++c) {
        size_t off = (size_t)c * SHADOW_AOT_CHUNK_BYTES;
        size_t len = (size_t)rsize - off;
        if (len > SHADOW_AOT_CHUNK_BYTES) len = SHADOW_AOT_CHUNK_BYTES;
        sha256(bytes + off, len, digests + (size_t)c * 32u);
    }
    writer->region_chunks[region - 1] = digests;
    return 0;
}

size_t shadow_aot_writer_next(const ShadowAotWriter *writer) { return writer->code_end; }

// Room for one more entry.
static int entry_room(ShadowAotWriter *writer) {
    if (writer->entry_count < writer->entry_capacity) return 0;
    size_t capacity = writer->entry_capacity ? 2 * writer->entry_capacity : 256;
    ShadowShareEntry *entries = realloc(writer->entries, capacity * sizeof(*entries));
    if (!entries) return -1;
    writer->entries = entries;
    writer->entry_capacity = capacity;
    return 0;
}

int shadow_aot_writer_add(ShadowAotWriter *writer, uint32_t fingerprint, uint32_t region, uint64_t rip,
                          uint32_t guest_bytes, uint32_t code_bytes, const void *bytes, size_t size) {
    if (writer->failed || writer->module_count || !fingerprint || fingerprint > writer->fingerprint_count || !region ||
        region > writer->region_count)
        goto fail;
    const ShadowShareRegionKey *key = &writer->regions[region - 1];
    uint64_t offset = rip - key->start;
    if (rip < key->start || offset + guest_bytes > key->end - key->start || !code_bytes || code_bytes > UINT16_MAX ||
        !guest_bytes || guest_bytes > UINT16_MAX || code_bytes > size)
        goto fail;
    const ShadowShareEntry *last = writer->entry_count ? &writer->entries[writer->entry_count - 1] : NULL;
    if (!writer->module_count && last &&
        !entry_before(last->fingerprint, last->region, last->offset, fingerprint, region, (uint32_t)offset))
        goto fail;
    size_t at = writer->code_end, end = (at + size + 15u) & ~(size_t)15u;
    if (end - SHADOW_SHARED_HEADER_BYTES > SHADOW_AOT_MAX_CODE) goto fail;
    if (end > writer->code_capacity) {
        size_t capacity = writer->code_capacity ? writer->code_capacity : SHADOW_SHARED_HEADER_BYTES + (1 << 20);
        while (capacity < end) capacity *= 2;
        unsigned char *code = realloc(writer->code, capacity);
        if (!code) goto fail;
        memset(code + writer->code_capacity, 0, capacity - writer->code_capacity);
        writer->code = code;
        writer->code_capacity = capacity;
    }
    if (entry_room(writer)) goto fail;
    assert(writer->entries); // entry_room made room
    memcpy(writer->code + at, bytes, size);
    writer->entries[writer->entry_count++] = (ShadowShareEntry){
        .offset = (uint32_t)offset, .region = region & 0xffffff, .fingerprint = fingerprint & 0xff,
        .code = (uint32_t)at, .code_bytes = (uint16_t)code_bytes, .guest_bytes = (uint16_t)guest_bytes,
    };
    writer->code_end = end;
    return 0;
fail:
    writer->failed = 1;
    return -1;
}

int64_t shadow_aot_writer_module(ShadowAotWriter *writer, const unsigned char sha256[32], uint64_t bytes) {
    ShadowAotModule *grown = !writer->failed && writer->code_end == SHADOW_SHARED_HEADER_BYTES && bytes &&
                                     writer->module_count < UINT32_MAX
                                 ? realloc(writer->modules, (writer->module_count + 1) * sizeof(*grown))
                                 : NULL;
    if (!grown) {
        writer->failed = 1;
        return -1;
    }
    writer->modules = grown;
    ShadowAotModule *module = &grown[writer->module_count];
    memset(module, 0, sizeof(*module));
    memcpy(module->sha256, sha256, sizeof(module->sha256));
    module->bytes = bytes;
    module->first_entry = (uint32_t)writer->entry_count;
    return (int64_t)writer->module_count++;
}

int shadow_aot_writer_add_function(ShadowAotWriter *writer, uint32_t fingerprint, uint32_t region, uint64_t rip,
                                   uint32_t guest_bytes, uint32_t module) {
    if (writer->failed || !writer->module_count || module != writer->module_count - 1 || !fingerprint ||
        fingerprint > writer->fingerprint_count || !region || region > writer->region_count)
        goto fail;
    const ShadowShareRegionKey *key = &writer->regions[region - 1];
    uint64_t offset = rip - key->start;
    ShadowAotModule *last_module = &writer->modules[module];
    if (rip < key->start || offset + guest_bytes > key->end - key->start || !guest_bytes ||
        guest_bytes > UINT16_MAX || last_module->entry_count > UINT16_MAX)
        goto fail;
    const ShadowShareEntry *last = writer->entry_count ? &writer->entries[writer->entry_count - 1] : NULL;
    if (!writer->module_count && last &&
        !entry_before(last->fingerprint, last->region, last->offset, fingerprint, region, (uint32_t)offset))
        goto fail;
    if (entry_room(writer)) goto fail;
    writer->entries[writer->entry_count++] = (ShadowShareEntry){
        .offset = (uint32_t)offset, .region = region & 0xffffff, .fingerprint = fingerprint & 0xff, .code = module,
        .code_bytes = (uint16_t)last_module->entry_count, .guest_bytes = (uint16_t)guest_bytes,
    };
    ++last_module->entry_count;
    return 0;
fail:
    writer->failed = 1;
    return -1;
}

unsigned char *shadow_aot_writer_at(ShadowAotWriter *writer, size_t offset) {
    return offset >= SHADOW_SHARED_HEADER_BYTES && offset < writer->code_end ? writer->code + offset : NULL;
}

static int entry_cmp(const void *x, const void *y) {
    const ShadowShareEntry *a = x, *b = y;
    if (a->fingerprint != b->fingerprint) return a->fingerprint < b->fingerprint ? -1 : 1;
    if (a->region != b->region) return a->region < b->region ? -1 : 1;
    return a->offset < b->offset ? -1 : a->offset > b->offset;
}

int shadow_aot_writer_finish(ShadowAotWriter *writer, unsigned char **out, size_t *size) {
    *out = NULL;
    *size = 0;
    if (writer->failed) return -1;
    if (writer->module_count && writer->entry_count > 1)
        qsort(writer->entries, writer->entry_count, sizeof(writer->entries[0]), entry_cmp);
    int write_chunks = writer->region_chunks != NULL && writer->region_count > 0;
    size_t total_chunks = 0;
    for (size_t r = 0; write_chunks && r < writer->region_count; ++r) {
        if (!writer->region_chunks[r]) {
            write_chunks = 0;
            break;
        }
        uint64_t rsize = writer->regions[r].end - writer->regions[r].start;
        total_chunks += (size_t)((rsize + SHADOW_AOT_CHUNK_BYTES - 1ull) / SHADOW_AOT_CHUNK_BYTES);
    }
    size_t index = sizeof(ShadowAotHeader) + writer->fingerprint_count * sizeof(ShadowShareFingerprint) +
                   writer->region_count * sizeof(ShadowShareRegionKey) + writer->entry_count * sizeof(ShadowShareEntry) +
                   writer->module_count * sizeof(ShadowAotModule) +
                   (write_chunks ? writer->region_count * sizeof(uint32_t) + total_chunks * 32u : 0);
    size_t code_offset = index, code_bytes = 0;
    if (!writer->module_count) {
        code_offset = (index + SHADOW_AOT_ALIGN - 1) / SHADOW_AOT_ALIGN * SHADOW_AOT_ALIGN;
        code_bytes = writer->code_end - SHADOW_SHARED_HEADER_BYTES;
        // Whole pages of code, so that the mapping of it ends where the file does.
        code_bytes = (code_bytes + SHADOW_AOT_ALIGN - 1) / SHADOW_AOT_ALIGN * SHADOW_AOT_ALIGN;
        if (code_bytes > SHADOW_AOT_MAX_CODE) return -1;
    }
    for (size_t m = 0; m < writer->module_count; ++m)
        if (!writer->modules[m].entry_count) return -1;
    size_t total = code_offset + code_bytes;
    unsigned char *image = calloc(1, total);
    if (!image) return -1;
    ShadowAotHeader header = {
        .format = write_chunks ? SHADOW_AOT_FORMAT_CHUNKS : SHADOW_AOT_FORMAT, .translator_id = writer->translator_id,
        .fingerprint_count = (uint32_t)writer->fingerprint_count, .region_count = (uint32_t)writer->region_count,
        .entry_count = (uint32_t)writer->entry_count, .module_count = (uint32_t)writer->module_count,
        .code_offset = code_offset, .code_bytes = code_bytes, .total_bytes = total,
    };
    memcpy(header.magic, SHADOW_AOT_MAGIC, sizeof(header.magic));
    memcpy(header.translator, writer->translator, sizeof(header.translator));
    unsigned char *at = image;
    memcpy(at, &header, sizeof(header));
    at += sizeof(header);
    if (writer->fingerprint_count) memcpy(at, writer->fingerprints, writer->fingerprint_count * sizeof(ShadowShareFingerprint));
    at += writer->fingerprint_count * sizeof(ShadowShareFingerprint);
    if (writer->region_count) memcpy(at, writer->regions, writer->region_count * sizeof(ShadowShareRegionKey));
    at += writer->region_count * sizeof(ShadowShareRegionKey);
    if (writer->entry_count) memcpy(at, writer->entries, writer->entry_count * sizeof(ShadowShareEntry));
    at += writer->entry_count * sizeof(ShadowShareEntry);
    if (writer->module_count) memcpy(at, writer->modules, writer->module_count * sizeof(ShadowAotModule));
    at += writer->module_count * sizeof(ShadowAotModule);
    if (write_chunks) {
        uint32_t off = 0;
        for (size_t r = 0; r < writer->region_count; ++r) {
            memcpy(at, &off, sizeof(uint32_t));
            at += sizeof(uint32_t);
            uint64_t rsize = writer->regions[r].end - writer->regions[r].start;
            off += (uint32_t)((rsize + SHADOW_AOT_CHUNK_BYTES - 1ull) / SHADOW_AOT_CHUNK_BYTES);
        }
        for (size_t r = 0; r < writer->region_count; ++r) {
            uint64_t rsize = writer->regions[r].end - writer->regions[r].start;
            size_t nchunks = (size_t)((rsize + SHADOW_AOT_CHUNK_BYTES - 1ull) / SHADOW_AOT_CHUNK_BYTES);
            memcpy(at, writer->region_chunks[r], nchunks * 32u);
            at += nchunks * 32u;
        }
    }
    if (writer->code_end > SHADOW_SHARED_HEADER_BYTES)
        memcpy(image + code_offset, writer->code + SHADOW_SHARED_HEADER_BYTES, writer->code_end - SHADOW_SHARED_HEADER_BYTES);
    *out = image;
    *size = total;
    return 0;
}

void shadow_aot_writer_destroy(ShadowAotWriter *writer) {
    if (writer->region_chunks) {
        for (size_t r = 0; r < writer->region_count; ++r) free(writer->region_chunks[r]);
        free(writer->region_chunks);
    }
    free(writer->fingerprints);
    free(writer->regions);
    free(writer->entries);
    free(writer->modules);
    free(writer->code);
    memset(writer, 0, sizeof(*writer));
}

// ---- Profiles -----------------------------------------------------------------------------------

static const char hex_digits[] = "0123456789abcdef";

size_t shadow_aot_profile_format(const ShadowAotProfileUnit *units, size_t count, char *out, size_t size) {
    size_t length = 0;
    char line[256];
    const ShadowShareRegionKey *last = NULL;
    int n = snprintf(line, sizeof(line), "vmia-aot-profile 1\n");
    for (size_t i = 0;; ++i) {
        if (n > 0) {
            if (out && length + (size_t)n < size) memcpy(out + length, line, (size_t)n + 1);
            length += (size_t)n;
        }
        if (i == count) break;
        const ShadowAotProfileUnit *unit = &units[i];
        n = 0;
        if (unit->key.kind != SHADOW_SHARE_CONTENT) continue;
        if (!last || !same_region(last, &unit->key)) {
            char digest[65];
            for (int b = 0; b < 32; ++b) {
                unsigned byte = (unsigned)(unit->key.identity[1 + b / 8] >> (8 * (b % 8))) & 0xff;
                digest[2 * b] = hex_digits[byte >> 4];
                digest[2 * b + 1] = hex_digits[byte & 15];
            }
            digest[64] = 0;
            n = snprintf(line, sizeof(line),
                         unit->key.identity[5] ? "region %s %llu %llx %llx %llx compat\n"
                                               : "region %s %llu %llx %llx %llx\n",
                         digest, (unsigned long long)unit->key.identity[0],
                         (unsigned long long)unit->key.origin, (unsigned long long)unit->key.start,
                         (unsigned long long)unit->key.end);
            last = &unit->key;
        }
        if (unit->native_fn)
            n += snprintf(line + n, sizeof(line) - (size_t)n, "unit %llx %llx %x\n",
                          (unsigned long long)unit->offset, (unsigned long long)unit->ic_target,
                          (unsigned)unit->native_fn);
        else if (unit->ic_target)
            n += snprintf(line + n, sizeof(line) - (size_t)n, "unit %llx %llx\n",
                          (unsigned long long)unit->offset, (unsigned long long)unit->ic_target);
        else
            n += snprintf(line + n, sizeof(line) - (size_t)n, "unit %llx\n", (unsigned long long)unit->offset);
    }
    if (out && size && length >= size) out[0] = 0;
    return length;
}

// The next word of `line`, from *at: its start and length (0 at the line's end).
static size_t next_word(const char *line, size_t length, size_t *at, const char **word) {
    while (*at < length && (line[*at] == ' ' || line[*at] == '\t')) ++*at;
    size_t start = *at;
    while (*at < length && line[*at] != ' ' && line[*at] != '\t') ++*at;
    *word = line + start;
    return *at - start;
}

static int parse_number(const char *word, size_t length, int base, uint64_t *value) {
    char buffer[32];
    if (!length || length >= sizeof(buffer)) return -1;
    memcpy(buffer, word, length);
    buffer[length] = 0;
    char *end;
    unsigned long long parsed = strtoull(buffer, &end, base);
    if (*end) return -1;
    *value = parsed;
    return 0;
}

static int hex_value(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

int shadow_aot_profile_parse(const char *text, size_t size, ShadowAotProfileUnit **units, size_t *count,
                             size_t *line_number) {
    ShadowAotProfileUnit *list = NULL;
    size_t used = 0, capacity = 0, number = 0;
    ShadowShareRegionKey key;
    int have_region = 0, have_magic = 0;
    for (size_t start = 0; start < size;) {
        size_t end = start;
        while (end < size && text[end] != '\n') ++end;
        const char *line = text + start;
        size_t length = end - start, at = 0;
        start = end + 1;
        ++number;
        const char *word;
        size_t n = next_word(line, length, &at, &word);
        if (!n || word[0] == '#') continue;
        if (n == 16 && !memcmp(word, "vmia-aot-profile", 16)) {
            uint64_t version;
            n = next_word(line, length, &at, &word);
            if (parse_number(word, n, 10, &version) || version != 1) goto bad;
            have_magic = 1;
        } else if (!have_magic) {
            goto bad;
        } else if (n == 6 && !memcmp(word, "region", 6)) {
            memset(&key, 0, sizeof(key));
            key.kind = SHADOW_SHARE_CONTENT;
            key.flags = SHADOW_SHARE_PERSISTENT;
            n = next_word(line, length, &at, &word);
            if (n != 64) goto bad;
            for (int b = 0; b < 32; ++b) {
                int high = hex_value(word[2 * b]), low = hex_value(word[2 * b + 1]);
                if (high < 0 || low < 0) goto bad;
                key.identity[1 + b / 8] |= (uint64_t)(high << 4 | low) << (8 * (b % 8));
            }
            n = next_word(line, length, &at, &word);
            if (parse_number(word, n, 10, &key.identity[0])) goto bad;
            n = next_word(line, length, &at, &word);
            if (parse_number(word, n, 16, &key.origin)) goto bad;
            n = next_word(line, length, &at, &word);
            if (parse_number(word, n, 16, &key.start)) goto bad;
            n = next_word(line, length, &at, &word);
            if (parse_number(word, n, 16, &key.end) || key.end <= key.start) goto bad;
            n = next_word(line, length, &at, &word);
            if (n == 6 && !memcmp(word, "compat", 6)) key.identity[5] = 1;
            else if (n != 0) goto bad;
            have_region = 1;
        } else if (n == 4 && !memcmp(word, "unit", 4) && have_region) {
            uint64_t offset, ic_target = 0, native_fn = 0;
            n = next_word(line, length, &at, &word);
            if (parse_number(word, n, 16, &offset) || offset >= key.end - key.start) goto bad;
            n = next_word(line, length, &at, &word);
            if (n) {
                if (parse_number(word, n, 16, &ic_target) || ic_target >= key.end - key.start) goto bad;
                n = next_word(line, length, &at, &word);
                if (n && (parse_number(word, n, 16, &native_fn) || native_fn > 0xff)) goto bad;
            }
            if (used == capacity) {
                capacity = capacity ? 2 * capacity : 256;
                ShadowAotProfileUnit *grown = realloc(list, capacity * sizeof(*grown));
                if (!grown) goto bad;
                list = grown;
            }
            list[used++] = (ShadowAotProfileUnit){
                .key = key, .offset = offset, .ic_target = ic_target, .native_fn = (uint8_t)native_fn};
        } else {
            goto bad;
        }
        if (next_word(line, length, &at, &word)) goto bad;
    }
    if (!have_magic) goto bad;
    *units = list;
    *count = used;
    if (line_number) *line_number = 0;
    return 0;
bad:
    free(list);
    *units = NULL;
    *count = 0;
    if (line_number) *line_number = number;
    return -1;
}
