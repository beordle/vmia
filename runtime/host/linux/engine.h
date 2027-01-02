#ifndef ELF_RUNTIME_LINUX_ENGINE_H
#define ELF_RUNTIME_LINUX_ENGINE_H

// The execution engine of the Linux x86-64 worker, and the per-thread block it uses: the x86-64
// shadow engine (engine/shadow/x86_64.h, host/linux/shadow_x86_64.c). Guest code is translated block by block
// when the guest first reaches it and runs from a code bank; system calls and the FS base are the
// translator's. Guest code and data stay at the guest's own addresses, and the engine enforces an
// instruction policy (arch/x86_64/insn_policy.h).
//
// Safe points: another thread kicks a guest thread (LinuxEngine.kick) to have it out of guest code
// soon, where the worker delivers its signals or ends it (LinuxEngineConfig.safe_point). The kick
// is a host signal, LINUX_KICK_SIGNAL, whose handler on the kicked thread hands the interrupted
// registers to the engine (LinuxEngine.interrupted); a host call the thread makes through
// linux_thread_host_call fails with EINTR instead of sleeping. Faults of guest code reach the
// worker at a safe point too.
//
// There is no engine that runs guest code directly on the host CPU: one would see every
// instruction unfiltered, so it could enforce no instruction policy and stop at no safe point.

#include "core/util/debug_options.h"
#include <signal.h>
#include <stdint.h>

#if defined(__aarch64__)
#include "../../abi/aarch64/context.h"
#include "../../arch/aarch64/insn_isa.h"
#include "../../core/guest.h"
#include "../../engine/shadow/aarch64.h"
#else
#include "../../arch/x86_64/insn_policy.h"
#include "../../abi/x86_64/context.h"
#include "../../core/abi_wire.h"
#include "../../arch/x86_64/shadow_abi.h"
#include "../../core/guest.h"
#include "../../engine/shadow/x86_64.h"
#endif
#include "memory.h"

struct Instance;
struct KernelCodeShare;
struct KernelProcessTable;

// One guest thread. While it runs, the GS base points here, and translated code finds the engine's
// thread state through `self` and `engine_state`, at the offsets of arch/x86_64/shadow_abi.h
// (X86_THREAD_BLOCK_*). The worker's own fields fill the bytes below them.
typedef struct LinuxGuestThread {
#if defined(__aarch64__)
    uint64_t guest_fs; // the guest's TPIDR_EL0
    uint64_t clear_child_tid; // CLONE_CHILD_CLEARTID's word, a guest address; 0 for none
    uint32_t tid;
    _Atomic uint32_t interrupted;
    _Atomic uint32_t kick_sent;
    void *engine_state;
    struct LinuxGuestThread *self;
    stack_t signal_stack;
    struct KernelTask *task;
#else
    union {
        struct {
            uint64_t guest_fs; // the guest's TLS pointer, as arch_prctl(ARCH_SET_FS) last set it
            uint64_t clear_child_tid; // CLONE_CHILD_CLEARTID's word, a guest address; 0 for none
            uint32_t tid;
            // Kicked and not at its safe point yet: host calls fail with EINTR
            // (linux_thread_host_call). Set by the engine's kick, cleared at the safe point: so an
            // engine that asks for the safe point apart sets it before it asks, and never after.
            _Atomic uint32_t interrupted;
            // A kick signal is on its way, so another need not be sent.
            _Atomic uint32_t kick_sent;
            uint32_t hybrid_pad;
            // Scratch r11 slot at gs:0x20 for --debug shadow-hybrid native entry trampoline.
            uint64_t hybrid_r11;
        };
        unsigned char below_engine_state[X86_THREAD_BLOCK_STATE];
    };
    void *engine_state;
    struct LinuxGuestThread *self;
    // Scratch slots at gs:0x38 and gs:0x40 for --debug shadow-hybrid native entry trampoline.
    uint64_t hybrid_target;
    uint64_t hybrid_rax;
    stack_t signal_stack;
    // The kernel's task of the thread, whose system calls the engine may answer without the
    // handler (core/syscall_fast.h): the worker's to set before attach or clone hands the thread
    // to the engine.
    struct KernelTask *task;
    // A guest window's words (arch/x86_64/shadow_abi.h, X86_WINDOW_WORD_*) in the slot and reg
    // variants (--debug window-variant), which find them through GS: the engine's.
    uint64_t window_words[X86_WINDOW_WORDS];
#endif
} LinuxGuestThread;

