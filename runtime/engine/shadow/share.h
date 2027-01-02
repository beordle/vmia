#ifndef ELF_RUNTIME_ENGINE_SHADOW_SHARE_H
#define ELF_RUNTIME_ENGINE_SHADOW_SHARE_H

// Translations the processes of an instance share (refactor/27-shared-translations.md), the part
// every shadow engine has alike: the shared banks as a host gives them (ShadowSharedBanks), the
// instance's index of what is in them (ShadowShareArea), the records an engine keeps of the code it
// may share (ShadowShareRecords), and what an engine keeps of all that (ShadowShare): the key a
// block or unit of translated code is found by, adoption by a lookup of the key, publication. What
// is translated, how its code is laid out in a bank and what may be written into it after it is
// published is each engine's own (x86_64.c, aarch64.c, "Shared translations").
//
// The key of a translation, whatever made it: its region (what the bytes are, where they are mapped
// and which part of them is code: ShadowShareRegionKey), its offset in the region, and the
// fingerprint of the translator (everything the code depends on but those bytes and that address:
// ShadowShareFingerprint, with the engine, its version, the guest window's kind, the CPU baseline
// and the engine's own options). Code found by the key runs the same in every process that has the
// region, at the same offset of every view of the banks.
//
// Sources (refactor/32-no-jit.md): the shared banks the instance's processes fill as they translate
// (JIT) and the persistent cache that fills them before anything runs (share_cache.h) are one source,
// the instance's index. An image of translations made ahead of time (share_aot.h: built from a
// profile, shipped read-only, on iOS the signed file in the app bundle) is the other, looked in
// first: engines look translations up through shadow_share_adopt and shadow_share_locate, which say
// where the code is in the engine's own address space and whether anything may be written into it
// (ShadowShareHit.fixed: never into an image's).

#include "../../abi/isa_policy.h"
#include "../../core/guest.h"

#include <stddef.h>
#include <stdint.h>

// ---- The shared banks -------------------------------------------------------------------------
//
// The shared banks are `count` banks of SHADOW_SHARED_BANK_BYTES from `base`, at the same host
// address in every process of the instance (the host makes them before its first fork, or each
// process maps them there). A bank's first SHADOW_SHARED_HEADER_BYTES are the process's own (the
// engine's header: stubs to its trampolines, its lookup table's address), committed and written
// through the engine's own callbacks as a bank of its own is; its code is one copy for the instance,
// executable in every process from the start (a link another process wrote may lead anywhere in it),
// which the engine writes for all of them. An engine may keep cells at a bank's end (x86-64: its
// indirect branches' cells, the process's own, which every process finds empty where it has not
// written them: cells_template); one that has none leaves those callbacks NULL.
//
// A host process that runs several guest processes, an engine each (refactor/22-single-process.md,
// section 15), gives every engine but the first a view of the banks (`view`): the same code mapped
// again, at another address, with a header (and cells) of the engine's own there. Code runs the same
// in every view only when nothing in it names a host address absolutely: an engine shares in a view
// only code it translates position independent, which its fingerprint says.
enum {
    SHADOW_SHARED_BANK_BYTES = 64 << 20,
    SHADOW_SHARED_HEADER_BYTES = 64 << 10,
    SHADOW_SHARED_MAX_BANKS = 16,
    SHADOW_SHARE_PAGE = 4096, // the index's pages of code (ShadowShareArea.page_heads)
};

