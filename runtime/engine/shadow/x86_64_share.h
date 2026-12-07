#ifndef ELF_RUNTIME_ENGINE_SHADOW_X86_64_SHARE_H
#define ELF_RUNTIME_ENGINE_SHADOW_X86_64_SHARE_H

// The instance's index of shared translations (refactor/27-shared-translations.md), in the memory
// every process of the instance maps (core/instance/code_share.h): what of the shared banks
// (engine/shadow/x86_64.h, X86SharedBanks) is handed out, and which block of which code is where.
//
// - Regions: what a block's bytes are, the same in every process that has the region: a program
//   image or a file (its identity), where it is mapped (`origin`, the guest address of its first
//   byte) and the part of it that is code ([start, end)). Two processes with the same region have
//   the same bytes in all of it, so a link from one of its blocks to another is right for both.
// - Fingerprints: how the translator works in a process (its version, its options, its policy),
//   the same in two processes, the same code from the same bytes.
// - Entries: the translation of the block at `rip` of a region by a fingerprint: where its code
//   is, and how many guest bytes it covers.
// - The shared banks' pages, each with the entries whose code starts there: which block a host PC
//   in a shared bank is in, also in a process that never looked that block up itself (a link
//   another process wrote led it there).
//
// Everything is added, never changed or taken away, for as long as the instance lives: a record
// is written whole, then published with one release store (of a list's head, or of a count),
// which readers load with acquire; they read without the lock. Who adds holds the lock word
// (X86SharedBanks.lock), which recovers from a holder that died: what it had published stays, what
// it had not is lost. A full table adds nothing more, and the code it would have held is
// translated by each process for itself.

#include "x86_64.h"

#include <stdint.h>

enum {
    X86_SHARE_FORMAT = 2, // 2: the fingerprint has position_independent
    X86_SHARE_FINGERPRINTS = 16, // fewer than 2^8 (X86ShareEntry.fingerprint)
    X86_SHARE_REGIONS = 8192, // fewer than 2^24 (X86ShareEntry.region)
    X86_SHARE_REGION_BUCKETS = 4096,
    X86_SHARE_ENTRIES = 1 << 19,
    X86_SHARE_ENTRY_BUCKETS = 1 << 18,
    X86_SHARE_PAGES = X86_SHARED_MAX_BANKS * (X86_SHARED_BANK_BYTES / 4096),
};

// What a region's bytes are. Kinds: X86_SHARE_IMAGE, a program image (core/task/image.h), identity
// its key's file identity (KernelImageKey: dev, ino, size, mtime, ctime; its layout is the region's
// place and extent); X86_SHARE_FILE, a private mapping of a file, identity the file's
// (X86FileIdentity, in its order). Flags: X86_SHARE_PERSISTENT, the identity names the same bytes
// in another instance too (a host file's stat), so that the region's translations may be kept for
// later instances (refactor/30-persistent-translations.md). Flags are not part of what a region is:
// two keys of the same identity have the same.
enum { X86_SHARE_IMAGE = 1, X86_SHARE_FILE = 2 };
enum { X86_SHARE_PERSISTENT = 1 };
typedef struct {
    uint32_t kind;
    uint32_t flags;
    uint64_t identity[7];
    uint64_t origin, start, end;
} X86ShareRegionKey;

// Everything the translation of a block depends on but its bytes and its address
// (refactor/27-shared-translations.md, section 9, item 9). Zeroed before it is filled, so that two
// compare whole.
typedef struct {
    uint32_t format; // X86_SHARE_FORMAT
    uint8_t immutable, frames_on_stack, divert, poll_safe_points;
    uint8_t table_hash, counting;
    // The guest window code is translated for (X86TranslateRequest.window, window_shift): 0 for none,
    // as the bytes held before there were windows.
    uint8_t window, window_shift;
    // The code runs in every view of the banks (X86TranslateRequest.position_independent; x86_64.h,
    // X86SharedBanks.view), as code of a guest window is.
    uint8_t position_independent;
    uint32_t table_size;
    uint64_t counts; // where a counting build's code counts (shadow_emit.h, x86_64_site_counts)
    uint8_t actions[X86_INSN_CLASS_COUNT];
    GuestIsaPolicy isa;
    // X86TranslateRequest.window_slot: where a slot window's code finds the base (0: none).
    int32_t window_slot;
} X86ShareFingerprint;

// A block: 24 bytes, as there are hundreds of thousands (a region is less than 4 GiB:
// x86_share_add_region).
typedef struct {
    uint32_t offset;          // its guest address, from its region's start
    uint32_t region : 24;     // its region's number
    uint32_t fingerprint : 8; // the number of the fingerprint it was translated by
    uint32_t next;            // the next entry of its bucket, as an entry's number (0: none)
    uint32_t next_on_page;    // the next entry whose code starts on the same page
    uint32_t code;            // where its code, from its header, starts: from the first bank's address
    uint16_t code_bytes, guest_bytes;
} X86ShareEntry;
_Static_assert(sizeof(X86ShareEntry) == 24, "an entry");

