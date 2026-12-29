#ifndef ELF_RUNTIME_ENGINE_SHADOW_X86_64_H
#define ELF_RUNTIME_ENGINE_SHADOW_X86_64_H

// The shadow (translation) engine for x86-64 guests on x86-64 hosts: guest code pages are data
// to the host; each basic block is translated (arch/x86_64/shadow_emit.c) into a code bank and
// runs from there. This file is the host-independent part: the code banks, the guest-RIP to
// translation tables, direct-branch patching, write watches on writable code and invalidation.
// A host supplies the few primitives it needs in X86ShadowHost, reports write faults on watched
// pages with x86_shadow_write_fault, and answers system calls (x86_shadow_host_syscall).
//
// Nothing is translated before the guest first jumps there, and nothing is kept between runs. The
// processes of an instance share the translations of code that is the same in all of them, where
// the host gives them banks at the same address (X86SharedBanks); the rest each process translates
// for itself. No guest instruction runs
// untranslated, so the instruction policy (insn_policy.h) holds for all of them, and every guest
// register is in the engine's X86ThreadState whenever the engine's own code runs (system calls,
// traps, lookups): the safe points a snapshot stops threads at.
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
// Each guest thread has an X86ThreadState, found by translated code through the GS segment.
// Darwin uses a pthread TSD slot. Linux uses a thread block with the same layout as Windows'
// TEB (arch/x86_64/shadow_abi.h).

#include "engine/shadow/switches.h"
#include "../../arch/x86_64/insn_policy.h"
#include "../../arch/window.h"
#include "../../arch/x86_64/shadow_emit.h"
#include "../../abi/x86_64/context.h"
#include "../../abi/x86_64/user_desc.h"
#include "core/task/clock.h"
#include "../../core/guest.h"
#include "share.h"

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
    // The processor's exception as the host reported it (with has_trap): its vector, as Linux's
    // sigcontext gives it in trapno, and its error code (err; #PF: present 1, write 2, user 4,
    // instruction fetch 16). Without it the engine derives them from the signal
    // (x86_shadow_fault_context).
    int has_trap;
    uint32_t trapno, error;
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

// What Linux's sigcontext says of the fault `signal` delivers (trapno, err, cr2), from the
// processor's exception where the host reported it, else as the signal implies: #PF (14) for
// SIGSEGV and SIGBUS of an address, #GP (13) for SIGSEGV SI_KERNEL, #UD (6) for SIGILL, #BP (3) or
// #DB (1) for SIGTRAP, #DE (0) or the floating-point exceptions for SIGFPE. Programs read them:
// Wine tells a page fault from other faults, and a write from a read, by them. Every worker calls
// it on the registers it delivers a fault with.
void x86_shadow_fault_context(GuestContext *regs, const X86ShadowSignal *signal);

typedef struct {
    X86ExceptionKind kind;
    // #PF, #AC: the address the instruction accessed.
    uint64_t address;
    // #PF: the page is the guest's but could not be read in, as a file mapping past the file's end.
    int unbacked;
    // #PF: the access was a write, an instruction fetch (as the host's exception says, when it does).
    int write, fetch;
    // #MF, #XM: the unmasked exceptions raised, in the bits of the x87 status word and of MXCSR
    // (invalid 0x01, denormal 0x02, divide by zero 0x04, overflow 0x08, underflow 0x10,
    // precision 0x20).
    uint32_t fp_exceptions;
} X86Exception;

// The granularity in which the engine commits code memory (X86ShadowHost.commit_code).
enum { X86_CODE_COMMIT_STEP = 64 * 1024 };

