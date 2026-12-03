#ifndef ELF_RUNTIME_ENGINE_SHADOW_X86_64_H
#define ELF_RUNTIME_ENGINE_SHADOW_X86_64_H

// The shadow (translation) engine for x86-64 guests on x86-64 hosts: guest code pages are data
// to the host; each basic block is translated (arch/x86_64/shadow_emit.c) into a code bank and
// runs from there. This file is the host-independent part: the code banks, the guest-RIP to
// translation tables, direct-branch patching, write watches on writable code and invalidation.
// A host supplies the few primitives it needs in X86ShadowHost, reports write faults on watched
// pages with x86_shadow_write_fault, and answers system calls (x86_64_shadow_handle_syscall).
//
// The same engine is the AOT engine when the host calls x86_shadow_translate_image before the
// guest starts and sets X86ShadowHost.ahead_of_time: each image, the program and its interpreter
// before the guest starts and every ELF image's code the guest maps later (the libraries a dynamic
// linker loads, ExecHooks.image_mapped), is translated whole up front (or read back from a cache),
// with its direct branches linked, and only code the walk from its entry points does not reach,
// and code the guest makes at run time, is translated when the guest first jumps there. Either
// way no guest instruction runs untranslated, so the instruction policy (insn_policy.h) holds for
// all of them, and every guest register is in the engine's X86ThreadState whenever the engine's
// own code runs (system calls, traps, lookups): the safe points a snapshot stops threads at.
//
// Safe points (refactor/05-engine.md, "kick"). A host that wants a thread out of guest code (to
// deliver a signal, or to end it) calls x86_shadow_request_safe_point and then interrupts the
// thread, for example with a host signal, and hands its interrupted registers to x86_shadow_steer.
// The engine then brings the thread to the next block entry: at once when it is there, by
// single-stepping it (the trap flag) through the rest of its block otherwise, and through its
// dispatcher's check when it is in engine code. There, with every guest register in its
// X86ThreadState, the engine calls the host's safe_point. Faults of translated code reach the
// host the same way (x86_shadow_catch_fault, or x86_shadow_catch_exception for a host that knows
// the processor's exception rather than Linux's signal): the engine finds the guest instruction
// that faulted.
//
// Each guest thread has an X86ThreadState. Translated code finds it through the GS segment: the
// GS base is a thread block with a pointer to itself at X86_THREAD_BLOCK_SELF and the state at
// X86_THREAD_BLOCK_STATE (arch/x86_64/shadow_abi.h). Windows' TEB has this shape; other hosts
// give each guest thread such a block.

#include "../../arch/x86_64/insn_policy.h"
#include "../../arch/x86_64/shadow_emit.h"
#include "../../abi/x86_64/context.h"
#include "../../core/guest.h"

#include <stddef.h>
#include <stdint.h>

typedef enum {
    X86_SHADOW_FAULT_SEGV,     // the guest jumped to memory it cannot execute: SIGSEGV
    X86_SHADOW_FAULT_ILLEGAL,  // a forbidden instruction (insn_policy.h): SIGILL
    X86_SHADOW_FAULT_INTERNAL, // the engine could not translate a block
} X86ShadowFault;

// A synchronous signal of a guest instruction, in the guest's (Linux's) numbers: a fault the host
// caught in translated code, a forbidden instruction, a jump to memory the guest cannot execute.
typedef struct {
    int signal;
    int32_t code;     // si_code
    uint64_t address; // si_addr
    // The host reported the PC after the instruction (a trap, such as INT3's), not at it.
    int after;
    // Whether the thread state holds the guest's registers at the instruction (and its RIP, or
    // the next one's for a trap). When not, the guest cannot handle the signal: the fault was
    // inside the engine's own code for an instruction, which has no guest state to show.
    int precise;
} X86ShadowSignal;

// A processor exception a host caught on a guest thread, as the processor raised it: what a host
// whose exceptions are not Linux signals already (Windows) knows of one. The engine turns it into
// the guest's signal as Linux does (x86_shadow_catch_exception), so every host reports the same
// signal, si_code and si_addr for the same fault.
typedef enum {
    X86_EXCEPTION_DIVIDE,             // #DE: division by zero or a quotient too large
    X86_EXCEPTION_BREAKPOINT,         // #BP: INT3
    X86_EXCEPTION_INVALID_OPCODE,     // #UD
    X86_EXCEPTION_GENERAL_PROTECTION, // #GP, #SS: a privileged instruction, a non-canonical address
    X86_EXCEPTION_PAGE_FAULT,         // #PF
    X86_EXCEPTION_ALIGNMENT,          // #AC
    X86_EXCEPTION_FLOATING_POINT,     // #MF, #XM
} X86ExceptionKind;

