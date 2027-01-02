#ifndef ELF_RUNTIME_ARCH_IR_WASM_H
#define ELF_RUNTIME_ARCH_IR_WASM_H

// The IR's WebAssembly back end (refactor/39-aot.md, section 5; 34-wasm.md, section 5): IR blocks
// (ir.h) to a WebAssembly module, its bytes emitted here, no tool behind it. It knows no guest
// architecture and no host: what a block reads and writes of the guest is the IR's (the state by
// the IrGuest's offsets, guest memory in a window, helpers by number), and what runs the module
// (worker/wasm_x86_64.c and embed/js/vmia.mjs, or a test) instantiates it against its own memory.
//
// The module, for `count` blocks:
//
//   imports   "vmia" "memory"  the memory the guest's window and state are in (any limits)
//             "vmia" "table"   a function table (funcref) the blocks go into
//             "vmia" "base"    an i32 global: where in the table block 0 goes; block i at base + i
//             "vmia" "helper"  (i32 id, i32 state, i64 a, i64 b, i64 c) -> i64: calls the guest's
//                              helper number `id` (IrGuest.helpers) as the interpreter does
//             "vmia" "op"      (i32 opcode, i64 a, i64 b, i64 c) -> i64: an IR operation the back end
//                              leaves to ir_ops.h (128-by-64-bit division beyond its fast paths)
//             "vmia" "access"  (i32 context, i64 address, i32 size) -> i32: an access the window's
//                              tables do not allow at once, by its pages (ir_wasm_access)
//   functions one per block, of type IrWasmBlockFn: (i32 context, i32 fuel) -> i32; then the
//             module's own leave, which the blocks' seldom taken ways out (no fuel, a fault, a trap,
//             a system call) tail-call to write the exit (refactor/39-aot.md, section 5)
//   elements  the blocks, into the table at base (instantiation puts them there; nothing exported)
//
// A block (the contract every IR back end keeps, 39-aot.md section 5):
//
//   - Fuel: on entry, a block whose `fuel` is 0 leaves at once (IR_EXIT_JUMP to its own pc, the
//     state as it was); else it goes on with fuel - 1, which it passes to the block it goes to. The
//     fuel left goes into the context as the block leaves (IrWasmContext.fuel).
//   - State: every GET is a load from the state and every PUT a store, in the IR's order, so that
//     wherever the block leaves the state is precise (ir.h).
//   - Memory: guest memory is a paged window (arch/window.h) of chunks of 2^IR_WASM_CHUNK_SHIFT bytes
//     and 2^32 bytes of guest address space, whose tables the context names. An access of n bytes at
//     guest address a reads the load table (a write, or a read-modify-write, the store table) at
//     a >> IR_WASM_CHUNK_SHIFT; where that entry is not 0, a is below 2^32 and the access stays in the
//     chunk, it is at the entry + (a & mask). Else the import "access" says where (ir_wasm_access),
//     or that it faults (IR_FAULT_MAPERR): the caller then runs the instruction again in the
//     interpreter, which says which fault it is, if any (an access across chunks is none).
//     IR_MEM_ALIGNED's misalignment faults first (IR_FAULT_GENERAL). An access happens whole or not
//     at all.
//   - Runs of pages: a chunk whose pages do not all allow the access has no entry, though most of a
//     small program's data and heap may lie in such chunks. So the code keeps, for each kind of
//     access, the runs of pages (IrWasmRun) that its accesses lay in, by the number of the page, and
//     looks there; "access" makes them, from what the window says of each page. One run that may be
//     written is the arena, which the blocks compare with in line: the one most accesses lie in, as
//     counted while there is none. Runs hold until the window changes (whoever changes it makes the
//     context forget them) or memory of it moves. Another thread's first write to a chunk moves it
//     while the code runs, so with shared memory the code compares IrWasmContext.moves before each
//     use of a run; the arena is of chunks that are written in place, which none moves.
//   - Leaving: the guest's program counter goes into the state (IrGuest.pc_offset) and how the block
//     left into the context's exit (IrWasmContext.exit, as IrExit says it), then the block returns
//     the exit's kind. A jump to a block of the same module is a tail call (return_call) instead;
//     any other jump (to a constant elsewhere, or indirect) looks its target up in the context's
//     jump cache (IrWasmJump) and tail-calls what it finds there (return_call_indirect) when it is
//     a block of the same module (its function is within base and the module's count), or leaves:
//     a tail call never goes into another instance (JavaScriptCore on iOS dies on one).
//   - Branch hints: the custom section "metadata.code.branch_hint" (the WebAssembly branch hinting
//     proposal) says which way the branches to a way out, a slow access or a cached page almost
//     always go. They change no result; an engine that does not know them ignores them.
//   - Regions (ir_region.h): blocks one of them dominates are one function too, their edges plain
//     branches, entered at that block. Fuel, state and faults are as if each block were its own
//     function, which the others also have; nothing outside the module can tell which one ran.
//   - Atomics: shared-memory builds use Wasm atomics for naturally aligned ATOMIC_RMW and
//     CMPXCHG. Single-worker builds and unaligned accesses use separate reads and writes,
//     matching the interpreter's alignment limitation.

