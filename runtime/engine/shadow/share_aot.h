#ifndef ELF_RUNTIME_ENGINE_SHADOW_SHARE_AOT_H
#define ELF_RUNTIME_ENGINE_SHADOW_SHARE_AOT_H

// Translations made ahead of time (refactor/39-aot.md; 32-no-jit.md, M5; 27-shared-translations.md,
// section 13): a file of a translator's translations of the units of code a profile says ran, made
// on a developer's machine from a base image's files, and shipped read-only with the runtime (on iOS,
// the signed file in the app bundle; in a browser, next to the root file system's image). It is a source of the instance's shared translations (share.h),
// read-only, which engines look in before the instance's index: by the same key, a region (its
// content digest, ShadowContentIdentity, and where it is mapped), the offset of the code in it, and
// the translator's fingerprint (the guest window's kind, the CPU baseline, ahead_of_time). Its code
// runs where it is mapped: it names no host address, and nothing writes it, ever. Its direct
// branches to its own translations of the same region were linked as it was built; every other way
// out looks its target up (AArch64TranslateRequest.ahead_of_time).
//
// The file:
//
//   ShadowAotHeader
//   fingerprints  fingerprint_count ShadowShareFingerprint      (numbered from 1)
//   regions       region_count ShadowShareRegionKey             (numbered from 1; SHADOW_SHARE_CONTENT)
//   entries       entry_count ShadowShareEntry (next, next_on_page 0), in the order of (fingerprint,
//                 region, offset), and their code in the same order: an entry's `code` is where it
//                 starts from the image's bank (header included), each after the one before
//   modules       module_count ShadowAotModule, in an image of modules (below)
//   ...           zeros, to code_offset (a multiple of SHADOW_AOT_ALIGN)
//   code          code_bytes: the bank from SHADOW_SHARED_HEADER_BYTES on, each translation's code
//                 followed by what the engine keeps of it (aarch64_unit.h)
//
// That is an image of code that runs where it lies (the shadow translators'). An image of modules
// (an IR back end's whose code is modules of its target, refactor/39-aot.md section 3: WebAssembly)
// has module_count modules and no code: code_bytes is 0 and code_offset is where its index ends. A
// module is a file of its own, named by the SHA-256 of its bytes, and holds the translations of
// consecutive entries (first_entry, entry_count), one function each, in their order. Such an entry's
// `code` is its module's number (from 0) and its `code_bytes` its function's in the module.
//
// A host maps the whole file read-only for the index (shadow_aot_open), and the code again,
// read-only and executable, SHADOW_SHARED_HEADER_BYTES after a header of the engine's own
// (ShadowSharedBanks.aot_bank). Little-endian, with the layout of LP64 (every host that runs an
// engine).
//
// The translator's digest (`translator`) names the translator that made the code: an engine takes
// the image only when its own translator gives the same digest (aarch64_aot_translator), so that an
// image goes with the build of the runtime that made it.

#include "share.h"

#include <stddef.h>
#include <stdint.h>

enum {
    SHADOW_AOT_FORMAT = 1,
    SHADOW_AOT_FORMAT_CHUNKS = 2, // format 1 + per-64 KiB chunk SHA-256 table for lazy verification
    SHADOW_AOT_CHUNK_BYTES = 64 << 10,
    // Where the code starts in the file: a multiple of every host's page (iOS and macOS: 16 KiB).
    SHADOW_AOT_ALIGN = 64 << 10,
    // The most code an image holds: its bank is in reach of a B from its header.
    SHADOW_AOT_MAX_CODE = SHADOW_SHARED_BANK_BYTES - SHADOW_SHARED_HEADER_BYTES,
};
#define SHADOW_AOT_MAGIC "vmia-aot"

typedef struct {
    char magic[8]; // SHADOW_AOT_MAGIC, without its NUL
    uint32_t format; // SHADOW_AOT_FORMAT
    uint32_t translator_id; // shadow_translator_id (share.h): SHADOW_SHARE_AARCH64, ...
    unsigned char translator[32];
    uint32_t fingerprint_count, region_count, entry_count;
    uint32_t module_count; // 0: the image's code runs where it lies
    uint64_t code_offset, code_bytes, total_bytes;
} ShadowAotHeader;
_Static_assert(sizeof(ShadowAotHeader) == 88, "the header is recorded as it is");