typedef struct {
    // The banks: `count` of SHADOW_SHARED_BANK_BYTES each from `base`, at the same address in every
    // process of the instance.
    uintptr_t base;
    size_t count;
    // Where this engine has them, 0 for at `base` (above): `count` banks there too.
    uintptr_t view;
    // A random number the host drew as it made the banks: the index takes only banks of the same.
    uint64_t token;
    // The instance's index (core/instance/code_share.h, KernelCodeShareArea: a ShadowShareArea) and
    // its size, and its lock word, which the engine takes only with its own lock held (its lock,
    // then this one).
    void *area;
    size_t area_bytes;
    void (*lock)(void);
    int (*try_lock)(void); // 1 when it took the lock
    void (*unlock)(void);
    // For an engine with cells (above), else NULL. Where the engine writes what the cells [address,
    // address + size) of a shared bank hold in every process that has not written them: whole
    // pages, which it fills once, before any block has a cell there. NULL when the host has no
    // memory for them.
    unsigned char *(*cells_template)(uintptr_t address, size_t size);
    // For an engine with cells. The cells [address, address + size), whole pages of a shared bank's,
    // are what the template holds again in this process, without writing them: 0, or -1 when the
    // host could not. The cells are then as they were, or none at all, and the engine touches them
    // no more until a later reset_cells of every shared bank's succeeds (the process does not share
    // meanwhile).
    int (*reset_cells)(uintptr_t address, size_t size);
    // The engine is about to fill [address, address + size), code of a shared bank that no process
    // has written yet: a host takes its pages in now (Windows commits them; Linux faults them in
    // at once, as commit_code does for a bank's own code). 0, or -1 when it has no memory for them.
    // Optional for an engine whose own banks the host commits whole (AArch64).
    int (*prepare_code)(uintptr_t address, size_t size);
    // For a host whose banks start with code that is not the instance's to write: kept translations
    // it maps from their file, which other instances map too. Before the engine reads code there to
    // change it, under `lock`: makes [address, address + size) the instance's own, the same bytes,
    // with what its other processes changed there. 0, or -1 when it cannot: the engine then changes
    // nothing there. NULL: all of it is the instance's.
    int (*own_code)(uintptr_t address, size_t size);
    // For an engine with cells. Which of the `pages` pages of cells from `address` this process has
    // written (its own, no longer the template's): written[i] is nonzero for those. 0, or -1 when
    // the host cannot say (the engine then reads them all).
    int (*written_cells)(uintptr_t address, size_t pages, unsigned char *written);
    // The file identity of the program image whose object (KERNEL_OBJECT_IMAGE) has key {slot,
    // generation}: dev, ino, size, mtime and ctime (seconds, nanoseconds), and whether it is a host
    // file's, the same in every instance (core/task/image.h, kernel_image_identity). 0, or -1 when
    // there is none: the image's code is not shared.
    int (*image_identity)(uint64_t slot, uint64_t generation, uint64_t identity[7], int *persistent);
    // An image of translations made ahead of time (share_aot.h), NULL for none: its index, opened
    // (shadow_aot_open) from a read-only mapping of the file, and where its bank is in this host
    // process, the same for every engine of it: SHADOW_SHARED_HEADER_BYTES of header, which the
    // engine writes (readable, writable and executable, as a bank's own header), then the image's
    // code, mapped read-only and executable from the file.
    const struct ShadowAotImage *aot;
    uintptr_t aot_bank;
} ShadowSharedBanks;

// What a file a process maps privately is, as its stat says (dev, ino, size, mtime, ctime): the
// same in two processes, the same bytes, when the file's last change was settled as it was mapped
// (core/task/image.h, kernel_file_settled). The identity is taken as the file is mapped. A file
// written in place (write(2), not a new file renamed over it) while mapped privately changes, in
// the pages the process has not written, under a mapping whose identity is the old one: a process
// that adopts a translation of it later runs the one another process made of whichever bytes it
// read, where a process translating for itself would read the file as it is then. Programs do not
// write the libraries they run (a package manager writes a new file and renames it), and the
// engines do not watch immutable code for such writes even for themselves; but sharing makes one
// process's stale translation every later process's.
typedef struct {
    uint64_t dev, ino, size;
    int64_t mtime_sec, mtime_nsec, ctime_sec, ctime_nsec;
} ShadowFileIdentity;

// What a file's bytes are as a digest of them, made where the file was made (an image's index of
// its files, the build of an image of translations made ahead of time: share_aot.h): the same on
// every machine, so that it survives packaging, where a stat does not. A package updated later has
// another digest, and nothing made of the old bytes is found for it.
typedef struct {
    uint64_t size;
    unsigned char sha256[32];
} ShadowContentIdentity;

