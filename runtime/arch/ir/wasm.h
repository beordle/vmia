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
//             "vmia" "access"  (i32 context, i64 address, i32 size) -> i32: an access that the
//                              code has no run of pages for (ir_wasm_run)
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
//   - Memory: guest memory is a paged window (arch/window.h). An access looks in the context for the
//     run of pages that its address lies in (IrWasmRun), by the number of its page: pages next to each
//     other for the guest and on the host, all of which allow it. One comparison says that the access
//     lies in it, whatever its width, but for the run's last bytes (IR_WASM_RUN_TAIL), which a function
//     of the module looks at, as it does in the runs by 64 KiB (IrWasmContext.far). Without a run the
//     import "access" says where the bytes are (ir_wasm_run), and keeps the run it found for the next
//     access, or that it faults (IR_FAULT_MAPERR): the caller
//     then runs the instruction again in the interpreter, which says which fault it is, if any (the
//     first write of a page that is copied for it is none). 32-bit code, the stack and thread-local
//     storage look there as any other access does. A block keeps the run it found for what it does at
//     fixed distances of the same address; what it does to the stack it looks at once
//     (IrWasmContext.span), and a loop at its addresses once for many rounds (IR_WASM_ACCESS_EXTENT).
//     IR_MEM_ALIGNED's misalignment faults first (IR_FAULT_GENERAL). An access happens whole or not
//     at all.
//   - How long a run holds: as long as the window's mappings are as they are and its memory stays where
//     it is; a span and an extent too, and a block's or a loop's copy of one in its locals. What this
//     thread does of that is outside the code, and whoever does it makes the context forget them
//     (ir_wasm_forget). With shared memory there are other threads, and:
//       * The mappings of a process do not change while one of its threads is in a burst of guest code:
//         who calls a block keeps that (the workers hold the address space for reading, KSYS_LOCK_MM_READ,
//         over each call), and gives a burst so little fuel that who changes them waits a bounded time.
//         So the code compares nothing for it.
//       * Another thread's first write of a chunk that is copied before it is written moves the chunk
//         while this one runs. It counts that (IrWasmContext.moves) after the window names the new chunk
//         and before anybody writes there. No run, span or extent that is looked at inline is of such a
//         chunk; the runs by 64 KiB may be (IR_WASM_RUN_MOVES), and the function that looks there compares
//         the count each time first, and uses what it finds for that one access. So who has read what the
//         other thread wrote after the move does not read the old bytes after it.
//   - Leaving: the guest's program counter goes into the state (IrGuest.pc_offset) and how the block
//     left into the context's exit (IrWasmContext.exit, as IrExit says it), then the block returns
//     the exit's kind. A jump to a block of the same module is a tail call (return_call) instead;
//     any other jump (to a constant elsewhere, or indirect) looks its target up in the context's
//     jump cache (IrWasmJump) and goes on in what it finds there, whichever module's block it is:
//     by a tail call (return_call_indirect) within the module, and into another with
//     IR_WASM_F_CROSS_TAIL or where the context says that its host can (IR_WASM_CROSS_TAILS: an
//     image is made once for every host); else (JavaScriptCore on iOS dies on a tail call into
//     another instance) by a plain call, at most IR_WASM_CROSS_DEPTH_MAX deep, and then it leaves.
//     A jump that may change the guest's mode (IrTerm.no_chain) goes on in the other mode's jump cache
//     (IrWasmContext.other_jumps), which then is the context's, as the first one is the other's.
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
    IR_WASM_ABI = 32,            // this contract's version: part of every fingerprint of the back end's code
    IR_WASM_CHUNK_SHIFT = 16,    // the paged window's chunk (wasm.h, "Memory")
    IR_WASM_ACCESS_STORE = 1 << 30, // in the import "access"'s size: a write (or read-modify-write)
    IR_WASM_ACCESS_SPAN = 3 << 27, // there too, not 0: of a span of the stack, 1 + its IrWasmSpan (ir_wasm_span)
    IR_WASM_ACCESS_SPAN_SHIFT = 27,
    IR_WASM_SPAN_MAX = 512,      // the most bytes of a span
    IR_WASM_SPAN_CLASSES = 3,    // of up to 32, 128 and IR_WASM_SPAN_MAX bytes
    IR_WASM_ACCESS_EXTENT = 1 << 29, // there too: how far around it may be accessed as well (ir_wasm_extent)
    IR_WASM_MODULE_BLOCKS = 4096, // the most blocks a module holds (refactor/39-aot.md, section 3)
    IR_WASM_CROSS_TAILS = -1, // IrWasmContext.cross_depth
    IR_WASM_CROSS_DEPTH_MAX = 10, // max non-tail cross-module call_indirect depth (WebKit/JSC safe)
    IR_WASM_RUNS = 512,          // the runs a context keeps for each kind of access: a power of two
    IR_WASM_RUN_TAIL = 63,       // the widest access but a few of whole register files is of one byte more
    // In `delta` of a run by 64 KiB, whose addresses are pages' and leave the bit 0: another thread's first
    // write moves its chunks ("How long a run holds"). It is of such chunks alone, and never goes into the
    // runs by page. Only with shared memory.
    IR_WASM_RUN_MOVES = 1,
};