// ---- Shared banks (refactor/27-shared-translations.md) ----------------------------------------------
//
// The processes of an instance share the code the engine translates from code that is the same in
// all of them: a program image or a file mapped privately, unchanged since it was mapped. Such code
// goes into shared banks, which every process of the instance has at the same host address
// (share.h, ShadowSharedBanks), and the instance's index (share.h, ShadowShareArea) says where each
// block is; a process that misses a block looks there before it translates. A shared bank is a bank
// as any other, in three parts:
//
// - its header, the first X86_SHARED_HEADER_BYTES: the process's own (the stubs to its
//   trampolines, its lookup table's address, whether it runs several threads), committed and
//   written through commit_code and writable_code as a bank's code is, and the process's alone
//   after a fork as that is;
// - its code, up to X86_SHARED_CODE_END: one copy for the instance, read-execute in every process
//   from the start (a link another process wrote may lead anywhere in it), which writable_code
//   writes for all of them (a fork does not make it the process's own);
// - its cells, the last X86_SHARED_CELL_BYTES: the process's own, each a pointer to the bank's
//   empty header until the process writes it, also where the process never wrote anything
//   (cells_template), as any other process's code may lead there too.
//
// Between code and cells, X86_SHARED_GAP_BYTES stay unused.
//
// The banks and the index are the instance's, and every engine that shares points to the same
// (X86ShadowHost.shared); what an engine keeps of them, its records of shared blocks and regions,
// is its own (X86ShadowSpace). The headers are the host process's, at one address in all of them:
// in a host process, one engine at a time has the shared banks at `base`.
//
// A host process that runs several guest processes, an engine each (refactor/22-single-process.md,
// section 15), gives every engine but the first a view of the banks (`view`): the same code
// mapped again, at another address, with a header and cells of the engine's own there. Code runs
// the same in every view only when nothing in it names a host address absolutely, so the engine
// translates shared code position independent (X86TranslateRequest.position_independent) and for
// `base`, wherever it writes it: the entry address in a block's header is base's, which the engine
// maps to its view where it reads one. It does so in a guest window, the only place a host gives
// views; the fingerprint says so, and the code of the two kinds is never mixed.
//
// The banks the engine runs are at view (when nonzero) or base. Each callback that takes an address
// takes one of the engine's banks.
enum {
    X86_SHARED_BANK_BYTES = SHADOW_SHARED_BANK_BYTES,
    X86_SHARED_HEADER_BYTES = SHADOW_SHARED_HEADER_BYTES,
    X86_SHARED_CELL_BYTES = 8 << 20,
    X86_SHARED_GAP_BYTES = 2 * X86_CODE_COMMIT_STEP,
    X86_SHARED_CODE_END = X86_SHARED_BANK_BYTES - X86_SHARED_CELL_BYTES - X86_SHARED_GAP_BYTES,
    X86_SHARED_MAX_BANKS = SHADOW_SHARED_MAX_BANKS,
};
_Static_assert((size_t)X86_SHARED_HEADER_BYTES == (size_t)X86_CODE_COMMIT_STEP, "a shared bank's header is a commit step");

typedef ShadowSharedBanks X86SharedBanks;
// Where in a bank the empty block header is whose address a shared bank's cells hold until a
// process writes them (the persistent cache fills the cells' template so: share_cache.h).
enum { X86_SHADOW_EMPTY_HEADER = 0x78 };
typedef ShadowFileIdentity X86FileIdentity;