// A module of an image of modules: a file of `bytes` bytes whose SHA-256 is `sha256`, which holds the
// translations of entries [first_entry, first_entry + entry_count).
typedef struct {
    unsigned char sha256[32];
    uint64_t bytes;
    uint32_t first_entry, entry_count;
} ShadowAotModule;
_Static_assert(sizeof(ShadowAotModule) == 48, "a module is recorded as it is");

// An image opened: pointers into its bytes, which stay where they are while it is used.
typedef struct ShadowAotImage {
    const ShadowAotHeader *header;
    const ShadowShareFingerprint *fingerprints;
    const ShadowShareRegionKey *regions;
    const ShadowShareEntry *entries;
    const ShadowAotModule *modules; // an image of modules', else NULL
    const uint32_t *chunk_offsets;  // format 2: [region_count] starting index into chunk_digests, else NULL
    const unsigned char *chunk_digests; // format 2: [total_chunks * 32] per-64 KiB SHA-256 digests, else NULL
    uint32_t total_chunks;
    const unsigned char *code; // the file's code, as read (code_bytes from code_offset)
} ShadowAotImage;

// Opens the image whose file is the `size` bytes at `bytes`: 0, or -1 when they are not an image
// whose every entry lies in its region and its code (*why says what is wrong).
int shadow_aot_open(ShadowAotImage *image, const void *bytes, size_t size, const char **why);
// The bytes of the bank that hold the image's code: SHADOW_SHARED_HEADER_BYTES + code_bytes.
size_t shadow_aot_bank_bytes(const ShadowAotImage *image);
// The number of `fingerprint` in the image, 0 when it has none.
uint32_t shadow_aot_fingerprint(const ShadowAotImage *image, const ShadowShareFingerprint *fingerprint);
// The number of the region `key` in the image (its flags aside), 0 when it has none.
uint32_t shadow_aot_region(const ShadowAotImage *image, const ShadowShareRegionKey *key);
// Content-addressed region lookup (ignores virtual start/end/origin for PIC modules).
uint32_t shadow_aot_region_content(const ShadowAotImage *image, const ShadowShareRegionKey *key);
// Number of 64 KiB chunks covering `region` (numbered from 1), or 0.
uint32_t shadow_aot_region_chunks(const ShadowAotImage *image, uint32_t region);
// 32-byte SHA-256 digest of 64 KiB chunk `chunk` in `region` (numbered from 1), or NULL in format 1.
const unsigned char *shadow_aot_chunk_digest(const ShadowAotImage *image, uint32_t region, uint32_t chunk);
// Finds a region (numbered from 1) whose size is `region_size`, compat flag is `compat`, and whose
// 64 KiB chunk `chunk` has SHA-256 `digest`; returns 0 if none matches or image lacks chunk digests.
uint32_t shadow_aot_find_region_by_chunk(const ShadowAotImage *image, uint64_t region_size, uint32_t chunk,
                                         const unsigned char digest[32], uint32_t compat);
// The translation of the code at `rip` of region `region` by fingerprint `fingerprint`, NULL when
// the image has none.
const ShadowShareEntry *shadow_aot_find(const ShadowAotImage *image, uint32_t region, uint64_t rip,
                                        uint32_t fingerprint);
const ShadowShareEntry *shadow_aot_find_offset(const ShadowAotImage *image, uint32_t region, uint32_t offset,
                                               uint32_t fingerprint);
// The translation whose code holds `offset` (from the bank's start), NULL when none does (and in an
// image of modules).
const ShadowShareEntry *shadow_aot_entry_at(const ShadowAotImage *image, uint64_t offset);
// The guest address of the code `entry` translates.
uint64_t shadow_aot_rip(const ShadowAotImage *image, const ShadowShareEntry *entry);

// ---- Making an image (the build tool, tools/aot_build.c, and the tests) --------------------------

typedef struct {
    uint32_t translator_id;
    unsigned char translator[32];
    ShadowShareFingerprint *fingerprints;
    ShadowShareRegionKey *regions;
    ShadowShareEntry *entries;
    ShadowAotModule *modules;
    size_t fingerprint_count, region_count, entry_count, entry_capacity, module_count;
    unsigned char **region_chunks; // optional [region_count] arrays of per-64 KiB SHA-256 digests
    unsigned char *code; // the bank from its start: its header's bytes are not written
    size_t code_end, code_capacity;
    int failed; // out of memory, or an entry out of order
} ShadowAotWriter;