// ---- The index ---------------------------------------------------------------------------------
//
// The instance's index, in the memory every process of the instance maps (core/instance/code_share.h):
// what of the shared banks is handed out, and which translation of which code is where.
//
// - Regions: what a translation's bytes are, the same in every process that has the region: a
//   program image or a file (its identity), where it is mapped (`origin`, the guest address of its
//   first byte) and the part of it that is code ([start, end)). Two processes with the same region
//   have the same bytes in all of it, so a link from one of its translations to another is right
//   for both.
// - Fingerprints: how the translator works in a process (ShadowShareFingerprint), the same in two
//   processes, the same code from the same bytes.
// - Entries: the translation of the code at `rip` of a region by a fingerprint (an x86-64 block, an
//   AArch64 unit): where its code is, and how many guest bytes it covers.
// - The shared banks' pages, each with the entries whose code starts there: which translation a
//   host PC in a shared bank is in, also in a process that never looked it up itself (a link
//   another process wrote led it there).
//
// Everything is added, never changed or taken away, for as long as the instance lives: a record is
// written whole, then published with one release store (of a list's head, or of a count), which
// readers load with acquire; they read without the lock. Who adds holds the lock word
// (ShadowSharedBanks.lock), which recovers from a holder that died: what it had published stays,
// what it had not is lost. A full table adds nothing more, and the code it would have held is
// translated by each process for itself.
enum {
    // 3: the fingerprint is ShadowShareFingerprint, the engine's own options in its `engine` bytes.
    SHADOW_SHARE_FORMAT = 3,
    SHADOW_SHARE_FINGERPRINTS = 16, // fewer than 2^8 (ShadowShareEntry.fingerprint)
    SHADOW_SHARE_REGIONS = 8192,    // fewer than 2^24 (ShadowShareEntry.region)
    SHADOW_SHARE_REGION_BUCKETS = 4096,
    SHADOW_SHARE_ENTRIES = 1 << 21,
    SHADOW_SHARE_ENTRY_BUCKETS = 1 << 20,
    SHADOW_SHARE_PAGES = SHADOW_SHARED_MAX_BANKS * (SHADOW_SHARED_BANK_BYTES / SHADOW_SHARE_PAGE),
};

// What a region's bytes are. Kinds: SHADOW_SHARE_IMAGE, a program image (core/task/image.h),
// identity its key's file identity (KernelImageKey: dev, ino, size, mtime, ctime; its layout is the
// region's place and extent); SHADOW_SHARE_FILE, a private mapping of a file, identity the file's
// (ShadowFileIdentity, in its order); SHADOW_SHARE_CONTENT, a private mapping of a file the host
// knows by its content (ShadowContentIdentity: identity[0] its size, [1..4] its SHA-256, eight bytes
// a word from the first, least significant first; the rest 0), the only kind an image made ahead of
// time has translations of (shadow_share_content_key). Keys of different kinds are different
// regions. Flags: SHADOW_SHARE_PERSISTENT, the identity names the same bytes in another instance too
// (a host file's stat, a content digest), so that the region's translations may be kept for later
// instances (refactor/30-persistent-translations.md). Flags are not part of what a region is: two
// keys of the same identity have the same.
enum { SHADOW_SHARE_IMAGE = 1, SHADOW_SHARE_FILE = 2, SHADOW_SHARE_CONTENT = 3, SHADOW_SHARE_ANON = 4 };
enum { SHADOW_SHARE_PERSISTENT = 1 };
typedef struct {
    uint32_t kind;
    uint32_t flags;
    uint64_t identity[7];
    uint64_t origin, start, end;
} ShadowShareRegionKey;

// The key of the region of content `content` mapped at [start, start + size) from its offset `offset`.
static inline ShadowShareRegionKey shadow_share_content_key(const ShadowContentIdentity *content, uint64_t start,
                                                            uint64_t size, uint64_t offset) {
    ShadowShareRegionKey key = {.kind = SHADOW_SHARE_CONTENT, .flags = SHADOW_SHARE_PERSISTENT,
                                .origin = start - offset, .start = start, .end = start + size};
    key.identity[0] = content->size;
    for (int i = 0; i < 4; ++i)
        for (int b = 0; b < 8; ++b) key.identity[1 + i] |= (uint64_t)content->sha256[8 * i + b] << (8 * b);
    return key;
}