// Answers one guest system call on the guest thread, on a host stack. The engine hands over the
// guest's registers in call->regs (abi/x86_64/context.h) and takes them back afterwards: the
// handler leaves there what the call returns, and whatever else the kernel changed (a signal
// handler entered, rt_sigreturn, a vfork parent resuming). To end the thread or the process it
// does not return.
typedef void (*LinuxSyscallHandler)(LinuxGuestThread *thread, GuestSyscall *call);

// A safe point of the guest thread on this host thread, with its registers in `regs`: after a
// kick (fault NULL), or a fault of its code. The worker delivers signals there, changing `regs`,
// or ends the thread and does not return. Runs on the thread's dispatch stack.
typedef void (*LinuxSafePoint)(LinuxGuestThread *thread, GuestContext *regs, const KernelGuestFault *fault);

typedef struct {
    LinuxSyscallHandler handler;
#if defined(__aarch64__)
    GuestCpuModel cpu;
    GuestIsaPolicy isa;
#else
    X86InsnPolicy insn_policy;
#endif
    LinuxSafePoint safe_point;
    // The worker's handler for the host signals the engine keeps for faults (SIGSEGV, SIGBUS,
    // SIGILL, SIGFPE, SIGTRAP) when a process sent one rather than a fault raised it.
    void (*sent_signal)(int signal, siginfo_t *info, void *context);
    // The CPU the guest is shown, the worker's, and how a thread the engine cannot run on ends: for
    // the cross engine (worker/linux_cross_engine.h).
    const GuestCpuModel *model;
    void (*failed)(LinuxGuestThread *thread);
    // The instance's shared translations (core/instance/code_share.h), their index, and the process
    // table whose lock words guard them: with the shared banks (linux_shadow_share_reserve), the
    // engine shares translations with the instance's other processes. NULL: it does not.
    struct KernelCodeShare *code_share;
    struct KernelCodeShareArea *code_share_area;
    struct KernelProcessTable *processes;
    // The instance, whose image table names the program images whose code is shared
    // (core/task/image.h, kernel_image_identity).
    struct Instance *instance;
} LinuxEngineConfig;

// A program loaded into guest memory, ready to start (worker.c, and execve).
typedef struct {
    uint64_t entry, sp, vdso;
    int darwin_macho;
    // The program's machine: an IA-32 one starts in compatibility mode (refactor/57-ia32.md), an
    // AArch32 one in AArch32 (58-aarch32.md); GUEST_X86_64 or GUEST_AARCH64 otherwise.
    GuestMachine machine;
} LinuxProgram;

// The engine of one guest address space (LinuxEngine.open): what it made of the code in that
// memory. Every guest thread runs in one (attach), and a clone runs in its parent's.
typedef struct LinuxEngineSpace LinuxEngineSpace;