void shadow_aot_writer_init(ShadowAotWriter *writer, uint32_t translator_id, const unsigned char translator[32]);
// The number of `fingerprint` and of region `key` in the image to be, added when it has none; 0
// without memory.
uint32_t shadow_aot_writer_fingerprint(ShadowAotWriter *writer, const ShadowShareFingerprint *fingerprint);
uint32_t shadow_aot_writer_region(ShadowAotWriter *writer, const ShadowShareRegionKey *key);
// Records per-64 KiB chunk SHA-256 digests for `region` (numbered from 1) from its `bytes` (`size`).
// When provided for all regions, shadow_aot_writer_finish emits SHADOW_AOT_FORMAT_CHUNKS (format 2).
int shadow_aot_writer_region_chunks(ShadowAotWriter *writer, uint32_t region, const unsigned char *bytes, size_t size);
// Where the next translation's code goes, from the bank's start: what it is to be translated for.
size_t shadow_aot_writer_next(const ShadowAotWriter *writer);
// Adds the translation of the code at `rip` of region `region` by fingerprint `fingerprint`,
// `guest_bytes` of it, whose code is `code_bytes` of `bytes` (`size` of them, what the engine keeps
// after its code included), at shadow_aot_writer_next. In the order of (fingerprint, region, rip).
// 0, or -1 when out of order, too large or without memory.
int shadow_aot_writer_add(ShadowAotWriter *writer, uint32_t fingerprint, uint32_t region, uint64_t rip,
                          uint32_t guest_bytes, uint32_t code_bytes, const void *bytes, size_t size);
// An image of modules: adds the module of `bytes` bytes whose SHA-256 is `sha256`, and returns its
// number (from 0), or -1 without memory (or in an image with code).
int64_t shadow_aot_writer_module(ShadowAotWriter *writer, const unsigned char sha256[32], uint64_t bytes);
// Adds the translation of the code at `rip` of region `region` by fingerprint `fingerprint`,
// `guest_bytes` of it, as the next function of module `module`, the last one added. In the order of
// (fingerprint, region, rip). 0, or -1 when out of order or without memory.
int shadow_aot_writer_add_function(ShadowAotWriter *writer, uint32_t fingerprint, uint32_t region, uint64_t rip,
                                   uint32_t guest_bytes, uint32_t module);
// The bank's bytes at `offset` (from its start), to link a branch there before the image is made.
unsigned char *shadow_aot_writer_at(ShadowAotWriter *writer, size_t offset);
// The image, in *out (malloc'ed, `*size` bytes): 0, or -1 when the writer failed.
int shadow_aot_writer_finish(ShadowAotWriter *writer, unsigned char **out, size_t *size);
void shadow_aot_writer_destroy(ShadowAotWriter *writer);

// ---- Profiles ------------------------------------------------------------------------------------
//
// Which units of which files ran: what an engine says it ran (aarch64_shadow_profile), and what an
// image is built from. Text, one record a line, so that profiles of several runs can be joined with
// cat; a unit listed twice is built once:
//
//   vmia-aot-profile 1
//   region SHA256 SIZE ORIGIN START END          the region a run had (hex, but SIZE decimal)
//   unit OFFSET                                  a unit of it that ran: its offset from START (hex)
//
// Only regions known by their content (SHADOW_SHARE_CONTENT) are in a profile.
typedef struct {
    ShadowShareRegionKey key;
    uint64_t offset;    // of the unit, from key.start
    uint64_t ic_target; // optional monomorphic indirect-jump target offset from key.start (0: none)
    uint8_t native_fn;  // optional IR_NATIVE_* | IR_NATIVE_ABI_* intrinsic tag (0: none)
} ShadowAotProfileUnit;

// Writes the profile of `units` into `out` when it has room for it (`size` bytes, its NUL
// included), and returns its length either way.
size_t shadow_aot_profile_format(const ShadowAotProfileUnit *units, size_t count, char *out, size_t size);
// Parses `size` bytes of profile text into *units (malloc'ed, *count of them): 0, or -1 when it is
// not a profile (*line the line that is not) or without memory.
int shadow_aot_profile_parse(const char *text, size_t size, ShadowAotProfileUnit **units, size_t *count,
                             size_t *line);

#endif
