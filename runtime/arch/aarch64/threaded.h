#ifndef ELF_RUNTIME_ARCH_AARCH64_THREADED_H
#define ELF_RUNTIME_ARCH_AARCH64_THREADED_H

// The threaded tier (refactor/32-no-jit.md, section 4.4; milestone M1): the second back end of the
// AArch64 front end (decode.h), for a host that cannot generate code. A unit of guest code (the
// translator's 1 KiB, FN_CODE_SIZE) becomes an array of operations, which is data: each names a
// gadget, code of the worker's own, and the gadgets run the guest's instructions one after the
// other, each calling the next (threaded code). The engine keeps these arrays where it keeps
// translations, by the same unit, in the same table, watched and dropped as they are
// (engine/shadow/aarch64.c, "The threaded tier"): only what an array is differs.
//
// The gadgets of M1 are generic: the guest's registers are in the thread state
// (AArch64ThreadState.threaded), not in the host's. An instruction the tier runs as it is (integer
// and SIMD&FP data processing, system registers, the access of a load or store) runs as a member of
// the library threaded_exec.S holds for its family (threaded_families.h), the guest's registers
// loaded into the library's fixed ones and back; the rest (branches, system calls, addresses of
// guest memory, exclusives, the instructions with SP or a large immediate) is C. M3's gadgets,
// specialised by register with the guest's registers in the host's, replace generic ones family
// by family; nothing here assumes that an operation's gadget is a C function.
//
// The contracts are the translator's:
//   - Guest memory is reached through the same address arithmetic as translated code (shadow_emit.c,
//     "Guest windows": linear, 4 GiB, chunked with its delta table read where translated code reads
//     it, or none with the low window of fixed programs), and the access itself is the guest's
//     instruction of the same width and kind, at the same host address: a fault has the same host
//     address, and the same guest address once the engine converts it. Fused compares can
//     widen ordinary LDRB pairs after both pages have been read, within both 4 KiB spans
//     and any byte count. They stop at the first mismatch (also NUL for string compares).
//   - A fault happens in threaded_exec.S's code, with x28 the thread's state and the instruction's
//     guest pc in threaded.pc, its registers as before it (the tier writes no register of an
//     instruction before its access): aarch64_threaded_holds says so for a host pc, and the engine
//     takes such a fault as one of translated code (aarch64_shadow_find, the async trampoline).
//   - A thread calls out (a system call, a trap, an engine lookup that must lock) with its registers
//     in saved_x and the rest, as from translated code, and takes them back after.
// A host can set threaded.interrupt_pending even in the middle of a gadget. A taken back
// edge or a unit lookup services it with the next guest PC and the completed instruction's state.
// Fused loops poll at most 16 byte pairs or one original scan/copy/fill iteration apart.

#include "shadow_emit.h"

#include <stdint.h>

typedef struct AArch64ThreadedOp AArch64ThreadedOp;
// A gadget: runs the operation `op`, the guest instruction at `pc`, and those after it, until the
// tier must leave the array: 0 to go on at threaded.pc through the engine's lookup; otherwise the
// address of translated code to go on at, with the guest's registers in saved_x and the rest.
typedef uintptr_t (*AArch64ThreadedGadget)(AArch64ThreadState *state, const AArch64ThreadedOp *op, uint64_t pc);

// One guest instruction of an array: its gadget, the instruction, and what the gadget needs of it.
struct AArch64ThreadedOp {
    AArch64ThreadedGadget gadget;
    uint32_t insn;
    uint32_t arg;
};
_Static_assert(sizeof(AArch64ThreadedOp) == 16, "an operation is 16 bytes");

// The array of a unit (req->source, FN_CODE_WORDS instructions at req->guest_page), made for the
// window, CPU model and instruction set of `req` (bank_base, shadow_base and the translator's other
// fields are unused): out->code is the array (data, to be copied anywhere), out->offsets its
// operation of each guest word (as a translation's offsets, in 4-byte words), main_code_bytes its
// size. 0, or -1 when there is no memory.
int aarch64_threaded_translate_page(const AArch64TranslateRequest *req, AArch64TranslateResult *out);

// Optional finalization before publication, under the engine lock. A
// non-null epoch must outlive the bank and change before the data can.
typedef const _Atomic uint64_t *(*AArch64ReadEpoch)(void *context, uint64_t address, unsigned width);
void aarch64_threaded_bind_reads(AArch64TranslateResult *out, uint64_t guest_page,
                                 AArch64ReadEpoch epoch_for, void *context);

// Where the engine sends a thread that is to run in the tier (aarch64_shadow_enter_locked returns
// it, with the guest pc in threaded.pc): the trampoline in shadow_entry.S, which saves the guest's
// registers as every way out of translated code does, and runs aarch64_threaded_run on the
// thread's dispatch stack.
extern void aarch64_threaded_entry(void);
// The tier's loop: from threaded.pc, until it leaves for translated code (whose address it
// returns). The thread's registers are in saved_x and the rest on the way in and out.
uintptr_t aarch64_threaded_run(AArch64ThreadState *state);

// The engine's (engine/shadow/aarch64.c), as shadow_entry.S's callbacks are: the operation of
// `guest_pc`, its array made if need be; it does not return for code the guest cannot run there.
const AArch64ThreadedOp *aarch64_shadow_threaded_lookup(AArch64ThreadState *state, uint64_t guest_pc);

// The thread's registers from saved_x and the rest into the tier, and back.
void aarch64_threaded_load(AArch64ThreadState *state);
void aarch64_threaded_save(AArch64ThreadState *state);

// Whether host pc `pc` is in threaded_exec.S's code, where the tier faults (above).
int aarch64_threaded_holds(uintptr_t pc);
// The thread this host thread last ran in the tier (for a fault handler, with aarch64_threaded_holds).
AArch64ThreadState *aarch64_threaded_current(void);

#endif