// Which translator made a translation (refactor/39-aot.md, section 2): its kind and the guest's and
// the target's architectures, as four bytes, least significant first: the guest, the target (0: the
// guest's own, a translator of one instruction set), the kind, 0. A shadow translator's (kind 0,
// target 0) is the number of its engine, as the fingerprint's first versions had it, so that the
// instance's index, the persistent cache and the images made ahead of time keep their bytes.
enum { SHADOW_ARCH_X86_64 = 1, SHADOW_ARCH_AARCH64 = 2, SHADOW_ARCH_WASM32 = 3 };
enum {
    SHADOW_TRANSLATOR_SHADOW = 0,   // the guest's code on its own instruction set, rewritten (shadow engines)
    SHADOW_TRANSLATOR_IR = 1,       // a front end to the IR (arch/ir/ir.h), a back end of the target's
    SHADOW_TRANSLATOR_THREADED = 2, // arrays of the threaded tier (refactor/32-no-jit.md, section 4.4)
};
static inline uint32_t shadow_translator_id(unsigned kind, unsigned guest, unsigned target) {
    return (uint32_t)(guest & 0xff) | (uint32_t)(target == guest ? 0 : target & 0xff) << 8 | (uint32_t)(kind & 0xff) << 16;
}
static inline unsigned shadow_translator_kind(uint32_t id) { return (id >> 16) & 0xff; }
static inline unsigned shadow_translator_guest(uint32_t id) { return id & 0xff; }
static inline unsigned shadow_translator_target(uint32_t id) { return (id >> 8) & 0xff ? (id >> 8) & 0xff : id & 0xff; }
// The shadow engines' translators.
enum { SHADOW_SHARE_X86_64 = SHADOW_ARCH_X86_64, SHADOW_SHARE_AARCH64 = SHADOW_ARCH_AARCH64 };
enum { SHADOW_SHARE_ENGINE_BYTES = 160 };

// Everything a translation depends on but its bytes and its address (refactor/27-shared-translations.md,
// section 9, item 9): the translator and its version, the guest window code is translated
// for, whether it is position independent (it runs in every view of the banks) and whether it was
// made ahead of time (nothing writes it once placed: refactor/32-no-jit.md), the CPU baseline the
// guest is held to, and the engine's own options in `engine`, which it lays out as it likes. Zeroed
// before it is filled, so that two compare whole.
typedef struct {
    uint32_t format;  // SHADOW_SHARE_FORMAT
    uint32_t translator_id; // shadow_translator_id: SHADOW_SHARE_X86_64, SHADOW_SHARE_AARCH64 for the shadow engines
    uint32_t version;       // the translator's: a translator that emits other code has another
    // The guest window's kind and chunk size, as the engine numbers them (0: none).
    uint8_t window, window_shift;
    uint8_t position_independent, ahead_of_time;
    GuestIsaPolicy isa;
    unsigned char engine[SHADOW_SHARE_ENGINE_BYTES];
} ShadowShareFingerprint;

// A translation: 24 bytes, as there are hundreds of thousands (a region is less than 4 GiB:
// shadow_share_add_region).
typedef struct {
    uint32_t offset;          // its guest address, from its region's start
    uint32_t region : 24;     // its region's number
    uint32_t fingerprint : 8; // the number of the fingerprint it was translated by
    uint32_t next;            // the next entry of its bucket, as an entry's number (0: none)
    uint32_t next_on_page;    // the next entry whose code starts on the same page
    uint32_t code;            // where its code starts: from the first bank's address
    uint16_t code_bytes, guest_bytes;
} ShadowShareEntry;
_Static_assert(sizeof(ShadowShareEntry) == 24, "an entry");

typedef struct {
    ShadowShareRegionKey key;
    uint32_t next;       // the next region of its bucket (0: none)
    uint32_t entry_head; // the first published entry of this region (1-based; 0: none)
} ShadowShareRegion;

