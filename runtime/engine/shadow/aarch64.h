#ifndef ELF_RUNTIME_ENGINE_SHADOW_AARCH64_H
#define ELF_RUNTIME_ENGINE_SHADOW_AARCH64_H

// The AArch64 shadow engine's thread state (arch/aarch64/shadow_emit.h) as the guest's registers
// (abi/aarch64/context.h), and back: what a worker hands the kernel at a system call, so that
// kernel_syscall_exit can restart the call, push a signal frame or return from one.
//
// The engine keeps guest x18 and x26..x28 in virt_x (it uses those registers itself), and the
// guest's pc outside the state: translated code has it in its own host pc, and the engine hands it
// to each entry into the worker (a system call's next_pc, a trap's guest_pc, the async signal
// trampoline's FN_TRAP_ARG). Whoever has the thread out of translated code owns it: a GuestContext
// while the kernel has the thread (a system call, a safe point, a park for a snapshot), and the
// worker's thread object (its start_pc) for a thread that has not entered translated code yet,
// which aarch64_shadow_thread_restore and aarch64_shadow_load_context return it for.
//
// Safe points. Every guest register is in AArch64ThreadState whenever translated code calls into
// the worker. A worker brings a thread that runs translated code there by interrupting it (a host
// signal on macOS, SuspendThread on Windows): where its host pc is the start of a guest
// instruction's translation (aarch64_shadow_guest_pc_exact), it points the thread at
// aarch64_shadow_async_signal_trampoline with the guest pc in FN_TRAP_ARG, which saves the guest's
// registers and calls aarch64_shadow_handle_async_signal; anywhere else it tries again (the thread
// soon reaches a block entry or the worker itself). There the engine lets go of the host's lock and
// hands the thread to its host (AArch64ShadowHost.safe_point) with the guest's registers, and with
// the fault the worker left for it, at the guest's address, or the instruction the guest's CPU
// lacks: the host's kernel delivers the thread's signals there and parks it while its process is
// frozen (core/task/guest_thread.h), as at a system call. The engine itself knows no signal.

#include "../../abi/aarch64/context.h"
#include "../../abi/guest_abi.h"
#include "../../arch/aarch64/shadow_emit.h"
#include "../../arch/aarch64/store_decode.h"
#include "core/event/kernel_lock.h"
#include "core/guest.h"
#include "core/task/exec_hooks.h"
#include "core/util/debug_options.h"
#include "core/task/task.h"
#include "share.h"
#include "share_aot.h"

// ---- The engine (aarch64.c) and what its host provides ---------------------------------------
//
// The engine translates guest pages into banks of code memory, looks them up for translated code
// (aarch64_shadow_table, a thread's table_base), and keeps them current: a page the guest can write
// is read-only on the host while its translation lives (a write watch), and a write to it drops
// the translation, or, once the guest has shown it names the code it changes (IC IVAU), the page
// is trusted and the guest's word drops it (engine/shadow/watch.h, "Trust"); a direct branch patched to another page's translation is put back when that
// page goes. It implements the entries translated code calls (arch/aarch64/shadow_emit.h) but
// aarch64_shadow_handle_syscall, which is the worker's. Every function but those entries, which
// take it themselves, runs with the host's lock held (AArch64ShadowHost.lock).

