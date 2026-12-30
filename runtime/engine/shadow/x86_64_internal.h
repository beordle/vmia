#ifndef ELF_RUNTIME_ENGINE_SHADOW_X86_64_INTERNAL_H
#define ELF_RUNTIME_ENGINE_SHADOW_X86_64_INTERNAL_H

// Shared by the parts of the x86-64 shadow engine: x86_64.c (banks, blocks, lookup, linking,
// invalidation, traps) and x86_64_system.c (the system instructions).

#include "x86_64.h"
#include "code_space.h"
#include "slab.h"
#include "translation.h"
#include "watch.h"
#include "share.h"
#include "gdb_rsp.h"
#include "../../core/host_sync.h"

enum {
    X86_BANK_BYTES = 64u << 20, // one code bank: its code, then its cells
    X86_PAGE_SIZE = 4096,
    // Each bank starts with a stub per trampoline (`jmp [rip]` and its target), and blocks reach
    // the trampolines through them, wherever the host loaded the engine; the lookup table's
    // address follows them, then an empty block header for cells that point to no block yet.
    //
    // Blocks fill the bank upwards from its header; indirect branch cells (shadow_abi.h) fill it
    // downwards from its end. Code is read-execute and cells read-write (X86ShadowHost), so the
    // two are committed apart: at least a commit step of neither lies between them.
    X86_STUB_INDIRECT = 0,
    X86_STUB_DIRECT,
    X86_STUB_SYSCALL,
    X86_STUB_TRAP,
    X86_STUB_LEARN,
    X86_STUB_EXIT,
    X86_STUB_TRAP_EXIT,
    X86_STUB_COUNT,
    X86_STUB_BYTES = 16,
    X86_BANK_TABLE_SLOT = X86_STUB_COUNT * X86_STUB_BYTES,
    X86_BANK_EMPTY_HEADER = X86_BANK_TABLE_SLOT + 8,
    // 0 while one thread runs the process's code, 1 once several may (shadow_emit.h,
    // X86TranslateRequest.shared_cells_slot). Code reads it; the engine changes it.
    X86_BANK_SHARED_CELLS = X86_BANK_EMPTY_HEADER + 8,
    X86_BANK_HEADER_BYTES = X86_BANK_SHARED_CELLS + 16, // blocks start at a 16-byte boundary
    X86_BANK_CELL_GAP = 2 * X86_CODE_COMMIT_STEP,
    // Banks are only ever added (x86_shadow_steer reads them without the lock), but all of them go
    // at once at execve (x86_shadow_reset_all).
    X86_MAX_BANKS = 256,
};

// A shared bank is a bank (x86_64.h, X86SharedBanks), whose header is a bank's.
_Static_assert((size_t)X86_SHARED_BANK_BYTES == (size_t)X86_BANK_BYTES, "a shared bank is a bank");
_Static_assert((size_t)X86_BANK_HEADER_BYTES <= (size_t)X86_SHARED_HEADER_BYTES, "a shared bank's header");
_Static_assert((size_t)X86_BANK_EMPTY_HEADER == (size_t)X86_SHADOW_EMPTY_HEADER, "the empty header a shared bank's cells hold");

enum { X86_LDT_ENTRIES = 8192 };
// The base of the data segment LDT entry `index` of the thread's address space gives, as a load of
// a selector with the table bit sets it: 0, or -1 when the entry is past the table, not present, or
// not a data (or readable code) segment of privilege 3, which the load faults on.
int x86_shadow_ldt_base(const X86ThreadState *state, unsigned index, uint64_t *base);
// The base a load of `selector` into FS or GS gives: 0 for a null or flat selector, a GDT TLS
// entry's or an LDT entry's; -1 for one the load faults on.
int x86_shadow_selector_base(const X86ThreadState *state, uint16_t selector, uint64_t *base);

int64_t x86_shadow_compat_syscall(X86ThreadState *state);
enum { X86_COMPAT_MAPPING_HISTORY = 32 };
typedef struct { uint64_t start, end; } X86CompatMappingChange;
size_t x86_shadow_compat_mapping_changes(X86ShadowSpace *engine, uint64_t *epoch, X86CompatMappingChange *changes);

