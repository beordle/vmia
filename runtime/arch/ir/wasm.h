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
//   functions one per block, of type IrWasmBlockFn: (i32 context, i32 fuel) -> i32
//   elements  the blocks, into the table at base (instantiation puts them there; nothing exported)
//
// A block (the contract every IR back end keeps, 39-aot.md section 5):
//
//   - Fuel: on entry, a block whose `fuel` is 0 leaves at once (IR_EXIT_JUMP to its own pc, the
//     state as it was); else it goes on with fuel - 1, which it passes to the block it goes to. The
//     fuel left goes into the context as the block leaves (IrWasmContext.fuel).
//   - State: every GET is a load from the state and every PUT a store, in the IR's order, so that
//     wherever the block leaves the state is precise (ir.h).
//   - Memory: an access of n bytes at guest address a is at host address base + a when a + n is at
//     most `limit` (IrWasmContext), else it faults (IR_FAULT_MAPERR); IR_MEM_ALIGNED's misalignment
//     faults first (IR_FAULT_GENERAL). An access happens whole or not at all. As the interpreter's
//     direct path with every other address unmapped.
//   - Leaving: the guest's program counter goes into the state (IrGuest.pc_offset) and how the block
//     left into the context's exit (IrWasmContext.exit, as IrExit says it), then the block returns
//     the exit's kind. A jump to a block of the same module is a tail call (return_call) instead;
//     any other jump (to a constant elsewhere, or indirect) looks its target up in the context's
//     jump cache (IrWasmJump) and tail-calls what it finds there (return_call_indirect), or
//     leaves.
//   - Atomics: none. ATOMIC_RMW and CMPXCHG are a read and a write: one wasm thread runs every
//     guest thread (34-wasm.md section 6), so nothing comes between.

#include "ir.h"
#include "ir_interp.h"

#include <stddef.h>
#include <stdint.h>

enum {
    IR_WASM_ABI = 1,             // this contract's version: part of every fingerprint of the back end's code
    IR_WASM_MODULE_BLOCKS = 2048, // the most blocks a module holds (refactor/39-aot.md, section 3)
};

// What a block's context pointer points at, in the module's memory (the layout is wasm32's: an
// address is 4 bytes). Written by who calls a block, but for `exit`, which the block writes as it
// leaves.
typedef struct IrWasmContext {
    uint32_t state;     // the guest state's address
    uint32_t base;      // the host address of guest address 0
    uint64_t limit;     // guest addresses below it are in the window
    uint32_t jumps;     // the jump cache's address: jump_mask + 1 IrWasmJump
    uint32_t jump_mask; // a power of two less one
    int32_t fuel;       // written as a block leaves: the fuel it had left (blocks not run)
    uint32_t reserved;
    struct {
        uint8_t kind;  // IrExitKind
        uint8_t code;  // IR_EXIT_TRAP: IrTrapKind; IR_EXIT_FAULT: IrFault
        uint8_t hint;  // IR_EXIT_JUMP: IrJumpHint
        uint8_t flags; // IR_EXIT_FAULT: IR_WASM_EXIT_WRITE, IR_WASM_EXIT_STACK
        uint32_t insn; // IrExit.insn, of the block that left
        uint64_t info; // IR_EXIT_TRAP: its info; IR_EXIT_FAULT: the address
    } exit;
} IrWasmContext;
_Static_assert(sizeof(IrWasmContext) == 48, "the context's layout is the blocks'");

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

// The exit a block wrote into `context` as an IrExit, the state's program counter `pc`.
void ir_wasm_exit(const IrWasmContext *context, uint64_t pc, IrExit *exit);

// ---- Making a module ------------------------------------------------------------------------------

// The module of `count` blocks (each checked by ir_check, of one guest's): `blocks[i]` its function i.
// A jump to the pc of another of them is a tail call to it. 0 with the module's bytes in *out
// (malloc'ed, *size), or -1 (*why says why: an operation the back end has no code for, too many
// blocks, no memory).
int ir_wasm_module(const IrBlock *const *blocks, size_t count, unsigned char **out, size_t *size, const char **why);

#endif