typedef struct {
    // The guest's memory, and where guest addresses below 4 GiB are on the host
    // (AArch64ThreadState.fixed_bias): `fixed_bias` points at the host's value, and
    // `redirect_low_window` at whether to redirect them; NULL: when *fixed_bias is not 0.
    const GuestMemory *memory;
    const uintptr_t *fixed_bias;
    const int *redirect_low_window;
    const unsigned *fixed_window_bits; // optional, for a window larger than 4 GiB
    unsigned fixed_window_tail_bits; // leave this power-of-two tail at its original address
    const int *darwin_syscalls; // optional, changes only when the worker resets translations on exec
    // The CPU the guest is shown and the instruction set it is held to (abi/isa_policy.h).
    const GuestCpuModel *cpu;
    const GuestIsaPolicy *isa;
    // Whether pages the guest can write are watched at all (else their translations are not
    // dropped when the guest writes them).
    int watch;
    // Non-zero: invalidating a range (aarch64_shadow_invalidate) makes the watched pages in it
    // writable again, as the host calls it before a change of guest memory that may keep the
    // mapping (Windows). Zero: the change itself sets the pages' protection (macOS).
    int restore_on_invalidate;
    // Non-zero when the host CPU supports native Apple Silicon AMX passthrough (probed dynamically
    // by the host, e.g. darwin_host_probe_amx); zero traps AMX instructions to arch/aarch64/amx.c.
    int host_amx;
    // `size` bytes of memory for a bank of code, readable, writable and executable (through
    // write_code), or NULL; and gives it back. NULL itself for a host that cannot generate code
    // (iOS, a W^X policy): the engine runs the threaded tier (arch/aarch64/threaded.h), and
    // calls none of allocate_code, release_code, write_code and patch_code.
    void *(*allocate_code)(size_t size);
    void (*release_code)(void *address, size_t size);
    // Writes `size` bytes of code at `destination` in a bank and makes the CPU see them.
    void (*write_code)(void *destination, const void *source, size_t size);
    // Stores one 4-byte word of translated code at `site`, which other threads may run meanwhile,
    // atomically, and makes the CPU see it: a direct branch, or a word of an inline target site
    // (arch/aarch64/shadow_emit.h, AArch64InlineSite).
    void (*patch_code)(uint32_t *site, uint32_t instruction);
    // Makes [guest_address, guest_address + size), whole pages of guest memory, read-only or
    // writable again. Returns 0, or -1 when the host could not.
    int (*protect)(uint64_t guest_address, size_t size, int writable);
    // Writes `size` bytes at guest address `guest_address`, within one page that protect made
    // read-only, through another view of the memory, which this process can write meanwhile: what
    // the engine replays a store to a watched page with (engine/shadow/watch.h). 0, or -1 when it
    // could not. Optional: without it, a write to a watched page makes the page writable again.
    int (*write_guest)(uint64_t guest_address, const void *bytes, size_t size);
    // The same for a shared mapping. Optional: with it, code translated from a shared executable
    // mapping is watched through every writable shared mapping (the guest may write it through
    // another mapping of the same object); without, shared code counts as code of a private
    // mapping. (Windows does not provide it yet; runtime/refactor/19-layout.md 2.1.)
    void (*protect_shared)(uint64_t guest_address, size_t size, int writable);
    // The host's lock, around the entries of translated code; trylock takes it only when it is
    // free (nonzero: taken). The host's lock keeps guest memory as it is and the engine's state
    // its own: the read side of `mm` (unless the thread holds the address space already,
    // KERNEL_HELD_MEMORY) and then the engine's own mutex (macOS, Windows ARM64). The engine takes no kernel lock while it
    // holds it, and lets go of it before it hands the thread to the kernel (a safe point).
    void (*lock)(void);
    void (*unlock)(void);
    int (*trylock)(void);
    // Sleeps with the host's lock let go (all of it: the read side of `mm` too) until `wake`, or
    // spuriously, and returns with it held; wakes every thread that sleeps so. What a thread that
    // waits for another's translation of the same code does (engine/shadow/translation.h).
    void (*wait)(void);
    void (*wake)(void);
    // Required: the host's monotonic clock, in nanoseconds (host_clock_monotonic_ns on a host). The
    // engine's own pace (the watch's holds and audits, the kicks of request_reentry) runs on it, not on the guest's clock,
    // which a restore moves (core/task/clock.h). The engine is part of no host, so it gets the
    // clock here; the init refuses a host without one rather than pace on the guest's clock.
    int64_t (*monotonic_ns)(void);
    // Optional. Interrupt a thread still pinning retired code so the host can send it through its
    // usual asynchronous trampoline at an exact guest instruction boundary.
    void (*request_reentry)(AArch64ThreadState *state);
    // Optional. Called under the host's engine lock right after a thread leaves translated code
    // (aarch64_shadow_leave_locked), so the host can wake any rendezvous waiters immediately.
    void (*on_leave)(AArch64ThreadState *state);
    uint64_t (*recover_pc)(AArch64ThreadState *state, uint64_t pc);
    // The task of the thread whose state is `state`.
    KernelTask *(*task)(AArch64ThreadState *state);
    // The guest cannot go on at `guest_pc`: the process dies as of the Linux signal `signal`, with
    // `reason` reported. Does not return.
    void (*fatal)(uint64_t guest_pc, uint64_t address, int signal, const char *reason) __attribute__((noreturn));
    // The guest window `memory` is in (arch/window.h; refactor/22-single-process.md, sections 13
    // and 14), NULL for none, as memory->window: the engine translates its code for the window
    // (AArch64TranslateRequest.window, aarch64_shadow_window_mode), each thread it attaches runs with
    // x27 (fixed_bias) the window's base, or a chunked window's delta table, and with SP the host
    // address of the guest's stack pointer, which the engine converts at its boundary
    // (aarch64_shadow_save_context, aarch64_shadow_load_context; aarch64_guest_sp). Not with
    // *fixed_bias other than 0 (the low window of fixed programs): the window holds them.
    const GuestWindow *window;
    // The thread's safe point (the async signal trampoline, a trap of an instruction the guest's CPU
    // lacks), out of translated code with no lock held and its registers in `regs`, which the host
    // may change: where its kernel delivers the thread's signals, parks it while its process is
    // frozen and ends it when its process ends it (core/task/guest_thread.h). `fault` is NULL, or
    // the signal of the guest's instruction: a fault a worker left for the safe point
    // (aarch64_shadow_defer_fault), its address the guest's (aarch64_shadow_fault_address), or
    // SIGILL with ILL_ILLOPN at an instruction the guest's CPU lacks. The thread goes on at the pc
    // `regs` holds after it.
    void (*safe_point)(AArch64ThreadState *state, GuestContext *regs, const KernelGuestFault *fault);
    // The instance's shared banks (engine/shadow/share.h, ShadowSharedBanks), NULL where the engine
    // does not share translations ("Shared translations" below). Read as the engine starts: an
    // engine keeps the banks it started with (aarch64_shadow_rebind does not change them). The
    // banks' code is written through write_code and patch_code as a bank's own is, which the host
    // makes reach the one copy every view runs; a bank's header (its first
    // SHADOW_SHARED_HEADER_BYTES) is the engine's own, there.
    const ShadowSharedBanks *shared;
} AArch64ShadowHost;