// Guest pages that follow each other on the host as they do for the guest and that allow one kind of
// access as they are ("Memory" above). limit == 0: none.
typedef struct IrWasmRun {
    uint64_t low;   // guest address
    uint32_t limit; // its bytes less IR_WASM_RUN_TAIL: an access that begins below lies in it
    uint32_t delta; // host address less guest address, in 32 bits (and IR_WASM_RUN_MOVES)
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

// What a block does to the stack that it looks at once (IrWasmContext.span): by its stack pointer, and by
// its frame pointer where it writes there and where it does not. A frame pointer may be a pointer to
// anything, so that what it only reads need not be writable.
typedef enum { IR_WASM_SPAN_STACK, IR_WASM_SPAN_FRAME, IR_WASM_SPAN_FRAME_READ, IR_WASM_SPANS } IrWasmSpan;
static inline uint32_t ir_wasm_span_bytes(unsigned class) { return class ? class == 1 ? 128 : IR_WASM_SPAN_MAX : 32; }

// What a block's context pointer points at, in the module's memory (the layout is wasm32's: an
// address is 4 bytes). Written by who calls a block, but for `exit`, which the block writes as it
// leaves.
typedef struct IrWasmContext {
    uint32_t state;     // the guest state's address
    uint32_t window;    // the window's (a GuestWindow)
    uint32_t jumps;     // the jump cache's address: ir_wasm_jump_cells(jump_mask) IrWasmJump
    uint32_t jump_mask; // a power of two less one
    int32_t fuel;       // written as a block leaves: the fuel it had left (blocks not run)
    uint32_t page_gen;  // nonzero process+mapping generation; 0 forces cache invalidation on entry
    struct {
        uint8_t kind;  // IrExitKind
        uint8_t code;  // IR_EXIT_TRAP: IrTrapKind; IR_EXIT_FAULT: IrFault
        uint8_t hint;  // IR_EXIT_JUMP: IrJumpHint
        uint8_t flags; // IR_EXIT_FAULT: IR_WASM_EXIT_*
        uint32_t insn; // IrExit.insn, of the block that left
        uint64_t info; // IR_EXIT_TRAP: its info; IR_EXIT_FAULT: the address
    } exit;
    // How deep in calls of other modules it is, where the host cannot tail-call them; or
    // IR_WASM_CROSS_TAILS: it can, and a module made without IR_WASM_F_CROSS_TAIL does so too.
    uint32_t cross_depth;
    // Set by code that burnt its fuel as it waits for another thread (a loop with PAUSE, or one that
    // only reads memory): whoever runs it lets the others run first (kernel_sched_give_up), and clears it.
    uint32_t spun;
    // The guest address the block running stands for less the one it was made for (IR_WASM_F_PIC;
    // other blocks do not read it): given with the block called, and by a jump from its entry.
    uint64_t pc_delta;
    // The last target an indirect jump had to search its module for, as the jump cache does not have
    // it: whoever runs the blocks enters it there (and clears this), so that the next jump finds it.
    // It is an address of the mode whose IrBlock.compat is `unnamed_compat`.
    uint64_t unnamed;
    // The jump cache of the guest's other mode (IrBlock.compat), as `jumps` and `jump_mask`; 0: none,
    // and a jump into that mode leaves. Such a jump swaps the two.
    uint32_t other_jumps;
    uint32_t other_mask;
    uint32_t moves;      // the address of a count of the moves of the window's memory (GuestPaged.moves)
    uint32_t moves_seen; // *moves when the runs, spans and extents were made
    // Of each kind of span, where the last one was: bytes next to each other for the guest and on the
    // host, all of which it may read, and write in place (IR_WASM_SPAN_FRAME_READ: or not). What a block
    // does to the stack is at fixed distances of what its stack pointer or its frame pointer held as it
    // began, so that it looks once: the up to ir_wasm_span_bytes(c) bytes from g on are at the 32-bit sum
    // of g and `delta` where g - low < reach[c]. It holds as long as `run` does, and is emptied with it.
    struct {
        uint64_t low, reach[IR_WASM_SPAN_CLASSES];
        uint32_t delta, unused;
    } span[IR_WASM_SPANS];
    uint32_t extent_behind, extent_ahead; // the last answer's (ir_wasm_extent): bytes before and from its address on
    // Page and kind of access of a loop's addresses that had no extent, so that a loop entered over
    // and over asks once. It holds nothing back but speed, and is cleared before each run.
    uint32_t refused[16];
    uint32_t extent_next;
    uint32_t unnamed_compat;
    uint32_t loop_count[4]; // IR_WASM_F_LOOP_CHECK: how often each IrWasmLoopCount
    IrWasmExtent extent[8]; // the last ones looked for in the window, whoever asked; as long as `run` holds
    IrWasmRun run[2][IR_WASM_RUNS]; // of reads, of writes; the run of an address at ir_wasm_run_slot
    // The same by the address's 64 KiB (ir_wasm_far_slot), for what goes all over more pages than `run`
    // has places for, and for what is read of chunks that another thread moves (IR_WASM_RUN_MOVES): a
    // function of the module looks here before it asks.
    IrWasmRun far[2][IR_WASM_RUNS];
} IrWasmContext;
_Static_assert(offsetof(IrWasmContext, run) == 488 && sizeof(IrWasmContext) == 488 + 4 * 16 * IR_WASM_RUNS,
               "the context's layout is the blocks'");

static inline uint32_t ir_wasm_run_slot(uint64_t addr) { return (uint32_t)(addr >> 12) & (IR_WASM_RUNS - 1u); }
static inline uint32_t ir_wasm_far_slot(uint64_t addr) { return (uint32_t)(addr >> IR_WASM_CHUNK_SHIFT) & (IR_WASM_RUNS - 1u); }

enum {
    IR_WASM_EXIT_WRITE = 1, IR_WASM_EXIT_STACK = 2,
    IR_WASM_EXIT_UPDATE = 4, // times the bytes of a read-modify-write: the fault is of its read or its write
};

// The jump cache: where the block of guest address `pc` is in the table. It is in the first cell that
// was free from ir_wasm_jump_slot(pc, mask) on, of IR_WASM_JUMP_REACH: the engine and a block find it
// in any of them, a block with a call of its module's jump_find past the first IR_WASM_JUMP_NEAR.
// So two addresses of one slot are both found; past the last slot there are cells for its neighbours,
// and nothing wraps. `function` 0 is none (no block goes to a table's slot 0). An empty cell holds
// ir_wasm_jump_empty(cell), which matches nothing a lookup there is for but address 0, whose
// function then is none (the guest may go to any address, ~0 too).
enum { IR_WASM_JUMP_NEAR = 2, IR_WASM_JUMP_REACH = 8 };
typedef struct IrWasmJump {
    uint64_t pc;
    uint32_t function;
    uint32_t reserved; // the table's owner's
    uint64_t pc_delta; // IrWasmContext.pc_delta for the block
} IrWasmJump;
_Static_assert(sizeof(IrWasmJump) == 24, "the jump cache's layout is the blocks'");

static inline uint32_t ir_wasm_jump_slot(uint64_t pc, uint32_t mask) {
    return ((uint32_t)pc ^ (uint32_t)(pc >> 13)) & mask;
}

// For a mask of at least 1: address 0 is slot 0's, address 1 slot 1's.
static inline uint64_t ir_wasm_jump_empty(uint32_t slot) { return slot ? 0 : 1; }

static inline uint32_t ir_wasm_jump_cells(uint32_t mask) { return mask + IR_WASM_JUMP_REACH; }

// The cell with `pc`, or NULL.
static inline IrWasmJump *ir_wasm_jump_find(IrWasmJump *jumps, uint32_t mask, uint64_t pc) {
    IrWasmJump *cell = &jumps[ir_wasm_jump_slot(pc, mask)];
    for (unsigned i = 0; i < IR_WASM_JUMP_REACH; ++i, ++cell)
        if (__atomic_load_n(&cell->pc, __ATOMIC_ACQUIRE) == pc && cell->function) return cell;
    return NULL;
}

// The cell of `pc`: the one that has it, or the first free one it may be in, or NULL.
static inline IrWasmJump *ir_wasm_jump_cell(IrWasmJump *jumps, uint32_t mask, uint64_t pc) {
    IrWasmJump *cell = ir_wasm_jump_find(jumps, mask, pc);
    if (cell) return cell;
    cell = &jumps[ir_wasm_jump_slot(pc, mask)];
    for (unsigned i = 0; i < IR_WASM_JUMP_REACH; ++i, ++cell)
        if (!cell->function) return cell;
    return NULL;
}

// `jump` into a free cell while other threads' blocks may look at it: the address comes last, so who
// sees it sees the rest. A cell with a block has no such way to another: what a thread read of one
// and what it reads next would be two blocks'. Not for address 0, which most empty cells hold.
static inline void ir_wasm_jump_publish(IrWasmJump *cell, IrWasmJump jump) {
    cell->pc_delta = jump.pc_delta;
    cell->reserved = jump.reserved;
    cell->function = jump.function;
    __atomic_store_n(&cell->pc, jump.pc, __ATOMIC_RELEASE);
}

// A block's function, as a C caller in the module's memory has it (a function pointer is an index
// into the table there).
typedef uint32_t (*IrWasmBlockFn)(IrWasmContext *context, int32_t fuel);

// The import "vmia" "op": what an IR back end leaves to the IR's definitions (ir_ops.h). Returns
// the operation's value, as the interpreter computes it.
uint64_t ir_wasm_op(uint32_t opcode, uint64_t a, uint64_t b, uint64_t c);

// The import "vmia" "access": the host address of an access of `size` bytes (with
// IR_WASM_ACCESS_STORE, a write) at guest address `address` that the pages of the context's window
// allow, or 0; and keeps the run of pages it lies in for the code to find ("Memory"), one that another
// thread moves only among those by 64 KiB (IR_WASM_RUN_MOVES). In the module's memory: a context is
// wasm32's.
uint32_t ir_wasm_run(IrWasmContext *context, uint64_t address, uint32_t size);

// The window's mappings have changed, or memory of it moved: no run, span or extent is known.
void ir_wasm_forget(IrWasmContext *context);

// The same import with IR_WASM_ACCESS_EXTENT (and IR_WASM_ACCESS_STORE): the host address of [address,
// address + size) when all of it may be accessed so in one piece, with how much around it may too in
// the context's extent_behind and extent_ahead; or 0. It changes nothing but what the context keeps
// of its answers, which whoever changes the window's mappings, or moves its memory, makes it forget.
uint32_t ir_wasm_extent(IrWasmContext *context, uint64_t address, uint32_t size);

// The same import with an IR_WASM_ACCESS_SPAN: the host address of the `size` bytes from `address` on,
// where they are in one piece and allow what its kind of span does, around which the context's `span`
// then is; or 0. That is no fault: the block then does each of its accesses there by itself.
uint32_t ir_wasm_span(IrWasmContext *context, uint64_t address, uint32_t size);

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
    IR_WASM_F_AGGRESSIVE = 1u << 4, // opt-in offline aggressive AOT: superblock fusion, inverted loops, full reg promotion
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