// The layout of KernelCodeShare.area. Numbers of regions, fingerprints and entries count from 1;
// 0 is none.
typedef struct {
    uint32_t format; // SHADOW_SHARE_FORMAT once the first process set the banks (shadow_share_attach)
    uint32_t bank_count;
    uint64_t base;
    // A random number the banks' host gave them as it made them (ShadowSharedBanks.token): another
    // process's banks at the same address are not these.
    uint64_t token;
    // Set once the shared banks or the index have no room left: from then on the instance's processes
    // translate for themselves.
    uint32_t full;
    // Entries loaded from a persistent cache file before the instance ran (shadow_cache_load), and
    // how many times processes of this instance adopted one of those loaded entries (relaxed atomic).
    // Used by shadow_cache_save to distinguish high-hit deterministic caches from low-hit ASLR ones.
    uint32_t loaded_entries;
    uint32_t adopted_loaded;
    // What of each bank is handed out: code from its start (its header included), cells from its end.
    struct {
        uint32_t code, cells;
    } banks[SHADOW_SHARED_MAX_BANKS];
    uint32_t fingerprint_count, region_count, entry_count;
    ShadowShareFingerprint fingerprints[SHADOW_SHARE_FINGERPRINTS];
    uint32_t region_heads[SHADOW_SHARE_REGION_BUCKETS];
    ShadowShareRegion regions[SHADOW_SHARE_REGIONS];
    uint32_t entry_heads[SHADOW_SHARE_ENTRY_BUCKETS];
    uint32_t page_heads[SHADOW_SHARE_PAGES];
    ShadowShareEntry entries[SHADOW_SHARE_ENTRIES];
    // Per-region singly-linked list next pointers (1-based, 0: none), parallel to entries[].
    // Touched lazily as entries are published, enabling O(blocks-in-region) bulk table prefill.
    uint32_t region_next[SHADOW_SHARE_ENTRIES];
} ShadowShareArea;

// How an engine lays a shared bank out: its code from SHADOW_SHARED_HEADER_BYTES up to code_end at
// most, its cells (cell_bytes, 0 for none) at the bank's end; and the most bytes of code one
// translation has (from its code's start: how far back from a host PC its start may be).
typedef struct {
    uint32_t code_end, cell_bytes;
    uint32_t max_code_bytes;
} ShadowShareLayout;

// With the lock: checks that the area is for the banks `base`, `count` that the host made with
// `token` (the first process to come sets it so). 0, or -1 when it is not: the process does not share.
int shadow_share_attach(ShadowShareArea *area, uint64_t base, uint32_t count, uint64_t token);
// With the lock: the number of `fingerprint`, added when the area has none; 0 when it is full.
uint32_t shadow_share_fingerprint(ShadowShareArea *area, const ShadowShareFingerprint *fingerprint);
// The number of the region `key`; without the lock, 0 when the area has none (shadow_share_find_region),
// and with it, added when it has none, 0 when it is full (shadow_share_add_region).
// A region of 4 GiB or more gets no number.
uint32_t shadow_share_find_region(const ShadowShareArea *area, const ShadowShareRegionKey *key);
uint32_t shadow_share_add_region(ShadowShareArea *area, const ShadowShareRegionKey *key);
// Without the lock: the entry of the code at `rip` of `region` by `fingerprint`, NULL when there is
// none; and in *head (unless NULL) the head of its bucket as it was (shadow_share_unchanged).
const ShadowShareEntry *shadow_share_find(const ShadowShareArea *area, uint32_t region, uint64_t rip,
                                          uint32_t fingerprint, uint32_t *head);
// Whether the bucket of the code at `rip` of `region` by `fingerprint` still has the head `head`:
// then no entry was added to it, and one shadow_share_find did not find is still not there.
int shadow_share_unchanged(const ShadowShareArea *area, uint32_t region, uint64_t rip, uint32_t fingerprint,
                           uint32_t head);