// ---- Shared translations (aarch64.c, "Shared translations"; refactor/27-shared-translations.md,
// section 15) ---------------------------------------------------------------------------------------
//
// The guest processes of an instance share the translations of 1 KiB units of code that is the same
// in all of them: a program image or a file mapped privately, executable and not writable, unchanged
// since it was mapped (share.h, "What an engine keeps"). Such a unit is translated once, into the
// instance's shared banks, and published in the instance's index (the same one, and the same keys,
// as the x86-64 engine's: share.h), with what the engine needs to keep it (its offsets, its stubs'
// guest pcs, its digest) after its code; an engine that misses the unit adopts it from there. Units
// are shared only where their code names no host address: in a guest window (whose code keeps
// guest addresses and relative branches only), or without one where the guest's addresses are the
// host's (no low window of fixed programs); and in a view of the banks only in a window. The
// fingerprint says which (the window's mode and chunk size, the CPU model and the instruction set
// the guest is held to).
//
// A direct branch or an inline target site of shared code is linked only to a shared unit of the
// same region, which is the same translation at the same offset of every view; nothing else is
// ever written into shared code for one process. A process that changes code of a region it joined
// (mprotect and a write, a new mapping over it) leaves sharing until its next program, its other
// processes not affected.
//
// - aarch64_shadow_mapped_file, aarch64_shadow_mapped_images: what a worker reports of the guest's
//   mappings, as engine/shadow/x86_64.h's x86_shadow_mapped_file and x86_shadow_mapped_images say,
//   with the host's lock held.
// - aarch64_shadow_fork_space: `child`, the engine of a fork child's address space (a copy of
//   `parent`'s, which no thread runs yet), starts from what `parent` recorded of the code it may
//   share, as x86_shadow_fork_space does; the child adopts the parent's units from the index as it
//   runs them. With the host's lock held, before the child's first thread.
//
// Made ahead of time (refactor/32-no-jit.md, M5; share_aot.h). With ShadowSharedBanks.aot, the
// engine looks a unit up in that image first and runs its translation where the host mapped it,
// writing nothing into it (aarch64.c, "Shared translations"); its statistics count those units in
// aot_adopted, and in translated_pages only the units it translated itself.
// - aarch64_shadow_mapped_content: as aarch64_shadow_mapped_file, of a file the host knows by its
//   content (share.h, ShadowContentIdentity): the only regions an image made ahead of time has.
// - aarch64_shadow_profile: the units of such regions the engine keeps now (the code that ran since
//   its program started, as it translates or adopts a unit as it first runs it), each in out[i]
//   while i < max; their count. What a profile is made of (share_aot.h, shadow_aot_profile_format).
typedef struct AArch64ShadowSpace AArch64ShadowSpace;
void aarch64_shadow_mapped_file(AArch64ShadowSpace *engine, uint64_t start, uint64_t size, uint64_t offset,
                                const ShadowFileIdentity *file);
