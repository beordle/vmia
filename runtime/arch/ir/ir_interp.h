#ifndef ELF_RUNTIME_ARCH_IR_IR_INTERP_H
#define ELF_RUNTIME_ARCH_IR_IR_INTERP_H

// The IR interpreter: runs one block (ir.h) against a guest state and guest memory, operation by
// operation, with each operation's semantics from ir_ops.h. It is the first tier of the
// WebAssembly host (refactor/34-wasm.md, M2) and the reference every other tier is compared with
// (refactor/37-ir.md). It knows no guest architecture and no host: memory is a table of callbacks
// (IrMemory), and the guest's architecture makes signals of how a block left (IrExit).
//
// A block is prepared once (ir_interp_prepare) into the interpreter's own form: compact
// operations specialized by type and by a constant operand, an address's constant offset folded
// into its access, the cold operations (IR_OP_COLD) left out; they run threaded (computed goto
// where the compiler has it, a switch elsewhere). Operations it has no special form for run as
// the IR has them (ir_ops.h), one function for all.

#include "ir.h"
#include "arch/window.h"

#include <stddef.h>
#include <stdint.h>

// Why a guest memory access failed (IrMemory's callbacks).
typedef enum {
    IR_FAULT_NONE = 0,
    IR_FAULT_MAPERR, // nothing is mapped there
    IR_FAULT_ACCERR, // it is mapped without the access
    IR_FAULT_GENERAL, // the address itself is wrong (not canonical, or misaligned for IR_MEM_ALIGNED)
    IR_FAULT_BUS,     // the page is mapped, but what is behind it is gone (a file mapped past its end)
    IR_FAULT_NO_ACCESS, // it is mapped with no access at all (PROT_NONE): IR_FAULT_ACCERR to Linux, not present to the CPU
} IrFault;

// Guest memory. An access of `size` bytes at guest address `addr` either happens whole or fails
// without having changed anything (a store that crosses into a page it may not write changes
// neither page). The direct path, by the interpreter itself, and atomic where the IR says so
// (ATOMIC_RMW, CMPXCHG), is either
//   - linear: an access that lies wholly below `limit` is at host address addr + delta; where such
//     an access can fault on the host, the host catches the fault and abandons the block
//     (ir_interp_abandon), and the interpreter records before each access which operation it is
//     (IrInterp.at); or
//   - paged (`paged`, a paged window, arch/window.h): an access its tables allow, by the window's
//     rule, which never faults.
// Everything else goes through the callbacks, which return 0 or an IrFault.
typedef struct IrMemory {
    void *ctx;
    uintptr_t delta;
    uint64_t limit; // 0: no linear direct path
    int (*read)(void *ctx, uint64_t addr, void *out, size_t size);
    int (*write)(void *ctx, uint64_t addr, const void *in, size_t size);
    const GuestWindow *paged; // NULL: linear
} IrMemory;

typedef enum {
    IR_EXIT_JUMP,    // the guest goes on at pc (a jump, a branch, an indirect jump, EXIT_IF to an address)
    IR_EXIT_SYSCALL, // a system call; the guest goes on at pc afterwards
    IR_EXIT_TRAP,    // trap `trap` with `info`
    IR_EXIT_FAULT,   // a memory access of instruction `insn` failed: `fault` at address `info`
} IrExitKind;

// How a block left. The state is precise: up to instruction `insn` exclusive for a trap of an
// EXIT_IF and for a fault, everything for the others; its program counter (IrGuest.pc_offset) is
// `pc`.
typedef struct IrExit {
    uint8_t kind;  // IrExitKind
    uint8_t trap;  // IR_EXIT_TRAP: IrTrapKind
    uint8_t hint;  // IR_EXIT_JUMP from an indirect jump: IrJumpHint
    uint8_t fault; // IR_EXIT_FAULT: IrFault
    uint8_t write; // IR_EXIT_FAULT: the access was a write
    uint8_t stack; // IR_EXIT_FAULT: the access was IR_MEM_STACK
    uint32_t insn;
    uint64_t pc;
    uint64_t info;
} IrExit;

// A block prepared for the interpreter (ir_interp_prepare): its operations in the interpreter's
// form, kept with the block. What is in it is the interpreter's.
typedef struct IrInterpCode {
    const IrBlock *block;
    struct IrInterpInsn *insns; // what runs on the way through the block, then its end
    uint32_t ninsns, insn_cap;
    uint32_t *slot;             // the value of each operation of the block: its first 8-byte slot
    uint32_t slot_cap;          // operations slot has room for
    uint32_t nslots;
    uint8_t cold;               // the block has cold operations: leaving early recovers them
    // Which preparation this is: each ir_interp_prepare gives the structure another, so a link
    // (IrInterpLink) made to an earlier block prepared in the same memory is never followed into
    // this one. Whoever prepares blocks into memory another one held may set it, if it keeps it
    // different from every stamp before (IrCache: its count of lifts).
    uint64_t stamp;
} IrInterpCode;

typedef struct IrInterpTlb {
    uint64_t rtag;    // guest & ~0xfff; UINT64_MAX when empty
    uintptr_t rdelta; // host - (uintptr_t)guest for read
    uint64_t wtag;    // guest & ~0xfff; UINT64_MAX when empty
    uintptr_t wdelta; // host - (uintptr_t)guest for write
} IrInterpTlb;

enum { IR_INTERP_TLB = 256, IR_INTERP_LINKS = 2048 };