typedef struct {
    X86ExceptionKind kind;
    // #PF, #AC: the address the instruction accessed.
    uint64_t address;
    // #PF: the page is the guest's but could not be read in, as a file mapping past the file's end.
    int unbacked;
    // #MF, #XM: the unmasked exceptions raised, in the bits of the x87 status word and of MXCSR
    // (invalid 0x01, denormal 0x02, divide by zero 0x04, overflow 0x08, underflow 0x10,
    // precision 0x20).
    uint32_t fp_exceptions;
} X86Exception;

// The granularity in which the engine commits code memory (X86ShadowHost.commit_code).
enum { X86_CODE_COMMIT_STEP = 64 * 1024 };

typedef struct {
    const GuestMemory *memory;
    // Address space for translated code at exactly `address`, or anywhere when `address` is 0;
    // NULL when that is not possible. With commit_code, it only needs to be reserved: the engine
    // commits what it uses. Without commit_code, all of it must be read-write-execute memory.
    void *(*allocate_code)(uintptr_t address, size_t size);
    // Makes [address, address + size) of memory from allocate_code read-write-execute, which
    // takes it from the commit limit. Both are multiples of X86_CODE_COMMIT_STEP. Returns 0, or
    // -1 when the memory is not available. Optional.
    int (*commit_code)(void *address, size_t size);
    // Makes one guest page read-only while code translated from it is live, and writable again.
    void (*protect_page)(uint64_t page, int writable);
    // Held around translation, so the guest memory map does not change meanwhile. Optional.
    void (*lock_memory)(void);
    void (*unlock_memory)(void);
    // A fault the guest has no handler for: the process dies of it. Does not return.
    void (*fault)(uint64_t guest_rip, X86ShadowFault fault);
    // A safe point (signal NULL) or a synchronous signal of the guest instruction at
    // state->saved_rip, on the thread's dispatch stack with every guest register in `state`: the
    // host delivers its signals there, changing the state, or ends the thread and does not
    // return. Optional: without it, the engine never stops threads, and the guest's faults end the
    // process (fault).
    void (*safe_point)(X86ThreadState *state, const X86ShadowSignal *signal);
    // The instruction policy, and what emulating it needs; all-zero runs every instruction.
    X86InsnPolicy policy;
    X86InsnHost insn;
    // A store for translated images, keyed by content (x86_shadow_translate_image). Optional:
    // all of cache_load, cache_release and cache_store, or none. cache_load returns 0 with a
    // read-only view of what cache_store stored under the key, `size` bytes at `data`, which
    // stays the same until cache_release(handle) ends it.
    int (*cache_load)(const unsigned char key[32], const void **data, size_t *size, void **handle);
    void (*cache_release)(void *handle);
    void (*cache_store)(const unsigned char key[32], const void *data, size_t size);
    // Puts the `size` bytes at `offset` in a loaded entry at `address`, memory from allocate_code,
    // readable, writable and executable and copy-on-write: the pages nothing writes stay shared
    // with every process that maps the same entry. offset and address are multiples of
    // X86_CODE_COMMIT_STEP; what follows `size` up to the host's next page boundary is
    // unspecified. Returns 0, or -1 when it cannot; the engine then leaves that memory unused.
    // Optional: without it, the engine copies the entry.
    int (*cache_map)(void *handle, uint64_t offset, void *address, size_t size);
    // Translates the code of each ELF image the guest maps (ExecHooks.image_mapped) ahead of time,
    // as x86_shadow_translate_image does, when the thread that mapped it leaves the kernel: in
    // x86_shadow_continue, x86_64_shadow_handle_syscall's way back into translated code. The
    // translation holds no lock (x86_shadow_translate_image), so it blocks no other thread.
    int ahead_of_time;
    int trace;
} X86ShadowHost;

// Also registers this engine's ExecHooks (core/exec_hooks.h); invalidation goes through them.
// Fails when the host lacks what the instruction policy needs, or XSAVE (the guest's vector
// state is kept with it).
int x86_shadow_init(const X86ShadowHost *host);
// Translates an image (core/guest.h) ahead of time into a code bank of its own: every block in its
// read-only executable memory reachable from its entries through direct branches and call
// returns, with the direct branches between them linked. Uses the host's cache when it holds this
// image, fills it otherwise. The work is done on a copy of the image's code, without the engine's
// lock or the host's memory lock; only the copy and installing the result take them, briefly. The
// result is installed only when the image's code is still what was copied and nothing of it has
// been translated meanwhile. Call before the guest runs the image. Returns the number of blocks
// installed.
size_t x86_shadow_translate_image(const GuestCodeImage *image);
// The translation of the block at guest_rip, translating it first if needed.
uintptr_t x86_shadow_lookup_or_translate(uint64_t guest_rip);
// The same for a thread going on at state->saved_rip, as after a system call: where the guest
// cannot execute, the host's safe_point gets SIGSEGV for it (when there is one).
uintptr_t x86_shadow_continue(X86ThreadState *state);
// Drops every translation (execve).
void x86_shadow_reset_all(void);
// A write to a watched page faulted: drops the translations from that page and makes it
// writable again. Returns 1 when the fault was the engine's (retry the write), 0 otherwise.
int x86_shadow_write_fault(uint64_t address);
// Sets up a thread's state to start at `rip` with stack `rsp`. dispatch_sp is the host stack the
// engine's own code runs on for this thread; it must be 16-byte aligned.
void x86_shadow_thread_init(X86ThreadState *state, void *dispatch_sp, uint64_t rip, uint64_t rsp);
// The engine's lock, which translation and invalidation hold. A host that forks holds it across
// the fork, so the child does not inherit it held by a thread the child does not have.
void x86_shadow_lock(void);
void x86_shadow_unlock(void);
// Sets up a thread created by clone: `parent`'s guest state at its system call, with RAX 0 (clone's
// result in the child) and stack `rsp` (the parent's when 0). The dispatch stack is `dispatch_sp`.
void x86_shadow_thread_clone(X86ThreadState *child, const X86ThreadState *parent, void *dispatch_sp, uint64_t rsp);