void aarch64_shadow_mapped_content(AArch64ShadowSpace *engine, uint64_t start, uint64_t size, uint64_t offset,
                                   const ShadowContentIdentity *content);
void aarch64_shadow_mapped_images(AArch64ShadowSpace *engine, uint64_t start, uint64_t size);
size_t aarch64_shadow_profile(AArch64ShadowSpace *engine, ShadowAotProfileUnit *out, size_t max);
void aarch64_shadow_fork_space(AArch64ShadowSpace *child, AArch64ShadowSpace *parent);

// The AARCH64_WINDOW_* mode code of guest window `window` is translated for: none for NULL or no
// window; AARCH64_WINDOW_CHUNKED for a chunked one; AARCH64_WINDOW_LINEAR_4G for a linear one of
// exactly 4 GiB, which then holds every access the guest makes; AARCH64_WINDOW_LINEAR for any
// other linear one.
static inline int aarch64_shadow_window_mode(const GuestWindow *window) {
    if (!window || !guest_window_active(window)) return AARCH64_WINDOW_NONE;
    if (guest_window_chunked(window)) return AARCH64_WINDOW_CHUNKED;
    return window->size == GUEST_WINDOW_ALIGN ? AARCH64_WINDOW_LINEAR_4G : AARCH64_WINDOW_LINEAR;
}

// The engine's debugging switches (core/util/debug_options.h), which a worker lists:
//  (or threaded-only) runs the threaded tier (arch/aarch64/threaded.h) on a host that
// can generate code, as an engine whose host cannot (allocate_code NULL) always does
// (refactor/32-no-jit.md, section 4.1). Read as the engine starts.
extern const DebugOptionInfo aarch64_shadow_debug_options[];
// Select the same dispatch mode as aarch64_shadow_init before creating the host locks.
int aarch64_shadow_wants_threaded(const AArch64ShadowHost *host);