// Where a jump goes without leaving the chain (ir_interp_exec_chain): `code`, as it was prepared
// when the link was made (`stamp`). A block kept in a cache that several processes share (the
// WebAssembly worker's) is lifted again, in its place, for a process whose code at the same
// address differs: the link then leads nowhere, rather than into the other one's code. The
// address the link is for is the block's own (code->block->pc), which the chain compares: the
// link holds no copy of it, so that it is 16 bytes on 32-bit hosts (WebAssembly) as on 64-bit
// ones (refactor/37-ir.md, section 7).
typedef struct IrInterpLink {
    const IrInterpCode *code;
    uint64_t stamp;
} IrInterpLink;
_Static_assert(sizeof(IrInterpLink) == 16, "a thread's links are 32 KiB, which WebAssembly never gives back");

// What a thread's links were made under (ir_cache_links): they last while all of it stays. Its
// `cache` is NULL while there are none to keep.
typedef struct IrInterpLinkKey {
    const void *cache;   // whose memory the linked blocks are in (an IrCache)
    uint64_t aged;       // that cache's count of blocks let go of (IrCache.aged)
    uint64_t owner;      // the asker the blocks were checked for (IrCacheHost.owner)
    uint64_t generation; // the asker's mappings (IrCacheHost.generation)
    uint64_t mode;       // anything else of the engine's that changes what a block runs as
} IrInterpLinkKey;

// The interpreter's own memory: the values of a block while it runs. One per thread.
typedef struct IrInterp {
    uint64_t *values;
    uint32_t capacity;           // slots
    volatile uint32_t at;        // the operation of the block that accesses memory now (IrMemory, direct path)
    const IrInterpCode *running; // what ir_interp_exec ran last, for ir_interp_abandon
    IrInterpCode scratch;        // ir_interp_run's
    const GuestWindow *tlb_window;
    uint64_t tlb_gen;
    IrInterpLinkKey link_key;
    IrInterpTlb tlb[IR_INTERP_TLB];
    IrInterpLink links[IR_INTERP_LINKS];
} IrInterp;

void ir_interp_init(IrInterp *in);
void ir_interp_destroy(IrInterp *in);
static inline void ir_interp_invalidate(IrInterp *in) {
    in->tlb_window = NULL;
    in->link_key.cache = NULL; // the links go at the next ir_cache_links
}
// Links a jump to `pc` to `code`, the block at `pc` as the caller checked it for this thread now:
// made from its code, which nothing changes until the caller clears the links. A link lasts while
// that holds (the caller's to know: ir_cache_links, as when its mappings change) and `code`
// is not prepared again (IrInterpCode.stamp); the memory of `code` must outlive it. `pc` is
// code->block->pc.
static inline void ir_interp_link(IrInterp *in, uint64_t pc, const IrInterpCode *code) {
    IrInterpLink *l = &in->links[(pc ^ (pc >> 12)) & (IR_INTERP_LINKS - 1)];
    l->code = code;
    l->stamp = code->stamp;
}
// Whether a jump to `pc` is linked to `code` as it is prepared now.
static inline int ir_interp_linked(const IrInterp *in, uint64_t pc, const IrInterpCode *code) {
    const IrInterpLink *l = &in->links[(pc ^ (pc >> 12)) & (IR_INTERP_LINKS - 1)];
    return l->code == code && l->stamp == code->stamp && code->block && code->block->pc == pc;
}
void ir_interp_links_clear(IrInterp *in);

// Prepares block `b` (well formed: ir_check) into `code` (zeroed, or prepared before: its memory is
// used again), which refers to `b` from then on. 0, or -1 without memory.
int ir_interp_prepare(IrInterpCode *code, const IrBlock *b);
void ir_interp_code_destroy(IrInterpCode *code);
// Gives back the room a prepared block does not fill, as ir_block_fit: for one that is kept.
void ir_interp_code_fit(IrInterpCode *code);
// The memory a prepared block holds besides its own structure, as ir_block_bytes.
size_t ir_interp_code_bytes(const IrInterpCode *code);

// Runs a prepared block against `state` (of the layout b->guest) and `mem`. 0, or -1 when the
// interpreter's memory for the block cannot be had (nothing ran).
int ir_interp_exec(IrInterp *in, const IrInterpCode *code, void *state, const IrMemory *mem, IrExit *exit);

// Runs up to `fuel` chained prepared blocks starting at `code`, following jumps/branches whose
// targets are cached in `in->links`. Writes the number of blocks run into `*ran`.
// If present, path has room for max(1, fuel) PCs and receives the executed block entries in order.
int ir_interp_exec_chain(IrInterp *in, const IrInterpCode *code, void *state, const IrMemory *mem, IrExit *exit,
                         int fuel, int *ran, uint64_t *path);

// Prepares block `b` and runs it (for a block that runs once). 0, or -1 without memory.
int ir_interp_run(IrInterp *in, const IrBlock *b, void *state, const IrMemory *mem, IrExit *exit);

// The host caught a fault of a direct access of block `b`, the one that `in` ran last (operation
// in->at), which it left without returning: fills `exit` as that access's IR_EXIT_FAULT (`fault`
// at guest address `addr`; a write unless the operation is a LOAD) and sets the state's program
// counter to its instruction's. The state is precise there (ir.h), as the interpreter writes the
// state in the IR's order and recovers what is cold before the access.
void ir_interp_abandon(const IrInterp *in, const IrBlock *b, void *state, int fault, uint64_t addr, IrExit *exit);

#endif