// Code memory is never writable and executable at once (refactor/05-engine.md, "Isolation"). A
// bank (allocate_code) has two parts: code from its start, which the CPU runs and which is only
// ever read-execute where it runs, and indirect branch cells at its end, which translated code
// writes and which are read-write and never executable. The engine writes code through another
// view of the same memory (writable_code), at another address, which is never executable.
typedef struct {
    // The guest memory the engine runs code from: it sets its ExecHooks there
    // (core/task/exec_hooks.h), through which the memory's changes reach it.
    GuestMemory *memory;
    // The guest window `memory` is in (arch/window.h; base 0: none, guest addresses are host
    // addresses): the engine translates its code for it (X86TranslateRequest.window), and its
    // threads run with RSP at the host address of the guest's stack (X86ThreadState.window).
    GuestWindow window;
    // A host whose GS is its own thread block (Windows' TEB), which a linear window cannot have for
    // its base: where from the GS base each thread holds the window's words instead (TLS slots of the
    // TEB; arch/x86_64/shadow_abi.h, X86_WINDOW_WORD_*), the base among them, which the host sets on
    // every thread before it runs guest code, pointing its X86ThreadState.window_words at them (where
    // translated code keeps the registers it borrows); its code is translated for X86_WINDOW_SLOT, or
    // with `window_reg` for X86_WINDOW_REG, and finds the thread's state through GS as outside a window.
    // 0: the window's base is the GS base (Linux's default). Chunked windows have no such variant yet.
    int32_t window_slot;
    // With window_slot: X86_WINDOW_REG, whose code keeps the base in r15 and the guest's r15 in its
    // word (the host points each thread's X86ThreadState.window_words at its words, and sets
    // x86_window_reg_slot, before the thread enters translated code).
    int window_reg;
    // The host's own, the first argument of what it does to that memory and its process
    // (protect_page, write_guest, lock_memory, unlock_memory, fault): which of its guest
    // processes the engine serves.
    void *context;
    // Address space for a bank of translated code of `size` bytes at exactly `address`, or
    // anywhere when `address` is 0; NULL when that is not possible. It only needs to be reserved:
    // the engine commits what it uses (commit_code).
    void *(*allocate_code)(uintptr_t address, size_t size);
    // Commits [address, address + size) of a bank: read-execute code, with a writable view of it
    // (writable_code), or, with `cells`, read-write cells. Either takes it from the commit limit.
    // Both are multiples of X86_CODE_COMMIT_STEP; code is committed from the bank's start and
    // cells from its end, and the two never meet. Returns 0, or -1 when the memory is not
    // available.
    int (*commit_code)(void *address, size_t size, int cells);
    // Where the engine writes [address, address + size), committed code of one bank: the same
    // memory, writable and not executable. What it writes there is what the CPU runs at
    // `address` from then on. The host keeps that so for this process alone, also when the
    // process forks. Never fails: a host that cannot make the memory its own ends the process.
    unsigned char *(*writable_code)(void *address, size_t size);
    // Gives back [address, address + size), all of what one allocate_code returned, with its
    // writable view, without writing to it.
    void (*release_code)(void *address, size_t size);
    // For hosts that cache execution across writes through the writable view. Disables live
    // direct branch patching. Refreshes the committed executable part of a retired bank after
    // all threads have left it, before that space is reused. Must preserve the mapping and contents.
    void (*refresh_code)(void *address, size_t size);
    // `size` bytes of read-write memory, zero and page aligned, for the engine's tables and its own
    // record (X86ShadowSpace); NULL when there is none.
    void *(*allocate_tables)(size_t size);
    // Makes [address, address + size), whole pages of what allocate_tables returned, zero again
    // without writing to them, so that a process a host fork made copies none of them.
    void (*clear_tables)(void *address, size_t size);
    // Makes one guest page read-only while code translated from it is live, and writable again.
    // Returns 0, or -1 when the host could not (Linux: the map count limit).
    int (*protect_page)(void *context, uint64_t page, int writable);
    // Optional (--debug shadow-hybrid): toggles host PROT_EXEC on one baseline-verified read-only
    // guest 4 KiB page (PROT_READ|PROT_EXEC when executable!=0, PROT_READ when 0), the upper
    // bound of guest addresses (MM_ARENA_END) for lock-free signal-safe native-PC detection, and
    // the host native-entry trampoline that switches hardware FS to state->fs_base before jumping
    // to guest_rip.
    int (*protect_exec)(void *context, uint64_t page, int executable);
    uint64_t hybrid_arena_end;
    uintptr_t hybrid_enter_tramp;
    int hybrid_all;
    // Writes `size` bytes at guest address `address`, within one page that protect_page made
    // read-only, through another view of the memory, which this process can write meanwhile: what
    // the engine replays a store to a watched page with (engine/shadow/watch.h). 0, or -1 when it
    // could not. Optional: without it, a write to a watched page makes the page writable again.
    int (*write_guest)(void *context, uint64_t address, const void *bytes, size_t size);
    // Held around translation, so the guest memory map does not change meanwhile. Optional.
    void (*lock_memory)(void *context);
    void (*unlock_memory)(void *context);
    // lock_memory if it can be had at once: nonzero when taken (unlock_memory lets go of it), 0
    // when it is not. Optional: the diverter (x86_shadow_divert_threads, with pause_thread) never
    // waits for the memory's lock, which the thread it works for may hold, or wait for behind a
    // thread that does; nor does a write fault (x86_shadow_write_fault), which without it drops
    // code without reading the guest's memory map.
    int (*try_lock_memory)(void *context);
    // A fault the guest has no handler for: the process dies of it. Does not return.
    void (*fault)(void *context, uint64_t guest_rip, X86ShadowFault fault);
    // Optional fatal diagnostic when a guest attempts to enter 32-bit compatibility mode.
    void (*unsupported_compat_mode)(uint64_t guest_rip);
    // Run a bounded slice of guest compatibility-mode code on the dispatch stack.
    void (*run_compat)(X86ThreadState *state);
    // Nonzero: the host answers int $0x80 as Linux does, as IA-32's system call of any process
    // (x86_shadow_host_syscall with X86ThreadState.ia32_call set; refactor/57-ia32.md). Zero: the
    // engine answers set_thread_area alone and every other number with ENOSYS (x86_shadow_compat_syscall).
    int ia32_syscalls;
    // A safe point (signal NULL) or a synchronous signal of the guest instruction at
    // state->saved_rip, on the thread's dispatch stack with every guest register in `state`: the
    // host delivers its signals there, changing the state, or ends the thread and does not
    // return. Optional: without it, the engine never stops threads, and the guest's faults end the
    // process (fault).
    void (*safe_point)(X86ThreadState *state, const X86ShadowSignal *signal);
    // Interrupts the thread of `state`, which runs translated code, so that it reaches a safe point
    // soon (as a kick does: x86_shadow_request_safe_point, then x86_shadow_steer where it was
    // interrupted). The engine asks for this when it is to reuse code space the thread may be in,
    // under its lock, so it must not wait for that thread. Optional: without it, such a thread is
    // waited for until it leaves translated code by itself.
    void (*kick)(X86ThreadState *state);
    // Optional, together: stop the thread of `state` where it is (it runs on, unaware, once
    // resumed) and return its host PC, 0 when it cannot; and let it run again. A host that has them
    // stops threads in translated code by diverting their way out (x86_shadow_divert_threads), and
    // the blocks of code that does not change poll for safe points no more (poll_safe_points).
    // pause_thread is called with the engine's lock held: it must not wait for the thread.
    uintptr_t (*pause_thread)(X86ThreadState *state);
    void (*resume_thread)(X86ThreadState *state);
    // Optional, with pause_thread: the paused thread's host registers (as x86_shadow_steer takes
    // them; the vector fields unused), and the registers it goes on with once resumed. 0, or -1. A
    // host that has them stops a thread paused in shared code where it is rather than unlink the
    // block's exits, which are every process's (x86_64.c, divert_locked).
    int (*paused_registers)(X86ThreadState *state, GuestContext *regs);
    int (*set_paused_registers)(X86ThreadState *state, const GuestContext *regs);
    // Non-zero when the host builds exception frames on the thread's own stack, below the guest's
    // RSP (Windows): X86TranslateRequest.frames_on_stack.
    int frames_on_stack;
    int poll_safe_points; // X86TranslateRequest.poll_safe_points
    // Optional, for profilers: names [start, start + size) of a bank, translated code or a bank's
    // stubs, as shadow.KIND.RIP (KIND: body, lookup, stub, bank; tests/perf/README.md). The
    // engine calls it under its lock, as it places the code.
    void (*name_code)(uintptr_t start, size_t size, const char *name);
    // The instruction policy, and what emulating it needs; all-zero runs every instruction.
    // Without insn.read_tsc, emulated RDTSC and RDTSCP read the guest's monotonic clock in
    // nanoseconds (core/task/clock.h).
    X86InsnPolicy policy;
    X86InsnHost insn;
    int trace;
    int stats; // measure per-block translate/learn/lock timings (--debug shadow-stats)
    // Optional: what names the process in the engine's reports (--debug shadow-trap-sites), the
    // host process's id.
    long (*report_id)(void);
    // Required: the host's monotonic clock, in nanoseconds (host_clock_monotonic_ns on a host). The
    // engine's own pace (the watch's holds and audits) runs on it, not on the guest's clock,
    // which a restore moves (core/task/clock.h). The engine is part of no host, so it gets the
    // clock here; the init refuses a host without one rather than pace on the guest's clock.
    int64_t (*monotonic_ns)(void);
    // The instance's shared banks (above), NULL where the engine does not share translations: the
    // host gives them to one engine of the host process, whose headers they then hold.
    const X86SharedBanks *shared;
} X86ShadowHost;