// What the engine counts, for the host's statistics.
typedef struct {
    uint64_t translated_pages, indirect_misses, direct_patches;
    // The write watches' counts are the watch's own (engine/shadow/watch.h), in the formatted line.
    uint64_t invalidated_pages, reclaimed_banks;
    // Inline target sites (arch/aarch64/shadow_emit.c): those that learned a first target, the
    // times one missed it (the engine's learn stub), those whose compare is skipped.
    uint64_t inline_sites, inline_misses, inline_skips;
    // Lookups that found a translation without the host's lock, of the indirect misses and of the
    // learn and link ways (aarch64.c, lookup_unlocked).
    uint64_t unlocked_hits;
    // The counting build's counts (AARCH64_SHADOW_COUNTERS), of the threads that left translated
    // code since.
    uint64_t counts[AARCH64_COUNT_KINDS];
    // Shared translations (share.h): units adopted and published, exits, and the rest.
    ShadowShareStats share;
} AArch64ShadowStats;

// The engine of one guest address space: what it translated of the guest code in host->memory, and
// the threads that run it (AArch64ThreadState.engine). The host's calls name it, or a thread that
// runs in it.
typedef struct AArch64ShadowSpace AArch64ShadowSpace;

// What the engine counted so far.
const AArch64ShadowStats *aarch64_shadow_stats(const AArch64ShadowSpace *engine);
// The statistics as one line of `name=value` words, for the hosts' reports: its length (at most
// size - 1), NUL-terminated in `out`.
size_t aarch64_shadow_format_stats(AArch64ShadowSpace *engine, char *out, size_t size);

// Starts the engine of host->memory, before anything else for it; `host` stays the host's, and
// is read as it is when used. NULL when there is no memory for it.
AArch64ShadowSpace *aarch64_shadow_init(const AArch64ShadowHost *host);
// The thread of `state` runs in `engine` from now on: its table_base is the engine's table, which
// translated code looks pages up in; in a guest window (AArch64ShadowHost.window) its window and
// fixed_bias are the window's. Before the thread's SP is set (aarch64_set_guest_sp), which is the
// window's host address from then on.
void aarch64_shadow_thread_attach(AArch64ShadowSpace *engine, AArch64ThreadState *state);
// The translation of guest pc `guest_pc`, translating its page if need be, with the host's lock
// held; 0 when it is not guest code. With `state`, the thread has seen every translation so far.
// A translation is made with the host's lock let go (engine/shadow/aarch64.c, "Translating outside
// the lock"): what the caller found out under the lock before the call is to be found out again
// after it.
uintptr_t aarch64_shadow_enter_locked(AArch64ShadowSpace *engine, AArch64ThreadState *state, uint64_t guest_pc);
// Lock-free translation lookup for a thread that stayed pinned (did not call
// aarch64_shadow_leave_locked) across a non-blocking host call. Advances the thread's epoch
// and returns the translated host PC, or 0 if the page is not published (caller must unpin and
// fall back to aarch64_shadow_enter_locked).
uintptr_t aarch64_shadow_lookup_pinned(AArch64ShadowSpace *engine, AArch64ThreadState *state, uint64_t guest_pc);
// The thread exits, with the host's lock held: the engine takes back what it kept for it (its code
// spaces). It must not enter translated code again.
void aarch64_shadow_thread_exit(AArch64ThreadState *state);
// The thread is at a host continuation that will return via a fresh guest-PC lookup. Call with
// the engine lock held before a syscall or signal handler can block. Faults that resume the host
// PC and direct misses that still hold a patch site are still pinned.
void aarch64_shadow_leave_locked(AArch64ThreadState *state);
// Lock-free syscall park/unpark: marks an active thread as temporarily outside translated code
// without taking engine_lock (paired with Dekker seq_cst checks in collect_banks, kick_stale,
// drop_return_stacks, and rendezvous). Returns 1 if parked without the lock; caller must pair
// with aarch64_shadow_unpark_fast (or aarch64_shadow_leave_locked on slow/exit paths).
int aarch64_shadow_park_fast(AArch64ShadowSpace *engine, AArch64ThreadState *state);
uintptr_t aarch64_shadow_unpark_fast(AArch64ShadowSpace *engine, AArch64ThreadState *state, uint64_t next_pc);
void aarch64_shadow_slow_park_begin(AArch64ShadowSpace *engine);
void aarch64_shadow_slow_park_end(AArch64ShadowSpace *engine);
// Requests reentry for every active thread in `engine` (other than `caller`) for which
// `predicate(thread)` returns non-zero (NULL: all other active threads). Returns the count of
// matching threads still inside translated code. Caller holds the engine state lock.
size_t aarch64_shadow_rendezvous_kick_locked(AArch64ShadowSpace *engine,
                                             const AArch64ThreadState *caller,
                                             int (*predicate)(const AArch64ThreadState *));