// The system instructions (x86_64_system.c). x86_shadow_system carries out the one at guest_rip,
// whose trap info is `info` (X86_TRAP_SYSTEM), on the guest registers in `state`, as Linux does for
// a 64-bit process: the state then holds where the guest goes on (state->saved_rip), in its signal
// handler if the instruction raised one. Needs no lock held.
void x86_shadow_system(X86ThreadState *state, uint64_t guest_rip, uint64_t info);
// A synchronous signal of the guest instruction at state->saved_rip: the host delivers it (the
// state then holds the handler's registers), or the process ends of it when the host has no
// safe points.
void x86_shadow_raise(X86ThreadState *state, X86ShadowSignal signal);
// The SIGSEGV of a page fault at `address`, for an access `error` tells of (X86_PF_WRITE, X86_PF_FETCH):
// its code, and the error code of the CPU's exception, whose P bit is clear where nothing is mapped and
// for a page of no access alike, which Linux maps absent. The memory's lock is held.
enum { X86_PF_PRESENT = 1, X86_PF_WRITE = 2, X86_PF_USER = 4, X86_PF_FETCH = 16 };
X86ShadowSignal x86_shadow_page_fault(const GuestMemory *memory, uint64_t address, unsigned error);
// Linux's PKRU for a new process: every protection key but 0 denies access.
enum { X86_INIT_PKRU = 0x55555554 };
enum {
    // Hash buckets for exact block lookup, about one block each, so that a lookup the table misses
    // walks a chain of one or two: 2^X86_BLOCK_BUCKET_FIRST_BITS of them at first, doubled as the
    // blocks outnumber them (grow_buckets_locked), up to 2^X86_BLOCK_BUCKET_MAX_BITS, enough for
    // a large program (Chromium's processes translate 150 to 300 thousand blocks as they start).
    // The host's zeroed memory holds the most there can be, and only the pages of the buckets in
    // use are ever written: the hash spreads blocks over every bucket in use, so a fixed count
    // would have a small program write every page of it.
    X86_BLOCK_BUCKET_FIRST_BITS = 12,
    X86_BLOCK_BUCKET_MAX_BITS = 18,
    X86_CODE_PAGE_BUCKETS = 1u << 12, // 4096 hash buckets for the pages of code that may change
    // A thread's code space (X86CodeSpace, engine/shadow/code_space.h): the bytes of code and of
    // cells it takes from a bank at a time, and the bytes of cells a translation needs at least (of
    // code: X86_MIN_CODE_BYTES).
    X86_SPACE_CODE = 64 * 1024,
    X86_SPACE_CELLS = 8 * 1024,
    X86_SPACE_MIN_CELLS = 8 * X86_MAX_BLOCK_CELLS,
    // A thread's shared code space takes one page of cells (share_reserve_locked): a block has a cell
    // for each of its indirect branches, about one, so a page holds the cells of far more blocks
    // than its X86_SPACE_CODE does; and each page handed out is a page of the template.
    X86_SHARED_SPACE_CELLS = X86_PAGE_SIZE,
    X86_SHARE_QUIET_SLOTS = 4096, // X86ShadowSpace.share.quiet
};

// The x86-64 engine's own part of a shared translation's fingerprint (share.h,
// ShadowShareFingerprint.engine): everything its code depends on beyond the shared part
// (refactor/27-shared-translations.md, section 9, item 9).
enum { X86_SHARE_VERSION = 2 }; // ShadowShareFingerprint.version: 2, position_independent
typedef struct {
    uint8_t immutable, frames_on_stack, divert, poll_safe_points;
    uint8_t table_hash, counting;
    uint8_t vendor_amd; // X86TranslateRequest.vendor_amd
    uint8_t emulate_xsave; // X86TranslateRequest.emulate_xsave (0 in fingerprints from before it)
    uint32_t table_size;
    uint64_t counts; // where a counting build's code counts (shadow_emit.h, x86_64_site_counts)
    uint8_t actions[X86_INSN_CLASS_COUNT];
    // X86TranslateRequest.window_slot: where a slot window's code finds the base (0: none).
    int32_t window_slot;
} X86ShareEngine;
_Static_assert(sizeof(X86ShareEngine) <= SHADOW_SHARE_ENGINE_BYTES, "the engine's part of a fingerprint");