// The engine of one guest address space: what it translated of the guest code in host->memory, and
// the threads that run it (X86ThreadState.engine). The host's calls name it, or a thread that runs
// in it.
typedef struct X86ShadowSpace X86ShadowSpace;

// Starts the engine of host->memory, before any other call for it, and sets its ExecHooks there
// (core/task/exec_hooks.h): the memory's changes reach it through them. NULL when the host lacks
// what the instruction policy needs, or XSAVE (the guest's vector state is kept with it), or memory
// for the engine. The engine's records come from host->allocate_tables, zero and untouched until
// used (a new worker's pages are faulted in as it runs).
X86ShadowSpace *x86_shadow_init(const X86ShadowHost *host);
// x86_shadow_init, and on NULL *why (when `why` is not NULL) says which of those it lacked, a
// constant string.
X86ShadowSpace *x86_shadow_init_why(const X86ShadowHost *host, const char **why);
// What the guest's RDTSC reads in translated code under `policy`, as the counter of the vDSO's
// fast clocks (core/task/vdso.h), which read it with RDTSC: the host's TSC (`lfence; rdtsc`, its rate
// measured) when RDTSC runs as the host does it, the CPU's TSC is invariant and the host keeps its
// own clock on it (`host_tsc_trusted`: the host found it synchronized between CPUs); the
// emulation's counter when emulated (`read_tsc`, the X86ShadowHost's, measured; or, when NULL, the
// engine's default, the guest's monotonic nanoseconds at exactly 1 GHz); none when forbidden or
// untrusted, and the page stays off.
GuestVdsoCounter x86_shadow_vdso_counter(const X86InsnPolicy *policy, uint64_t (*read_tsc)(void),
                                         int host_tsc_trusted);
// What a worker's settings choose for the engine, from their text forms, each NULL or "" for its
// default: `insn_policy` in x86_insn_policy_parse's syntax (default: every instruction runs), and
// `cpu`, the CPU baseline the guest is shown (guest_cpu_baseline_parse; default: the host's), set
// on the policy after `insn_policy` by x86_insn_policy_choose_cpu, which also gives the model in
// *model. Every x86-64 worker of this engine reads its settings through this. Returns NULL, or a message about
// the setting that is wrong.
const char *x86_shadow_configure(const char *insn_policy, const char *cpu, X86InsnPolicy *policy,
                                 GuestCpuModel *model);