// With the lock, under which shadow_share_find found no entry for its code: publishes `entry`, the
// translation of the code at `rip` (its offset and links are the area's to set). The published
// entry, NULL when the area is full.
const ShadowShareEntry *shadow_share_publish(ShadowShareArea *area, uint64_t rip, const ShadowShareEntry *entry);
// The guest address of `entry`'s code.
uint64_t shadow_share_rip(const ShadowShareArea *area, const ShadowShareEntry *entry);
// Without the lock: head (1-based entry index, 0: none) and next pointer of a region's published entries.
uint32_t shadow_share_region_head(const ShadowShareArea *area, uint32_t region);
static inline uint32_t shadow_share_region_next(const ShadowShareArea *area, uint32_t index) {
    return area->region_next[index - 1];
}
// Without the lock: the entry whose code holds `offset` (from the first bank's address), of at most
// `max_code_bytes` (ShadowShareLayout), NULL when none does.
const ShadowShareEntry *shadow_share_entry_at(const ShadowShareArea *area, uint32_t offset, uint32_t max_code_bytes);
// With the lock: whether bank `bank` has room for `code` more bytes of code and `cells` more of
// cells, by `layout`, and then where they would start in it, from its start (*code_at) and from its
// end (*cells_at, the cells it handed out so far). shadow_share_hand_out then takes them: each count
// only grows, by one store, and a holder that dies meanwhile loses what it took.
int shadow_share_room(const ShadowShareArea *area, uint32_t bank, const ShadowShareLayout *layout, size_t code,
                      size_t cells, size_t *code_at, size_t *cells_at);
void shadow_share_hand_out(ShadowShareArea *area, uint32_t bank, size_t code_end, size_t cells);
// Without the lock: whether the area is full (and so the banks translated into for no longer).
int shadow_share_full(const ShadowShareArea *area);
void shadow_share_set_full(ShadowShareArea *area);

// The part of the index a later instance may take (refactor/30-persistent-translations.md): every
// fingerprint, the regions of SHADOW_SHARE_PERSISTENT (numbered anew, in their order) and their
// entries, and what each bank handed out. In this order: ShadowShareCounts, the fingerprints, the
// regions' keys, the entries (their lists' links 0). The code is not in it: an entry's `code` says
// where it lies in the banks, which hold it as they did.
typedef struct {
    uint32_t fingerprint_count, region_count, entry_count, bank_count;
    struct {
        uint32_t code, cells;
    } banks[SHADOW_SHARED_MAX_BANKS];
} ShadowShareCounts;

// With the lock: writes the export into `out` when it has room for it (`size` bytes), and returns
// its size either way.
size_t shadow_share_export(const ShadowShareArea *area, unsigned char *out, size_t size);
// Fills `area`, empty (zeroed), with the export `in` of `size` bytes, for banks `bank_count` laid out
// as `layout` says, each holding the code its counts say: 0, or -1 when `in` is not such an export
// (the area may then hold part of it: the caller zeroes it again).
int shadow_share_import(ShadowShareArea *area, const unsigned char *in, size_t size, uint32_t bank_count,
                        const ShadowShareLayout *layout);

// ---- What an engine keeps (share_records.c) ---------------------------------------------------
//
// What is the same everywhere. A translation is shared only when all of its bytes lie in a region:
// code mapped from a program image (core/task/image.h), or privately from a file that was settled
// as it was mapped (shadow_share_mapped_file); executable, not writable, and unchanged since it was
// mapped. The engine records such code as it is mapped (ShadowShareRecord), the program's images
// once the loader laid them out (shadow_share_target's first call), and forgets every part that any
// change of memory touches (shadow_share_changed) until something is mapped there anew: that is the
// engine's taint of a page. A process joins a region whole, the first time it looks one of its
// translations up: from then on any of the region's translations may run in it, whoever made them.
// A change of a region it joined makes it leave sharing whole (the engine's, x86_64.c and aarch64.c,
// "Leaving"): links written into shared code cannot be undone for one process.

// Code this process may share: one region (key) as this process maps it.
typedef struct {
    ShadowShareRegionKey key; // what it is; key.start and key.end are its guest addresses
    uint32_t region;          // its number in the index once the process joined it, 0 before
    int refused;              // it cannot be joined (the index is full, or it is not as recorded)
    uint32_t aot_region;      // its number in the image made ahead of time once joined; 0: none
    uint8_t prefilled;        // 1 once this engine bulk-prefilled this region's entries into its table
    uint8_t adopt_hits;       // on-demand lookups in this region before triggering bulk prefill
} ShadowShareRecord;