// Each guest thread runs on a host thread. Engine code and the kernel layer run on a dispatch
// stack the worker gives the thread (attach), not on the guest's stack.
typedef struct {
    const char *name;
    // Checks that the host supports the engine and installs its signal handlers. Returns NULL or
    // a message saying what is missing.
    const char *(*init)(const LinuxEngineConfig *config);
    // Starts the engine of `space`, the memory of a guest process, which the engine reads under its
    // read lock when it translates code; guest memory lies in [space->low, space->high), host
    // memory above it. Returns NULL with the engine's in *engine, or a message saying what failed.
    const char *(*open)(LinuxAddressSpace *space, LinuxEngineSpace **engine);
    // Makes the calling host thread run `thread` in `engine`, with its engine code on the 16-byte
    // aligned stack ending at `dispatch_top`. Returns 0 or a negative Linux errno.
    int (*attach)(LinuxGuestThread *thread, LinuxEngineSpace *engine, void *dispatch_top);
    // At execve, once the calling thread is its process's only one and before the old program's
    // memory goes: drops everything `engine` made of the old program, at once rather than as its
    // memory goes.
    void (*exec)(LinuxEngineSpace *engine);
    // Gives `thread` the state Linux starts a process in at `program`; its earlier state is
    // dropped. Before the thread first runs, resume then starts it. In execve, `regs` are those of
    // the call (GuestSyscall.regs), which the handler returns with: they become the new state too,
    // and the thread goes on from the call into the new program as from any other call.
    void (*start)(LinuxGuestThread *thread, const LinuxProgram *program, GuestContext *regs);
    // During a clone system call of `parent`: gives `child` the parent's guest state with clone
    // returning 0 there, on `stack` (the parent's when 0). Returns 0 or a negative Linux errno.
    int (*clone)(LinuxGuestThread *parent, LinuxGuestThread *child, uint64_t stack);
    // During a fork system call of `parent` that makes a child in this host process, in an address
    // space of its own (refactor/22-single-process.md, section 15): gives `child` the parent's guest
    // state with fork returning 0 there, on `stack` (the parent's when 0), in `space`, the child's
    // engine. 0 or a negative Linux errno.
    int (*fork)(LinuxGuestThread *parent, LinuxGuestThread *child, LinuxEngineSpace *space, uint64_t stack);
    // The guest process of `space` ended while the host process goes on, and none of its threads
    // runs: `space` drops what it made, before the memory goes; open may hand it out again.
    void (*close)(LinuxEngineSpace *space);
    // Continues `thread` (attached on this host thread) from the state start, clone or restore gave it.
    // Does not return.
    void (*resume)(LinuxGuestThread *thread);
    // As resume, from `regs`: `thread` ran in another engine until its execve started a program of
    // this one's (start with these `regs`), and that call has ended.
    void (*enter)(LinuxGuestThread *thread, GuestContext *regs);
    // A snapshot's restore (core/snapshot/snapshot.h): gives `thread`, attached on this host thread, the
    // registers of the record GuestAbi.context_encode made, and its guest_fs. Returns 0 or a
    // negative Linux errno (-LINUX_ENOTSUP: the record has vector state this host does not keep).
    int (*restore)(LinuxGuestThread *thread, const unsigned char *record, size_t size);
    // Releases what attach and clone allocated, once the thread runs no more guest code.
    void (*detach)(LinuxGuestThread *thread);
    // In the child of a host fork, once the engine's own fork handler has made the calling thread
    // the only one it runs: `thread` ran on another host thread of the parent, which the child does
    // not have (Linux's fork copies the calling thread alone). Releases what attach and clone
    // allocated for it, as detach would, without touching any host thread.
    void (*forget)(LinuxGuestThread *thread);
    // Brings `thread`, attached on another host thread or this one, to its safe point soon.
    // Async-signal-safe.
    void (*kick)(LinuxGuestThread *thread);
    // In the handler of LINUX_KICK_SIGNAL on the kicked thread, with the handler's ucontext_t:
    // sends the thread on toward its safe point from where the signal interrupted it.
    void (*interrupted)(LinuxGuestThread *thread, void *context);
    // Optional. First in every host signal handler that may return into `thread`'s code through the
    // kernel's frame (`context`, the handler's ucontext_t), before anything reads or changes it: puts
    // back in the frame what the host kernel's frame does not keep of the guest's state (an AMD
    // CPU's x87 pointers while FSW.ES is clear: x86_resume_x87_pointers). Async-signal-safe.
    void (*signal_frame)(LinuxGuestThread *thread, void *context);
    // arch_prctl(2) of `thread`, in its system call: the FS base it sets is the thread's guest_fs
    // afterwards. Returns what the call returns.
    int64_t (*arch_prctl)(LinuxGuestThread *thread, uint64_t code, uint64_t argument);
    // The FS and GS bases of `thread`, the calling one, read into `base` or (`set`) set from it
    // (HostTask.thread_bases); the FS base set is its guest_fs afterwards.
    void (*thread_bases)(LinuxGuestThread *thread, int set, uint64_t base[2]);
#if !defined(__aarch64__)
    // set_thread_area (`set`) and get_thread_area of `thread`: its IA-32 TLS entries
    // (x86_shadow_tls_area), the descriptor already copied in. Returns what the call returns.
    int64_t (*tls_area)(LinuxGuestThread *thread, int set, LinuxUserDesc *desc);
    // modify_ldt of `thread`'s address space (x86_shadow_modify_ldt): read up to `size` bytes of
    // the table into `bytes` (`desc` NULL), or write `desc`. Optional.
    int64_t (*modify_ldt)(LinuxGuestThread *thread, const LinuxUserDesc *desc, int old_mode, void *bytes, size_t size);
#endif
    // Optional: an executable private mapping of a file was made (linux_shadow_mapped_file).
    void (*mapped_file)(LinuxEngineSpace *engine, uint64_t start, uint64_t size, uint64_t offset,
                        const ShadowFileIdentity *file);
} LinuxEngine;