// A system call of the guest thread of `state`: the host answers it, with every guest register in
// `state` (the vector registers in its XSAVE area), guest RIP `next_rip` after the instruction,
// and returns the translation to go on at (x86_shadow_continue). Each host defines it; the engine
// calls it on the thread's dispatch stack for every call core/ does not answer itself
// (core/syscall_fast.h), for the thread's kernel task (X86ThreadState.task) when the host gave it
// one.
uintptr_t x86_shadow_host_syscall(X86ThreadState *state, uint64_t next_rip);
// set_thread_area (`set`) and get_thread_area on the thread's GDT TLS entries, without guest
// memory: the caller copied the descriptor in and copies it out. Entry -1 allocates a free entry,
// whose number set_thread_area writes back to desc->entry. 0, -EINVAL or -ESRCH.
int64_t x86_shadow_tls_area(X86ThreadState *state, int set, X86TlsDescriptor *desc);
// modify_ldt(2) on the local descriptor table of the thread's address space, as Linux's
// arch/x86/kernel/ldt.c, without guest memory. Reading (`desc` NULL) copies up to `size` bytes of
// the table's descriptors to `bytes` and returns how many there are (0 for no table); the caller
// fills the rest of the guest's buffer with zeros. Writing installs `desc` (a user_desc, flags as
// X86TlsDescriptor's, bit 7 `lm`), in the old mode (func 1) or the new (0x11): 0 or -EINVAL. An FS
// or GS that selects the entry keeps its base until it is loaded again, as on Linux.
int64_t x86_shadow_modify_ldt(X86ThreadState *state, const X86TlsDescriptor *desc, int old_mode, void *bytes,
                              size_t size);
// The guest of the space runs a new program (execve): its translations go, and its LDT, which
// Linux's new mm does not have.
void x86_shadow_exec(X86ShadowSpace *engine);
// The translation of the block at state->saved_rip, translating it first if needed, for the thread
// to go on there, as after a system call or when it starts: where the guest cannot execute, the
// host's safe_point gets SIGSEGV for it (when there is one). From then on the engine lists the
// thread (x86_shadow_thread_exit).
uintptr_t x86_shadow_continue(X86ThreadState *state);
// A thread whose state the engine lists ends: the host calls this before it frees the state.
void x86_shadow_thread_exit(X86ThreadState *state);
// In the child of a host fork, after x86_shadow_thread_alone: `state` was another thread's, which
// the child does not have. Gives back what it held of the engine, as x86_shadow_thread_exit; the
// host frees the state after.
void x86_shadow_thread_forget(X86ThreadState *state);
// In the child of a host fork, under the engine's lock the host holds across the fork: the thread
// whose state is `state` (NULL: none listed yet) is the only one. The host lets the lock go after
// (x86_shadow_unlock).
void x86_shadow_thread_alone(X86ShadowSpace *engine, X86ThreadState *state);
// Drops every translation and gives back the banks (execve), without writing to what it drops.
// No other thread may run translated code meanwhile.
void x86_shadow_reset_all(X86ShadowSpace *engine);
// With only one host thread running the engine, drop old translations and set whether new blocks
// poll for cross-thread safe points.
void x86_shadow_reset_with_polling(X86ShadowSpace *engine, int enabled);
// A write to guest address `address` faulted with its page read-only, at host registers `regs` (the
// vector fields unused) and XMM registers `xmm` (NULL when not known; or `regs` NULL): when the page
// is one the engine watches, the engine either replays the store for the thread (the host's
// write_guest) and drops only the translations of the bytes it wrote, moving regs->rip past it
// (X86_WRITE_REPLAYED: the host goes on at `regs`), or drops the page's translations and makes it
// writable again (X86_WRITE_RETRY: the host runs the store again). A store that wrote the code after
// it in the block it runs is started again by itself in the thread `state` (NULL: the host cannot
// say), and the code after it translated anew (X86_WRITE_REPLAYED, with regs leading there), as the
// CPU runs the bytes the store leaves. 0: the fault is not the engine's.
// Takes the engine's lock, and the memory's (lock_memory) only if it can at once (try_lock_memory):
// a host signal handler, not async-signal-safe beyond that.
enum { X86_WRITE_RETRY = 1, X86_WRITE_REPLAYED = 2 };
int x86_shadow_write_fault(X86ShadowSpace *engine, X86ThreadState *state, uint64_t address, GuestContext *regs,
                           const unsigned char (*xmm)[16]);
// Sets up a thread's state to run in `engine`, starting at `rip` with stack `rsp`. dispatch_sp is
// the host stack the engine's own code runs on for this thread; it must be 16-byte aligned. A
// state that is set up again (execve, a restore) keeps a safe point asked of it
// (x86_shadow_request_safe_point): it is the host thread's, which another thread interrupted, not
// the program's.
void x86_shadow_thread_init(X86ShadowSpace *engine, X86ThreadState *state, void *dispatch_sp, uint64_t rip,
                            uint64_t rsp);