// What the engine of one guest address space keeps of the instance's shared translations: every
// engine that shares points to the same banks and index, the rest is its own. Zero: not sharing.
typedef struct {
    const ShadowSharedBanks *banks; // NULL: the engine does not share
    ShadowShareArea *area;          // the instance's index
    size_t count;                   // the engine shares the banks [0, count); 0 when it does not
    // Where this engine has the shared banks (ShadowSharedBanks.view, else base), and what takes an
    // address of them there to the instance's (base - view).
    uintptr_t base, shift;
    // The engine left sharing, until its next program: it looks nothing up in the index and
    // translates nothing into the shared banks.
    int out;
    // The program's images are yet to be recorded: from execve until the first translation is looked
    // for, when the loader has laid them out and nothing changed them.
    int scan_images;
    ShadowShareFingerprint fingerprint;
    uint32_t fingerprint_number; // in the index; 0 until a translation needs it
    int fingerprint_refused;     // the index has no room for it
    // The code this engine may share, by guest address: sorted, disjoint.
    ShadowShareRecord *records;
    size_t record_count, record_capacity;
    // Where the engine counts the memory of its records (its statistics' metadata bytes).
    uint64_t *metadata_bytes;
    // The image of translations made ahead of time the engine looks in first (ShadowSharedBanks.aot,
    // once the engine found it made by its own translator; NULL for none), where its bank is in
    // this host process, and the number of the engine's fingerprint (with ahead_of_time set) in
    // it, 0 when it has none: taken as fingerprint_number is.
    const struct ShadowAotImage *aot;
    uintptr_t aot_bank;
    uint32_t aot_fingerprint;
} ShadowShare;

// What an engine counts of its sharing (each engine has these in its statistics).
typedef struct {
    // Translations this process took from the instance's index rather than translate them, and those
    // it put there; how often it left sharing; the bytes of the shared banks the instance has handed
    // out (code and cells); faults and host PCs located in shared code it keeps no record of, through
    // the index's pages; whether it found the banks or the index full, and so stopped sharing.
    uint64_t shared_adopted, shared_published, shared_exits, shared_bytes, shared_located, shared_full;
    // Translations this process took from the image made ahead of time (share_aot.h).
    uint64_t aot_adopted;
} ShadowShareStats;

// The banks `banks` for the engine `share` (zero), which translates code position independent or
// not: the instance's index takes them (it is for these banks, or the first process sets it so), and
// a view of them is taken only for position-independent code. 0 with share's banks, area, base and
// shift set (count stays 0 until the engine set up the banks' headers and says so), or -1: the
// engine does not share.
int shadow_share_attach_banks(ShadowShare *share, const ShadowSharedBanks *banks, int position_independent);
// A new program: the engine records the program's images again before its first lookup, and joins
// nothing yet.
void shadow_share_reset(ShadowShare *share);
// The engine's records go (it leaves sharing, or ends).
void shadow_share_records_clear(ShadowShare *share);
void shadow_share_destroy(ShadowShare *share);
// Whether the host address `address` is in the engine's shared banks.
static inline int shadow_share_holds(const ShadowShare *share, uintptr_t address) {
    return share->count && address - share->base < share->count * (size_t)SHADOW_SHARED_BANK_BYTES;
}
// The record of the code at `address`, NULL when there is none.
ShadowShareRecord *shadow_share_record_at(ShadowShare *share, uint64_t address);
// Guest memory [start, start + size) of `memory` is now a new private mapping of `file` from
// `offset` on, executable and not writable (shadow_share_mapped_file); or mapped anew, parts of it
// possibly images the host's loader mapped (shadow_share_mapped_images). Both record what may be
// shared there, as the engines' x86_shadow_mapped_file and x86_shadow_mapped_images say.
void shadow_share_mapped_file(ShadowShare *share, uint64_t start, uint64_t size, uint64_t offset,
                              const ShadowFileIdentity *file);
// The same for a file the host knows by its content (shadow_share_content_key): a host whose files
// come from an image with an index of their digests (imagefs; the app bundle's base image).
void shadow_share_mapped_content(ShadowShare *share, uint64_t start, uint64_t size, uint64_t offset,
                                 const ShadowContentIdentity *content);
