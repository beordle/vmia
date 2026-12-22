#ifndef VMIA_HOST_WIN32_GUEST_H
#define VMIA_HOST_WIN32_GUEST_H

// The Windows worker, whatever the guest's architecture: one or more guest processes in this host
// process, their threads, system calls, signals' safe points, fork (a new worker from a snapshot,
// or a guest process beside the others in a guest window), vfork, execve, vmia exec's processes,
// snapshots and their restore. What is the guest's instruction set's is an engine's
// (WindowsGuestEngine), which each worker file defines: host/win32/shadow_x86_64.c (the x86-64 shadow
// engine) and host/win32/shadow_aarch64.c (the AArch64 one). As host/darwin/darwin_guest.h is macOS's.
//
// The process's locks are core's in fine mode (KernelProcess.locks, core/event/kernel_lock.h): the
// dispatcher takes the ones each system call's class names, and everything that sleeps lets go of
// exactly those (kernel_block_hooks). An engine's own lock is a leaf under them: it takes no
// kernel lock while it holds it.

#include "threads.h"
#include "instance.h"
#include "../../abi/cpu_model.h"
#include "../../abi/guest_abi.h"
#include "../../abi/isa_policy.h"
#include "core/instance/window_setting.h"
#include "../../core/guest.h"
#include "core/snapshot/snapshot.h"
#include "core/task/task.h"

#include <windows.h>

#include <stddef.h>
#include <stdint.h>

// The engine's objects, which this layer only holds: the engine of one guest address space, and a
// thread's state in it.
typedef struct WindowsEngineSpace WindowsEngineSpace;
typedef struct WindowsEngineThread WindowsEngineThread;

// A guest thread of a guest process of this host process.
typedef struct WindowsThread {
    WindowsGuestThread guest; // its task, tid and tid word (host/win32/threads.h)
    WindowsEngineThread *engine; // its registers, its TLS: the engine's
    // The Windows thread handle, set once it exists and closed on exit: what a kick suspends.
    HANDLE host;
    HANDLE ready; // what a new thread waits for before it runs
    int snapshot_staged; // a restored thread, which waits for the restore to be done
    // The first thread of a guest process this host process started for another's fork or a vfork
    // child's execve (refactor/22-single-process.md, section 15), which waits for the process's locks
    // before it runs guest code; `at_program`: it starts at the entry its program's load left.
    int first_of_process, at_program;
    GuestAddress entry, sp;
    // The stack pointer at the system call the thread is in (WindowsGuestEngine.call_stack_pointer),
    // and the munmap of its own stack that waits for it to end (guest.c, mem_unmap).
    uint64_t call_sp, unmap_start, unmap_size;
    // The thread's execve changed the process's engine (guest.c, change_engine): its call ends in
    // `exec_regs`, a GuestContext of the new program's ABI, and it goes on in the new engine.
    int engine_changed;
    _Alignas(16) uint64_t exec_regs[128];
} WindowsThread;

// Whether a guest process shares translations with the instance's others (the x86-64 engine's
// shared banks, refactor/27-shared-translations.md): the instance's first worker makes them, its
// fork children and execve's new workers join them, and a restored process, or one beside the
// root in this host process, does neither.
typedef enum { WINDOWS_GUEST_SHARE_NONE, WINDOWS_GUEST_SHARE_CREATE, WINDOWS_GUEST_SHARE_JOIN } WindowsGuestShare;