// The thread set up by x86_shadow_thread_init starts an IA-32 program: in compatibility mode, with
// the selectors Linux's start_thread_ia32 loads (CS 0x23; DS, ES and SS 0x2b; FS and GS 0).
void x86_shadow_thread_ia32(X86ThreadState *state);
// Guest memory [start, start + size) of `engine`, page aligned, is now a new private mapping of
// `file`, a host file (its stat the host's, the same in every instance), from `offset` on,
// executable and not writable: code whose translations the processes of the instance may share
// (X86ShadowHost.shared) for as long as the mapping stays as it is. The host says so right after it
// mapped it, with the guest memory locked for writing, as the change was made. Does nothing where
// the engine does not share.
void x86_shadow_mapped_file(X86ShadowSpace *engine, uint64_t start, uint64_t size, uint64_t offset,
                            const X86FileIdentity *file);
// Guest memory [start, start + size) of `engine` is now mapped anew, and parts of it may be the
// images of a library the host's loader mapped (core/task/image.h: each a memory object of its
// own): their code the processes of the instance may share as they share the program's, which the
// engine finds as it starts. Called as x86_shadow_mapped_file is, by a host whose loader maps the
// guest's libraries (Windows'). Does nothing where the engine does not share.
void x86_shadow_mapped_images(X86ShadowSpace *engine, uint64_t start, uint64_t size);
// Sets up a thread of a snapshot (core/snapshot/snapshot.h) to run in `engine` and go on where
// `record`, the registers GuestAbi.context_encode recorded, says, with FS base `fs_base`. 0, or a
// negative Linux errno for a record this CPU cannot hold.
int x86_shadow_thread_restore(X86ShadowSpace *engine, X86ThreadState *state, void *dispatch_sp,
                              const unsigned char *record, size_t size, uint64_t fs_base);
// arch_prctl(2)'s ARCH_SET_FS, ARCH_GET_FS, ARCH_SET_GS and ARCH_GET_GS on the thread's state, as
// Linux answers them (engine/shadow/x86_64_system.c); EINVAL for other codes. Every worker's
// arch_prctl goes here.
// The base of FS (`index` 4) or GS (5) given by itself, as ARCH_SET_FS, ARCH_SET_GS and an x86-64
// CLONE_SETTLS do: the segment register has the null selector then, so that a TLS descriptor it named
// before no longer says its base.
void x86_shadow_set_base(X86ThreadState *state, unsigned index, uint64_t base);
// The FS base a host keeps for the thread beside its state: one that is not the state's was given so.
void x86_shadow_thread_tls(X86ThreadState *state, uint64_t tls);
int64_t x86_shadow_arch_prctl(X86ThreadState *state, uint64_t code, uint64_t argument);
// The thread's FS and GS bases, read into `base` or (`set`) set from it, as ptrace's registers
// show them (HostTask.thread_bases).
void x86_shadow_thread_bases(X86ThreadState *state, int set, uint64_t base[2]);
// The engine's lock, which translation and invalidation hold. A host that forks holds it across
// the fork, so the child does not inherit it held by a thread the child does not have.
void x86_shadow_lock(X86ShadowSpace *engine);
void x86_shadow_unlock(X86ShadowSpace *engine);
// Sets up a thread created by clone: `parent`'s guest state at its system call, with RAX 0 (clone's
// result in the child) and stack `rsp` (the parent's when 0), in the parent's engine. The dispatch
// stack is `dispatch_sp`.
void x86_shadow_thread_clone(X86ThreadState *child, const X86ThreadState *parent, void *dispatch_sp, uint64_t rsp);
// The same for the first thread of a fork child in another address space of the host process
// (refactor/22-single-process.md, section 15): `parent`'s guest state at its system call, with RAX
// 0 and stack `rsp` (the parent's when 0), in `engine`, the child's, whose window the stack pointer
// is now in.
void x86_shadow_thread_fork(X86ThreadState *child, const X86ThreadState *parent, X86ShadowSpace *engine,
                            uint64_t rsp);
// `child`, the engine of a fork child's address space (a copy of `parent`'s, just made, which no
// thread runs yet), starts from what `parent` shares with the instance: the code it may share, as it
// recorded it (the program's images, the files it mapped, and what changed since: the same in the
// copy), so that the child adopts from the index what the parent shares there; or, where the parent
// no longer shares (it changed code it shared, or does not share at all), the child shares nothing
// either, until its next program (x86_shadow_reset_all). The parent's own translations stay its
// own. Called before the child's first thread
// (x86_shadow_thread_fork), with the parent's memory locked, as a fork holds it.
void x86_shadow_fork_space(X86ShadowSpace *child, X86ShadowSpace *parent);