// A block the engine keeps. The fields lookups read without the lock (find_block_unlocked) never
// change once its bucket lists it.
typedef struct X86Block {
    uint64_t guest_rip;
    size_t guest_bytes;
    uintptr_t shadow_pc; // the entry; the block's code starts X86_BLOCK_HEADER_BYTES before it
    size_t code_bytes;   // its header included
    int immutable;
    // Code of a checked page (engine/shadow/watch.h): it checks its bytes each time it is entered,
    // reading them from check_offset to check_end of its code (X86TranslateResult).
    int checked;
    uint16_t check_offset, check_end;
    // A block that is only run this once, by the thread it was translated for: its page could
    // not be watched (translate), so the engine neither keeps nor links it.
    int transient;
    int forgotten; // on the list of forgotten blocks (forget_block), its code kept until its bank is reused
    // A transient block of one instruction (X86ThreadState.single_rip).
    int single;
    // A Native Trampoline Block (--debug shadow-hybrid) that enters native guest code directly.
    int hybrid_tramp;
    // A block of a shared bank (x86_64.h, X86SharedBanks), of the instance's region `region`
    // (share.h): every process that has the region may run it, so the engine never empties
    // its key, and links into it only from its region's blocks ("Shared translations").
    int shared;
    uint32_t region;
    // The guest bytes it was translated from, where the guest's own may differ from them: the copy
    // a block of a checked page was made from, and, once a block is forgotten (forget_block, before
    // the write or the change of memory that forgets it lands), its bytes as they were. NULL: the
    // guest's bytes at guest_rip are the block's. find_instruction translates the block again from
    // them, for the same boundaries.
    unsigned char *source;
    struct X86Block *next_bucket;
    // The list of all blocks; once the block is forgotten, the list of forgotten ones
    // (X86ShadowSpace.forgotten).
    struct X86Block *next_all, *prev_all;
    // A block of code that may change (not immutable) is listed by each page it has bytes in
    // (CodePage): its first page's list through next_on_page[0], the next page's through [1].
    struct X86Block *next_on_page[2];
    // Direct branches and inline sites currently linked to this block; undone in O(in-degree)
    // when forget_block() drops it (including mutable JIT blocks on write-watch / stale traps).
    struct DirectPatch *in_patches;
} X86Block;

// A direct branch linked to a block, and how to undo it: patch_site is the address of the rel32 of
// its `jmp` or `jcc` (shadow_emit.c, emit_exit_jmp and emit_exit_jcc).
typedef struct DirectPatch {
    uintptr_t patch_site;
    int32_t orig_rel32;
    uint16_t site_bank;
    struct DirectPatch *s_prev, *s_next;
    struct X86Block *target;
    struct DirectPatch *t_prev, *t_next;
} DirectPatch;

// The blocks of code that may change with bytes in one guest page: what a write the engine
// replays there drops (drop_code), without looking at any other block.
typedef struct CodePage {
    uint64_t page;
    X86Block *blocks;
    struct CodePage *next;
} CodePage;

enum { X86_HYBRID_PAGE_BUCKETS = 4096, HYBRID_STATE_SHADOW = 1, HYBRID_STATE_NATIVE = 2 };
typedef struct HybridPage {
    uint64_t page;
    uint8_t state;
    uint16_t nx_exits;
    struct HybridPage *next;
} HybridPage;

// The engine's tables, in memory the host empties without writing it (X86ShadowHost.allocate_tables):
// a page whose last X86_TABLE_ENTRIES bytes are the lookup table's empty header, the table's
// address (shadow_abi.h); the lookup table's entries after it; then the block buckets.
enum {
    TABLE_PAGE_BYTES = 4096,
    TABLE_ENTRY_BYTES = X86_TABLE_SIZE * X86_TABLE_WAYS * 8,
    TABLE_BUCKET_BYTES = ((size_t)1 << X86_BLOCK_BUCKET_MAX_BITS) * sizeof(void *),
};

// The engine of one guest address space (x86_64.h): everything it keeps of the code it translated
// from that memory, and the threads that run it. Each thread's state points to its own
// (X86ThreadState.engine).
// A count of --debug shadow-trap-sites (x86_shadow_print_trap_sites): key 0 is a free slot.
enum { X86_TRAP_SITES = 65536 };
typedef struct X86TrapSite {
    uint64_t key; // guest RIP (48 bits), kind, operation
    uint64_t count;
} X86TrapSite;