typedef struct {
    X86ShareRegionKey key;
    uint32_t next; // the next region of its bucket (0: none)
    uint32_t reserved;
} X86ShareRegion;

// The layout of KernelCodeShare.area. Numbers of regions, fingerprints and entries count from 1;
// 0 is none.
typedef struct {
    uint32_t format; // X86_SHARE_FORMAT once the first process set the banks (x86_share_attach)
    uint32_t bank_count;
    uint64_t base;
    // A random number the banks' host gave them as it made them (X86SharedBanks.token): another
    // process's banks at the same address are not these.
    uint64_t token;
    // Set once the shared banks or the index have no room left: from then on the instance's processes
    // translate for themselves (x86_64.c, share_quit_locked).
    uint32_t full;
    // What of each bank is handed out: code from its start (its header included), cells from its end.
    struct {
        uint32_t code, cells;
    } banks[X86_SHARED_MAX_BANKS];
    uint32_t fingerprint_count, region_count, entry_count;
    X86ShareFingerprint fingerprints[X86_SHARE_FINGERPRINTS];
    uint32_t region_heads[X86_SHARE_REGION_BUCKETS];
    X86ShareRegion regions[X86_SHARE_REGIONS];
    uint32_t entry_heads[X86_SHARE_ENTRY_BUCKETS];
    uint32_t page_heads[X86_SHARE_PAGES];
    X86ShareEntry entries[X86_SHARE_ENTRIES];
} X86ShareArea;

// With the lock: checks that the area is for the banks `base`, `count` that the host made with
// `token` (the first process to come sets it so). 0, or -1 when it is not: the process does not share.
int x86_share_attach(X86ShareArea *area, uint64_t base, uint32_t count, uint64_t token);
// With the lock: the number of `fingerprint`, added when the area has none; 0 when it is full.
uint32_t x86_share_fingerprint(X86ShareArea *area, const X86ShareFingerprint *fingerprint);
// The number of the region `key`; without the lock, 0 when the area has none (x86_share_find_region),
// and with it, added when it has none, 0 when it is full (x86_share_add_region).
// A region of 4 GiB or more gets no number.
uint32_t x86_share_find_region(const X86ShareArea *area, const X86ShareRegionKey *key);
uint32_t x86_share_add_region(X86ShareArea *area, const X86ShareRegionKey *key);
// Without the lock: the entry of the block at `rip` of `region` by `fingerprint`, NULL when there is
// none; and in *head (unless NULL) the head of its bucket as it was (x86_share_unchanged).
const X86ShareEntry *x86_share_find(const X86ShareArea *area, uint32_t region, uint64_t rip, uint32_t fingerprint,
                                    uint32_t *head);
// Whether the bucket of the block at `rip` of `region` by `fingerprint` still has the head `head`:
// then no entry was added to it, and one x86_share_find did not find is still not there.
int x86_share_unchanged(const X86ShareArea *area, uint32_t region, uint64_t rip, uint32_t fingerprint, uint32_t head);
// With the lock, under which x86_share_find found no entry for its block: publishes `entry`, the block
// at `rip` (its offset and links are the area's to set). The published entry, NULL when the area is
// full.
const X86ShareEntry *x86_share_publish(X86ShareArea *area, uint64_t rip, const X86ShareEntry *entry);
// The guest address of `entry`'s block.
uint64_t x86_share_rip(const X86ShareArea *area, const X86ShareEntry *entry);
// Without the lock: the entry whose code holds `offset` (from the first bank's address), NULL when
// none does.
const X86ShareEntry *x86_share_entry_at(const X86ShareArea *area, uint32_t offset);

// The part of the index a later instance may take (refactor/30-persistent-translations.md): every
// fingerprint, the regions of X86_SHARE_PERSISTENT (numbered anew, in their order) and their
// entries, and what each bank handed out. In this order: X86ShareCounts, the fingerprints, the
// regions' keys, the entries (their lists' links 0). The code is not in it: an entry's `code` says
// where it lies in the banks, which hold it as they did.
typedef struct {
    uint32_t fingerprint_count, region_count, entry_count, bank_count;
    struct {
        uint32_t code, cells;
    } banks[X86_SHARED_MAX_BANKS];
} X86ShareCounts;

// With the lock: writes the export into `out` when it has room for it (`size` bytes), and returns
// its size either way.
size_t x86_share_export(const X86ShareArea *area, unsigned char *out, size_t size);
// Fills `area`, empty (zeroed), with the export `in` of `size` bytes, for banks `bank_count`, each
// holding the code its counts say: 0, or -1 when `in` is not such an export (the area may then hold
// part of it: the caller zeroes it again).
int x86_share_import(X86ShareArea *area, const unsigned char *in, size_t size, uint32_t bank_count);

#endif