// Guest memory [start, start + size) changes (core/task/exec_hooks.h): its translations, watches and
// patched branches to it go, and with them all of shared code.
void aarch64_shadow_invalidate(AArch64ShadowSpace *engine, uint64_t start, size_t size);
// Copy bytes from a host buffer into a validated guest range under the process lock. Only the
// affected executable pages (including aliases of the same backing object) are unpublished.
size_t aarch64_shadow_copy_out(AArch64ShadowSpace *engine, const GuestMemory *memory, const GuestRegion *region, GuestAddress dst,
                               const void *src, size_t size);
// The store a write fault is at, as the host saw it, for the engine to replay it (write_guest): the
// instruction at the faulting host pc, the host's registers there (arch/aarch64/store_decode.h;
// `regs.v` NULL when the host does not have the SIMD&FP registers), and the fault's address as the
// host has it. A replayed store's base register writeback comes back in `writeback` (-1: none) and
// `writeback_value`.
typedef struct {
    uint32_t insn;
    AArch64StoreRegs regs;
    uint64_t host_address;
    int writeback;
    uint64_t writeback_value;
} AArch64WriteFault;
// A write fault at guest address `guest_addr`, at the store `fault` describes (NULL: not known),
// with the host's lock held: when the page is one the engine watches, or a writable view of shared
// code, the engine either replays the store and drops only the translations of the bytes it wrote
// (AARCH64_WRITE_REPLAYED: the host goes on after the instruction, with its writeback), or drops
// the page's translations and makes it writable again (AARCH64_WRITE_RETRY: the host runs the
// store again). 0: the fault is the guest's.
enum { AARCH64_WRITE_RETRY = 1, AARCH64_WRITE_REPLAYED = 2 };
int aarch64_shadow_write_fault(AArch64ShadowSpace *engine, uint64_t guest_addr, AArch64WriteFault *fault);
// Host write scopes (core/task/exec_hooks.h, host_block and host_unblock): while a host thread writes
// guest memory itself, no page is watched.
void aarch64_shadow_host_enter(AArch64ShadowSpace *engine);
void aarch64_shadow_host_leave(AArch64ShadowSpace *engine);
int aarch64_shadow_host_has_scope(void);
void aarch64_shadow_host_block(AArch64ShadowSpace *engine);
void aarch64_shadow_host_unblock(AArch64ShadowSpace *engine);
// The guest pc whose translation starts at `host_pc`, if one does (a safe point may interrupt
// there); *in_bank, when given, is set when `host_pc` is in a bank at all.
int aarch64_shadow_find_exact(AArch64ShadowSpace *engine, uintptr_t host_pc, uint64_t *guest_pc, int *in_bank);
// The guest pc of the translated code at `host_pc`, if it is translated code.
int aarch64_shadow_find(AArch64ShadowSpace *engine, uintptr_t host_pc, uint64_t *guest_pc);
// Starts vdebug GDB/LLDB RSP debugging on 127.0.0.1:port and exposes stop helper.
struct GdbRspArchOps;
const struct GdbRspArchOps *aarch64_gdb_arch_ops(void);
int aarch64_shadow_gdb_init(AArch64ShadowSpace *engine, int port, int diagnostic_fd);
void aarch64_shadow_gdb_stop_locked(AArch64ShadowSpace *engine, AArch64ThreadState *state, uint64_t *guest_pc,
                                    int signal_num, int is_swbreak, KernelTask *task);