struct X86ShadowSpace {
    X86ShadowHost host;
    KernelMutex lock;
    uint64_t xsave_mask; // the guest vector state threads keep (guest_vector_state)
    uint32_t use_xsaveopt; // X86ThreadState.use_xsaveopt: XSAVE, XSAVEOPT or X86_SAVE_FXSAVE
    // The host runs no XSAVE family (GuestHostCpu.xsave_emulated, Rosetta 2), or --debug
    // shadow-emulate-xsave says to act so: threads keep x87, SSE and AVX alone, saved with FXSAVE and
    // vector moves (X86_SAVE_FXSAVE), and the guest's XSAVE, XSAVEOPT, XSAVEC, XRSTOR and XGETBV are
    // the engine's (x86_64_system.c, emulated_xsave; refactor/06-hosts.md section 6.4.7).
    int emulate_xsave;
    int gdb_entry_pending; // a debugger is attached and the guest has not yet stopped for it (gdb_rsp.h)

    unsigned char *table; // the lookup table's address: its empty header
    uintptr_t *table_entries;

    unsigned char *banks[X86_MAX_BANKS];
    uint64_t shared_cells; // what every bank's X86_BANK_SHARED_CELLS holds (count_threads_locked)
    // The banks' code spaces (engine/shadow/code_space.h), by the same index as `banks`: what of
    // each bank is handed out to threads' code spaces (X86ThreadState.space, which fill them) or
    // used, code from its start and cells before its end, and its serial.
    ShadowCodeSpaces spaces;
    // What blocks fill of each bank, and its header (shadow_bytes_used).
    size_t bank_filled[X86_MAX_BANKS];
    // How much of each bank is committed: bytes from its start, and bytes before its end.
    size_t bank_committed_low[X86_MAX_BANKS];
    size_t bank_committed_high[X86_MAX_BANKS];
    uint64_t bank_home[X86_MAX_BANKS];
    size_t bank_count;
    // How many banks there may be, and how much code each may hold: X86_MAX_BANKS and all of a
    // bank, unless a test asks for less (--debug shadow-banks, x86_shadow_init) to run out soon.
    size_t bank_limit;
    size_t bank_code_limit;
    // The bank the engine is emptying for reuse (recycle_locked), which takes no code meanwhile,
    // and the last epoch in which a thread may have run code of each bank since retired
    // (code_alive), 0 for none.
    unsigned char bank_retired[X86_MAX_BANKS];
    uint64_t bank_retired_epoch[X86_MAX_BANKS];

    // Reuse of code space. Threads leave the engine for translated code with the epoch they
    // may run code of (X86ThreadState.epoch, .running, set under the lock); retiring code
    // advances the epoch, and its space is reused once no thread runs code of an epoch that saw it.
    X86ThreadState *threads; // every thread that ran translated code, until x86_shadow_thread_exit
    // The address space's local descriptor table (modify_ldt; Linux's mm->context.ldt): NULL until
    // the first write, then X86_LDT_ENTRIES descriptors, of which the first ldt_entries are in use.
    // Written under the lock; load_segment reads it without (x86_shadow_ldt_base).
    uint64_t *ldt;
    uint32_t ldt_entries;
    uint64_t epoch;
    uint64_t reset_epoch; // the last epoch whose code all went with its banks (reset_all_locked)
    // The guest region exec_region found last, where it looks first (guest_memory_region_near).
    size_t last_region;
    uint64_t last_region_gen;
    const GuestRegion *last_region_ptr;
    // Set while a write fault holds the engine's lock without the memory's (memory_now): the
    // guest's memory map, which another thread may be changing, is not read (forget_block).
    int map_unlocked;
    int recycling;
    // Threads diverted toward a safe point that have not got there (X86ThreadState.diverted):
    // while there are any, the engine links nothing, so that a thread's way out stays unlinked.
    uint32_t diverting;
    KernelMutex pause_lock; // what a thread that waits for others sleeps on
    KernelCond pause;