#include "ir.h"
#include "ir_interp.h"

#include <stddef.h>
#include <stdint.h>

enum {
    IR_WASM_ABI = 25,            // this contract's version: part of every fingerprint of the back end's code
    IR_WASM_CHUNK_SHIFT = 16,    // the paged window's chunk (wasm.h, "Memory")
    IR_WASM_BAND_SHIFT = 26,     // 64 MiB high-address band for 47-bit core layout
    IR_WASM_ACCESS_STORE = 1 << 30, // in the import "access"'s size: a write (or read-modify-write)
    IR_WASM_ACCESS_EXTENT = 1 << 29, // there too: how far around it may be accessed as well (ir_wasm_extent)
    IR_WASM_MODULE_BLOCKS = 4096, // the most blocks a module holds (refactor/39-aot.md, section 3)
    IR_WASM_CROSS_DEPTH_MAX = 10, // max non-tail cross-module call_indirect depth (WebKit/JSC safe)
    IR_WASM_RUNS = 128,           // the runs a context keeps for each kind of access: a power of two
    IR_WASM_RUN_TAIL = 63,        // the widest access but a few of whole register files is of one byte more
    IR_WASM_ARENA_VOTES = 8,      // the runs that may become the arena at once ("Runs of pages")
};

// Cached 64 MiB high-address band for inline 47-bit paged lookup (base == 0: empty).
typedef struct IrWasmBand {
    uint64_t base;  // 64 MiB aligned guest base (>= 4 GiB), or 0 when empty
    uint32_t load;  // band's GuestWindow.load (1024 entries)
    uint32_t store; // band's GuestWindow.store (1024 entries)
} IrWasmBand;
_Static_assert(sizeof(IrWasmBand) == 16, "IrWasmBand layout is the blocks'");

// Guest pages that follow each other on the host as they do for the guest and that allow one kind of
// access as they are ("Runs of pages" above). limit == 0: none.
typedef struct IrWasmRun {
    uint64_t low;   // guest address
    uint32_t limit; // its bytes less IR_WASM_RUN_TAIL: an access that begins below lies in it
    uint32_t delta; // host address less guest address, in 32 bits
} IrWasmRun;
_Static_assert(sizeof(IrWasmRun) == 16, "IrWasmRun's layout is the blocks'");

// Pages next to each other for the guest and on the host, each of which may be read, or written too
// (ir_wasm_extent).
typedef struct IrWasmExtent {
    uint64_t low;   // the first one's guest address
    uint32_t bytes; // 0: none
    uint32_t host;  // where `low` is
    uint32_t store; // whether they may be written
    uint32_t pad;
} IrWasmExtent;