// The guest address of a fault of the guest instruction at `guest_pc` that the host reported at
// host address `host_address`, with the thread's registers in `state` as they were before the
// instruction (a safe point's): without a guest window, `host_address`; in one, the guest address
// of a host address the window holds (its chunks' slots, its linear reservation), else the address
// the instruction names (arch/aarch64/access_decode.h), as a chunked window's access of a chunk
// without a slot faults at an address of the host's (GUEST_WINDOW_NO_CHUNK, the tables' guard), and
// a 4 GiB one's keeps only the low 32 bits. With the host's lock held.
uint64_t aarch64_shadow_fault_address(AArch64ShadowSpace *engine, const AArch64ThreadState *state, uint64_t guest_pc,
                                      uint64_t host_address);
// A worker's fault handler took a fault of the thread's translated code, whose guest address may not
// be the host's (a guest window): it leaves the fault for the thread's safe point, where the
// engine makes its address the guest's (aarch64_shadow_fault_address) and hands it to
// AArch64ShadowHost.safe_point, and steers the thread to aarch64_shadow_async_signal_trampoline at the
// guest pc of the instruction (aarch64_shadow_find), which takes it there. Async-signal-safe.
static inline void aarch64_shadow_defer_fault(AArch64ThreadState *state, int signal, int code, uint64_t host_address) {
    state->fault_code = code;
    state->fault_address = host_address;
    state->fault_esr = 0;
    state->fault_signal = signal;
}
// A new program (execve): retire every translation and release the banks after their last user.
void aarch64_shadow_reset(AArch64ShadowSpace *engine);

// Several guest processes in one host process (refactor/22-single-process.md, section 15), the same
// three as engine/shadow/x86_64.h's, with the host's lock held:
// - aarch64_shadow_thread_fork: the first thread of a fork child in another address space takes the
//   guest state of `parent` at its system call, x0 0 (fork's result in the child), SP `sp` (the
//   parent's when 0), and runs in `engine`, the child's: its window and x27 are the child's
//   (aarch64_shadow_thread_attach), and SP the child window's host address. Where it goes on (the
//   pc after the call) is the host's, as for a clone.
// - aarch64_shadow_close: the guest process of `engine` ended: everything it translated goes
//   (aarch64_shadow_reset). No thread runs in it.
// - aarch64_shadow_rebind: the closed `engine` becomes the engine of host->memory and host->window,
//   another process's, as aarch64_shadow_init would make one, keeping what it allocated.
void aarch64_shadow_thread_fork(AArch64ThreadState *child, const AArch64ThreadState *parent,
                                AArch64ShadowSpace *engine, uint64_t sp);
void aarch64_shadow_close(AArch64ShadowSpace *engine);
void aarch64_shadow_rebind(AArch64ShadowSpace *engine, const AArch64ShadowHost *host);
// In the child of a fork whose banks did not survive it (macOS's MAP_JIT): the engine starts over,
// in a host write scope when `host_writes`. It shares no translations any more: the host gives a
// new process's engine its banks.
void aarch64_shadow_forked(AArch64ShadowSpace *engine, int host_writes);
// Re-attaches the engine to host->shared after aarch64_shadow_forked when the host kept or rebuilt
// the shared banks in the child. Called with the engine's lock held.
void aarch64_shadow_share_reattach(AArch64ShadowSpace *engine);

// regs->v points at state->saved_v: the vector registers are not copied. SP is the guest's (in a
// window, saved_sp is its host address: aarch64_guest_sp).
static inline void aarch64_shadow_save_context(GuestContext *regs, AArch64ThreadState *state, uint64_t pc) {
    state->context_pc = pc;
    for (int index = 0; index < 31; ++index) regs->x[index] = state->saved_x[index];
    regs->x[18] = state->virt_x[0];
    regs->x[26] = state->virt_x[1];
    regs->x[27] = state->virt_x[2];
    regs->x[28] = state->virt_x[3];
    regs->sp = aarch64_guest_sp(state);
    regs->pc = pc;
    regs->pstate = state->saved_nzcv & UINT64_C(0xf0000000);
    regs->orig_x0 = regs->x[0];
    regs->fpsr = (uint32_t)state->saved_fpsr;
    regs->fpcr = (uint32_t)state->saved_fpcr;
    regs->v = state->saved_v;
}