    X86Block **buckets;   // after the lookup table's entries; 2^bucket_bits of them in use
    uint32_t bucket_bits; // stored with the lock, read without it by find_block_unlocked
    size_t bucketed;      // the blocks the buckets list
    X86Block *all_blocks;
    // The blocks whose code is on each page of each bank, kept and forgotten ones alike, by the
    // bank's index (NULL until its first block): which block a host PC is in (block_holding_locked),
    // from the few on its page rather than from every block.
    struct HostPageBlocks *host_pages[X86_MAX_BANKS];
    // Records of forgotten blocks, kept for as long as their code (forget_block): freed when their
    // bank is reused (reuse_retired_locked).
    X86Block *forgotten;
    // Translations under way with the engine's lock let go (translate_locked; engine/shadow/
    // translation.h), and what a thread that waits for one sleeps on.
    ShadowTranslations translations;
    KernelCond translated;
    DirectPatch *bank_out_patches[X86_MAX_BANKS];
    // Slab pools for X86Block and DirectPatch (freed wholesale in reset_all_locked).
    ShadowSlab block_pool, patch_pool;
    uint64_t code_region_bits[64]; // 4096-bit 1 MiB region bloom bitmap for O(1) data-range skip
    CodePage *code_pages[X86_CODE_PAGE_BUCKETS];
    HybridPage *hybrid_pages[X86_HYBRID_PAGE_BUCKETS];
    int hybrid_tripped; // set when NX ping-pong circuit breaker demotes native pages back to Shadow
    // The write watches on code that may change (engine/shadow/watch.h): which pages are read-only
    // while code translated from them lives, what a write to one drops, and shared code by object.
    ShadowWatch watch;
    ShadowWatchOps watch_ops; // the engine's, with write_through when the host can write guest memory
    // What translate hands out for a block it does not keep (X86Block.transient).
    X86Block transient;
    uint64_t min_block_rip;
    uint64_t max_block_end;

    X86ShadowStats stats;
    int trace_faults; // --debug shadow-faults (trace_fault)
    // --debug shadow-trap-sites (x86_shadow_print_trap_sites): an open-addressed table of
    // X86_TRAP_SITES counts, NULL without the switch; how often to print it (0: at the end only),
    // when next, and the sites that found no room.
    struct X86TrapSite *trap_sites;
    int64_t trap_sites_every_ns;
    int64_t trap_sites_next_ns;
    uint64_t trap_sites_lost;
    // The changes of the memory below COMPAT_ADDRESS_LIMIT that the compatibility CPU caches
    // (x86_shadow_compat_mapping_changes): a ring of the last ones, and how many there were.
    uint64_t compat_memory_epoch;
    X86CompatMappingChange compat_mapping_history[X86_COMPAT_MAPPING_HISTORY];

    // The translations this engine shares with the instance's other processes ("Shared
    // translations", x86_64.c): what it keeps of them, its own (share.h). The banks and the index
    // are the instance's (X86ShadowHost.shared), which every engine that shares them points to.
    // Shared code is translated for the instance's address of the banks (share.shift takes this
    // engine's to it), and the entry addresses in its headers are those.
    ShadowShare share;
    // What only this engine keeps of sharing.
    struct {
        // A thread leaves sharing as the memory changes (share_changed_locked), and waits for the
        // others with the memory locked for writing: the diverter takes only the engine's lock
        // meanwhile (x86_shadow_divert_threads).
        int leaving_with_memory;
        // The engine leaves (share_leave_locked): from `out` until its threads are out of shared
        // code. Meanwhile the shared blocks it has no record of are still found through the index
        // (share_block_at_locked), so that a thread in one can be diverted.
        int leaving;
        // A shared bank's cells could not be reset (X86SharedBanks.reset_cells): the engine does
        // not touch them, and does not share, until they are.
        int cells_out;
        // Sites of shared code this engine asks itself to link no more (share_quiet).
        uintptr_t quiet[X86_SHARE_QUIET_SLOTS];
        // Where block_holding_locked describes a block of a shared bank the engine has no record of.
        X86Block found;
    } share_x86;
};

// The host of the engine that runs the thread.
static inline const X86ShadowHost *x86_shadow_host(const X86ThreadState *state) { return &state->engine->host; }

// How the engine decodes its guest's instructions (decode.h): 32-bit code or 64-bit, as the vendor
// of the guest's CPU does (X86TranslateRequest.vendor_amd: the translator decodes so too).
static inline unsigned x86_shadow_decode_mode(const X86ShadowHost *host, int compat) {
    return (compat ? X86_DECODE_AS_COMPAT : 0u) |
           (guest_cpu_vendor(&host->policy.cpu) == GUEST_CPU_VENDOR_AMD ? X86_DECODE_AS_AMD : 0u);
}

// The guest's registers as the debugger's server reads them (x86_64_gdb.c, engine/shadow/gdb_rsp.h).
const GdbRspArchOps *x86_gdb_ops(void);

#endif