extern const LinuxEngine linux_shadow_engine;
#if defined(__aarch64__)
void linux_shadow_aarch64_load_context(LinuxGuestThread *thread, const GuestContext *regs, uint64_t tls);
#endif
#if !defined(__aarch64__)
// The interpreter (host/linux/interp_x86_64.c; --debug interp): guest code runs through the IR's
// x86-64 front end and interpreter (refactor/37-ir.md), what the WebAssembly worker runs, so that
// it can be tried and compared here. For x86-64-v2 guests (--cpu x86-64-v2) at their own addresses
// (no guest window); it neither shares translations nor restores snapshots.
extern const LinuxEngine linux_interp_engine;
// The x86-64 shadow engine of `space` may share the translations of [start, start + size), a private
// executable mapping of `file` from `offset`, with the instance's other processes (engine/shadow/x86_64.h,
// x86_shadow_mapped_file).
void linux_shadow_mapped_file(LinuxEngineSpace *space, uint64_t start, uint64_t size, uint64_t offset,
                              const X86FileIdentity *file);
#endif

// The banks in which the instance's processes share translations (engine/shadow/x86_64.h,
// X86SharedBanks), made by the instance's first worker before it forks anything, at the same
// address in every worker that descends from it; LinuxEngineConfig.code_share then shares through
// them. A restored process makes them once its memory has the addresses it needs. --debug shadow-no-share:
// none, and the processes translate each for itself.
//
// With them, what an earlier instance of the same `program` (the instance's first, as the worker was
// asked to run it) kept of its shared translations goes back into them and into `area`, the
// instance's index (refactor/30-persistent-translations.md): its processes then adopt those blocks
// instead of translating them. The file is in `settings->cache_directory`, and is this program's
// in this root (`settings->root`, the host directory that is the guest's root).
typedef struct {
    const char *cache_directory; // NULL: nothing is taken, and nothing kept
    const char *root;
} LinuxShadowShare;
void linux_shadow_share_reserve(const char *program, const LinuxShadowShare *settings, struct KernelCodeShareArea *area);

// The Linux engine's debugging switches (core/util/debug_options.h).
extern const DebugOptionInfo linux_shadow_debug_options[];
extern const DebugOptionInfo linux_interp_debug_options[];
// The instance's first process ends: it keeps the instance's shared translations for later
// instances of its program, when it has more than it took (above). Nothing for a process without the
// shared banks.
void linux_shadow_share_keep(void);

// Shared by the engines' attach: makes `thread` this host thread's guest thread and gives it a
// signal stack. Returns 0 or a negative Linux errno.
int linux_thread_prepare(LinuxGuestThread *thread);
// Undoes linux_thread_prepare on this host thread; nothing for a thread it did not prepare.
void linux_thread_release(LinuxGuestThread *thread);
// Frees what linux_thread_prepare allocated for `thread`, which another host thread prepared and
// which is not in this process any more (LinuxEngine.forget): this thread's own state is untouched.
void linux_thread_forget(LinuxGuestThread *thread);
// The guest thread running on this host thread; NULL on host threads. For C code, which always
// runs with the host's FS base.
LinuxGuestThread *linux_thread_current(void);

// The host signal that kicks a thread. It is also the guest's signal 64, which the worker still
// catches and posts (linux_thread_is_kick tells the two apart), so the guest keeps every signal.
// SIGWINCH (28): POSIX default action is Ign, so even a compromised worker in a seccomp cage
// cannot terminate any other same-UID host process via rt_tgsigqueueinfo.
enum { LINUX_KICK_SIGNAL = 28 };
// The host's part of a kick: marks `thread` interrupted and sends it LINUX_KICK_SIGNAL unless one
// is on its way. Async-signal-safe.
void linux_thread_kick(LinuxGuestThread *thread);
// The signal alone, for an engine that marked the thread before it asked for a safe point: by now
// the thread may have reached it and cleared the mark, which no safe point would clear again.
void linux_thread_send_kick(LinuxGuestThread *thread);
// Whether a LINUX_KICK_SIGNAL that arrived on the host thread of `thread` (NULL once the guest
// thread is gone) is a kick, not the guest's signal; a kick is acknowledged.
int linux_thread_is_kick(LinuxGuestThread *thread, const siginfo_t *info);
// System call `number` with `args`, made by `thread` (on this host thread) in place of guest code
// that waits: returns its result or -errno, and -EINTR without making it when the thread was
// kicked before it started to sleep (linux_thread_steer_host_call).
long linux_thread_host_call(LinuxGuestThread *thread, long number, const uint64_t args[6]);
// In the kick's handler, with its ucontext_t: a thread about to make a host call through
// linux_thread_host_call does not make it.
void linux_thread_steer_host_call(void *context);

#endif