// A guest process ended while its host process goes on: the engine of its memory drops everything
// it made of it (x86_shadow_reset_all), and lets its memory be. x86_shadow_rebind then makes it the
// engine of `memory` in `window` (the host's, X86ShadowHost.memory and .window), another process's,
// as x86_shadow_init would, keeping what it reserved for itself. Called with no thread in it.
void x86_shadow_close(X86ShadowSpace *engine);
void x86_shadow_rebind(X86ShadowSpace *engine, GuestMemory *memory, const GuestWindow *window);

// Asks the thread to stop at a safe point before it runs more translated code. Async-signal-safe;
// any thread may call it. The thread does not notice until it is interrupted (x86_shadow_steer)
// or leaves translated code by itself.
void x86_shadow_request_safe_point(X86ThreadState *state);
// On the thread of `state`, interrupted at `regs` (its host registers, PC in regs->rip; the vector
// fields unused), for example in a host signal handler: changes `regs` so that the thread goes on
// toward its safe point. In translated code at a block entry the thread is stopped at once
// (x86_64_shadow_interrupt_trampoline); elsewhere in translated code it single-steps (the trap
// flag): the host calls this again on each step's trap. In the dispatcher's way back into
// translated code it goes back to the check. Returns whether it changed `regs`: never for a state
// not yet started or restored (no engine), which runs no translated code. Async-signal-safe.
int x86_shadow_steer(X86ThreadState *state, GuestContext *regs);
// A host trap or fault (signal, with Linux's si_code and address) interrupted the thread of
// `state` at `regs`: when that was in translated code and the host has safe points, changes
// `regs` so that the thread reports it to the host's safe_point as a signal of the guest
// instruction, and returns 1. Otherwise 0: the fault is not the guest's. Async-signal-safe. An
// si_addr that is the host PC of the fault (Linux's for SIGILL and SIGFPE) becomes the guest
// instruction's address.
int x86_shadow_catch_fault(X86ThreadState *state, GuestContext *regs, const X86ShadowSignal *signal);
// Experimental (--debug shadow-hybrid): catch a native-page SIGSYS syscall and redirect to dispatch_sp,
// or enter Shadow (or newly-promoted native page) from a native->NX instruction fetch fault.
int x86_shadow_catch_syscall(X86ThreadState *state, GuestContext *regs);
uintptr_t x86_shadow_hybrid_enter(X86ShadowSpace *engine, X86ThreadState *state, uint64_t guest_rip, uint64_t fault_addr, uint64_t guest_rsp);
int x86_shadow_hybrid_is_native(X86ShadowSpace *engine, uint64_t address);
// The same for a processor exception (X86Exception), with `regs` as the processor reports it: at
// the instruction for a fault, past it for #BP. The engine decides the signal, si_code and si_addr
// as Linux does; si_addr of a fault reported at its instruction (SIGILL, SIGFPE) is the guest's
// address of the instruction. Takes the host's lock_memory to look at the guest's memory map.
int x86_shadow_catch_exception(X86ThreadState *state, GuestContext *regs, const X86Exception *exception);

// The guest's registers at a system call (GuestSyscall.regs), which the kernel reads and changes,
// and back. The XSAVE area is the thread state's own.
void x86_shadow_save_context(GuestContext *regs, X86ThreadState *state);
// The x87's last instruction pointer in the thread state becomes the guest instruction's whose
// translation the CPU recorded (the guest's images and signal frames show it). Takes the engine's
// lock when it is the translated code's.
void x86_shadow_guest_fip(X86ThreadState *state);
void x86_shadow_load_context(X86ThreadState *state, const GuestContext *regs);