// Asks the thread to stop at a safe point before it runs more translated code. Async-signal-safe;
// any thread may call it. The thread does not notice until it is interrupted (x86_shadow_steer)
// or leaves translated code by itself.
void x86_shadow_request_safe_point(X86ThreadState *state);
// On the thread of `state`, interrupted at `regs` (its host registers, PC in regs->rip; the vector
// fields unused), for example in a host signal handler: changes `regs` so that the thread goes on
// toward its safe point. In translated code at a block entry the thread is stopped at once
// (x86_64_shadow_interrupt_trampoline); elsewhere in translated code it single-steps (the trap
// flag): the host calls this again on each step's trap. In the dispatcher's way back into
// translated code it goes back to the check. Returns whether it changed `regs`.
// Async-signal-safe.
int x86_shadow_steer(X86ThreadState *state, GuestContext *regs);
// A host trap or fault (signal, with Linux's si_code and address) interrupted the thread of
// `state` at `regs`: when that was in translated code and the host has safe points, changes
// `regs` so that the thread reports it to the host's safe_point as a signal of the guest
// instruction, and returns 1. Otherwise 0: the fault is not the guest's. Async-signal-safe. An
// si_addr that is the host PC of the fault (Linux's for SIGILL and SIGFPE) becomes the guest
// instruction's address.
int x86_shadow_catch_fault(X86ThreadState *state, GuestContext *regs, const X86ShadowSignal *signal);
// The same for a processor exception (X86Exception), with `regs` as the processor reports it: at
// the instruction for a fault, past it for #BP. The engine decides the signal, si_code and si_addr
// as Linux does; si_addr of a fault reported at its instruction (SIGILL, SIGFPE) is the guest's
// address of the instruction. Takes the host's lock_memory to look at the guest's memory map.
int x86_shadow_catch_exception(X86ThreadState *state, GuestContext *regs, const X86Exception *exception);

// The guest's registers at a system call (GuestSyscall.regs), which the kernel reads and changes,
// and back. The XSAVE area is the thread state's own.
void x86_shadow_save_context(GuestContext *regs, X86ThreadState *state);
void x86_shadow_load_context(X86ThreadState *state, const GuestContext *regs);

typedef struct {
    uint64_t blocks_translated; // when the guest first jumped there (ELFRUN_SHADOW_TRACE lists them)
    uint64_t direct_patches;
    uint64_t invalidations;
    uint64_t write_watch_faults;
    uint64_t shadow_bytes_used; // code and cells in the banks
    uint64_t traps;
    uint64_t images;           // installed: translated ahead of time or loaded from the cache
    uint64_t image_blocks;     // the blocks in them
    uint64_t image_cache_hits; // images loaded from the cache
    uint64_t image_cache_stores;
    // Bytes of code mapped from the cache (host.cache_map) rather than copied.
    uint64_t image_bytes_mapped;
    uint64_t bank_bytes_reserved;  // address space of the banks
    uint64_t bank_bytes_committed; // of that, what the host has made usable (commit charge)
    // Heap memory of the engine's records: blocks, links and watched pages. The lookup table
    // (X86_TABLE_SIZE entries) is a fixed X86_TABLE_SIZE * 16 bytes on top.
    uint64_t metadata_bytes;
    // Calls of the engine's lookup from its own code (system calls, traps, misses), and of those
    // the misses of translated code's inline probes (x86_64_shadow_dispatch_indirect).
    uint64_t lookups;
    uint64_t indirect_misses;
} X86ShadowStats;

X86ShadowStats x86_shadow_stats(void);
// Writes the statistics as one line to stderr, starting with "elfrun-x86-shadow: stats ".
void x86_shadow_print_stats(void);

#endif