// Returns the guest's pc. The vector registers are copied only when regs->v is not saved_v. A
// context that goes on elsewhere than the last one saved left off (a signal handler, sigreturn, a
// restarted call, a new thread or program) switches the guest's stack or its calls, which the
// thread's return stack no longer follows: it starts over.
static inline uint64_t aarch64_shadow_load_context(AArch64ThreadState *state, const GuestContext *regs) {
    if (regs->pc != state->context_pc || regs->sp != aarch64_guest_sp(state)) aarch64_return_stack_clear(state);
    state->context_pc = regs->pc;
    for (int index = 0; index < 31; ++index) state->saved_x[index] = regs->x[index];
    state->virt_x[0] = regs->x[18];
    state->virt_x[1] = regs->x[26];
    state->virt_x[2] = regs->x[27];
    state->virt_x[3] = regs->x[28];
    aarch64_set_guest_sp(state, regs->sp);
    state->saved_nzcv = regs->pstate & UINT64_C(0xf0000000);
    state->saved_fpsr = regs->fpsr;
    state->saved_fpcr = regs->fpcr;
    if (regs->v && regs->v != state->saved_v) memcpy(state->saved_v, regs->v, sizeof(state->saved_v));
    return regs->pc;
}

// A thread of a snapshot (core/snapshot/snapshot.h): its registers from `record`, GuestAbi.context_encode's
// record of them, and its thread pointer (TPIDR_EL0) `tls`. The rest of the state (dispatch stack,
// table, fixed_bias, a window: aarch64_shadow_thread_attach) is the worker's, set before. Returns 0 and the guest pc to start at in *pc, or
// a negative Linux errno for a damaged record.
// Mirror: engine/shadow/x86_64.c:x86_shadow_thread_restore
static inline int aarch64_shadow_thread_restore(AArch64ThreadState *state, const unsigned char *record, size_t size,
                                                uint64_t tls, uint64_t *pc) {
    GuestContext regs = {.v = state->saved_v}; // decoded into the state's own vector registers
    int error = guest_abi_aarch64.context_decode(&regs, record, size);
    if (error) return error;
    *pc = aarch64_shadow_load_context(state, &regs);
    state->tls = tls;
    return 0;
}

// Standard ExecHooks backed by AArch64ShadowSpace (takes host->lock()/unlock() around
// aarch64_shadow_invalidate and aarch64_shadow_copy_out; host_block/host_unblock are no-ops).
extern const ExecHooks aarch64_shadow_exec_hooks;

// Classifies a SIGSEGV (signal 11) inside a guest window as SEGV_ACCERR when a guest mapping or
// stack holds the fault address, else SEGV_MAPERR (acquiring KSYS_LOCK_SIGNAL for the safe point).
static inline const KernelGuestFault *aarch64_shadow_classify_window_fault(const GuestMemory *memory, KernelTask *task,
                                                                           const KernelGuestFault *fault,
                                                                           KernelGuestFault *out) {
    enum { AARCH64_SEGV_MAPERR = 1, AARCH64_SEGV_ACCERR = 2 };
    if (!fault || fault->signal != 11 || !memory || !memory->window) return fault;
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    size_t index = 0;
    *out = *fault;
    out->code = guest_memory_region_near(memory, fault->address, &index) ||
                        fault->address - memory->stack.start.value < memory->stack.size
                    ? AARCH64_SEGV_ACCERR
                    : AARCH64_SEGV_MAPERR;
    return out;
}

#endif