// What a block's context pointer points at, in the module's memory (the layout is wasm32's: an
// address is 4 bytes). Written by who calls a block, but for `exit`, which the block writes as it
// leaves.
typedef struct IrWasmContext {
    uint32_t state;     // the guest state's address
    uint32_t load;      // the paged window's load table's address (arch/window.h)
    uint32_t store;     // its store table's
    uint32_t window;    // the window's (a GuestWindow), for ir_wasm_access
    uint32_t jumps;     // the jump cache's address: jump_mask + 1 IrWasmJump
    uint32_t jump_mask; // a power of two less one
    int32_t fuel;       // written as a block leaves: the fuel it had left (blocks not run)
    uint32_t page_gen;  // nonzero process+mapping generation; 0 forces cache invalidation on entry
    struct {
        uint8_t kind;  // IrExitKind
        uint8_t code;  // IR_EXIT_TRAP: IrTrapKind; IR_EXIT_FAULT: IrFault
        uint8_t hint;  // IR_EXIT_JUMP: IrJumpHint
        uint8_t flags; // IR_EXIT_FAULT: IR_WASM_EXIT_WRITE, IR_WASM_EXIT_STACK
        uint32_t insn; // IrExit.insn, of the block that left
        uint64_t info; // IR_EXIT_TRAP: its info; IR_EXIT_FAULT: the address
    } exit;
    // The arena: when (uint64_t)(addr - arena_va) < arena_limit, host_addr = (uint32_t)addr +
    // arena_delta, for reads and writes of up to IR_WASM_RUN_TAIL + 1 bytes. arena_limit == 0: there is none.
    uint64_t arena_va;
    uint32_t arena_limit;
    uint32_t arena_delta;
    IrWasmBand bands[8]; // direct-mapped 64 MiB high-address band caches ((base >> 26) & 7)
    IrWasmRun run[2][IR_WASM_RUNS]; // of reads, of writes; the run of an address at ir_wasm_run_slot
    uint32_t cross_depth; // current non-tail cross-module call_indirect depth (WebKit/JSC fallback)
    // Set by code that burnt its fuel as it waits for another thread (a loop with PAUSE, or one that
    // only reads memory): whoever runs it lets the others run first (kernel_sched_give_up), and clears it.
    uint32_t spun;
    uint64_t pc_delta;    // runtime region_start - compiled region_start (for IR_WASM_F_PIC modules)
    uint32_t extent_behind, extent_ahead; // the last answer's (ir_wasm_extent): bytes before and from its address on
    // Page and kind of access of a loop's addresses that had no extent, so that a loop entered over
    // and over asks once. It holds nothing back but speed, and is cleared before each run.
    uint32_t refused[16];
    IrWasmExtent extent[8]; // the last answers; as long as `run` holds
    uint32_t extent_next, extent_pad;
    uint32_t loop_count[4]; // IR_WASM_F_LOOP_CHECK: how often each IrWasmLoopCount
    // Which run is the arena (ir_wasm_run). These stay when the context is made anew.
    uint32_t arena_sample; // the accesses past the arena until one is looked at; 0: none is
    uint32_t arena_polls;  // those that voted
    uint64_t arena_at;    // an address in the chosen run, when `arena_chosen`
    uint32_t arena_chosen, arena_blocks; // whether it is chosen; the blocks run since it was, or since it was last asked
    uint32_t arena_wait;   // the blocks until it is asked again
    uint32_t moves_seen;   // *moves when the runs and extents were made
    uint32_t moves;        // the address of a count of the moves of the window's memory (GuestPaged.moves)
    uint32_t moves_pad;
    struct { uint64_t low; uint32_t bytes, hits; } vote[IR_WASM_ARENA_VOTES];
} IrWasmContext;
_Static_assert(sizeof(IrWasmContext) == 4760, "the context's layout is the blocks'");

static inline uint32_t ir_wasm_run_slot(uint64_t addr) {
    return (uint32_t)((addr >> 12) ^ (addr >> 19)) & (IR_WASM_RUNS - 1u);
}

enum { IR_WASM_EXIT_WRITE = 1, IR_WASM_EXIT_STACK = 2 };

// The jump cache: where the block of guest address `pc` is in the table, at slot
// ir_wasm_jump_slot(pc, mask). `function` 0 is none (no block goes to a table's slot 0). An empty
// slot holds ir_wasm_jump_empty(slot): an address whose slot is another, which no lookup there
// finds (the guest may go to any address, ~0 too).
typedef struct IrWasmJump {
    uint64_t pc;
    uint32_t function;
    uint32_t reserved;
} IrWasmJump;
_Static_assert(sizeof(IrWasmJump) == 16, "the jump cache's layout is the blocks'");

static inline uint32_t ir_wasm_jump_slot(uint64_t pc, uint32_t mask) {
    return ((uint32_t)pc ^ (uint32_t)(pc >> 13)) & mask;
}

// For a mask of at least 1: address 0 is slot 0's, address 1 slot 1's.
static inline uint64_t ir_wasm_jump_empty(uint32_t slot) { return slot ? 0 : 1; }

// A block's function, as a C caller in the module's memory has it (a function pointer is an index
// into the table there).
typedef uint32_t (*IrWasmBlockFn)(IrWasmContext *context, int32_t fuel);

// The import "vmia" "op": what an IR back end leaves to the IR's definitions (ir_ops.h). Returns
// the operation's value, as the interpreter computes it.
uint64_t ir_wasm_op(uint32_t opcode, uint64_t a, uint64_t b, uint64_t c);

// The import "vmia" "access": the host address of an access of `size` bytes (with
// IR_WASM_ACCESS_STORE, a write) at guest address `address` that the pages of the context's window
// allow (guest_window_paged_access), or 0. In the module's memory: a context is wasm32's.
uint32_t ir_wasm_access(const IrWasmContext *context, uint64_t address, uint32_t size);