typedef struct {
    const char *name; // "x86-64", in messages
    GuestMachine machine;
    const GuestAbi *abi;
    // Optional: the 32-bit ABI its processes run programs of too (KernelProcess.compat32), and the
    // ABI of a program of either machine (without it, `abi`).
    GuestMachine compat32;
    const GuestAbi *(*program_abi)(GuestMachine machine);
    // The guest window its processes run in without --debug window; WINDOW_SETTING_NONE: none, at
    // the guest's own addresses. With one every process has one, a 32-bit program's of its 4 GiB:
    // an execve then builds its program in a window of its own (guest.c, exec_build), and a fork
    // is always one in this host process.
    WindowSetting window;
    // Its system calls (core/guest.h).
    GuestSyscallResult (*syscall)(KernelTask *task, const GuestSyscall *call);
    // How its programs load (host/win32/image.h, WindowsLoader): the vDSO's system call, and,
    // optional, where a fixed-address program goes and the vDSO's clock.
    uint32_t vdso_trap;
    unsigned char *(*place_fixed)(GuestMemory *memory, uint64_t low, size_t size);
    void (*prepare_vdso)(void *page, size_t size);
    // Optional: the vDSO's clocks (core/task/vdso.h), set up before the first program runs.
    void (*vdso_clock)(void);

    // The CPU the guest is shown and the engine's settings: from the command line (--insn-policy,
    // --cpu; NULL, or what is wrong), in a fork child from its parent's record of `settings_bytes`,
    // and from a snapshot (`translator` checks its instruction set; set_cpu takes what it found).
    const char *(*configure)(const char *insn_policy, const char *cpu, GuestCpuModel *out);
    size_t settings_bytes;
    void (*save_settings)(void *out);
    void (*load_settings)(const void *in);
    // An engine without thread_snapshot takes no snapshot, and one without thread_restore resumes
    // none: it needs none of these three.
    const GuestIsaTranslator *translator;
    const GuestIsaPolicy *(*isa)(void);
    void (*set_cpu)(const GuestCpuModel *cpu, const GuestIsaPolicy *isa);

    // Optional, with a guest window (host/win32/window_memory.h): whether the engine runs in
    // `window` (NULL, or why not), and what it needs once the first one is open.
    const char *(*window_check)(const GuestWindow *window);
    const char *(*window_start)(void);

    // The engine of a guest process's address space (process->memory): NULL without memory, or
    // with what refused it in `*why` (left as it is when there is no more to say: a --debug value
    // out of its range, as the Linux and macOS workers say it). `instance` is the one it shares
    // translations in, as `share` says.
    WindowsEngineSpace *(*space_open)(KernelProcess *process, WindowsInstance *instance, WindowsGuestShare share,
                                      const char **why);
    void (*space_close)(WindowsEngineSpace *space); // the process ended: no thread of it is left
    // Once, as the host process's first engine runs: its handlers, its threads of its own. NULL, or
    // what failed.
    const char *(*start)(WindowsEngineSpace *first);
    void (*space_exec)(WindowsEngineSpace *space); // execve: every translation goes
    // Optional: after mmap mapped a file's image, and before a call that unmaps or changes
    // [address, address + size) (munmap, mprotect, mremap, madvise).
    void (*mapped_image)(WindowsEngineSpace *space, uint64_t address, uint64_t size);
    void (*memory_change)(WindowsEngineSpace *space, uint64_t address, uint64_t size);
    void (*print_stats)(WindowsEngineSpace *space); // --debug shadow-stats, as a process ends

    // A thread's state: made with its WindowsThread, which it keeps (NULL without memory), and given
    // back if it never ran.
    WindowsEngineThread *(*thread_new)(WindowsThread *owner);
    void (*thread_free)(WindowsEngineThread *thread);
    // Its registers: a program's start, all zero but the stack pointer; a clone of `parent` at its
    // system call (`regs`), which returns 0 in it, on `stack` when not 0; what a snapshot recorded.
    void (*thread_entry)(WindowsEngineSpace *space, WindowsEngineThread *thread, GuestAddress entry, GuestAddress sp);
    int (*thread_clone)(WindowsEngineSpace *space, WindowsEngineThread *child, WindowsEngineThread *parent,
                        const GuestContext *regs, uint64_t stack);
    // Its registers as they are, where it runs next: an execve's call ends in them (exec_replace).
    void (*thread_context)(WindowsEngineThread *thread, GuestContext *regs);
    // Optional, of an engine a process may change to (guest.c, change_engine): the registers the
    // thread runs next, once its execve's call ended in `regs`.
    void (*thread_resume)(WindowsEngineThread *thread, const GuestContext *regs);
    int (*thread_restore)(WindowsEngineSpace *space, WindowsEngineThread *thread, const KernelSnapshotRestoredThread *record);
    uint64_t (*tls)(const WindowsEngineThread *thread);
    void (*set_tls)(WindowsEngineThread *thread, uint64_t tls);
    void (*thread_snapshot)(const WindowsEngineThread *thread, KernelSnapshotThread *out); // stopped
    // Runs the calling thread's guest code, from where its state is. Never returns.
    void (*run)(WindowsEngineThread *thread) __attribute__((noreturn));
    // The calling thread ends: the engine lets go of it (it runs no guest code again).
    void (*thread_exit)(WindowsEngineThread *thread);
    // A thread to its safe point, soon: it is not the calling one.
    void (*kick)(WindowsThread *thread);
    // Optional: the calling thread, which has not run yet, stops at its safe point before its first
    // instruction (signals sent before the program started, its tracer's stop).
    void (*first_safe_point)(WindowsEngineThread *thread);

    // Optional, for a fork child in a new worker: the child's thread in a record of
    // fork_thread_bytes, from its parent's state and its registers at fork, `regs`, in which fork
    // returns 0, on `stack` when not 0, with `tls` (0, or a negative errno); and back. Without them,
    // fork is ENOSYS (vfork is not the engine's). Records, the settings' too, are not aligned.
    size_t fork_thread_bytes;
    int (*fork_thread_save)(const WindowsEngineThread *parent, const GuestContext *regs, uint64_t stack, uint64_t tls,
                            void *out);
    int (*fork_thread_load)(WindowsEngineSpace *space, WindowsEngineThread *thread, const void *record);
    // Optional, for a fork child beside its parent in this host process (with guest windows): the
    // child's engine from what its parent's has, and its thread from the calling one.
    void (*space_fork)(WindowsEngineSpace *child, WindowsEngineSpace *parent);
    // 0 or a negative errno.
    int (*thread_fork)(WindowsEngineSpace *space, WindowsEngineThread *child, WindowsEngineThread *parent,
                       uint64_t stack, uint64_t tls);

    // Optional: the engine's registers that a GuestContext does not hold (HostTask.arch_prctl and
    // .thread_bases, core/host.h); and the guest's stack pointer at system call `call`, which a
    // munmap of the thread's own stack is put off for (guest.c, mem_unmap).
    int64_t (*arch_prctl)(WindowsEngineThread *thread, uint64_t code, uint64_t address);
    void (*thread_bases)(WindowsEngineThread *thread, int set, uint64_t bases[2]);
    uint64_t (*call_stack_pointer)(const GuestSyscall *call);
} WindowsGuestEngine;