void shadow_share_mapped_images(ShadowShare *share, const GuestMemory *memory, uint64_t start, uint64_t size);
// Guest memory [start, start + size) changes: 1 when the engine joined a region there (it is to
// leave sharing, and then clears its records), else 0, the records' parts there gone.
int shadow_share_changed(ShadowShare *share, uint64_t start, uint64_t size);
// Like shadow_share_changed, but collects the joined region numbers overlapping [start, start + size)
// into `evicted[0..cap-1]` and removes only the overlapping records, returning the number of joined
// regions found (> cap if too many overlapped and the caller should leave sharing instead).
size_t shadow_share_evict_joined(ShadowShare *share, uint64_t start, uint64_t size, uint32_t *evicted, size_t cap);
// Whether the code at `rip` may be shared, and if so its region (joined now when it was not yet:
// all of it is mapped as it was recorded, `hint` a guest_memory_region_near hint) in *region, the
// region's end in *end, and the engine's fingerprint numbered. 0 when it is not, or the engine does
// not share.
int shadow_share_target(ShadowShare *share, const GuestMemory *memory, size_t hint, uint64_t rip, uint32_t *region,
                        uint64_t *end);
// Whether `rip` is code of region `region` as this engine has it.
int shadow_share_in_region(ShadowShare *share, uint64_t rip, uint32_t region);

// A translation found in a source (above): its entry, where its code starts in this engine's address
// space, the guest address of what it translates, and whether it is fixed (the image made ahead of
// time's: nothing may be written into it, no link and no learning; its branches to its own
// translations of the same region were linked as it was built).
typedef struct {
    const ShadowShareEntry *entry;
    uintptr_t code;
    uint64_t rip;
    int fixed;
} ShadowShareHit;

// Callback for shadow_share_prefill_region: invoked for each published entry of the joined region
// matching this engine's fingerprint and [start, end) bounds.
typedef void (*ShadowSharePrefillFn)(void *context, uint32_t region, const ShadowShareHit *hit);
// Once on-demand lookups in the joined region containing `rip` reach the prefill threshold, walks
// every published entry of that region (once per engine) and invokes `fn`. Returns the number of
// entries visited (0 if not yet triggered or already prefilled).
size_t shadow_share_prefill_region(ShadowShare *share, uint64_t rip, ShadowSharePrefillFn fn, void *context);

// Without the lock: the translation of the code at `rip` of `region` (shadow_share_target) in the
// sources, the image made ahead of time first, 0 when there is none; and in *head the head of the
// instance index's bucket as it was (shadow_share_publish_entry).
int shadow_share_adopt(const ShadowShare *share, uint32_t region, uint64_t rip, uint32_t *head, ShadowShareHit *hit);
// Without the lock: the translation whose code holds `pc`, a host address of the engine's shared
// banks or of the image's bank, of at most `max_code_bytes`; 0 when there is none.
int shadow_share_locate(const ShadowShare *share, uintptr_t pc, uint32_t max_code_bytes, ShadowShareHit *hit);
// With the lock: publishes `entry`, whose code at `code` (this engine's address) is written by
// write(context) first, unless an entry of the same code was published since shadow_share_adopt
// gave `head`: the entry published (this one's when entry->code is the same), NULL when the index
// is full (then marked so).
const ShadowShareEntry *shadow_share_publish_entry(ShadowShare *share, uint64_t rip, ShadowShareEntry *entry,
                                                   uint32_t head, void (*write)(void *context), void *context);

// A fork child's engine (zero, or reset) in the same host process, whose memory is the parent's as
// it is now: it starts from what the parent recorded (the regions it may share, joined or refused,
// and whether its images are yet to be recorded). Where the parent no longer shares (it changed code
// it shared, or does not share at all) or its fingerprint is not the child's, the child shares
// nothing until its next program (refactor/27-shared-translations.md, section 12). 0, or -1 when the
// child does not share.
int shadow_share_fork(ShadowShare *child, const ShadowShare *parent);

#endif