// As ir_wasm_access, and keeps the run of pages the access lies in for the code to find; of its own
// page alone when `alone`. While there is no arena, it chooses one (IrWasmContext.arena_sample).
uint32_t ir_wasm_run(IrWasmContext *context, uint64_t address, uint32_t size, int alone);

// So many blocks ran with the context: every so often it sees whether the arena is still a good one.
void ir_wasm_ran(IrWasmContext *context, uint32_t blocks);

// The context has a window and no runs yet: the arena chosen before, where the window still has it.
void ir_wasm_arena_restore(IrWasmContext *context);

// The same import with IR_WASM_ACCESS_EXTENT (and IR_WASM_ACCESS_STORE): the host address of [address,
// address + size) when all of it may be accessed so in one piece, with how much around it may too in
// the context's extent_behind and extent_ahead; or 0. It changes nothing but what the context keeps
// of its answers, which whoever changes the window's mappings, or moves its memory, makes it forget.
uint32_t ir_wasm_extent(IrWasmContext *context, uint64_t address, uint32_t size);

// What IR_WASM_F_LOOP_CHECK counts of the loops that look at no address: entered, left because the
// memory looked at was used up, not entered because an address had none or it lasts too few rounds;
// and the answers the import gave (of one stream each, whatever came of the loop).
typedef enum { IR_WASM_LOOP_ENTERED, IR_WASM_LOOP_SPENT, IR_WASM_LOOP_REFUSED, IR_WASM_LOOP_EXTENT } IrWasmLoopCount;

// The exit a block wrote into `context` as an IrExit, the state's program counter `pc`.
void ir_wasm_exit(const IrWasmContext *context, uint64_t pc, IrExit *exit);

// ---- Making a module ------------------------------------------------------------------------------

// The module of `count` blocks (each checked by ir_check, of one guest's): `blocks[i]` its function i.
// A jump to the pc of another of them is a tail call to it. 0 with the module's bytes in *out
// (malloc'ed, *size), or -1 (*why says why: an operation the back end has no code for, too many
// blocks, no memory).
enum {
    // For tests and --debug aot=check-loops: every address of a loop that looks at none (refactor/61-regions.md,
    // section 10.7) is looked at all the same, and the module traps where that says otherwise.
    IR_WASM_F_LOOP_CHECK = 1u << 7,
    IR_WASM_F_PIC = 1u << 6, // position-independent module: add IrWasmContext.pc_delta to PC-relative values
    // A module of the live JIT that does not import table 0 (refactor/39-aot.md, section 10.14): its
    // blocks are in a table of its own, exported as "t", which the embedder copies into table 0 at
    // "base"; it reaches another module's block through the imported function "tail" (with
    // IR_WASM_F_CROSS_TAIL) or "jump", (i32 context, i32 fuel, i32 function) -> i32, which tail-calls
    // or calls table 0. An engine that keeps every instance importing a table alive as long as the
    // table (V8 12.4, Node 22) can then let go of a module once table 0 no longer holds its blocks.
    IR_WASM_F_DETACHED = 1u << 5,
    IR_WASM_F_AGGRESSIVE = 1u << 4, // opt-in offline aggressive AOT: superblock fusion, inverted loops, full reg promotion & arena hoisting
    IR_WASM_F_EDGE_REGS = 1u << 3, // permit edge-selected private parameters in small compact batches
    IR_WASM_F_COMPACT = 1u << 1, // use the public block ABI internally, retaining loop-local promotion
    IR_WASM_F_CROSS_TAIL = 1u << 0, // allow cross-instance return_call_indirect via table 0 (non-WebKit hosts)
};

// An instrumented module writes into its worker's private counters. Never
// cache it outside that instance. A consuming module only uses PC pairs as hints.
typedef struct {
    uint64_t from, to, hits;
    uint32_t batch, slots;
} IrWasmEdge;

typedef struct {
    IrWasmEdge *edges;
    uint32_t count, capacity; // capacity > 0 collects, otherwise count is the input length
    uint32_t batches, specialized, promoted;
} IrWasmPaths;

int ir_wasm_module_paths(const IrBlock *const *blocks, size_t count, uint32_t flags, IrWasmPaths *paths,
                         unsigned char **out, size_t *size, const char **why);
int ir_wasm_module_flags(const IrBlock *const *blocks, size_t count, uint32_t flags, unsigned char **out, size_t *size,
                         const char **why);
int ir_wasm_module(const IrBlock *const *blocks, size_t count, unsigned char **out, size_t *size, const char **why);

#endif