// The engines, each defined by its file: a build links those its host runs (x64: x86-64, and through
// the IR AArch64 with ARM; ARM64: AArch64 of its own, and the IR's for ARM), and the worker takes the
// first one of the guest's machine (guest.c, choose_engine). An execve of a program that only another
// of them runs changes the process to it (change_engine).
extern const WindowsGuestEngine windows_guest_engine_x86_64;
extern const WindowsGuestEngine windows_guest_engine_aarch64;
extern const WindowsGuestEngine windows_guest_engine_cross; // worker/windows_cross_engine.c

// The guest thread the calling host thread runs, or NULL.
WindowsThread *windows_guest_active(void);
// The engine of the address space a thread of `process` runs in (a vfork child's: its parent's).
WindowsEngineSpace *windows_guest_space(const KernelProcess *process);
// Whether every system call is traced (--debug shadow-trace).
int windows_guest_tracing(void);

// The calling thread's system call `call` (its registers in call->regs, after the instruction),
// `pc` the instruction's address: core runs it and ends it (kernel_syscall_exit), the result, a
// restart, signal handlers in call->regs; the thread stays at its end while the process is frozen
// or a tracer stops it. A successful execve ends there too, in the new program's registers
// (exec_replace). Called without locks; does not return when the thread ends.
void windows_guest_syscall(WindowsThread *thread, GuestSyscall *call, uint64_t pc);

// The calling thread at a safe point, with its guest registers in `regs`: its pending signals
// delivered, or `fault`'s; or its end, when another thread's execve ends it; or where it stays
// while its process is frozen. Called without locks; `regs` holds what it goes on with.
void windows_guest_safe_point(WindowsThread *thread, GuestContext *regs, const KernelGuestFault *fault);

// The calling thread ends at its safe point, with its kernel locks held: another thread's execve
// ends it, or its process ended alone (KernelTask.exiting).
_Noreturn void windows_guest_end_thread(WindowsThread *thread);

// The worker dies of a fault that is no guest signal, with exit status `code`.
_Noreturn void windows_guest_crash(unsigned code);

#endif