typedef struct {
    uint64_t blocks_translated; // when the guest first jumped there (--debug shadow-trace lists them)
    // Host time the translator took for the blocks translate_locked asked of it (outside the lock).
    uint64_t translate_ns;
    // Host time of the engine's locked way (continue_learning past continue_unlocked: the lookup
    // that missed, the translation, the links), and of that the waits for the memory's lock
    // (X86ShadowHost.lock_memory, which a change to the address space holds for writing) and for the
    // engine's own lock. Their ratio to the process's CPU time says what new code costs it.
    uint64_t learn_ns;
    uint64_t memory_wait_ns;
    uint64_t lock_wait_ns;
    uint64_t direct_patches;
    uint64_t invalidations;
    // Writes that faulted on a watched page; of those, the ones replayed, and the pages a burst of
    // writes made writable for a while (engine/shadow/watch.h); protection changes asked of the host.
    uint64_t write_watch_faults;
    uint64_t watch_replays;
    uint64_t watch_bursts;
    uint64_t watch_protections;
    uint64_t shared_code_drops; // a write or a change of memory dropped all code of shared mappings
    uint64_t object_code_drops; // a change of memory dropped the shared code of one object
    uint64_t shadow_bytes_used; // code and cells in the banks
    uint64_t traps;
    uint64_t bank_bytes_reserved;  // address space of the banks
    uint64_t bank_bytes_committed; // of that, what the host has made usable (commit charge)
    // Heap memory of the engine's records: blocks, links and watched pages. On top: the lookup
    // table, a fixed X86_TABLE_SIZE * X86_TABLE_WAYS * 8 bytes, and the block buckets, 8 bytes each,
    // as many as the blocks round up to a power of two, at least 4096 (X86ShadowHost.allocate_tables).
    uint64_t metadata_bytes;
    // Calls of the engine's locked lookup from its own code (traps, misses, and system calls whose
    // way back the lookup table did not have: continue_unlocked counts nothing), and of those the
    // misses of translated code's inline probes (x86_64_shadow_dispatch_indirect).
    uint64_t lookups;
    uint64_t indirect_misses;
    // How often the banks were full, and emptied for reuse.
    uint64_t recycles;
    // Threads diverted toward a safe point (x86_shadow_divert_threads).
    uint64_t diversions;
    // Inline target sites that learned their first target, of those the ones linked to it, and the
    // ones that compare no more (their first target could not be linked, or they took others).
    uint64_t inline_sites;
    uint64_t inline_links;
    uint64_t inline_skips;
    // Translations made outside the engine's lock (translate_locked): waits for another thread's
    // translation of the same block, and translations made again because they were stale.
    uint64_t translation_waits;
    uint64_t translation_retries;
    // Pages whose writes faulted so often that they are no longer watched: their code checks its
    // bytes (engine/shadow/watch.h, "Checked pages"); and entries of such code that found them changed.
    uint64_t checked_pages;
    uint64_t stale_entries;
    // Shared translations (X86SharedBanks): blocks this process took from the instance's index
    // rather than translate them, and blocks it put there; how often it left sharing (a change to
    // code it shared, x86_64.c, "Leaving"); and the bytes of the shared banks the instance has
    // handed out, code and cells (shadow_bytes_used counts none of them).
    uint64_t shared_adopted;
    uint64_t shared_published;
    uint64_t shared_exits;
    uint64_t shared_bytes;
    // Faults and FIPs this process located in shared blocks it keeps no record of, through the
    // index's pages (another process's link led its thread there); and whether it found the shared
    // banks or the index full, and so stopped sharing.
    uint64_t shared_located;
    uint64_t shared_full;
    // Threads stopped where they were in shared code (divert_locked), rather than diverted.
    uint64_t shared_diversions;
    // Kicks toward a safe point (x86_shadow_steer): requests that found the thread in translated
    // code, the single steps (host TF traps) they took on the way, and how many stopped at once.
    uint64_t kicks;
    uint64_t kick_steps;
    uint64_t kick_stops_at_once;
    uint64_t hybrid_native_pages;
    uint64_t hybrid_shadow_pages;
    uint64_t hybrid_fs_rejects;
    uint64_t hybrid_forbid_rejects;
    uint64_t hybrid_decode_rejects;
    uint64_t hybrid_sys_rejects;
    uint64_t hybrid_isa_rejects;
    uint64_t hybrid_nx_entries;
    uint64_t hybrid_sigsys;
} X86ShadowStats;

// For a host with X86ShadowHost.pause_thread: brings each thread that is asked to stop at a safe
// point (x86_shadow_request_safe_point) and runs translated code on toward it: the
// thread is paused, and the exits of the block it is in are unlinked, so that it leaves the
// block for the engine, where it stops (and no thread links anything until it has). Returns how
// many threads it could not divert where they were (between two blocks, or in code that changes,
// whose blocks poll); the host calls it again for those, soon, with no lock held, until it returns
// 0.
int x86_shadow_divert_threads(X86ShadowSpace *engine);

// --debug shadow-trap-sites=SECONDS (engine/shadow/switches.c): the engine counts, per guest
// RIP, each way out of translated code that is not a system call or a branch: traps (the
// instruction policy's, the system instructions', stale checked code), the safe points kicks
// stopped threads at, write-watch faults and the guest's faults. This prints the counts, most
// first, with the counters of kicks and steps, to stderr; with SECONDS above 0, the engine also prints
// them every SECONDS from its trap path, and the host may call it at system calls (x86_shadow_trap_sites_due).
void x86_shadow_print_trap_sites(X86ShadowSpace *engine);
// Prints them when SECONDS have gone by since the last time. Not for a signal handler.
void x86_shadow_trap_sites_due(X86ShadowSpace *engine);

X86ShadowStats x86_shadow_stats(X86ShadowSpace *engine);
// Writes the statistics as one line to stderr, starting with "vmia-x86-shadow: stats ".
void x86_shadow_print_stats(X86ShadowSpace *engine);

// The engine's debugging switches are x86_shadow_debug_options (switches.h).

#endif
