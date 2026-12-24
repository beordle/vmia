#include "fixed_native.h"
#include "abi/darwin/macho.h"
#include "abi/darwin/sandbox.h"
#include "../../arch/aarch64/insn_isa.h"
#include "../../arch/aarch64/threaded.h"
#include "../../engine/shadow/aarch64.h"
#include "../../engine/shadow/gdb_rsp.h"
#include "../../engine/shadow/share_cache.h"
#include "core/task/exec_hooks.h"
#include "core/syscall_fast.h"
#include "core/task/image.h"
#include "core/task/darwin_cfprefsd.h"
#include "core/task/darwin_windowserver.h"
#include "core/task/darwin_workqueue.h"
#include "core/task/clock.h"
#include "host/posix/errno_map.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_process.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_task.h"
#include "core/task/seccomp.h"
#include "core/task/vdso.h"
#include "core/task/vfork.h"
#include "core/task/guest_thread.h"
#include "core/host_memory.h"
#include "core/instance/object.h"
#include "core/instance/channel.h"
#include "core/instance/instance.h"
#include "darwin_guest.h"
#include "darwin_trace.h"
#include "window_memory.h"
#include "guest_futex.h"
#include "host_abilities.h"
#include "jit_publish.h"
#include "process.h"
#include "shadow_share.h"
#include "snapshot_gate.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/instance/worker_start.h"
#include "core/snapshot/http_source.h"
#include "core/snapshot/lazy.h"
#include "core/snapshot/session_coord.h"
#include "host/posix/host_file.h"
#include "host/posix/postcopy_tcp.h"
#include "host/posix/snapshot_lazy.h"
#include "host/posix/snapshot_session.h"
#include "host/posix/handoff.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/util/cache_budget.h"
#include "core/util/debug_options.h"

#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <sys/file.h>
#include <dispatch/dispatch.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include "darwin_vm.h"
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

const DebugOptionInfo fixed_native_debug_options[] = {
    {"shadow-stats", NULL, "print the engine's counters when a process ends"},
    {"shadow-trace", NULL, "report what the engine translates, and how the instance's engines share their translations"},
    {"darwin-diag-stderr", NULL, "write Darwin crash and inspection reports to stderr"},
    {"darwin-diag-dir", "DIR",
     "write Darwin crash and inspection reports in DIR (default /tmp/vmia-diag), and failed host RPCs to DIR/rpc-errors.log"},
    {"darwin-mig-record", NULL, "record inline host graphics Mach requests and replies on stderr (may contain app data)"},
    {"darwin-portable", NULL, "run Darwin guests via core/ portable host callbacks and synthesized commpage (no macOS host bridge)"},
    {"darwin-gpu", "auto|vulkan|soft", "select Darwin guest GPU backend (vulkan probes host Vulkan/Lavapipe/MoltenVK, soft uses core software)"},
    {"darwin-virtual-frame", "PATH", "dump unlocked virtual IOSurface frames to PATH (binary PPM)"},
    {"darwin-virtual-events", "SPEC", "script virtual WindowServer input events (e.g. click:X,Y;key:0x24)"},
    {"darwin-service-trace", NULL, "trace external Darwin Mach service lookups and RPCs"},
    {"shadow-share", "auto|dual|jit|off",
     "how the instance's engines share their translations: auto (the default) tries dual and falls back to jit"},
    {"no-translation-cache", NULL, "take and keep no translations between instances"},
    {"translation-cache-limit", "BYTES", "the most the kept translations of all programs may take (default: from the disk's room)"},
    {"shadow-unchecked", NULL, "check no page of translated code against the guest's writes"},
    {"seccomp-trace", NULL, "report each system call a seccomp filter of the guest's blocks"},
    {NULL, NULL, NULL},
};

enum {
    FN_GUARD_BYTES = 64 * 1024,
    FN_LOW_WINDOW = UINT64_C(1) << 32,
    FN_DARWIN_WINDOW_BITS = 36,
    FN_DARWIN_WINDOW_TAIL_BITS = 30, // ARM64 commpage nesting region
    FN_TRANSLATED_STACK_SIZE = 8 << 20,
    FN_DISPATCH_STACK_SIZE = 1 << 18,
    FN_SIGNAL_STACK_SIZE = 1 << 18,
};


typedef struct DarwinThread {
    AArch64ThreadState arch; // Must be first so AArch64ThreadState* == DarwinThread*.
    void *dispatch_stack;
    void *signal_stack;
    DarwinGuestThread thread;
    uint64_t robust_list_head;
    uint64_t set_tid;
    uint64_t clear_tid;
    uint64_t start_pc;
    // A fault left for the thread's safe point in a guest window (aarch64_shadow_defer_fault): the
    // host's signal and its syndrome, which say what Linux raises once the guest's address is known.
    int fault_host_signal;
    unsigned fault_esr;
    // A fault the guest cannot take, of a process that ends alone: it ends the process at the safe
    // point it was left for (safe_point).
    int fault_fatal;
    // Published by the creator after darwin_guest_thread_attach and thread-count update complete,
    // so fn_thread_start never enters guest code with tid=0 / unlinked task (e.g. Darwin workqueue
    // threads created under abi_lock rather than KSYS_LOCK_ALL).
    _Atomic int started;
    // Where the guest goes on after the system call the thread is in (a fork child's first thread
    // starts there).
    uint64_t syscall_pc;
    // The program execve installed, which the thread starts as its system call returns
    // (fixed_native_set_pending_exec), or a new process's first thread as it starts.
    int exec_pending;
    GuestAddress pending_sp, pending_entry;
    // The host thread is one this engine made (not the worker's first): once its guest thread
    // ended, it is joined and its storage goes (bury).
    int joinable;
    // Live only in a pthread started by fn_thread_start. Its original stack
    // belongs to libpthread, independently of the engine's dispatch stack.
    sigjmp_buf host_return;
    // An execve that moves the process to the successor (leave_engine): its call and how it ended.
    GuestSyscall moving_call;
    GuestSyscallResult moving_result;
    _Atomic uintptr_t host_mach_thread;
    struct DarwinThread *next_buried;
} DarwinThread;

// One guest process's part of the engine (refactor/22-single-process.md, section 15): its address
// space, the engine of it and the engine's host for it, and its threads. The worker's first process
// is `engine.root`; with guest processes in the host process, each other one has its own
// (fixed_native_process_new). A task finds its own through its memory (process_of), which a vfork
// child shares with its parent.
typedef struct FixedProcess {
    DarwinGuestSpace *space; // its memory (space->owner is this)
    DarwinGuestSpace own_space;
    GuestAbi macho_abi;
    AArch64ShadowSpace *shadow; // the engine of space->memory
    AArch64ShadowHost host;     // what the engine asks of this process's memory
    // A fixed-address program's low window outside core/mm (in the host's own memory only).
    uintptr_t reservation;
    size_t reservation_size;
    uintptr_t fixed_bias;
    unsigned fixed_window_bits;
    _Atomic unsigned threads; // its live threads
    DarwinThread *first;  // a process made here: its first thread, which core knows as its first task
    KernelProcess *process;
    GuestFdTable *files;  // a process made here: its descriptors and file state (darwin_guest.c's)
    KernelFiles *kernel_files;
    int moved;            // it goes on in the successor (fixed_native_set_successor)
} FixedProcess;

typedef struct {
    KernelVforkChild child;
    uint64_t tls, clear_tid, robust_list;
} DarwinInlineVfork;

// The engine's state of the host process: its lock, its settings, the CPU it shows, and the guest
// processes it runs.
//
// Locks. The guest processes' locks are core's (darwin_guest.c): the dispatcher
// takes what a system call's class needs, and a thread takes the SIGNAL class at a safe point
// (aarch64_shadow_kernel_lock), to start and to end. The engine's state, which all of the host
// process's guest processes share, is under `lock`, a leaf: a thread takes it after whatever
// kernel locks it holds and takes none while it holds it. The engine's host lock
// (AArch64ShadowHost.lock, lock_engine) is the read side of the process's `mm` and then `lock`.
static struct {
    FixedProcess root;
    pthread_mutex_t lock;
    // What a thread that waits for another's translation sleeps on (AArch64ShadowHost.wait): it
    // waits for `wakes` to change, under `wait_lock`, with the host lock let go.
    pthread_mutex_t wait_lock;
    pthread_cond_t translated;
    uint64_t wakes;
    // Dedicated condvar paired strictly with `lock` (never `wait_lock`) for thread rendezvous
    // (fixed_native_darwin_rendezvous), signaled by on_shadow_leave() whenever a thread leaves
    // translated code while waiters are present.
    pthread_cond_t rendezvous;
    uint32_t rendezvous_waiters;
    uint64_t syscalls; // atomically
    int diagnostic_fd, trace, seccomp_trace, active, watch_enabled;
    int darwin_image, threaded;
    dispatch_source_t memory_pressure_source;
    int forked_child;
    char exec_comm[64];
    // Guest processes in this host process (fixed_native_set_inprocess), or NULL.
    KernelInprocess *inprocess;
    // The engine spaces of guest processes that ended, closed, for the next ones (aarch64_shadow_close,
    // aarch64_shadow_rebind), and the threads that ended, to be joined (bury). Under `lock`.
    AArch64ShadowSpace **closed;
    size_t closed_count, closed_capacity;
    DarwinThread *buried;
    // The CPU the guest is shown and the instruction set it is held to (abi/isa_policy.h): the
    // baseline --cpu names, else the default one, as far as the translator carries the host's
    // features (fixed_native_choose_cpu); a restored process's, its snapshot's.
    GuestCpuModel cpu;
    GuestIsaPolicy isa;
    int cpu_chosen;
    PosixSnapshotLazyHost *lazy_host;
} engine;


// This engine's thread that runs `thread`, or NULL.
static DarwinThread *engine_thread(DarwinGuestThread *thread) {
    return thread ? (DarwinThread *)(void *)((char *)thread - offsetof(DarwinThread, thread)) : NULL;
}

// The engine's thread the calling host thread runs, or NULL.
static DarwinThread *running_thread(void) {
    return engine_thread(darwin_guest_thread_current());
}

// The engine of the programs this one does not run (fixed_native.h).
static const FixedNativeSuccessor *successor;

// The engine's part of the guest process whose memory `process` runs in.
static FixedProcess *process_of(const KernelProcess *process) {
    DarwinGuestSpace *space = (DarwinGuestSpace *)(void *)((char *)process->memory - offsetof(DarwinGuestSpace, memory));
    return space->owner ? space->owner : &engine.root;
}

// The space `space` is the root's, once the worker hands it over.
static FixedProcess *bind_space(DarwinGuestSpace *space) {
    if (!space->owner) {
        engine.root.space = space;
        space->owner = &engine.root;
    }
    return space->owner;
}

// The process of the thread the calling host thread runs, or the root's (a host thread of the worker's
// own, a signal handler on one).
static FixedProcess *running_process(void) {
    DarwinThread *thread = running_thread();
    return thread ? process_of(thread->thread.task.process) : &engine.root;
}

// ---- The engine's host lock (AArch64ShadowHost.lock) ---------------------------------------------
//
// The read side of `mm` of the process whose engine the thread works in, so that its address space
// stays as it is while the engine reads its code and sets its pages' protection, and then the
// engine's own lock. A thread whose kernel locks keep the address space as it is already
// (KERNEL_HELD_MEMORY: a system call's, a safe point's) takes `mm` no more: a read lock of `mm`
// after `files` would be out of order, and a second read lock may wait for a writer that waits for
// the first. What a thread took, it lets go of (held_mm), whatever it holds by then.

// The process whose engine a host thread works in outside its own process (the end of another), or
// NULL: the running thread's (running_process). The engine's protect calls name no space.
static _Thread_local FixedProcess *engine_process;
static _Thread_local KernelRwLock *held_mm;

static KernelRwLock *engine_mm(void) {
    const KernelTask *task = kernel_current;
    if (task && (task->locks_held & KERNEL_HELD_MEMORY)) return NULL;
    FixedProcess *self = engine_process ? engine_process : running_process();
    KernelProcess *process = self->process ? self->process : darwin_guest_process();
    return &(process->shared_locks ? process->shared_locks : &process->locks)->mm;
}

static _Thread_local int in_engine_lock;

static void lock_engine(void) {
    KernelRwLock *mm = engine_mm();
    if (mm) kernel_rwlock_read_lock(mm);
    pthread_mutex_lock(&engine.lock);
    in_engine_lock = 1;
    held_mm = mm;
}

static void unlock_engine(void) {
    KernelRwLock *mm = held_mm;
    held_mm = NULL;
    in_engine_lock = 0;
    pthread_mutex_unlock(&engine.lock);
    if (mm) kernel_rwlock_read_unlock(mm);
}

static int trylock_engine(void) {
    KernelRwLock *mm = engine_mm();
    if (mm && !kernel_rwlock_try_read_lock(mm)) return 0;
    if (pthread_mutex_trylock(&engine.lock)) {
        if (mm) kernel_rwlock_read_unlock(mm);
        return 0;
    }
    in_engine_lock = 1;
    held_mm = mm;
    return 1;
}

// Waits for another thread's translation with all of the host lock let go: a thread that keeps
// `mm` while it waits could hold up a writer that the translating thread, which takes `mm` again
// before it publishes, then waits behind.
static void wait_engine(void) {
    pthread_mutex_lock(&engine.wait_lock);
    uint64_t seen = engine.wakes;
    unlock_engine();
    while (engine.wakes == seen) pthread_cond_wait(&engine.translated, &engine.wait_lock);
    pthread_mutex_unlock(&engine.wait_lock);
    lock_engine();
}

static void wake_engine(void) {
    pthread_mutex_lock(&engine.wait_lock);
    ++engine.wakes;
    pthread_cond_broadcast(&engine.translated);
    pthread_mutex_unlock(&engine.wait_lock);
}

// The engine's lock alone, for what of its state reads no guest memory (a thread's attachment and
// end, the spaces of processes that ended): the address space may be one whose `mm` the thread holds
// for writing (a process it makes or lets go of under that process's ALL class).
static void lock_engine_state(void) {
    pthread_mutex_lock(&engine.lock);
    in_engine_lock = 1;
}
static void unlock_engine_state(void) {
    in_engine_lock = 0;
    pthread_mutex_unlock(&engine.lock);
}

// The engine's locks made new in the child of a host fork, where only the forking thread goes on:
// the forking thread holds the address space for writing, so no thread held them.
static void engine_locks_init(void) {
    memset(&engine.lock, 0, sizeof(engine.lock));
    memset(&engine.wait_lock, 0, sizeof(engine.wait_lock));
    memset(&engine.translated, 0, sizeof(engine.translated));
    memset(&engine.rendezvous, 0, sizeof(engine.rendezvous));
    pthread_mutexattr_t attributes;
    pthread_mutexattr_init(&attributes);
    // The threaded tier enters twice even for short system calls. Forced handoff to
    // a sleeping waiter can dominate the call. Limit this experiment to embedded workers.
    if (!engine.threaded || darwin_host_abilities()->owns_process)
        pthread_mutexattr_setpolicy_np(&attributes, PTHREAD_MUTEX_POLICY_FAIRSHARE_NP);
    pthread_mutex_init(&engine.lock, &attributes);
    pthread_mutexattr_destroy(&attributes);
    pthread_mutex_init(&engine.wait_lock, NULL);
    pthread_cond_init(&engine.translated, NULL);
    engine.wakes = 0;
    pthread_cond_init(&engine.rendezvous, NULL);
    engine.rendezvous_waiters = 0;
}

void fixed_native_before_fork(void) {
    pthread_mutex_lock(&engine.lock);
    pthread_mutex_lock(&engine.wait_lock);
}

void fixed_native_after_fork(int in_child) {
    if (in_child) {
        engine_locks_init();
    } else {
        pthread_mutex_unlock(&engine.wait_lock);
        pthread_mutex_unlock(&engine.lock);
    }
}

// Whether the guest process of `process` ends alone (core/task/inprocess.h): one of the host process's
// other than the root.
static int ends_alone(const KernelProcess *process) {
    return engine.inprocess && process_of(process) != &engine.root;
}

static int host_permissions(unsigned guest) {
    return (guest & (GUEST_READ | GUEST_EXEC) ? PROT_READ : 0) |
           (guest & GUEST_WRITE ? PROT_WRITE : 0);
}

static int compare_regions(const void *left, const void *right) {
    uint64_t a = ((const GuestRegion *)left)->start.value, b = ((const GuestRegion *)right)->start.value;
    return (a > b) - (a < b);
}

static void copy_segment(void *destination, const void *source, size_t size, size_t page) {
    size_t complete = size & ~(page - 1);
    if (size >= (1 << 20) && !(((uintptr_t)destination | (uintptr_t)source) & (page - 1)) &&
        mach_vm_copy(mach_task_self(), (uintptr_t)source, complete, (uintptr_t)destination) == KERN_SUCCESS) {
        destination = (unsigned char *)destination + complete;
        source = (const unsigned char *)source + complete;
        size -= complete;
    }
    memcpy(destination, source, size);
}

// Segment `i` of `image` into its pages from guest address `guest` (its first page; readable,
// writable and zeroed): the file's own pages mapped privately where `direct` says the loader may
// (kernel_image_direct; host_file -1 for no), the rest of the last of them zeroed where the segment's
// memory goes on, as Linux's loader maps an ELF file; else, or where the map fails, its bytes copied
// in. (The loader's guest addresses are the host's but in a guest window: darwin_space_map.)
static void fill_segment(DarwinGuestSpace *space, uint64_t guest, const ElfImage *image, size_t i, const KernelImageFile *file,
                         const KernelImageDirect *direct, size_t page) {
    const struct ElfFileSegment *segment = &image->file_segments[i];
    if (!segment->size) return;
    unsigned char *pages = darwin_space_at(space, guest);
    uint64_t mask = page - 1, delta = image->regions[i].start.value & mask;
    if (direct->host_file >= 0) {
        KernelImageSegment pages_of;
        kernel_image_segment(image, i, page, &pages_of);
        size_t size = (size_t)((pages_of.bytes + mask) & ~mask);
        if (darwin_space_map(space, (void *)(uintptr_t)guest, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED,
                             (int)direct->host_file, (off_t)(direct->at + pages_of.offset)) != MAP_FAILED) {
            uint64_t end = pages_of.bytes;
            if (pages_of.end > pages_of.address + end && (end & mask))
                memset(darwin_space_at(space, guest + end), 0, (size_t)(page - (end & mask)));
            return;
        }
        // The zeroed pages again, which the failed map may have taken, for the copy.
        darwin_space_map(space, (void *)(uintptr_t)guest, size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        // Subpage mappings replace the backing pointer, not just the bytes at that pointer.
        if (space->kind == DARWIN_SPACE_SUBPAGES) {
            const unsigned char *bytes = file->bytes->data;
            if (segment->offset >= delta && (segment->offset & mask) == delta)
                guest_memory_write(&space->memory, guest, bytes + (segment->offset - delta), segment->size + delta);
            else
                guest_memory_write(&space->memory, guest + delta, bytes + segment->offset, segment->size);
            return;
        }
    }
    const unsigned char *bytes = file->bytes->data;
    if (segment->offset >= delta && (segment->offset & mask) == delta)
        copy_segment(pages, bytes + (segment->offset - delta), segment->size + delta, page);
    else
        copy_segment(pages + delta, bytes + segment->offset, segment->size, page);
}

// Maps guest pages for `self`: delegates to darwin_space_map, except when the Darwin 64 GiB
// redirected low window is active in the host's own memory (self->fixed_window_bits != 0), where
// identity-mapped allocations (images, stack) must be placed above the redirected window.
static void *map_guest_pages(FixedProcess *self, void *hint, size_t size, int protection, int flags, int fd,
                             off_t offset) {
    if (!self->fixed_window_bits || (flags & MAP_FIXED))
        return darwin_space_map(self->space, hint, size, protection, flags, fd, offset);
    mach_vm_address_t address = (uintptr_t)hint >= self->reservation_size ? (uintptr_t)hint : self->reservation_size;
    if (mach_vm_map(mach_task_self(), &address, size, 0, VM_FLAGS_ANYWHERE, MEMORY_OBJECT_NULL, 0,
                    FALSE, VM_PROT_NONE, VM_PROT_ALL, VM_INHERIT_COPY) != KERN_SUCCESS) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    if (address < self->reservation_size) {
        mach_vm_deallocate(mach_task_self(), address, size);
        errno = ENOMEM;
        return MAP_FAILED;
    }
    void *mapped = mmap((void *)(uintptr_t)address, size, protection, flags | MAP_FIXED, fd, offset);
    if (mapped == MAP_FAILED) {
        int error = errno;
        mach_vm_deallocate(mach_task_self(), address, size);
        errno = error;
    }
    return mapped;
}

static int unmap_guest_pages(FixedProcess *self, void *address, size_t size) {
    if (!self->fixed_window_bits || (uintptr_t)address - self->reservation >= self->reservation_size)
        return darwin_space_unmap(self->space, address, size);
    return mmap(address, size, PROT_NONE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED ? -1 : 0;
}

// Loads position-independent `image` from `file` anywhere, or, `fixed`, a fixed one where it says
// (a guest window's, which holds its addresses): its file's own pages where the loader may map them
// (core/task/image.h, kernel_image_direct), else the instance's copy of it mapped copy-on-write
// where there is one (kernel_image_acquire), else its segments copied in. Fills in `regions` with
// its pages and *bias with its load bias.
static const char *load_interpreter_segments(FixedProcess *self, const ElfImage *image,
                                             const KernelImageFile *file, size_t page, GuestRegion *regions,
                                             uint64_t *bias, int fixed, uint64_t hint) {
    DarwinGuestSpace *space = self->space;
    GuestMemory *memory = &space->memory;
    uint64_t mask = page - 1;
    uint64_t bottom = UINT64_MAX, top = 0;
    for (size_t i = 0; i < image->region_count; ++i) {
        GuestRegion seg = image->regions[i];
        uint64_t end = seg.start.value + seg.size;
        if (end > UINT64_MAX - mask) return "interpreter segment overflows";
        uint64_t start = seg.start.value & ~mask;
        end = (end + mask) & ~mask;
        if (i && top > start) return "interpreter segments overlap at page granularity";
        if (start < bottom) bottom = start;
        top = end;
        regions[i] = (GuestRegion){.start = {start}, .size = end - start, .permissions = seg.permissions};
    }
    if (top <= bottom) return "invalid interpreter segment range";
    // `storage` is the guest's address, `host` where the host has it.
    void *want = fixed ? (void *)(uintptr_t)bottom : (hint ? (void *)(uintptr_t)hint : NULL);
    unsigned char *storage = map_guest_pages(self, want, top - bottom, PROT_NONE,
                                             MAP_PRIVATE | MAP_ANON | (fixed ? MAP_FIXED : 0), -1, 0);
    if (storage == MAP_FAILED) return "cannot reserve interpreter backing";
    if ((uintptr_t)storage < bottom || (fixed && (uintptr_t)storage != bottom)) {
        unmap_guest_pages(self, storage, top - bottom);
        return "interpreter image cannot be placed at usable address";
    }
    uint64_t load_bias = (uintptr_t)storage - bottom;
    struct Instance *instance = darwin_guest_process()->instance;
    KernelImageDirect direct;
    int64_t handle;
    KernelObjectId object = {0};
    if (!kernel_image_direct(memory, instance, file, image, page, &direct)) object = direct.object;
    int shared = direct.host_file < 0 && !kernel_image_acquire(memory, instance, file, image, &handle, &object);
    if (shared) {
        void *view = map_guest_pages(self, storage, top - bottom, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED,
                                     (int)handle, 0);
        host_memory_close(handle);
        if (view == MAP_FAILED) {
            kernel_objects_unlisted(memory, object);
            object = (KernelObjectId){0};
            shared = 0;
            // The reservation again, which the failed map may have taken.
            if (map_guest_pages(self, storage, top - bottom, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) ==
                MAP_FAILED)
                return "cannot reserve interpreter backing";
        }
    }
    // The pages between segments are not the guest's.
    uint64_t previous_end = bottom;
    for (size_t i = 0; shared && i < image->region_count; ++i) {
        if (regions[i].start.value > previous_end &&
            darwin_space_protect(space, load_bias + previous_end, regions[i].start.value - previous_end, PROT_NONE)) {
            unmap_guest_pages(self, storage, top - bottom);
            kernel_objects_unlisted(memory, object);
            return "cannot protect the gap between interpreter segments";
        }
        previous_end = regions[i].start.value + regions[i].size;
    }
    for (size_t i = 0; i < image->region_count; ++i) {
        GuestRegion *region = &regions[i];
        uint64_t guest = load_bias + region->start.value;
        // The regions name the image where the instance does (the direct way's, or its copy's).
        if (kernel_object_valid(object)) {
            region->object = object;
            region->offset = region->start.value - bottom;
        }
        if (!shared && darwin_space_protect(space, guest, region->size, PROT_READ | PROT_WRITE)) {
            unmap_guest_pages(self, storage, top - bottom);
            if (kernel_object_valid(object)) kernel_objects_unlisted(memory, object);
            return "cannot prepare interpreter segment";
        }
        if (!shared) fill_segment(space, guest, image, i, file, &direct, page);
        if (darwin_space_protect(space, guest, region->size, host_permissions(region->permissions))) {
            unmap_guest_pages(self, storage, top - bottom);
            if (kernel_object_valid(object)) kernel_objects_unlisted(memory, object);
            return "cannot protect interpreter segment";
        }
        region->start.value += load_bias;
    }
    *bias = load_bias;
    return NULL;
}

static void map_darwin_commpage(DarwinGuestSpace *space) {
    if (!engine.darwin_image || !darwin_space_window(space)) return;
    GuestMemory *memory = &space->memory;
    size_t page = memory->page_size;
    if (page != FN_PAGE_SIZE) return;
    static const uint64_t commpage_pages[] = {
        UINT64_C(0x0000000fffff4000),
        UINT64_C(0x0000000fffff8000),
        UINT64_C(0x0000000fffffc000),
    };
    MmSpace mm = darwin_space_mm(space);
    for (size_t cp = 0; cp < sizeof(commpage_pages) / sizeof(commpage_pages[0]); ++cp) {
        uint64_t commpage_addr = commpage_pages[cp];
        unsigned char buf[FN_PAGE_SIZE];
        mach_vm_size_t out_size = 0;
        if (mach_vm_read_overwrite(mach_task_self(), commpage_addr, page,
                                   (mach_vm_address_t)(uintptr_t)buf, &out_size) != KERN_SUCCESS ||
            out_size != page)
            continue;
        if (darwin_space_map(space, (void *)(uintptr_t)commpage_addr, page, PROT_READ | PROT_WRITE,
                             MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) != MAP_FAILED) {
            void *dst = darwin_space_at(space, commpage_addr);
            if (dst) memcpy(dst, buf, page);
            (void)mm.host->protect(&mm, commpage_addr, page, GUEST_READ);
            (void)mm_record_map(memory, commpage_addr, page, GUEST_READ | GUEST_ANONYMOUS | GUEST_PERMANENT);
        }
    }
}

// Mach-O uses libsystem's signal trampoline, including for signals delivered
// between translated instructions. Keep the interrupted red zone intact. All
// pointers in these records are guest addresses, never host stack pointers.
typedef struct {
    ucontext_t context;
    siginfo_t info;
    _STRUCT_MCONTEXT64 machine;
} DarwinSignalFrame;

static int darwin_signal_frame(const GuestMemory *memory, GuestContext *regs, const KernelSignalDelivery *d) {
    enum { RED_ZONE = 128, UC_FLAVOR = 30 };
    uint64_t top = d->stack ? d->stack : regs->sp;
    if (!d->action.restorer || top < sizeof(DarwinSignalFrame) + RED_ZONE) return -LINUX_EFAULT;
    uint64_t sp = (top - RED_ZONE - sizeof(DarwinSignalFrame)) & ~UINT64_C(15);
    if (sp < d->stack_base) return -LINUX_EFAULT;
    DarwinSignalFrame frame = {0};
    ucontext_t *uc = &frame.context;
    uc->uc_sigmask = (sigset_t)kernel_darwin_signal_mask(d->saved_mask, 1);
    uc->uc_onstack = !!(d->altstack.ss_flags & LINUX_SS_ONSTACK);
    uc->uc_stack.ss_sp = (void *)(uintptr_t)d->altstack.ss_sp;
    uc->uc_stack.ss_size = d->altstack.ss_size;
    uc->uc_stack.ss_flags = d->altstack.ss_size ? uc->uc_onstack : SS_DISABLE;
    uc->uc_mcsize = sizeof(frame.machine);
    uc->uc_mcontext = (mcontext_t)(uintptr_t)(sp + offsetof(DarwinSignalFrame, machine));
    uint64_t bit = kernel_darwin_signal_mask(UINT64_C(1) << (d->signal - 1), 1);
    if (!bit) return -LINUX_EINVAL;
    frame.info.si_signo = __builtin_ctzll(bit) + 1;
    frame.info.si_code = d->info.ssi_code == LINUX_SI_USER || d->info.ssi_code == LINUX_SI_TKILL
                             ? SI_USER : d->info.ssi_code;
    frame.info.si_pid = d->info.ssi_pid;
    frame.info.si_uid = d->info.ssi_uid;
    frame.info.si_status = d->info.ssi_status;
    if (frame.info.si_signo == SIGCHLD && (frame.info.si_code == CLD_KILLED || frame.info.si_code == CLD_DUMPED))
        frame.info.si_status = kernel_darwin_wait_status(frame.info.si_status);
    frame.info.si_addr = (void *)(uintptr_t)d->info.ssi_addr;
    _STRUCT_ARM_THREAD_STATE64 *ss = &frame.machine.__ss;
    memcpy(ss->__x, regs->x, sizeof(ss->__x));
    ss->__fp = regs->x[29];
    ss->__lr = regs->x[30];
    ss->__sp = regs->sp;
    ss->__pc = regs->pc;
    ss->__cpsr = (uint32_t)regs->pstate;
    frame.machine.__es.__far = d->info.ssi_addr;
    frame.machine.__es.__esr = (uint32_t)d->fault_esr;
    frame.machine.__ns.__fpsr = regs->fpsr;
    frame.machine.__ns.__fpcr = regs->fpcr;
    if (regs->v) memcpy(frame.machine.__ns.__v, regs->v, sizeof(frame.machine.__ns.__v));
    if (guest_copy_out(memory, sp, &frame, sizeof(frame))) return -LINUX_EFAULT;
    regs->sp = sp;
    regs->pc = d->action.restorer;
    regs->x[0] = d->action.handler;
    regs->x[1] = UC_FLAVOR;
    regs->x[2] = frame.info.si_signo;
    regs->x[3] = sp + offsetof(DarwinSignalFrame, info);
    regs->x[4] = sp + offsetof(DarwinSignalFrame, context);
    regs->x[5] = 0;
    return 0;
}

// sigreturn takes a pointer to the saved ucontext. Read the complete guest
// state before committing any of it, and restore only the guest's NZCV bits.
static int darwin_sigreturn(KernelTask *task, AArch64ThreadState *arch, uint64_t *pc) {
    const GuestMemory *memory = task->process->memory;
    ucontext_t uc;
    _STRUCT_MCONTEXT64 mc;
    if (guest_copy_in(memory, arch->saved_x[0], &uc, sizeof(uc)) ||
        uc.uc_mcsize != sizeof(mc) ||
        guest_copy_in(memory, (uintptr_t)uc.uc_mcontext, &mc, sizeof(mc))) return -LINUX_EFAULT;
    const _STRUCT_ARM_THREAD_STATE64 *ss = &mc.__ss;
    if (ss->__pc & 3) return -LINUX_EINVAL;
    GuestContext regs = {.pc = ss->__pc, .sp = ss->__sp, .pstate = ss->__cpsr & 0xf0000000u,
                         .fpsr = mc.__ns.__fpsr, .fpcr = mc.__ns.__fpcr, .v = arch->saved_v};
    memcpy(regs.x, ss->__x, sizeof(ss->__x));
    regs.x[29] = ss->__fp;
    regs.x[30] = ss->__lr;
    memcpy(regs.v, mc.__ns.__v, sizeof(mc.__ns.__v));
    kernel_signal_swap_mask(task, kernel_darwin_signal_mask(uc.uc_sigmask, 0));
    *pc = aarch64_shadow_load_context(arch, &regs);
    return 0;
}

static void select_signal_abi(FixedProcess *self, KernelProcess *process) {
    if (!process || process->machine != GUEST_AARCH64) return;
    if (engine.darwin_image) {
        self->macho_abi = guest_abi_aarch64;
        self->macho_abi.signal_frame_push = darwin_signal_frame;
        process->abi = &self->macho_abi;
    } else {
        process->abi = &guest_abi_aarch64;
    }
}

static const char *install_program_impl(DarwinGuestSpace *space, KernelProcess *process, const KernelProgram *image,
                                        const ElfImage *program, const KernelImageFile *program_file,
                                        const ElfImage *interpreter, const KernelImageFile *interpreter_file,
                                        const char *path, size_t argc, char **argv, size_t envc, char **envp,
                                        GuestAddress *sp, GuestAddress *entry) {
    // HV execs may load different address spaces concurrently. Keep their loader
    // state local instead of rebinding the shadow engine's root process.
    FixedProcess hv_loader;
    FixedProcess *self;
    if (process || space->kind == DARWIN_SPACE_SUBPAGES) {
        hv_loader = (FixedProcess){.space = space, .process = process};
        self = &hv_loader;
    } else {
        self = bind_space(space);
    }
    if (!process) process = self->process ? self->process : darwin_guest_process();
    GuestMemory *memory = &space->memory;
    if (self != &hv_loader) {
        engine.darwin_image = image ? image->darwin_macho : 0;
        select_signal_abi(self, process);
    }
    kernel_darwin_set_platform_code(process, DARWIN_PLATFORM_CODE_UNKNOWN);
    kernel_darwin_kevent_proc_reset(process);
    kernel_darwin_workqueue_proc_reset(process);
    const DarwinHost *mach = darwin_guest_mach_host();
    if (mach) kernel_darwin_reset(&process->darwin, mach, engine.darwin_image);
    if (image && image->darwin_signer_verified) {
        memcpy(process->darwin.executable_signer, image->darwin_signer, sizeof(process->darwin.executable_signer));
        process->darwin.executable_signer_verified = 1;
    }
    if (image && engine.darwin_image)
        memcpy(process->darwin.executable_uuid, image->darwin_executable.uuid,
               sizeof(image->darwin_executable.uuid));
    size_t page = memory->page_size;
    if (space->kind != DARWIN_SPACE_SUBPAGES && page != FN_PAGE_SIZE) return "fixed native engine requires 16 KiB guest pages";
    // Without a window a program goes in the host's own memory, but a position-independent one of a
    // process that can be snapshotted: in the checkpoint reservation, where a snapshot can take it
    // (a fixed-address one's addresses are low, where macOS keeps its own).
    darwin_space_fit(space, program->fixed);
    if (engine.darwin_image && space->kind == DARWIN_SPACE_CHUNKED) {
        // 64-bit Darwin Mach-O binaries reserve [0, 4 GiB) as __PAGEZERO; keep kernel placements
        // strictly above 4 GiB while staying within xzone_malloc's expected low-VA range.
        space->arena_low = UINT64_C(0x100000000);
        space->arena_end = UINT64_C(0x400000000);
    } else {
        space->arena_low = 0;
        space->arena_end = 0;
    }
    uint64_t mask = page - 1;
    size_t count = program->region_count + interpreter->region_count;
    GuestRegion *regions = calloc(count + 2, sizeof(*regions));
    if (!regions) return "cannot allocate ELF region table";

    ElfImage prog_view = *program;
    uint64_t img_start = 0, img_end = 0;
    if (program->fixed && !darwin_space_managed(space)) {
        uint64_t bottom = UINT64_MAX, top = 0;
        for (size_t i = 0; i < program->region_count; ++i) {
            GuestRegion seg = program->regions[i];
            uint64_t end = seg.start.value + seg.size;
            if (end > UINT64_MAX - mask) { free(regions); return "ELF segment page range overflows"; }
            uint64_t start = seg.start.value & ~mask;
            end = (end + mask) & ~mask;
            if (i && top > start) { free(regions); return "ELF segments overlap at worker page granularity"; }
            if (start < bottom) bottom = start;
            top = end;
            regions[i] = (GuestRegion){.start = {start}, .size = end - start, .permissions = seg.permissions};
        }
        if (top <= bottom || top > FN_LOW_WINDOW) {
            free(regions);
            return "unsupported fixed ELF address range";
        }

        size_t reserve_size = (size_t)(FN_GUARD_BYTES + FN_LOW_WINDOW + FN_GUARD_BYTES);
        unsigned char *reservation = mmap(NULL, reserve_size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (reservation == MAP_FAILED) {
            free(regions);
            return "cannot reserve 4 GiB low-address guest window";
        }
        uintptr_t fixed_bias = (uintptr_t)reservation + FN_GUARD_BYTES;
        // The file's own pages where the loader may map them; the regions name no image here (no
        // instance), as a fixed image's never have.
        KernelImageDirect direct;
        kernel_image_direct(memory, NULL, program_file, program, page, &direct);
        for (size_t i = 0; i < program->region_count; ++i) {
            GuestRegion *region = &regions[i];
            unsigned char *page_bytes = (unsigned char *)(fixed_bias + region->start.value);
            if (mprotect(page_bytes, region->size, PROT_READ | PROT_WRITE)) {
                munmap(reservation, reserve_size);
                free(regions);
                return "cannot prepare fixed ELF segment";
            }
            fill_segment(space, (uintptr_t)page_bytes, program, i, program_file, &direct, page);
            if (mprotect(page_bytes, region->size, host_permissions(region->permissions))) {
                munmap(reservation, reserve_size);
                free(regions);
                return "cannot protect fixed ELF segment";
            }
        }

        self->reservation = (uintptr_t)reservation;
        self->reservation_size = reserve_size;
        self->fixed_bias = fixed_bias;
        self->fixed_window_bits = 0;
        memory->fixed_start = regions[0].start.value;
        GuestRegion last = regions[program->region_count - 1];
        memory->fixed_end = last.start.value + last.size;
        memory->fixed_backing = (unsigned char *)(fixed_bias + memory->fixed_start);
        img_start = memory->fixed_start;
        img_end = memory->fixed_end;
    } else {
        if (engine.darwin_image && !darwin_space_managed(space)) {
            const size_t size = (UINT64_C(1) << FN_DARWIN_WINDOW_BITS) -
                                (UINT64_C(1) << FN_DARWIN_WINDOW_TAIL_BITS);
            mach_vm_address_t address = UINT64_C(512) << 30;
            if (mach_vm_map(mach_task_self(), &address, size, 0, VM_FLAGS_ANYWHERE, MEMORY_OBJECT_NULL, 0,
                            FALSE, VM_PROT_NONE, VM_PROT_ALL, VM_INHERIT_COPY) != KERN_SUCCESS) {
                free(regions);
                return "cannot reserve guest fixed-address window";
            }
            unsigned char *backing = (unsigned char *)(uintptr_t)address;
            self->reservation = (uintptr_t)backing;
            self->reservation_size = size;
            self->fixed_bias = (uintptr_t)backing;
            self->fixed_window_bits = FN_DARWIN_WINDOW_BITS;
            memory->fixed_start = 0;
            memory->fixed_end = size;
            memory->fixed_backing = backing;
        } else {
            self->reservation = 0;
            self->reservation_size = 0;
            self->fixed_bias = 0;
            self->fixed_window_bits = 0;
            memory->fixed_start = 0;
            memory->fixed_end = 0;
            memory->fixed_backing = NULL;
        }
        uint64_t prog_bias = 0;
        uint64_t prog_hint = 0;
        if (!program->fixed) {
            if (space->kind == DARWIN_SPACE_SUBPAGES && process && process->machine == GUEST_X86_64)
                prog_hint = space->arena;
            else if (darwin_space_identity(space) || (space->kind == DARWIN_SPACE_CHUNKED && space->snapshots))
                prog_hint = MM_ARENA_PROGRAMS;
        }
        const char *err = load_interpreter_segments(self, program, program_file, page, regions, &prog_bias,
                                                    program->fixed, prog_hint);
        if (err) { free(regions); return err; }
        prog_view.entry.value += prog_bias;
        prog_view.phdr.value += prog_bias;
        img_start = regions[0].start.value;
        GuestRegion last = regions[program->region_count - 1];
        img_end = last.start.value + last.size;
    }
    memory->regions_indexed = 0;
    memory->regions = regions;
    memory->region_count = count;

    uint64_t loader_bias = 0;
    int has_interpreter = interpreter_file && interpreter_file->bytes && interpreter_file->bytes->data;
    if (has_interpreter) {
        const char *err = load_interpreter_segments(self, interpreter, interpreter_file, page,
                                                    regions + program->region_count, &loader_bias, 0, 0);
        if (err) return err;
    }

    GuestAddress vdso_addr = {0};
    process->vdso_sigreturn = 0;
    unsigned char *vdso_guest = (engine.darwin_image ||
                                 (process->machine != GUEST_AARCH64 && process->machine != GUEST_X86_64))
                                    ? MAP_FAILED
                                    : map_guest_pages(self, NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (vdso_guest != MAP_FAILED) {
        unsigned char *vdso_page = darwin_space_at(space, (uintptr_t)vdso_guest);
        uint32_t vdso_trap = process->machine == GUEST_AARCH64 ? 0xd4000001u : (uint32_t)GUEST_VDSO_X86_SYSCALL;
        if (guest_vdso_build(vdso_page, page, process->machine, vdso_trap) == 0) {
            if (process->machine == GUEST_AARCH64) {
                uint64_t freq = 0, cnt = 0;
                __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
                struct timespec mono_ts = {0}, rt_ts = {0};
                clock_gettime(CLOCK_UPTIME_RAW, &mono_ts);
                __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(cnt));
                clock_gettime(CLOCK_REALTIME, &rt_ts);
                uint64_t mono_ns = (uint64_t)mono_ts.tv_sec * UINT64_C(1000000000) + (uint64_t)mono_ts.tv_nsec;
                uint64_t rt_ns = (uint64_t)rt_ts.tv_sec * UINT64_C(1000000000) + (uint64_t)rt_ts.tv_nsec;
                guest_vdso_set_clock(vdso_page, freq, cnt, mono_ns, rt_ns);
            }
            darwin_space_protect(space, (uintptr_t)vdso_guest, page, PROT_READ);
            vdso_addr.value = (uintptr_t)vdso_guest;
            if (process->machine == GUEST_AARCH64)
                process->vdso_sigreturn = guest_vdso_arm64_sigreturn(vdso_addr).value;
            regions[count] = (GuestRegion){.start = vdso_addr, .size = page, .permissions = GUEST_READ | GUEST_EXEC};
            memory->region_count = count + 1;
        } else {
            unmap_guest_pages(self, vdso_guest, page);
        }
    }

    unsigned char *stack = map_guest_pages(self, NULL, page + FN_TRANSLATED_STACK_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (stack == MAP_FAILED ||
        darwin_space_protect(space, (uintptr_t)stack + page, FN_TRANSLATED_STACK_SIZE, PROT_READ | PROT_WRITE))
        return "cannot allocate guest stack";
    stack += page;
    memory->stack = (GuestRegion){.start = {(uintptr_t)stack}, .size = FN_TRANSLATED_STACK_SIZE, .permissions = GUEST_READ | GUEST_WRITE};
    // Where core/mm keeps the memory, its guard page is a mapping it knows of: nothing is placed over
    // it, and a snapshot has it.
    if (darwin_space_managed(space)) {
        memory->regions_indexed = 0;
        regions[memory->region_count++] = (GuestRegion){.start = {(uintptr_t)stack - page}, .size = page,
                                                       .permissions = GUEST_ANONYMOUS};
        qsort(regions, memory->region_count, sizeof(*regions), compare_regions);
        if (!engine.darwin_image &&
            (kernel_image_mappings(memory, program_file, program, prog_view.entry.value - program->entry.value) ||
             (has_interpreter && kernel_image_mappings(memory, interpreter_file, interpreter, loader_bias))))
            return "cannot record ELF file mappings";
    }
    map_darwin_commpage(space);
    uint64_t random[4];
    arc4random_buf(random, sizeof(random));
    uint64_t boot_salt[2] = {0};
    if (image && engine.darwin_image && image->darwin_executable.has_cdhash) {
        arc4random_buf(boot_salt, sizeof(boot_salt));
        KernelProcessTable *table = kernel_cred_table(process);
        if (table) kernel_ptable_darwin_boot_salt(table, boot_salt);
    }
    // The guest is shown the CPU the translator's ID registers also show.
    if (!engine.cpu_chosen) {
        GuestCpuBaseline baseline = guest_cpu_default_baseline(GUEST_AARCH64);
        if (guest_isa_choose(&aarch64_isa_translator, baseline, &engine.cpu, &engine.isa, NULL))
            return "cannot read the host CPU's features";
        engine.cpu_chosen = 1;
    }
    if (engine.darwin_image) {
        engine.isa.enforced = 0;
        engine.cpu.baseline = GUEST_CPU_HOST;
    }
    GuestCpuAux cpu_aux;
    if (process->machine == GUEST_AARCH64) {
        guest_cpu_auxv(&engine.cpu, &cpu_aux);
    } else if (process->machine == GUEST_X86_64) {
        const GuestCpuModel *shown = darwin_guest_cpu();
        GuestCpuModel x86_cpu;
        if (shown && shown->machine == GUEST_X86_64)
            guest_cpu_auxv(shown, &cpu_aux);
        else if (!guest_cpu_model_init(&x86_cpu, GUEST_X86_64, (int)guest_cpu_default_baseline(GUEST_X86_64), NULL, NULL))
            guest_cpu_auxv(&x86_cpu, &cpu_aux);
        else
            memset(&cpu_aux, 0, sizeof(cpu_aux));
    } else {
        memset(&cpu_aux, 0, sizeof(cpu_aux));
    }
    unsigned char *stack_host = darwin_space_at(space, (uintptr_t)stack);
    int stack_error = (image && engine.darwin_image)
        ? darwin_macho_stack(memory->stack, stack_host, prog_view.phdr.value, has_interpreter,
                             path, argc, argv, envc, envp, page, random,
                             &image->darwin_executable, boot_salt, sp)
        : guest_initial_stack(&prog_view, memory, stack_host,
                              (GuestAddress){loader_bias}, vdso_addr,
                              &cpu_aux, (const unsigned char *)random,
                              path, argc, argv, envc, envp, sp);
    if (stack_error) return "guest arguments exceed stack capacity";
    *entry = has_interpreter ? (GuestAddress){interpreter->entry.value + loader_bias} : prog_view.entry;
    if (image) {
        const DarwinExecutable *signature = &image->darwin_executable;
        uint32_t entitlement_size = image->darwin_platform_exec ? signature->der_entitlements_size : 0;
        const void *entitlements = entitlement_size ? image->exec.contents.data + signature->der_entitlements_offset : NULL;
        uint32_t xml_size = image->darwin_platform_exec ? signature->xml_entitlements_size : 0;
        const void *xml_entitlements = xml_size ? image->exec.contents.data + signature->xml_entitlements_offset : NULL;
        kernel_ptable_finish_darwin_exec(kernel_cred_table(process), process->pid, image->exec.darwin_release_policy,
                                         entitlements, entitlement_size,
                                         xml_entitlements, xml_size,
                                         signature->has_cdhash ? signature->cdhash : NULL,
                                         signature->identity[0] ? signature->identity : NULL,
                                         signature->team_id[0] ? signature->team_id : NULL,
                                         image->darwin_identity_verified, signature->build_platform);
        if (engine.darwin_image) {
            process->darwin.storage_folders = image->darwin_storage_folders;
            if (image->darwin_platform_exec)
                kernel_darwin_set_platform_code(process, DARWIN_PLATFORM_CODE_EXEC);
            kernel_ptable_darwin_responsibility_on_exec(kernel_cred_table(process), process->pid, 0);
        }
        if (path && *path) {
            const char *base = strrchr(path, '/');
            snprintf(engine.exec_comm, sizeof(engine.exec_comm), "%s", base ? base + 1 : path);
        }
        const char *trace_proc = getenv("ELFRUN_TRACE_PROC");
        if (trace_proc && *trace_proc && path && strstr(path, trace_proc)) engine.trace = 1;
        if (engine.darwin_image && engine.trace)
            dprintf(engine.diagnostic_fd, "elfrun Mach-O path=%s worker=%d header=%#llx dyld_bias=%#llx entry=%#llx\n",
                    path, getpid(), (unsigned long long)prog_view.phdr.value, (unsigned long long)loader_bias,
                    (unsigned long long)entry->value);
    }
    darwin_guest_process_image(process, img_start, img_end - img_start, img_end);
    return NULL;
}

const char *fixed_native_install(DarwinGuestSpace *space, KernelProcess *process, const ElfImage *program,
                                 const KernelImageFile *program_file,
                                 const ElfImage *interpreter, const KernelImageFile *interpreter_file,
                                 const char *path, size_t argc, char **argv, size_t envc, char **envp,
                                 GuestAddress *sp, GuestAddress *entry) {
    return install_program_impl(space, process, NULL, program, program_file, interpreter, interpreter_file,
                                path, argc, argv, envc, envp, sp, entry);
}

const char *fixed_native_install_program(DarwinGuestSpace *space, KernelProgram *image,
                                         GuestAddress *sp, GuestAddress *entry) {
    if (image->image.machine == GUEST_AARCH32) {
        if (!successor) return "this engine runs no 32-bit ARM program";
        FixedProcess *self = bind_space(space);
        if (darwin_space_become_subpages(space)) return "no memory for a 32-bit ARM program's address space";
        self->moved = 1;
        return successor->install(space, self->process ? self->process : darwin_guest_process(), image, sp, entry);
    }
    KernelImageFile program_file = kernel_program_image(image);
    KernelImageFile interpreter_file = kernel_program_interpreter_image(image);
    return install_program_impl(space, NULL, image, &image->image, &program_file, &image->interpreter,
                                image->interpreter_contents.data ? &interpreter_file : NULL,
                                image->exec.path, image->exec.argc, image->exec.argv,
                                image->exec.envc, image->exec.envp, sp, entry);
}

int64_t fixed_native_console_write(const void *buffer, size_t length) {
    ssize_t written = write(engine.diagnostic_fd, buffer, length);
    return written < 0 ? -darwin_linux_errno(errno) : written;
}

const char *fixed_native_choose_cpu(const char *name) {
    int baseline = name ? guest_cpu_baseline_parse(GUEST_AARCH64, name) : (int)guest_cpu_default_baseline(GUEST_AARCH64);
    if (baseline < 0) return "--cpu names no AArch64 CPU baseline";
    const char *error = guest_isa_choose(&aarch64_isa_translator, (GuestCpuBaseline)baseline, &engine.cpu, &engine.isa,
                                         NULL);
    if (error) return error;
    engine.cpu_chosen = 1;
    return NULL;
}

void fixed_native_set_pending_exec(GuestAddress sp, GuestAddress entry) {
    DarwinThread *thread = running_thread();
    thread->pending_sp = sp;
    thread->pending_entry = entry;
    thread->exec_pending = 1;
}

int fixed_native_exec_ready(void) {
    return running_process()->threads == 1;
}

DarwinGuestSpace *fixed_native_space(const KernelProcess *process) { return process_of(process)->space; }

void fixed_native_reset(DarwinGuestSpace *space) {
    FixedProcess *self = bind_space(space);
    GuestMemory *memory = &space->memory;
    memory->lazy = NULL;
    if (self == &engine.root && engine.lazy_host) {
        PosixSnapshotLazyHost *lh = engine.lazy_host;
        engine.lazy_host = NULL;
        if (!engine.forked_child) posix_snapshot_lazy_stop(lh);
    }
    if (self == &engine.root && engine.memory_pressure_source) {
        dispatch_source_cancel(engine.memory_pressure_source);
        dispatch_release(engine.memory_pressure_source);
        engine.memory_pressure_source = NULL;
    }
    lock_engine_state(); // under the process's ALL locks: execve
    aarch64_shadow_reset(self->shadow);
    unlock_engine_state();
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion r = *guest_region_at(memory, i);
        if (self->reservation && r.start.value >= memory->fixed_start && r.start.value < memory->fixed_end)
            continue;
        unmap_guest_pages(self, (void *)(uintptr_t)r.start.value, (size_t)r.size);
    }
    if (self->reservation) {
        if (self->fixed_window_bits)
            mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)self->reservation, self->reservation_size);
        else
            munmap((void *)self->reservation, self->reservation_size);
        self->reservation = 0;
        self->reservation_size = 0;
        self->fixed_bias = 0;
        self->fixed_window_bits = 0;
    }
    if (memory->stack.size) {
        unmap_guest_pages(self, (void *)(uintptr_t)(memory->stack.start.value - memory->page_size),
                          (size_t)memory->stack.size + memory->page_size);
    }
    kernel_objects_forget(memory);
    mm_regions_release(memory);
    memory->stack = (GuestRegion){0};
    memory->fixed_start = 0;
    memory->fixed_end = 0;
    memory->fixed_backing = NULL;
    darwin_space_reset(space);
}

static void fixed_native_invalidate(void *backend, uint64_t start, size_t size) {
    if (!engine.active) return;
    lock_engine();
    aarch64_shadow_invalidate(backend, start, size);
    unlock_engine();
}

static void fixed_native_host_enter(FixedProcess *self) {
    if (!engine.active) return;
    lock_engine();
    aarch64_shadow_host_enter(self->shadow);
    unlock_engine();
}

static void fixed_native_host_leave(FixedProcess *self) {
    if (!engine.active) return;
    lock_engine();
    aarch64_shadow_host_leave(self->shadow);
    unlock_engine();
}

static void fixed_native_host_block(void *backend) {
    if (!engine.active || !aarch64_shadow_host_has_scope()) return;
    lock_engine();
    aarch64_shadow_host_block(backend);
    unlock_engine();
}

static void fixed_native_host_unblock(void *backend) {
    if (!engine.active || !aarch64_shadow_host_has_scope()) return;
    lock_engine();
    aarch64_shadow_host_unblock(backend);
    unlock_engine();
}

static size_t fixed_native_copy_out(void *backend, const GuestMemory *memory, const GuestRegion *region,
                                    GuestAddress dst, const void *src, size_t size) {
    lock_engine();
    size_t copied = aarch64_shadow_copy_out(backend, memory, region, dst, src, size);
    unlock_engine();
    return copied;
}

static void report_stats(void) {
    AArch64ShadowSpace *shadow = running_process()->shadow;
    if (!shadow || (!engine.trace && !debug_option("shadow-stats"))) return;
    const AArch64ShadowStats *stats = aarch64_shadow_stats(shadow);
    dprintf(engine.diagnostic_fd,
            "vmia fixed_native pages=%llu indirect_misses=%llu direct_patches=%llu syscalls=%llu\n",
            (unsigned long long)stats->translated_pages,
            (unsigned long long)stats->indirect_misses,
            (unsigned long long)stats->direct_patches,
            (unsigned long long)engine.syscalls);
    dprintf(engine.diagnostic_fd, "vmia reclaimed JIT banks=%llu\n",
            (unsigned long long)stats->reclaimed_banks);
    dprintf(engine.diagnostic_fd, "vmia translated invalidated_blocks=%llu\n",
            (unsigned long long)stats->invalidated_pages);
    char line[1024];
    aarch64_shadow_format_stats(shadow, line, sizeof(line));
    dprintf(engine.diagnostic_fd, "vmia shadow %s\n", line);
}

static void trace_darwin_frames(const GuestMemory *memory, const char *event, uint64_t frame) {
    for (unsigned depth = 0; frame && depth < 12; ++depth) {
        uint64_t record[2];
        if ((frame & 15) || guest_copy_in(memory, frame, record, sizeof(record))) break;
        uint64_t link = record[1] & UINT64_C(0x0000ffffffffffff);
        dprintf(engine.diagnostic_fd, "elfrun Darwin %s frame=%u lr=%#llx worker=%d\n",
                event, depth, (unsigned long long)link, getpid());
        if (record[0] <= frame) break;
        frame = record[0];
    }
}

static const KernelThreadHost thread_host;

// The guest cannot go on (AArch64ShadowHost.fatal, called without the engine's lock): the process dies
// as of `linux_sig`, the host process with it unless the process ends alone.
static void write_darwin_crash_report(int linux_sig, uint64_t guest_pc, uint64_t fault_addr, const char *reason,
                                      const ucontext_t *uc, uintptr_t raw_addr, uint32_t esr);

static void fatal_guest_stop(uint64_t guest_pc, uint64_t fault_addr, int linux_sig, const char *reason) __attribute__((noreturn));
static void fatal_guest_stop(uint64_t guest_pc, uint64_t fault_addr, int linux_sig, const char *reason) {
    KernelProcess *gp = darwin_guest_process();
    DarwinThread *state = running_thread();
    uint64_t sc_base = gp ? gp->darwin.shared_cache_base : 0;
    write_darwin_crash_report(linux_sig, guest_pc, fault_addr, reason, NULL, 0, 0);
    dprintf(engine.diagnostic_fd,
            "vmia: translated ARM64 stopped at %#llx (address %#llx): %s (pid=%d comm=%s cache=%#llx pc_off=%#llx lr=%#llx)\n",
            (unsigned long long)guest_pc, (unsigned long long)fault_addr, reason,
            gp ? gp->pid : -1, engine.exec_comm[0] ? engine.exec_comm : "?",
            (unsigned long long)sc_base,
            (unsigned long long)(sc_base && guest_pc >= sc_base ? guest_pc - sc_base : 0),
            (unsigned long long)(state ? state->arch.saved_x[30] : 0));
    if (engine.darwin_image && state) {
        const GuestMemory *memory = &running_process()->space->memory;
        trace_darwin_frames(memory, "stop", state->arch.saved_x[29]);
    }
    if (engine.trace && engine.darwin_image) {
        const GuestMemory *memory = &running_process()->space->memory;
        if (state) {
            dprintf(engine.diagnostic_fd, "elfrun Darwin stop tid=%d lr=%#llx tls=%#llx cache=%#llx worker=%d\n",
                    state->thread.tid, (unsigned long long)state->arch.saved_x[30], (unsigned long long)state->arch.tls,
                    (unsigned long long)darwin_guest_process()->darwin.shared_cache_base, getpid());
        }
        uint32_t instruction;
        if (!guest_copy_in(memory, guest_pc, &instruction, sizeof(instruction)))
            dprintf(engine.diagnostic_fd, "elfrun Darwin stop worker=%d instruction=%#010x\n", getpid(), instruction);
    }
    if (state && ends_alone(state->thread.task.process)) {
        kernel_lock_acquire(&state->thread.task, KSYS_LOCK_SIGNAL);
        kernel_thread_die(&thread_host, &state->thread.task, linux_sig);
    }
    darwin_guest_on_exit(128 + linux_sig);
    report_stats();
    darwin_host_end(128 + linux_sig);
}

static int64_t fn_affinity(const GuestMemory *memory, const uint64_t args[6]) {
    int ncpu = 1;
    size_t ncpu_sz = sizeof(ncpu);
    if (sysctlbyname("hw.ncpu", &ncpu, &ncpu_sz, NULL, 0) || ncpu < 1) ncpu = 1;
    uint64_t mask = (ncpu >= 64) ? ~UINT64_C(0) : ((UINT64_C(1) << ncpu) - 1u);
    if (args[1] < sizeof(mask)) return -22;
    if (guest_memory_piece_prefix(memory, (GuestAddress){args[2]}, sizeof(mask), GUEST_WRITE) != sizeof(mask))
        return -14;
    guest_memory_write(memory, args[2], &mask, sizeof(mask));
    return sizeof(mask);
}

static int64_t fn_sysinfo(const GuestMemory *memory, uint64_t address) {
    struct {
        int64_t uptime;
        uint64_t loads[3], total, free, shared, buffers, swap, free_swap;
        uint16_t processes, pad;
        uint64_t total_high, free_high;
        uint32_t unit;
    } info = {.uptime = (int64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000000,
              .processes = 1, .unit = 1};
    _Static_assert(sizeof(info) == 112, "Linux AArch64 sysinfo layout");
    if (guest_memory_piece_prefix(memory, (GuestAddress){address}, sizeof(info), GUEST_WRITE) != sizeof(info))
        return -14;
    size_t size = sizeof(info.total);
    if (sysctlbyname("hw.memsize", &info.total, &size, NULL, 0)) return -darwin_linux_errno(errno);
    guest_memory_write(memory, address, &info, sizeof(info));
    return 0;
}

static int writable_tid(const GuestMemory *memory, uint64_t address) {
    return !(address & 3) &&
           guest_memory_piece_prefix(memory, (GuestAddress){address}, sizeof(uint32_t), GUEST_WRITE) == sizeof(uint32_t);
}

static void publish_tid(const GuestMemory *memory, uint64_t address, uint32_t tid) {
    uint32_t *storage = guest_memory_data(memory, address);
    __atomic_store_n(storage, tid, __ATOMIC_RELEASE);
}

static void free_thread_state(DarwinThread *st) {
    munmap(st->dispatch_stack, FN_DISPATCH_STACK_SIZE);
    munmap(st->signal_stack, FN_SIGNAL_STACK_SIZE);
    free(st);
}

// The threads that ended are joined and their storage goes, a host thread at a time, outside the
// engine's lock: each ends once it let go of its locks, and touches its storage no more.
static void reap_buried(void) {
    lock_engine_state();
    DarwinThread *buried = engine.buried;
    engine.buried = NULL;
    unlock_engine_state();
    while (buried) {
        DarwinThread *st = buried;
        buried = st->next_buried;
        // A failed join gives us no lifetime guarantee for these mappings.
        if (!pthread_join(st->thread.host, NULL)) free_thread_state(st);
    }
}

// The guest thread of `st` ended: its storage goes once its host thread is gone, which then lets go
// of its locks and exits. The worker's first host thread is never joined: its storage stays.
static void bury(DarwinThread *st) {
    if (!st->joinable) return;
    lock_engine_state();
    st->next_buried = engine.buried;
    engine.buried = st;
    unlock_engine_state();
}

// A thread's state for `self`'s guest process, attached to its engine.
static int allocate_thread_state(FixedProcess *self, DarwinThread **out) {
    reap_buried();
    DarwinThread *st = NULL;
    if (posix_memalign((void **)&st, 64, sizeof(*st))) return -1;
    memset(st, 0, sizeof(*st));
    st->thread.task = (KernelTask){.process = self->process ? self->process : darwin_guest_process()};
    void *dstack = mmap(NULL, FN_DISPATCH_STACK_SIZE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    void *sstack = mmap(NULL, FN_SIGNAL_STACK_SIZE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (dstack == MAP_FAILED || sstack == MAP_FAILED) {
        if (dstack != MAP_FAILED) munmap(dstack, FN_DISPATCH_STACK_SIZE);
        if (sstack != MAP_FAILED) munmap(sstack, FN_SIGNAL_STACK_SIZE);
        free(st);
        return -1;
    }
    st->dispatch_stack = dstack;
    st->arch.dispatch_sp = (unsigned char *)dstack + FN_DISPATCH_STACK_SIZE;
    st->signal_stack = sstack;
    st->arch.fixed_bias = self->fixed_bias;
    lock_engine_state();
    aarch64_shadow_thread_attach(self->shadow, &st->arch);
    unlock_engine_state();
    *out = st;
    return 0;
}

// With the SIGNAL class's locks held (the thread list).
static DarwinThread *find_thread_by_tid_locked(int32_t tid) {
    return engine_thread(darwin_guest_thread_find(tid));
}

// The host thread runs the guest thread on its own alternate stack, for the host's handlers.
static void enter_thread(DarwinThread *st) {
    stack_t alt = {.ss_sp = st->signal_stack, .ss_size = FN_SIGNAL_STACK_SIZE};
    if (sigaltstack(&alt, NULL)) darwin_host_end(125);
    atomic_store_explicit(&st->host_mach_thread, (uintptr_t)pthread_mach_thread_np(pthread_self()),
                          memory_order_release);
    darwin_guest_thread_enter(&st->thread);
}

static _Noreturn void exit_thread(DarwinThread *state, int status);

enum { RETURN_FIRST = 1, RETURN_AND_BURY, RETURN_MOVED };

// ---- Programs of the successor (fixed_native.h) ----------------------------------------------------

void fixed_native_set_successor(const FixedNativeSuccessor *engine_after) { successor = engine_after; }
const FixedNativeSuccessor *fixed_native_successor(void) { return successor; }

// The calling thread, the process's only one, runs the installed program in the successor, on its host
// thread's own stack; `call` is the execve it comes from, or NULL. Returns once the thread ended.
static void run_moved(DarwinThread *state, const GuestSyscall *call) {
    FixedProcess *self = process_of(state->thread.task.process);
    state->exec_pending = 0;
    lock_engine_state();
    aarch64_shadow_thread_exit(&state->arch);
    unlock_engine_state();
    const int ends_with_process = state == self->first;
    FixedNativeMove move = {
        .thread = &state->thread, .sp = state->pending_sp, .entry = state->pending_entry, .call = call,
        .result = state->moving_result,
        .self = {.process = self->process ? self->process : darwin_guest_process(),
                 .task = self->first ? &self->first->thread.task : &state->thread.task, .files = self->files,
                 .kernel_files = self->kernel_files, .host = self}};
    successor->run(&move);
    // The first thread's storage goes with the process (fixed_native_process_release).
    if (!ends_with_process) bury(state);
}

// The end of an execve that moved the process: back on the host thread's own stack, with the call's
// locks held.
static _Noreturn void leave_engine(DarwinThread *state, const GuestSyscall *call, GuestSyscallResult result) {
    state->moving_call = *call;
    state->moving_result = result;
    siglongjmp(state->host_return, RETURN_MOVED);
}

static void *fn_thread_start(void *opaque) {
    DarwinThread *st = opaque;
    while (!atomic_load_explicit(&st->started, memory_order_acquire)) sched_yield();
    // A joiner can wake while libpthread is still finishing pthread_exit.
    // Resume the pthread entry frame before publishing the dispatch stack
    // for reuse. Keep the running mask, not the blocked mask from creation.
    switch (sigsetjmp(st->host_return, 0)) {
    case RETURN_AND_BURY:
        bury(st);
        return NULL;
    case RETURN_FIRST:
        // The process owns the first thread until fixed_native_process_release.
        return NULL;
    case RETURN_MOVED:
        run_moved(st, &st->moving_call);
        return NULL;
    }
    KernelTask *task = &st->thread.task;
    enter_thread(st);
    kernel_current = task;
    // Its creator ends its clone, and starts it, under the ALL class, which this waits for.
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    FixedProcess *self = process_of(task->process);
    const GuestMemory *memory = &self->space->memory;
    if (st->set_tid && writable_tid(memory, st->set_tid))
        publish_tid(memory, st->set_tid, (uint32_t)kernel_gettid(task));
    if (st->exec_pending && self->moved) {
        kernel_lock_release(task);
        run_moved(st, NULL);
        return NULL;
    }
    // A new process's first thread starts its program (fixed_native_load), with SP the window's.
    if (st->exec_pending) {
        st->exec_pending = 0;
        aarch64_set_guest_sp(&st->arch, st->pending_sp.value);
        st->start_pc = st->pending_entry.value;
    }
    if (atomic_load_explicit(&task->process->freezing, memory_order_acquire)) {
        GuestContext park_regs = {.v = st->arch.saved_v};
        aarch64_shadow_save_context(&park_regs, &st->arch, st->start_pc);
        kernel_signal_park(task, &park_regs);
        if (task->exiting) exit_thread(st, 0);
        kernel_lock_release(task);
        st->start_pc = aarch64_shadow_load_context(&st->arch, &park_regs);
    } else {
        kernel_lock_release(task);
    }
    lock_engine();
    uintptr_t shadow = aarch64_shadow_enter_locked(self->shadow, &st->arch, st->start_pc);
    unlock_engine();
    if (!shadow) fatal_guest_stop(st->start_pc, st->start_pc, SIGSEGV, "invalid thread start PC");
    darwin_jit_write_protect(1);
    aarch64_shadow_enter_asm(&st->arch, shadow);
}

// Both guest ABIs enter the same ARM64 worker with the same process and thread bookkeeping.
static int start_guest_thread(FixedProcess *self, DarwinThread *child, const KernelTask *parent,
                              const DarwinAbiThread *darwin_thread, uint64_t flags) {
    kernel_task_clone(&child->thread.task, parent, 1);
    int files_error = kernel_task_clone_files(&child->thread.task, parent, flags);
    if (files_error) {
        kernel_task_release(&child->thread.task);
        free_thread_state(child);
        return files_error;
    }
    if (darwin_thread) child->thread.task.darwin = *darwin_thread;
    int32_t tid = darwin_guest_thread_id(&child->thread.task);
    if (tid < 0) {
        kernel_task_release(&child->thread.task);
        free_thread_state(child);
        return tid;
    }
    child->thread.tid = tid;
    pthread_t thread;
    int err = darwin_guest_create_host_thread(&thread, fn_thread_start, child);
    if (err) {
        darwin_guest_thread_detach(&child->thread);
        free_thread_state(child);
        return -darwin_linux_errno(err);
    }
    child->joinable = 1;
    darwin_guest_thread_attach(&child->thread, thread);
    atomic_fetch_add_explicit(&self->threads, 1, memory_order_acq_rel);
    atomic_store_explicit(&child->started, 1, memory_order_release);
    return 0;
}

static void darwin_thread_upcall(AArch64ThreadState *arch, const DarwinThreadStart *start) {
    memset(arch->saved_x, 0, sizeof(arch->saved_x));
    memset(arch->virt_x, 0, sizeof(arch->virt_x));
    memcpy(arch->saved_x, start->registers, sizeof(start->registers));
    aarch64_set_guest_sp(arch, start->sp);
    arch->tls = start->tls;
    arch->ret_top = 0;
}

static const char *darwin_syscall_name(int64_t number) {
    switch (number) {
    case -10: return "mach_vm_allocate";
    case -12: return "mach_vm_deallocate";
    case -14: return "mach_vm_protect";
    case -15: return "mach_vm_map";
    case -18: return "mach_port_deallocate";
    case -21: return "mach_port_insert_right";
    case -24: return "mach_port_construct";
    case -26: return "mach_port_destruct";
    case -29: return "host_self_trap";
    case -33: return "semaphore_signal_trap";
    case -34: return "semaphore_signal_all_trap";
    case -36: return "semaphore_wait_trap";
    case -38: return "semaphore_timedwait_trap";
    case -41: return "mach_port_guard";
    case -47: return "mach_msg2_trap";
    case -50: return "mach_port_allocate";
    case -77: return "mach_port_type";
    case 2:   return "fork";
    case 3:   return "read";
    case 4:   return "write";
    case 5:   return "open";
    case 6:   return "close";
    case 73:  return "munmap";
    case 74:  return "mprotect";
    case 75:  return "madvise";
    case 78:  return "mincore";
    case 92:  return "fcntl";
    case 197: return "mmap";
    case 202: return "sysctl";
    case 220: return "getattrlist";
    case 244: return "posix_spawn";
    case 294: return "shared_region_check_np";
    case 297: return "psynch_rw_longrdlock";
    case 298: return "psynch_rw_yieldwrlock";
    case 299: return "psynch_rw_downgrade";
    case 300: return "psynch_rw_upgrade";
    case 301: return "psynch_mutexwait";
    case 302: return "psynch_mutexdrop";
    case 303: return "psynch_cvbroad";
    case 304: return "psynch_cvsignal";
    case 305: return "psynch_cvwait";
    case 306: return "psynch_rw_rdlock";
    case 307: return "psynch_rw_wrlock";
    case 308: return "psynch_rw_unlock";
    case 309: return "psynch_rw_unlock2";
    case 328: return "__pthread_kill";
    case 334: return "__semwait_signal";
    case 336: return "proc_info";
    case 338: return "stat64";
    case 339: return "fstat64";
    case 340: return "lstat64";
    case 360: return "bsdthread_create";
    case 362: return "kqueue";
    case 363: return "kevent";
    case 366: return "bsdthread_register";
    case 367: return "workq_open";
    case 368: return "workq_kernreturn";
    case 369: return "kevent64";
    case 372: return "thread_selfid";
    case 374: return "kevent_qos";
    case 375: return "kevent_id";
    case 381: return "mac_syscall";
    case 398: return "open_nocancel";
    case 410: return "__sigsuspend_nocancel";
    case 430: return "fileport_makeport";
    case 431: return "fileport_makefd";
    case 441: return "guarded_open_np";
    case 442: return "guarded_close_np";
    case 443: return "guarded_kqueue_np";
    case 444: return "change_fdguard_np";
    case 454: return "system_override";
    case 469: return "fstatat";
    case 470: return "fstatat64";
    case 478: return "bsdthread_ctl";
    case 483: return "csr_check";
    case 484: return "guarded_open_dprotected_np";
    case 500: return "getentropy";
    case 515: return "ulock_wait";
    case 516: return "ulock_wake";
    case 536: return "shared_region_map_and_slide_2_np";
    case 544: return "ulock_wait2";
    default:  return "syscall";
    }
}

static int diag_open_file(const char *kind, const char *comm) {
    if (debug_option("darwin-diag-stderr")) return dup(engine.diagnostic_fd);
    const char *dir = debug_option("darwin-diag-dir");
    if (!dir || !*dir) dir = "/tmp/vmia-diag";
    (void)mkdir(dir, 0755);
    char safe[64] = "";
    if (comm && *comm) {
        size_t j = 0;
        for (size_t i = 0; comm[i] && j + 1 < sizeof(safe); ++i) {
            char c = comm[i];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')
                safe[j++] = c;
            else
                safe[j++] = '_';
        }
        safe[j] = 0;
    }
    char path[256];
    if (safe[0])
        snprintf(path, sizeof(path), "%s/%s-%d-%s.txt", dir, kind, (int)getpid(), safe);
    else
        snprintf(path, sizeof(path), "%s/%s-%d.txt", dir, kind, (int)getpid());
    return open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
}

static void dump_darwin_trace_ring(const DarwinAbiThread *dt, int fd, int max_entries) {
    uint32_t total = dt->trace_ring_pos;
    if (!total) return;
    int count = (int)(total < DARWIN_TRACE_RING ? total : DARWIN_TRACE_RING);
    if (count > max_entries) count = max_entries;
    for (int i = count; i >= 1; --i) {
        uint32_t idx = (total - (uint32_t)i) & (DARWIN_TRACE_RING - 1);
        const DarwinTraceEntry *e = &dt->trace_ring[idx];
        dprintf(fd, "    RING[-%d] %s(%lld)(%#llx,%#llx) = %lld (%lldus) pc=%#llx\n",
                i, darwin_syscall_name(e->number), (long long)e->number,
                (unsigned long long)e->arg0, (unsigned long long)e->arg1,
                (long long)e->ret, (long long)(e->dur_ns / 1000),
                (unsigned long long)e->pc);
        if (dt->kevent_fault_stage[0] && dt->kevent_fault_pos == total - (uint32_t)i)
            dprintf(fd, "      KEVENT_FAULT stage=%.24s\n", dt->kevent_fault_stage);
        if (dt->receipt_error && dt->receipt_pos == total - (uint32_t)i) {
            dprintf(fd, "      KEVENT_ERROR filter=%d flags=%#x fflags=%#x errno=%d\n",
                    dt->receipt_filter, (unsigned)dt->receipt_flags, dt->receipt_fflags, dt->receipt_error);
            if (dt->receipt_guard.failed)
                dprintf(fd, "      WORKLOOP_GUARD readable=%u/8 cause=%s\n",
                        (unsigned)dt->receipt_guard.readable,
                        dt->receipt_guard.mapped ? "no-read-permission" : "unmapped");
        }
    }
}

static void dump_darwin_process_state(KernelProcess *process, int fd) {
    if (!process || fd < 0) return;
    int64_t now_ns = kernel_clock_monotonic_ns();
    const DarwinWorkqueue *wq = &process->darwin.workqueue;
    uint64_t pjobs = 0;
    for (unsigned o = 0; o < DARWIN_WORKQ_POOLS; ++o)
        for (unsigned q = 1; q <= 6; ++q) pjobs += wq->pending[o][q];
    dprintf(fd, "=== VMIA DARWIN INSPECT host_pid=%d guest_pid=%d comm=%s cache=%#llx ===\n",
            getpid(), process->pid, engine.exec_comm[0] ? engine.exec_comm : "?",
            (unsigned long long)process->darwin.shared_cache_base);
    dprintf(fd, "  WQ workers=%u has_idle=%d pending_jobs=%llu\n",
            wq->workers, wq->idle != NULL, (unsigned long long)pjobs);
    const DarwinSendFailure *failures[] = {
        &process->darwin.missing_destination, &process->darwin.unsupported_send, &process->darwin.unsupported_rpc,
    };
    static const char *const labels[] = {"MISSING", "UNSUPPORTED", "UNSUPPORTED_RPC"};
    for (unsigned i = 0; i < sizeof(failures) / sizeof(failures[0]); ++i) {
        const DarwinSendFailure *failure = failures[i];
        if (failure->count)
            dprintf(fd, "  MACH_SEND_%s count=%u dest=%#x id=%#x options=%#llx kind=%d\n",
                    labels[i], failure->count, failure->destination,
                    failure->id, (unsigned long long)failure->options, failure->kind);
    }
    if (process->darwin.unsupported_host_flavor)
        dprintf(fd, "  HOST_INFO_UNSUPPORTED flavor=%d\n", process->darwin.unsupported_host_flavor);
    if (process->darwin.unsupported_task_port)
        dprintf(fd, "  TASK_PORT_UNSUPPORTED which=%d\n", process->darwin.unsupported_task_port);
    for (unsigned i = 0; i < DARWIN_IO_MISSES; ++i) {
        const DarwinIOMiss *miss = &process->darwin.io_misses[i];
        if (miss->count)
            dprintf(fd, "  IOKIT_NO_MATCH class=%.*s count=%u\n", DARWIN_IO_NAME_MAX, miss->provider, miss->count);
    }
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t count = process->darwin.vp_call_counts[i];
        uint32_t first = count > DARWIN_VP_CALLS ? count - DARWIN_VP_CALLS + 1 : 1;
        for (uint32_t sequence = first; sequence && sequence <= count; ++sequence) {
            const DarwinVPCall *call = &process->darwin.vp_calls[i][(sequence - 1) % DARWIN_VP_CALLS];
            dprintf(fd, "  VP_CLIENT_CALL class=%s count=%u selector=%u scalars_in=%u bytes_in=%u "
                        "scalars_out=%u bytes_out=%u command=%#x first_scalar=%#llx status=%#x\n",
                    i ? "AppleCredentialManager" : "AppleKeyStore", call->count, call->selector,
                    call->scalar_count, call->input_size, call->output_scalars, call->output_size,
                    call->command, (unsigned long long)call->first_scalar, call->status);
        }
    }
    unsigned backlog_lines = 0;
    if (process->instance && process->instance->channels)
        for (size_t pg = 0; pg < DARWIN_PORT_PAGES && backlog_lines < 64; ++pg) {
            const DarwinPort *page = process->darwin.port_pages[pg];
            if (!page) continue;
            for (size_t i = 0; i < DARWIN_PORT_PAGE && backlog_lines < 64; ++i) {
                const DarwinPort *port = &page[i];
                if (!port->channel || port->channel_owner != process->pid) continue;
                uint32_t queued = 0;
                kernel_channel_debug_info(process->instance->channels, port->channel,
                                          NULL, NULL, NULL, &queued, NULL);
                if (queued < 3) continue;
                dprintf(fd, "  MACH_RECEIVE_BACKLOG name=%#x ch=%u q=%u local=%u limit=%u sets=%u waiting=%u\n",
                        port->name, port->channel, queued, port->message_count,
                        port->queue_limit, port->sets, port->receivers != NULL);
                ++backlog_lines;
            }
        }
    for (int hi = 0; hi < 3; ++hi) {
        uint64_t qa = process->darwin.hid_queues[hi].queue_addr;
        uint32_t wp = process->darwin.hid_queues[hi].wake_port;
        if (!qa && !wp) continue;
        uint32_t hd = 0, tl = 0;
        if (qa) {
            (void)guest_copy_in(process->memory, qa + 4, &hd, 4);
            (void)guest_copy_in(process->memory, qa + 8, &tl, 4);
        }
        dprintf(fd, "  HID[%d] q=%#llx wake=%#x head=%u tail=%u last=%#llx\n",
                hi, (unsigned long long)qa, wp, hd, tl,
                (unsigned long long)process->darwin.hid_queues[hi].last_raw);
    }
    if (process->darwin.gpu.trace) {
        char gbuf[4096];
        size_t glen = kernel_gpu_trace_format(&process->darwin.gpu, (uint64_t)now_ns, gbuf, sizeof(gbuf), 24);
        if (glen) (void)write(fd, gbuf, glen);
    }
    for (KernelTask *t = process->tasks; t; t = t->next_task) {
        const DarwinAbiThread *dt = &t->darwin;
        if (dt->trace_in_syscall) {
            int64_t ms = dt->trace_enter_ns ? (now_ns - dt->trace_enter_ns) / 1000000 : 0;
            dprintf(fd, "  TASK tid=%d port=%#x wl=%#llx mgr=%u BLOCKED %lldms in %s(%lld)(%#llx,%#llx) pc=%#llx\n",
                    t->tid, dt->self_port, (unsigned long long)dt->workloop, dt->event_manager,
                    (long long)ms, darwin_syscall_name(dt->trace_syscall), (long long)dt->trace_syscall,
                    (unsigned long long)dt->trace_arg0, (unsigned long long)dt->trace_arg1,
                    (unsigned long long)dt->trace_pc);
            if (dt->trace_syscall == -47 && dt->trace_arg0 >= 0x10000) {
                uint64_t msg_addr = dt->trace_arg0;
                uint32_t rcv_port = (uint32_t)(dt->trace_arg5 >> 32);
                int is_vec = (dt->trace_arg1 & UINT64_C(0x100000000)) != 0;
                if (is_vec) {
                    struct { uint64_t data, receive; uint32_t sent, capacity; } vec = {0};
                    if (!guest_copy_in(process->memory, dt->trace_arg0, &vec, sizeof(vec)))
                        msg_addr = vec.data ? vec.data : vec.receive;
                    else
                        msg_addr = 0;
                }
                uint32_t hdr[6] = {0};
                if (msg_addr >= 0x10000 && !guest_copy_in(process->memory, msg_addr, hdr, sizeof(hdr))) {
                    uint32_t target_port = hdr[2] ? hdr[2] : rcv_port;
                    uint32_t ch = 0;
                    int32_t peer_pid = 0;
                    if (target_port) {
                        for (size_t pg = 0; pg < DARWIN_PORT_PAGES && !ch; ++pg) {
                            const DarwinPort *page = process->darwin.port_pages[pg];
                            if (!page) continue;
                            for (size_t i = 0; i < DARWIN_PORT_PAGE; ++i) {
                                if (page[i].name == target_port) { ch = page[i].channel; break; }
                            }
                        }
                        if (ch && process->instance && process->instance->channels)
                            peer_pid = kernel_channel_receiver_pid(process->instance->channels, ch);
                    }
                    if (ch) {
                        if (peer_pid == 0 && process->instance && process->instance->channels) {
                            uint32_t cst = 0, rin = 0, q = 0;
                            int32_t rown = 0, so = 0;
                            kernel_channel_debug_info(process->instance->channels, ch, &cst, &rin, &rown, &q, &so);
                            uint32_t lch = 0, lq = 0, lmsgs = 0;
                            int32_t lso = 0;
                            if (hdr[3]) {
                                for (size_t pg = 0; pg < DARWIN_PORT_PAGES && !lch; ++pg) {
                                    const DarwinPort *page = process->darwin.port_pages[pg];
                                    if (!page) continue;
                                    for (size_t i = 0; i < DARWIN_PORT_PAGE; ++i) {
                                        if (page[i].name == hdr[3]) {
                                            lch = page[i].channel;
                                            lmsgs = page[i].message_count;
                                            break;
                                        }
                                    }
                                }
                                if (lch) kernel_channel_debug_info(process->instance->channels, lch, NULL, NULL, NULL, &lq, &lso);
                            }
                            dprintf(fd, "    MSG id=%#x(%u) remote=%#x ch=%u peer_pid=%d st=%u rin=%u rown=%d q=%u so=%d lch=%u lm=%u lq=%u lso=%d b=%#x local=%#x bits=%#x size=%u\n",
                                    hdr[5], hdr[5], hdr[2], ch, peer_pid, cst, rin, rown, q, so, lch, lmsgs, lq, lso, hdr[0], hdr[3], hdr[0], hdr[1]);
                            uint32_t carrier = rin;
                            for (unsigned depth = 0; carrier && depth < 4; ++depth) {
                                uint32_t next = 0, state = 0, queued = 0;
                                int32_t owner = 0, send_once = 0;
                                kernel_channel_debug_info(process->instance->channels, carrier,
                                                          &state, &next, &owner, &queued, &send_once);
                                dprintf(fd, "    RECEIVE_CARRIER depth=%u ch=%u peer_pid=%d st=%u rin=%u rown=%d q=%u so=%d\n",
                                        depth + 1, carrier,
                                        kernel_channel_receiver_pid(process->instance->channels, carrier),
                                        state, next, owner, queued, send_once);
                                if (next == carrier || next == ch) break;
                                carrier = next;
                            }
                        } else {
                            dprintf(fd, "    MSG id=%#x(%u) remote=%#x ch=%u peer_pid=%d local=%#x bits=%#x size=%u\n",
                                    hdr[5], hdr[5], hdr[2], ch, peer_pid, hdr[3], hdr[0], hdr[1]);
                        }
                    } else {
                        dprintf(fd, "    MSG id=%#x(%u) remote=%#x local=%#x bits=%#x size=%u\n",
                                hdr[5], hdr[5], hdr[2], hdr[3], hdr[0], hdr[1]);
                    }
                }
            }
            if (dt->trace_syscall != 368 && dt->trace_fp) {
                uint64_t fp = dt->trace_fp;
                dprintf(fd, "    BT:");
                for (int f = 0; f < 24 && fp >= 0x10000 && !(fp & 7); ++f) {
                    uint64_t pair[2] = {0, 0};
                    if (guest_copy_in(process->memory, fp, pair, sizeof(pair))) break;
                    uint64_t lr = pair[1] & UINT64_C(0x0000ffffffffffff);
                    dprintf(fd, " %#llx", (unsigned long long)lr);
                    if (pair[0] <= fp) break;
                    fp = pair[0];
                }
                dprintf(fd, "\n");
            }
        } else {
            uint64_t live_pc = 0, live_lr = 0, live_fp = dt->trace_fp;
            uintptr_t host_pc = 0;
            int in_shadow = 0;
            DarwinThread *dth = engine_thread((DarwinGuestThread *)t);
            mach_port_t mth = dth ? (mach_port_t)atomic_load_explicit(&dth->host_mach_thread, memory_order_acquire) : 0;
            if (mth && mth != mach_thread_self() && thread_suspend(mth) == KERN_SUCCESS) {
                arm_thread_state64_t ts;
                mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
                kern_return_t kr = thread_get_state(mth, ARM_THREAD_STATE64, (thread_state_t)&ts, &count);
                thread_resume(mth);
                if (kr == KERN_SUCCESS) {
                    host_pc = (uintptr_t)arm_thread_state64_get_pc(ts);
                    FixedProcess *fp_proc = process_of(process);
                    if (!engine.threaded && fp_proc && fp_proc->shadow)
                        in_shadow = aarch64_shadow_find(fp_proc->shadow, host_pc, &live_pc);
                    if (in_shadow) {
                        live_fp = (uint64_t)arm_thread_state64_get_fp(ts);
                        live_lr = (uint64_t)arm_thread_state64_get_lr(ts) & UINT64_C(0x0000ffffffffffff);
                    }
                }
            }
            dprintf(fd, "  TASK tid=%d port=%#x wl=%#llx mgr=%u USERSPACE last=%s(%lld) pc=%#llx",
                    t->tid, dt->self_port, (unsigned long long)dt->workloop, dt->event_manager,
                    darwin_syscall_name(dt->trace_syscall), (long long)dt->trace_syscall,
                    (unsigned long long)dt->trace_pc);
            if (in_shadow) {
                uint64_t cache = process->darwin.shared_cache_base;
                if (cache && live_pc >= cache)
                    dprintf(fd, " live_pc=%#llx(+%#llx) lr=%#llx fp=%#llx",
                            (unsigned long long)live_pc, (unsigned long long)(live_pc - cache),
                            (unsigned long long)live_lr, (unsigned long long)live_fp);
                else
                    dprintf(fd, " live_pc=%#llx lr=%#llx fp=%#llx",
                            (unsigned long long)live_pc, (unsigned long long)live_lr,
                            (unsigned long long)live_fp);
            } else if (host_pc) {
                dprintf(fd, " host_pc=%#llx", (unsigned long long)host_pc);
            }
            dprintf(fd, "\n");
            if (live_fp >= 0x10000 && !(live_fp & 7)) {
                uint64_t cache = process->darwin.shared_cache_base;
                uint64_t fp_walk = live_fp;
                dprintf(fd, "    BT:");
                if (live_lr) {
                    if (cache && live_lr >= cache)
                        dprintf(fd, " %#llx(+%#llx)", (unsigned long long)live_lr,
                                (unsigned long long)(live_lr - cache));
                    else
                        dprintf(fd, " %#llx", (unsigned long long)live_lr);
                }
                for (int f = 0; f < 24 && fp_walk >= 0x10000 && !(fp_walk & 7); ++f) {
                    uint64_t pair[2] = {0, 0};
                    if (guest_copy_in(process->memory, fp_walk, pair, sizeof(pair))) break;
                    uint64_t lr = pair[1] & UINT64_C(0x0000ffffffffffff);
                    if (cache && lr >= cache)
                        dprintf(fd, " %#llx(+%#llx)", (unsigned long long)lr, (unsigned long long)(lr - cache));
                    else
                        dprintf(fd, " %#llx", (unsigned long long)lr);
                    if (pair[0] <= fp_walk) break;
                    fp_walk = pair[0];
                }
                dprintf(fd, "\n");
            }
        }
        if ((dt->trace_syscall == 515 || dt->trace_syscall == 544) && dt->trace_arg1 >= 0x10000) {
            uint32_t word = 0;
            if (!guest_copy_in(process->memory, dt->trace_arg1, &word, sizeof(word))) {
                uint32_t owner = word | 3u;
                const DarwinPort *port = NULL;
                for (size_t pg = 0; pg < DARWIN_PORT_PAGES && !port; ++pg) {
                    const DarwinPort *page = process->darwin.port_pages[pg];
                    if (!page) continue;
                    for (size_t i = 0; i < DARWIN_PORT_PAGE; ++i)
                        if (page[i].name == owner) { port = &page[i]; break; }
                }
                int owner_tid = 0;
                for (KernelTask *candidate = process->tasks; candidate; candidate = candidate->next_task)
                    if (candidate->darwin.self_port == owner ||
                        (owner == DARWIN_THREAD_SELF && candidate->tid == process->pid && !candidate->exiting)) {
                        owner_tid = candidate->tid;
                        break;
                    }
                dprintf(fd, "    ULOCK_STATE addr=%#llx value=%#x owner=%#x kind=%u owner_tid=%d self=%#x\n",
                        (unsigned long long)dt->trace_arg1, word, owner, port ? port->kind : 0,
                        owner_tid, dt->self_port);
            }
        }
        if (dt->trace_syscall != 368 || !dt->trace_in_syscall)
            dump_darwin_trace_ring(dt, fd, 8);
    }
    for (size_t i = 0; i < sizeof(wq->events) / sizeof(wq->events[0]); ++i) {
        const DarwinWorkqueueEvent *e = &wq->events[i];
        if (!e->event.filter) continue;
        if (e->pending || e->dispatching || e->sync_waiter || !e->enabled ||
            e->event.filter == -8 || e->event.filter == -7) {
            int64_t dl_ms = e->timer_deadline_ns > 0 ? (e->timer_deadline_ns - now_ns) / 1000000 : 0;
            dprintf(fd, "  EV[%zu] f=%d id=%#llx wl=%#llx en=%u pend=%u disp=%u sw=%d dl_ms=%lld\n",
                    i, e->event.filter, (unsigned long long)e->event.ident,
                    (unsigned long long)e->workloop, e->enabled, e->pending, e->dispatching,
                    e->sync_waiter != NULL, (long long)dl_ms);
        }
    }
    for (size_t pg = 0; pg < DARWIN_PORT_PAGES; ++pg) {
        const DarwinPort *page = process->darwin.port_pages[pg];
        if (!page) continue;
        for (size_t i = 0; i < DARWIN_PORT_PAGE; ++i) {
            const DarwinPort *p = &page[i];
            if (p->name && (p->message_count || p->waiters))
                dprintf(fd, "  PORT name=%u(%#x) msgs=%u sem_count=%d waiters=%d\n",
                        p->name, p->name, p->message_count, p->count, p->waiters != NULL);
        }
    }
    for (size_t i = 0; i < DARWIN_WORKQ_WORKLOOPS_MAX; ++i) {
        const DarwinWorkloop *wl = &wq->workloops[i];
        if (!wl->id) continue;
        uint64_t dq_state = 0, label_ptr = 0, head_ptr = 0;
        char label[64] = "";
        if (wl->dq_addr)
            (void)guest_copy_in(process->memory, wl->dq_addr, &dq_state, sizeof(dq_state));
        (void)guest_copy_in(process->memory, wl->id + 0x58, &head_ptr, sizeof(head_ptr));
        (void)guest_copy_in(process->memory, wl->id + 0x48, &label_ptr, sizeof(label_ptr));
        if (label_ptr > 0x100000000ULL) {
            (void)guest_copy_in(process->memory, label_ptr, label, sizeof(label) - 1);
            label[sizeof(label) - 1] = 0;
        }
        dprintf(fd, "  WL[%zu] id=%#llx sp=%u dq_state=%#llx head=%#llx label='%s'\n",
                i, (unsigned long long)wl->id, wl->spawning,
                (unsigned long long)dq_state, (unsigned long long)head_ptr, label);
    }
    if (process->instance && process->instance->channels) {
        for (size_t pg = 0; pg < DARWIN_PORT_PAGES; ++pg) {
            const DarwinPort *page = process->darwin.port_pages[pg];
            if (!page) continue;
            for (size_t i = 0; i < DARWIN_PORT_PAGE; ++i) {
                const DarwinPort *port = &page[i];
                if (!port->name || (!port->message_count && !port->sets &&
                    port->channel != 100335 && port->channel != 68820)) continue;
                uint32_t queued = 0;
                if (port->channel)
                    kernel_channel_debug_info(process->instance->channels, port->channel,
                                              NULL, NULL, NULL, &queued, NULL);
                dprintf(fd, "  P[%#x] kind=%u ch=%u own=%d q=%u msgs=%u sets=%u\n",
                        port->name, port->kind, port->channel, port->channel_owner,
                        queued, port->message_count, port->sets);
            }
        }
    }
    for (size_t s = 0; s < sizeof(process->darwin.kevents) / sizeof(process->darwin.kevents[0]); ++s) {
        if (!process->darwin.kevents[s].active) continue;
        dprintf(fd, "  KQ[%zu] kq=%d f=%d id=%#llx flags=%#x\n",
                s, process->darwin.kevents[s].kq, process->darwin.kevents[s].filter,
                (unsigned long long)process->darwin.kevents[s].ident, process->darwin.kevents[s].flags);
    }
    dprintf(fd, "=== END INSPECT ===\n");
}

static int siginfo_pipe[2] = {-1, -1};

static void siginfo_handler(int signo) {
    (void)signo;
    int saved = errno;
    if (siginfo_pipe[1] >= 0) {
        char b = '!';
        ssize_t r = write(siginfo_pipe[1], &b, 1);
        (void)r;
    }
    errno = saved;
}

static void *siginfo_watcher(void *arg) {
    (void)arg;
    sigset_t unblock;
    sigemptyset(&unblock);
    sigaddset(&unblock, SIGINFO);
    pthread_sigmask(SIG_UNBLOCK, &unblock, NULL);
    char buf[32];
    for (;;) {
        ssize_t n = read(siginfo_pipe[0], buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        KernelProcess *proc = engine.root.process ? engine.root.process : darwin_guest_process();
        int fd = diag_open_file("inspect", engine.exec_comm);
        if (fd >= 0) {
            dump_darwin_process_state(proc, fd);
            close(fd);
        }
    }
    return NULL;
}

static void write_darwin_crash_report(int linux_sig, uint64_t guest_pc, uint64_t fault_addr, const char *reason,
                                      const ucontext_t *uc, uintptr_t raw_addr, uint32_t esr) {
    static _Atomic int crash_reported = 0;
    if (atomic_exchange(&crash_reported, 1)) return;
    int fd = diag_open_file("crash", engine.exec_comm);
    if (fd < 0) return;
    KernelProcess *proc = engine.root.process ? engine.root.process : darwin_guest_process();
    DarwinThread *rt = running_thread();
    uint64_t cache = proc ? proc->darwin.shared_cache_base : 0;
    uint64_t pc = guest_pc ? guest_pc : (rt ? rt->thread.task.darwin.trace_pc : 0);
    uint64_t lr = rt ? (rt->arch.saved_x[30] & UINT64_C(0x0000ffffffffffff)) : 0;
    dprintf(fd, "=== VMIA DARWIN CRASH sig=%d reason=%s host_pid=%d guest_pid=%d comm=%s ===\n",
            linux_sig, reason ? reason : "signal", (int)getpid(), proc ? proc->pid : -1,
            engine.exec_comm[0] ? engine.exec_comm : "?");
    void *hframes[16];
    int hn = backtrace(hframes, 16);
    if (hn > 0) {
        dprintf(fd, "  HOST_BT:\n");
        backtrace_symbols_fd(hframes, hn, fd);
    }
    dprintf(fd, "  cache=%#llx pc=%#llx pc_off=%#llx fault_addr=%#llx lr=%#llx\n",
            (unsigned long long)cache, (unsigned long long)pc,
            (unsigned long long)(cache && pc >= cache ? pc - cache : 0),
            (unsigned long long)fault_addr, (unsigned long long)lr);
    if (uc) {
        const arm_thread_state64_t *ss = &uc->uc_mcontext->__ss;
        uint32_t g_insn = 0;
        if (proc && proc->memory && pc) guest_copy_in(proc->memory, pc, &g_insn, sizeof(g_insn));
        dprintf(fd, "  FAULT raw=%#lx esr=%#x host_pc=%#llx insn=%#08x uc_lr=%#llx uc_fp=%#llx\n",
                (unsigned long)raw_addr, esr, (unsigned long long)ss->__pc, g_insn,
                (unsigned long long)(ss->__lr & UINT64_C(0x0000ffffffffffff)),
                (unsigned long long)ss->__fp);
        dprintf(fd, "  REGS x0=%#llx x1=%#llx x8=%#llx x16=%#llx x17=%#llx x26=%#llx x27=%#llx sp=%#llx\n",
                (unsigned long long)ss->__x[0], (unsigned long long)ss->__x[1],
                (unsigned long long)ss->__x[8], (unsigned long long)ss->__x[16],
                (unsigned long long)ss->__x[17], (unsigned long long)ss->__x[26],
                (unsigned long long)ss->__x[27], (unsigned long long)ss->__sp);
        if (proc && proc->memory && ss->__x[0] >= 0x10000 && !(ss->__x[0] & 7)) {
            uint64_t q[8] = {0};
            if (!guest_copy_in(proc->memory, ss->__x[0], q, sizeof(q)))
                dprintf(fd, "  X0_MEM: %#llx %#llx %#llx %#llx %#llx %#llx %#llx %#llx\n",
                        (unsigned long long)q[0], (unsigned long long)q[1],
                        (unsigned long long)q[2], (unsigned long long)q[3],
                        (unsigned long long)q[4], (unsigned long long)q[5],
                        (unsigned long long)q[6], (unsigned long long)q[7]);
        }
        if (proc && proc->memory && ss->__fp >= 0x10000 && !(ss->__fp & 7)) {
            uint64_t ufp = ss->__fp;
            dprintf(fd, "  UC_BT: %#llx", (unsigned long long)(ss->__lr & UINT64_C(0x0000ffffffffffff)));
            if (cache && (ss->__lr & UINT64_C(0x0000ffffffffffff)) >= cache)
                dprintf(fd, "(+%#llx)", (unsigned long long)((ss->__lr & UINT64_C(0x0000ffffffffffff)) - cache));
            for (int d = 0; d < 16 && ufp >= 0x10000 && !(ufp & 7); ++d) {
                uint64_t pair[2] = {0, 0};
                if (guest_copy_in(proc->memory, ufp, pair, sizeof(pair))) break;
                uint64_t flr = pair[1] & UINT64_C(0x0000ffffffffffff);
                dprintf(fd, " %#llx", (unsigned long long)flr);
                if (cache && flr >= cache)
                    dprintf(fd, "(+%#llx)", (unsigned long long)(flr - cache));
                if (pair[0] <= ufp) break;
                ufp = pair[0];
            }
            dprintf(fd, "\n");
        }
    }
    if (rt) {
        KernelTask *t = &rt->thread.task;
        uint64_t fp = rt->arch.saved_x[29] ? rt->arch.saved_x[29] : t->darwin.trace_fp;
        dprintf(fd, "  tid=%d last_sc=%s(%lld) fp=%#llx\n",
                t->tid, darwin_syscall_name(t->darwin.trace_syscall),
                (long long)t->darwin.trace_syscall, (unsigned long long)fp);
        if (proc && proc->memory && fp >= 0x10000 && !(fp & 7)) {
            dprintf(fd, "  BT:");
            for (int d = 0; d < 16 && fp >= 0x10000 && !(fp & 7); ++d) {
                uint64_t pair[2] = {0, 0};
                if (guest_copy_in(proc->memory, fp, pair, sizeof(pair))) break;
                uint64_t frame_lr = pair[1] & UINT64_C(0x0000ffffffffffff);
                dprintf(fd, " %#llx", (unsigned long long)frame_lr);
                if (cache && frame_lr >= cache)
                    dprintf(fd, "(+%#llx)", (unsigned long long)(frame_lr - cache));
                if (pair[0] <= fp) break;
                fp = pair[0];
            }
            dprintf(fd, "\n");
        }
        dprintf(fd, "  RECENT SYSCALLS (flight recorder):\n");
        dump_darwin_trace_ring(&t->darwin, fd, DARWIN_TRACE_RING);
    }
    if (proc) dump_darwin_process_state(proc, fd);
    close(fd);
}

void darwin_host_crash_report(int linux_sig) {
    if (linux_sig == 4 || linux_sig == 5 || linux_sig == 6 || linux_sig == 7 || linux_sig == 11)
        write_darwin_crash_report(linux_sig, 0, 0, "default_action", NULL, 0, 0);
}

static void start_siginfo_inspector(void) {
    if (siginfo_pipe[0] >= 0) { close(siginfo_pipe[0]); siginfo_pipe[0] = -1; }
    if (siginfo_pipe[1] >= 0) { close(siginfo_pipe[1]); siginfo_pipe[1] = -1; }
    if (pipe(siginfo_pipe) != 0) return;
    fcntl(siginfo_pipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(siginfo_pipe[1], F_SETFD, FD_CLOEXEC);
    fcntl(siginfo_pipe[1], F_SETFL, O_NONBLOCK);
    struct sigaction sa = {.sa_handler = siginfo_handler, .sa_flags = SA_RESTART};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINFO, &sa, NULL);
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    (void)pthread_create(&th, &attr, siginfo_watcher, NULL);
    pthread_attr_destroy(&attr);
}

static void trace_kevents(const GuestMemory *memory, uint64_t address, uint64_t count) {
    for (uint64_t i = 0; i < count && i < 16; ++i) {
        DarwinKevent event;
        if (guest_copy_in(memory, address + i * sizeof(event), &event, sizeof(event))) break;
        if (event.filter == -5)
            dprintf(engine.diagnostic_fd, "elfrun kevent proc pid=%llu flags=%#x notes=%#x status=%lld worker=%d\n",
                    (unsigned long long)event.ident, event.flags, event.fflags, (long long)event.data, getpid());
        if (event.filter != -8) continue;
        if (event.fflags)
            dprintf(engine.diagnostic_fd,
                    "elfrun kevent Mach status=%#x port=%llu flags=%#x size=%llu worker=%d\n",
                    event.fflags, (unsigned long long)event.ident, event.flags,
                    (unsigned long long)event.ext[1], getpid());
        if (event.fflags || event.ext[1] < sizeof(DarwinMachHeader)) continue;
        DarwinMachHeader header;
        if (guest_copy_in(memory, event.ext[0], &header, sizeof(header))) continue;
        dprintf(engine.diagnostic_fd, "elfrun kevent Mach delivery id=%#x port=%u reply=%u size=%u worker=%d\n",
                (uint32_t)header.id, header.local_port, header.remote_port, header.size, getpid());
    }
}

int fixed_native_start_darwin_thread(KernelTask *parent, const DarwinThreadStart *start,
                                      const DarwinAbiThread *thread) {
    FixedProcess *self = process_of(parent->process);
    DarwinThread *child = NULL;
    if (allocate_thread_state(self, &child)) return -LINUX_ENOMEM;
    darwin_thread_upcall(&child->arch, start);
    child->start_pc = start->pc;
    int result = start_guest_thread(self, child, parent, thread, KERNEL_CLONE_FILES | KERNEL_CLONE_FS);
    if (!result && engine.trace)
        trace_kevents(&self->space->memory, start->registers[3], start->registers[5]);
    return result;
}

// A synthetic KernelTask used by host relay/dispatch callbacks (Mach polling, memory pressure,
// Mach ingest) when no guest thread is currently on the stack. Inherit the process's credentials
// from an existing guest thread so workqueue workers spawned from relay callbacks run with the
// process's real UID/GID rather than falling back to kernel_cred_initial() (root).
static void init_holder_task(KernelTask *holder, KernelProcess *proc) {
    *holder = (KernelTask){.process = proc};
    holder->work = &holder->own_work;
    for (KernelTask *t = proc->tasks; t; t = t->next_task) {
        if (t->has_cred) {
            holder->cred = t->cred;
            holder->has_cred = 1;
            holder->secure_exec = t->secure_exec;
            break;
        }
    }
}

static _Atomic int restore_in_progress;
static _Atomic int relay_quiesce;
static _Atomic int relay_in_flight;

static void fixed_native_quiesce_relays(int enable) {
    if (enable) {
        atomic_store_explicit(&relay_quiesce, 1, memory_order_seq_cst);
        while (atomic_load_explicit(&relay_in_flight, memory_order_acquire) > 0) sched_yield();
        darwin_guest_quiesce_relays(1);
    } else {
        darwin_guest_quiesce_relays(0);
        atomic_store_explicit(&relay_quiesce, 0, memory_order_release);
    }
}

static void relay_memory_pressure(void *context) {
    if (atomic_load_explicit(&relay_quiesce, memory_order_acquire)) return;
    dispatch_source_t source = context;
    uint32_t notes = (uint32_t)dispatch_source_get_data(source);
    KernelProcess *proc = darwin_guest_process();
    if (atomic_load_explicit(&proc->freezing, memory_order_acquire)) return;
    kernel_darwin_abi_lock(proc);
    if (!atomic_load_explicit(&relay_quiesce, memory_order_acquire) &&
        !atomic_load_explicit(&proc->freezing, memory_order_acquire)) {
        atomic_fetch_add_explicit(&relay_in_flight, 1, memory_order_acq_rel);
        if (!atomic_load_explicit(&relay_quiesce, memory_order_acquire) &&
            proc->tasks && engine.memory_pressure_source == source) {
            KernelTask holder;
            init_holder_task(&holder, proc);
            holder.darwin.abi_lock_held = 1;
            kernel_current = &holder;
            kernel_darwin_memory_pressure(&holder, darwin_guest_mach_host(), notes);
            kernel_current = NULL;
        }
        atomic_fetch_sub_explicit(&relay_in_flight, 1, memory_order_release);
    }
    kernel_darwin_abi_unlock(proc);
}

int fixed_native_subscribe_memory_pressure(void) {
    if (engine.forked_child) return 0; // Host libdispatch is unsafe after fork() without exec().
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
        DISPATCH_MEMORYPRESSURE_NORMAL | DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
        dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0));
    if (!source) return -LINUX_ENOMEM;
    dispatch_set_context(source, source);
    dispatch_source_set_event_handler_f(source, relay_memory_pressure);
    engine.memory_pressure_source = source;
    dispatch_activate(source);
    return 0;
}

void fixed_native_poll_mach_locked(void) {
    if (!engine.active || !engine.darwin_image ||
        atomic_load_explicit(&restore_in_progress, memory_order_acquire) ||
        atomic_load_explicit(&relay_quiesce, memory_order_acquire))
        return;
    KernelProcess *proc = darwin_guest_process();
    if (!proc->darwin.abi_lock_ready ||
        atomic_load_explicit(&proc->freezing, memory_order_acquire) ||
        !kernel_darwin_needs_mach_poll(proc))
        return;
    kernel_darwin_abi_lock(proc);
    if (!atomic_load_explicit(&relay_quiesce, memory_order_acquire) &&
        !atomic_load_explicit(&proc->freezing, memory_order_acquire)) {
        atomic_fetch_add_explicit(&relay_in_flight, 1, memory_order_acq_rel);
        if (!atomic_load_explicit(&relay_quiesce, memory_order_acquire) &&
            proc->tasks && engine.active && engine.darwin_image) {
            KernelTask holder;
            init_holder_task(&holder, proc);
            holder.darwin.abi_lock_held = 1;
            kernel_current = &holder;
            kernel_darwin_poll_mach(&holder, darwin_guest_mach_host());
            kernel_darwin_kevent_proc_ready(proc);
            kernel_darwin_workqueue_proc_ready(&holder, darwin_guest_mach_host());
            kernel_current = NULL;
        }
        atomic_fetch_sub_explicit(&relay_in_flight, 1, memory_order_release);
    }
    kernel_darwin_abi_unlock(proc);
}

int fixed_native_ingest_mach(uint32_t name, uintptr_t receiver, const void *message, uint32_t capacity) {
    int accepted = 0;
    if (!engine.darwin_image || atomic_load_explicit(&relay_quiesce, memory_order_acquire)) return 0;
    KernelProcess *proc = darwin_guest_process();
    if (atomic_load_explicit(&proc->freezing, memory_order_acquire)) return 0;
    kernel_darwin_abi_lock(proc);
    if (!atomic_load_explicit(&relay_quiesce, memory_order_acquire) &&
        !atomic_load_explicit(&proc->freezing, memory_order_acquire)) {
        atomic_fetch_add_explicit(&relay_in_flight, 1, memory_order_acq_rel);
        if (!atomic_load_explicit(&relay_quiesce, memory_order_acquire) &&
            proc->tasks && engine.darwin_image) {
            KernelTask holder;
            init_holder_task(&holder, proc);
            holder.darwin.abi_lock_held = 1;
            kernel_current = &holder;
            accepted = kernel_darwin_ingest_mach(&holder, darwin_guest_mach_host(),
                                                name, receiver, message, capacity);
            kernel_current = NULL;
        }
        atomic_fetch_sub_explicit(&relay_in_flight, 1, memory_order_release);
    }
    kernel_darwin_abi_unlock(proc);
    return accepted;
}

static int64_t fn_clone_thread(DarwinThread *parent, uint64_t next_pc, const KernelCloneArgs *request) {
    uint64_t flags = request->flags;
    FixedProcess *self = process_of(parent->thread.task.process);
    const GuestMemory *memory = &self->space->memory;
    if (request->stack < 16 || (request->stack & 15) ||
        guest_memory_piece_prefix(memory, (GuestAddress){request->stack - 16}, 16, GUEST_WRITE) != 16 ||
        ((flags & KERNEL_CLONE_PARENT_SETTID) && !writable_tid(memory, request->parent_tid)) ||
        ((flags & (KERNEL_CLONE_CHILD_SETTID | KERNEL_CLONE_CHILD_CLEARTID)) &&
         !writable_tid(memory, request->child_tid)))
        return -14;
    DarwinThread *child = NULL;
    if (allocate_thread_state(self, &child)) return -12;
    memcpy(child->arch.virt_x, parent->arch.virt_x, sizeof(child->arch.virt_x));
    memcpy(child->arch.saved_x, parent->arch.saved_x, sizeof(child->arch.saved_x));
    memcpy(child->arch.saved_v, parent->arch.saved_v, sizeof(child->arch.saved_v));
    child->arch.saved_x[0] = 0;
    aarch64_set_guest_sp(&child->arch, request->stack);
    child->arch.saved_nzcv = parent->arch.saved_nzcv;
    child->arch.saved_fpcr = parent->arch.saved_fpcr;
    child->arch.saved_fpsr = parent->arch.saved_fpsr;
    child->arch.tls = (flags & KERNEL_CLONE_SETTLS) ? request->tls : parent->arch.tls;
    child->set_tid = (flags & KERNEL_CLONE_CHILD_SETTID) ? request->child_tid : 0;
    child->clear_tid = (flags & KERNEL_CLONE_CHILD_CLEARTID) ? request->child_tid : 0;
    child->start_pc = next_pc;
    int error = start_guest_thread(self, child, &parent->thread.task, NULL, flags);
    if (error) return error;
    int64_t visible = kernel_gettid(&child->thread.task);
    if (flags & KERNEL_CLONE_PARENT_SETTID) publish_tid(memory, request->parent_tid, (uint32_t)visible);
    return visible;
}

// Ends the process as killed by Linux signal `signal`, as the host's default action does.
static _Noreturn void terminate_by_signal(int signal) {
    darwin_host_crash_report(signal);
    report_stats();
    darwin_guest_process()->host->proc->default_action(signal);
    darwin_host_end(128 + signal);
}

static const uint64_t inline_vfork_resources = KERNEL_CLONE_FS | KERNEL_CLONE_FILES;
static const uint64_t inline_vfork_options = KERNEL_CLONE_SETTLS | KERNEL_CLONE_CLEAR_SIGHAND;
static const uint64_t inline_vfork_required = KERNEL_CLONE_VM | KERNEL_CLONE_VFORK | 17;

static int64_t start_inline_vfork(DarwinThread *state, GuestContext *regs, const KernelCloneArgs *request) {
    KernelTask *task = &state->thread.task;
    KernelProcess *parent = task->process;
    int error = kernel_clone_check_namespaces(task, request->flags);
    if (error) return error;
    if ((request->flags & ~(inline_vfork_options | inline_vfork_resources)) != inline_vfork_required ||
        kernel_vfork_active(parent))
        return -LINUX_EINVAL;
    if (request->stack && (request->stack < 16 || (request->stack & 15) ||
        guest_memory_piece_prefix(parent->memory, (GuestAddress){request->stack - 16}, 16, GUEST_WRITE) != 16))
        return -LINUX_EFAULT;

    DarwinInlineVfork *state_save = calloc(1, sizeof(*state_save));
    if (!state_save) return -LINUX_ENOMEM;
    KernelProcessTable *table = kernel_process_table(parent);
    unsigned options = request->flags & KERNEL_CLONE_CLEAR_SIGHAND ? KERNEL_CHILD_CLEAR_SIGHAND : 0;
    int32_t pid = kernel_ptable_add_child(table, 0, task->tid, (int)(request->flags & KERNEL_CSIGNAL), 0, options);
    error = pid < 0 ? pid : kernel_ptable_establish_cred(table, pid, kernel_task_cred(task));
    // The child runs on this thread, in this host process, which is its host (core/task/vfork.h).
    KernelPidRecord self;
    if (!error) error = kernel_ptable_get(table, parent->pid, &self);
    if (!error) error = kernel_ptable_set_host(table, pid, self.host, 0);
    state_save->tls = state->arch.tls;
    state_save->clear_tid = state->clear_tid;
    state_save->robust_list = state->robust_list_head;
    task->regs = regs;
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    if (!error)
        error = kernel_vfork_start(task, &state_save->child, request->flags, NULL);
    if (error) {
        pthread_sigmask(SIG_SETMASK, &previous, NULL);
        if (pid > 0) kernel_ptable_discard(table, pid);
        free(state_save);
        return error;
    }
    task->process->pid = pid;
    kernel_task_set_tid(task, pid);
    if (request->stack) parent->abi->set_stack_pointer(regs, request->stack);
    if (request->flags & KERNEL_CLONE_SETTLS) state->arch.tls = request->tls;
    state->clear_tid = state->robust_list_head = 0;
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    return 0;
}

static int64_t finish_inline_vfork(DarwinThread *state, GuestContext *regs, int64_t host, int32_t status) {
    KernelTask *task = &state->thread.task;
    KernelVforkChild *child = kernel_vfork_child(task->process);
    DarwinInlineVfork *save = (DarwinInlineVfork *)child;
    int64_t result = host;
    task->regs = regs;
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    if (!host) kernel_vfork_exit(task, status);
    kernel_vfork_join(task, &result);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    state->arch.tls = save->tls;
    state->clear_tid = save->clear_tid;
    state->robust_list_head = save->robust_list;
    if (kernel_vfork_release(child)) free(save);
    return kernel_ptable_pid_visible(kernel_process_table(task->process), task->process->pid, (int32_t)result);
}

static void shared_fork_child(void);

void fixed_native_fork_child(int host_writes) {
    DarwinThread *state = running_thread();
    // XNU drops the JIT mappings. Only the calling thread survived the fork (of the root: a host
    // process that runs several guest processes forks none); the process's locks are new already
    // (kernel_locks_after_fork, darwin_guest.c), and it holds them as its clone did.
    // The inherited dispatch source belongs to the parent's libdispatch queues.
    engine.memory_pressure_source = NULL;
    engine.forked_child = 1;
    atomic_store_explicit(&relay_quiesce, 0, memory_order_relaxed);
    atomic_store_explicit(&relay_in_flight, 0, memory_order_relaxed);
    engine_locks_init();
    lock_engine_state();
    aarch64_shadow_forked(engine.root.shadow, host_writes);
    shared_fork_child();
    unlock_engine_state();
    engine.root.threads = 1;
    engine.buried = NULL; // the parent's to join
    state->joinable = 0;  // no thread here may join the one this is now
    state->clear_tid = state->robust_list_head = 0;
    stack_t alt = {.ss_sp = state->signal_stack, .ss_size = FN_SIGNAL_STACK_SIZE};
    sigaltstack(&alt, NULL);
    if (engine.darwin_image) {
        kernel_darwin_fork(&darwin_guest_process()->darwin);
        // XNU fork_create_child creates a fresh initial thread in the child: no inherited
        // workqueue/workloop binding, old thread port (so thread_self_trap yields DARWIN_THREAD_SELF),
        // special reply port, voucher, or per-thread credentials.
        DarwinAbiThread *dt = &state->thread.task.darwin;
        dt->stack_bottom = 0;
        dt->pthread = 0;
        dt->workloop = 0;
        dt->self_port = 0;
        dt->special_reply_port = 0;
        dt->priority = 0;
        dt->voucher = 0;
        dt->restart_pending = 0;
        dt->event_manager = 0;
        dt->abi_lock_held = 0;
        dt->has_thread_ids = 0;
        memset(&dt->thread_cred, 0, sizeof(dt->thread_cred));
        dt->cancel_state = 0;
        dt->suspend_count = 0;
        dt->suspend_blocker = NULL;
        dt->receipt_pos = 0;
        dt->kevent_fault_pos = 0;
    }
    darwin_snapshot_gate_forked();
    darwin_guest_after_fork_ready();
    (void)darwin_snapshot_gate_start_peer(NULL);
    start_siginfo_inspector();
}

// ---- The end of a thread, and of a process --------------------------------------------------------

static void process_ended(FixedProcess *self, int status);

// The calling guest thread ends, with the SIGNAL class's locks held (the thread list, the process's
// count of threads), which it lets go of: its robust list and its clear-tid word as Linux's exit does
// them, its record. The last thread of the root ends the host process; the last of a process that
// ends alone ends that process (kernel_inprocess_end), and the host process goes on.
static _Noreturn void exit_thread(DarwinThread *state, int status) {
    atomic_store_explicit(&state->host_mach_thread, 0, memory_order_release);
    KernelTask *task = &state->thread.task;
    FixedProcess *self = process_of(task->process);
    const GuestMemory *memory = &self->space->memory;
    if (state->robust_list_head)
        darwin_futex_exit_robust_list(darwin_guest_futex_table(task->process), memory,
                                      state->robust_list_head, (uint32_t)state->thread.tid);
    if (state->clear_tid && writable_tid(memory, state->clear_tid)) {
        publish_tid(memory, state->clear_tid, 0);
        darwin_futex_wake_word(darwin_guest_futex_table(task->process), memory, state->clear_tid, 1);
    }
    lock_engine_state();
    aarch64_shadow_thread_exit(&state->arch);
    unlock_engine_state();
    if (self->threads == 1 && !ends_alone(task->process)) {
        if (!darwin_host_abilities()->owns_process) {
            int32_t ending = kernel_process_ending(task->process);
            if (ending > 0 && (ending & 127)) status = 128 + (ending & 127);
        }
        darwin_guest_on_exit(status);
        kernel_lock_release(task);
        report_stats();
        darwin_host_end(status);
    }
    darwin_guest_thread_detach(&state->thread);
    int last = --self->threads == 0;
    int do_bury = (state != self->first);
    kernel_lock_release(task);
    if (last) process_ended(self, status);
    // Publish onto engine.buried only after releasing all kernel locks and completing process_ended
    // so reap_buried() -> pthread_join() can never deadlock against relaying or KSYS_LOCK_*.
    kernel_current = NULL;
    if (state->joinable)
        siglongjmp(state->host_return, do_bury ? RETURN_AND_BURY : RETURN_FIRST);
    // The worker's initial thread and the survivor of fork have no joiner.
    pthread_exit(NULL);
}

static DarwinThread *thread_of_task(KernelTask *task) {
    return (DarwinThread *)(void *)((char *)task - offsetof(DarwinThread, thread.task));
}

// KernelThreadHost (core/task/guest_thread.h): how a thread of this engine ends, or its process.
__attribute__((noreturn)) static void thread_exit(KernelTask *task, int status) {
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL); // as exit_thread wants
    exit_thread(thread_of_task(task), status);
}

__attribute__((noreturn)) static void process_exit(KernelTask *task, int status) {
    gdb_rsp_on_exit(task->process, (status & 0xff) << 8); // a debugger's session hears of it
    darwin_guest_on_exit(status);
    report_stats();
    darwin_host_end(status);
}

__attribute__((noreturn)) static void process_dies(KernelTask *task, int signal) {
    (void)task;
    terminate_by_signal(signal);
}

// The inline vfork child the thread runs ends with wait status `status`, in the table alone; the
// thread is its parent's again, with the parent's registers in task->regs.
static int64_t vfork_end(KernelTask *task, int32_t status) {
    return finish_inline_vfork(thread_of_task(task), task->regs, 0, status);
}

static const KernelThreadHost thread_host = {.inprocess = &engine.inprocess,
                                             .thread_exit = thread_exit,
                                             .process_exit = process_exit,
                                             .process_dies = process_dies,
                                             .vfork_end = vfork_end,
                                             .dying = gdb_rsp_on_exit};

// The thread goes back into translated code at `pc` with no lock held; NULL when there is none.
static uintptr_t enter_guest(FixedProcess *self, AArch64ThreadState *arch_state, uint64_t pc) {
    lock_engine();
    uintptr_t shadow = aarch64_shadow_enter_locked(self->shadow, arch_state, pc);
    unlock_engine();
    return shadow;
}

static uintptr_t enter_exec(FixedProcess *self, DarwinThread *state) {
    AArch64ThreadState *arch = &state->arch;
    state->exec_pending = 0;
    state->thread.task.regs = NULL;
    state->thread.task.darwin = (DarwinAbiThread){0};
    memset(arch->saved_x, 0, sizeof(arch->saved_x));
    memset(arch->virt_x, 0, sizeof(arch->virt_x));
    memset(arch->saved_v, 0, sizeof(arch->saved_v));
    arch->saved_nzcv = 0;
    arch->saved_fpcr = 0;
    arch->saved_fpsr = 0;
    arch->tls = 0;
    arch->ret_top = 0;
    arch->fixed_bias = self->fixed_bias;
    aarch64_shadow_thread_attach(self->shadow, arch); // a guest window's x27 again
    aarch64_set_guest_sp(arch, state->pending_sp.value);
    state->clear_tid = 0;
    state->robust_list_head = 0;
    uint64_t entry = state->pending_entry.value;
    uintptr_t shadow = enter_guest(self, arch, entry);
    if (!shadow) fatal_guest_stop(entry, entry, SIGSEGV, "invalid exec entry PC");
    darwin_jit_write_protect(1);
    return shadow;
}

// Non-blocking, non-VM-mutating Darwin syscalls that do not take abi_lock (so they cannot
// deadlock with fixed_native_darwin_rendezvous) and never exit/fork/exec/deliver signals.
// Keeping the thread pinned across these calls avoids two engine.lock acquisitions per syscall.
static int darwin_syscall_can_stay_pinned(int64_t number) {
    switch (number) {
    case -28: // mach_task_self
    case -89: // mach_timebase_info
    case 20:  // getpid
    case 24:  // getuid
    case 25:  // geteuid
    case 39:  // getppid
    case 43:  // getegid
    case 47:  // getgid
    case 116: // gettimeofday
    case 169: case 170: // csops, csops_audittoken
    case 178: case 179: case 180: // kdebug_trace*
    case 199: // lseek
    case 234: case 235: // getxattr, fgetxattr
    case 302: case 303: case 304: // psynch_mutexdrop, psynch_cvbroad, psynch_cvsignal
    case 308: case 309: case 312: // psynch_rw_unlock, psynch_rw_unlock2, psynch_cvclrprepost
    case 327: // issetugid
    case 338: case 339: case 340: // stat64, fstat64, lstat64
    case 372: // thread_selfid
    case 516: // ulock_wake
        return 1;
    default:
        return 0;
    }
}

static uintptr_t darwin_syscall(DarwinThread *state, uint64_t next_pc) {
    AArch64ThreadState *arch = &state->arch;
    KernelTask *task = &state->thread.task;
    int64_t number = (int64_t)arch->saved_x[16];
    int stayed_pinned = darwin_syscall_can_stay_pinned(number) &&
                        !engine.threaded && !engine.trace && !arch->sync_hi &&
                        !gdb_rsp_active() &&
                        !__atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE) &&
                        !atomic_load_explicit(&arch->shadow_reentry, memory_order_relaxed) &&
                        arch->shadow_link != NULL;
    if (!stayed_pinned) {
        lock_engine();
        aarch64_shadow_leave_locked(arch);
        unlock_engine();
    }
    FixedProcess *self = process_of(task->process);
    const GuestMemory *memory = &self->space->memory;
    kernel_current = task;
    __atomic_add_fetch(&engine.syscalls, 1, __ATOMIC_RELAXED);

    DarwinThreadStart continuation = {0};
    uint32_t message_id = (uint32_t)(arch->saved_x[4] >> 32);
    if (engine.trace && number == -47 && (message_id == DARWIN_BOOTSTRAP_LOOKUP || message_id == 0x40000324)) {
        uint64_t msg_addr = arch->saved_x[0];
        uint32_t length = (uint32_t)(arch->saved_x[2] >> 32);
        if (arch->saved_x[1] & UINT64_C(0x100000000)) {
            struct { uint64_t data; uint64_t rcv_addr; uint32_t send_size; uint32_t rcv_size; } vec;
            if (!guest_copy_in(memory, msg_addr, &vec, sizeof(vec))) {
                msg_addr = vec.data;
                length = vec.send_size;
            } else {
                length = 0;
            }
        }
        char buffer[DARWIN_BOOTSTRAP_MESSAGE_MAX];
        if (length && length <= sizeof(buffer) && !guest_copy_in(memory, msg_addr, buffer, length)) {
            for (uint32_t i = 0; i + 10 < length; ++i) {
                if (memcmp(buffer + i, "com.apple.", 10)) continue;
                const char *end = memchr(buffer + i, 0, length - i);
                if (end) dprintf(engine.diagnostic_fd, "elfrun guest bootstrap lookup tid=%u %.*s\n",
                                 (unsigned)task->darwin.self_port, (int)(end - (buffer + i)), buffer + i);
                break;
            }
        }
    }
    if (engine.trace && number == -47 && message_id == 3403 &&
        (uint32_t)arch->saved_x[3] == DARWIN_TASK_SELF &&
        !(arch->saved_x[1] & UINT64_C(0x100000000))) {
        struct {
            DarwinMachHeader header;
            uint32_t count;
            DarwinMachPortDescriptor ports[3];
        } request;
        if ((arch->saved_x[2] >> 32) == sizeof(request) &&
            !guest_copy_in(memory, arch->saved_x[0], &request, sizeof(request)) && request.count == 3)
            dprintf(engine.diagnostic_fd, "elfrun Mach register ports=%u,%u,%u worker=%d\n",
                    request.ports[0].name, request.ports[1].name, request.ports[2].name, getpid());
    }
    if (engine.trace && number == 220) {
        uint32_t attributes[6];
        char path[1024];
        if (!guest_copy_in(memory, arch->saved_x[1], attributes, sizeof(attributes)) &&
            !guest_copy_string(memory, arch->saved_x[0], path, sizeof(path)))
            dprintf(engine.diagnostic_fd, "elfrun getattrlist common=%#x volume=%#x directory=%#x file=%#x fork=%#x %s\n",
                    attributes[1], attributes[2], attributes[3], attributes[4], attributes[5], path);
    }
    if (engine.trace && number == -47)
        dprintf(engine.diagnostic_fd,
                "elfrun Mach msg2 enter tid=%u id=%#x destination=%u reply=%u receive=%u opts=%#llx worker=%d\n",
                (unsigned)task->darwin.self_port, message_id, (unsigned)arch->saved_x[3],
                (unsigned)(arch->saved_x[3] >> 32), (unsigned)(arch->saved_x[5] >> 32),
                (unsigned long long)arch->saved_x[1], getpid());
    if (engine.trace && (number == -36 || number == -38)) {
        dprintf(engine.diagnostic_fd, "elfrun sem_wait enter tid=%d(p=%#x) num=%lld port=%#llx worker=%d\n",
                task->tid, (unsigned)task->darwin.self_port, (long long)number,
                (unsigned long long)arch->saved_x[0], getpid());
    }
    if (engine.trace && number == -47 && (message_id & 0xff000000u) == 0x40000000u)
        dprintf(engine.diagnostic_fd, "elfrun XPC msg2 begin id=%#x destination=%u reply=%u worker=%d\n",
                message_id, (unsigned)arch->saved_x[3], (unsigned)(arch->saved_x[3] >> 32), getpid());
    // A guest exec can replace the address space once the caller is the only guest thread.
    GuestSyscallResult result = {.value = -LINUX_EOPNOTSUPP};
    uint64_t second_result = arch->saved_x[1];
    enum DarwinPlatformCode old_platform_code = task->process->darwin.platform_code;
    task->darwin.trace_syscall = number;
    task->darwin.trace_arg0 = arch->saved_x[0];
    task->darwin.trace_arg1 = arch->saved_x[1];
    task->darwin.trace_arg5 = arch->saved_x[5];
    task->darwin.trace_pc = next_pc - 4;
    task->darwin.trace_fp = arch->saved_x[29];
    task->darwin.trace_enter_ns = kernel_clock_monotonic_ns();
    task->darwin.trace_in_syscall = 1;
    if (task->record.log) record_enter(task, REC_DARWIN, (int)number, next_pc - 4);
    if (engine.trace && engine.darwin_image && number == 328 && arch->saved_x[1] == 6) {
        dprintf(engine.diagnostic_fd, "elfrun Darwin abort tid=%d pc=%#llx lr=%#llx cache=%#llx worker=%d\n",
                task->tid, (unsigned long long)(next_pc - 4), (unsigned long long)arch->saved_x[30],
                (unsigned long long)task->process->darwin.shared_cache_base, getpid());
        trace_darwin_frames(task->process->memory, "abort", arch->saved_x[29]);
    }
    enum { DARWIN_SIGRETURN = 184 };
    if (number == DARWIN_SIGRETURN) {
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        result.value = darwin_sigreturn(task, arch, &next_pc);
        kernel_lock_release(task);
    } else if (number != 59 || fixed_native_exec_ready())
        result = kernel_darwin_syscall(task, darwin_guest_mach_host(),
                                      number, arch->saved_x, &arch->tls, &second_result, &continuation);
    // Process teardown wakes blocked Mach receivers. A sibling marked for exit
    // must not resume a guest run loop with a port that teardown just destroyed.
    if (!result.exited && __atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE))
        result = (GuestSyscallResult){.exited = GUEST_EXIT_THREAD};
    if (task->record.log) record_return(task, result.value, result.exited);
    task->darwin.trace_in_syscall = 0;
    if (engine.trace && old_platform_code != task->process->darwin.platform_code)
        dprintf(engine.diagnostic_fd, "elfrun Darwin platform identity verified=%d syscall=%lld worker=%d\n",
                task->process->darwin.platform_code == DARWIN_PLATFORM_CODE_VERIFIED, (long long)number, getpid());
    if (number == 2 && result.value >= 0) {
        if (!result.value) fixed_native_fork_child(0);
        // Darwin's fork wrapper selects the child's zero return using the second result.
        second_result = result.value == 0;
    }
    if (engine.trace && number == -47)
        dprintf(engine.diagnostic_fd,
                "elfrun Mach msg2 id=%u destination=%u reply=%u receive=%u capacity=%u worker=%d\n",
                (unsigned)(arch->saved_x[4] >> 32), (unsigned)arch->saved_x[3],
                (unsigned)(arch->saved_x[3] >> 32), (unsigned)(arch->saved_x[5] >> 32),
                (unsigned)arch->saved_x[6], getpid());
    if (engine.trace && number == -47 && message_id == 3404 && !result.value &&
        (uint32_t)arch->saved_x[3] == DARWIN_TASK_SELF &&
        !(arch->saved_x[1] & UINT64_C(0x100000000))) {
        struct {
            DarwinMachHeader header;
            uint32_t count;
            DarwinMachPortDescriptor ports[3];
        } reply;
        if (arch->saved_x[6] >= sizeof(reply) &&
            !guest_copy_in(memory, arch->saved_x[0], &reply, sizeof(reply)) && reply.count == 3)
            dprintf(engine.diagnostic_fd, "elfrun Mach lookup ports=%u,%u,%u worker=%d\n",
                    reply.ports[0].name, reply.ports[1].name, reply.ports[2].name, getpid());
    }
    if (engine.trace && number == -47 && (result.value || (arch->saved_x[1] & 3u) == 1u) &&
        (arch->saved_x[2] & UINT64_C(0x80000000)) &&
        !(arch->saved_x[1] & UINT64_C(0x100000000))) {
        struct {
            DarwinMachHeader header;
            uint32_t count;
            DarwinMachPortDescriptor first;
        } message;
        if ((arch->saved_x[2] >> 32) >= sizeof(message) &&
            !guest_copy_in(memory, arch->saved_x[0], &message, sizeof(message)) && message.count &&
            (result.value || (!message.first.type && message.first.disposition == 16)))
            dprintf(engine.diagnostic_fd, "elfrun Mach send descriptors=%u first_type=%u disposition=%u result=%lld worker=%d\n",
                    message.count, message.first.type, message.first.disposition, (long long)result.value, getpid());
    }
    if (engine.trace && number == -24 && result.value) {
        uint32_t options[2];
        if (!guest_copy_in(memory, arch->saved_x[1], options, sizeof(options)))
            dprintf(engine.diagnostic_fd, "elfrun Mach port construct flags=%#x qlimit=%u\n", options[0], options[1]);
    }
    if (engine.trace && number == 521) {
        char reason[512];
        if (!guest_copy_string(memory, arch->saved_x[4], reason, sizeof(reason)))
            dprintf(engine.diagnostic_fd, "elfrun Darwin abort: %s\n", reason);
        trace_darwin_frames(memory, "abort", arch->saved_x[29]);
    }
    if (engine.trace && number == 136) {
        char path[DARWIN_PATH_MAX];
        if (!guest_copy_string(memory, arch->saved_x[0], path, sizeof(path)))
            dprintf(engine.diagnostic_fd, "elfrun Darwin mkdir path=%s -> %lld worker=%d\n",
                    path, (long long)result.value, getpid());
    }
    if (engine.trace && number == 381) {
        char policy[64];
        if (!guest_copy_string(memory, arch->saved_x[0], policy, sizeof(policy))) {
            unsigned command = (uint32_t)arch->saved_x[1];
            int sandbox = !strcmp(policy, "Sandbox");
            if (result.value == -LINUX_ENOSYS || sandbox)
                dprintf(engine.diagnostic_fd, "elfrun Darwin MAC policy=%s call=%u worker=%d\n",
                        policy, command, getpid());
            if (sandbox && command == DARWIN_SANDBOX_SET_STORAGE_LABEL) {
                struct { uint64_t fd, label; } request;
                char label[64];
                if (!guest_copy_in(memory, arch->saved_x[2], &request, sizeof(request)) &&
                    !guest_copy_string(memory, request.label, label, sizeof(label)))
                    dprintf(engine.diagnostic_fd, "elfrun Darwin rootless storage fd=%llu label=\"%s\" -> %lld worker=%d\n",
                            (unsigned long long)request.fd, label, (long long)result.value, getpid());
            } else if (sandbox && command == DARWIN_SANDBOX_CHECK) {
                DarwinSandboxQuery request;
                char operation[64], name[256];
                if (!guest_copy_in(memory, arch->saved_x[2], &request, sizeof(request)) &&
                    !guest_copy_string(memory, request.operation, operation, sizeof(operation))) {
                    if (darwin_sandbox_is_name_filter(request.filter) && darwin_sandbox_mach_operation(operation) &&
                        !guest_copy_string(memory, request.argument, name, sizeof(name)))
                        dprintf(engine.diagnostic_fd, "elfrun Darwin Sandbox %s name=%s pid=%llu version=%llu -> %lld worker=%d\n",
                                operation, name, (unsigned long long)request.pid, (unsigned long long)request.pid_version,
                                (long long)result.value, getpid());
                    if (darwin_sandbox_service_operation(operation)) {
                        uint64_t decision;
                        int64_t outcome = result.value;
                        if (!outcome && !guest_copy_in(memory, request.decision, &decision, sizeof(decision)))
                            outcome = (int64_t)decision;
                        dprintf(engine.diagnostic_fd,
                                "elfrun Darwin Sandbox %s filter=%llu pid=%llu version=%llu -> %lld worker=%d\n",
                                operation, (unsigned long long)request.filter, (unsigned long long)request.pid,
                                (unsigned long long)request.pid_version, (long long)outcome, getpid());
                    }
                }
            } else if (sandbox && command == DARWIN_SANDBOX_APPLY_PROFILE) {
                DarwinSandboxApply request;
                if (!guest_copy_in(memory, arch->saved_x[2], &request, sizeof(request)))
                    dprintf(engine.diagnostic_fd, "elfrun Darwin Sandbox profile bytes=%llu status=%s -> %lld worker=%d\n",
                            (unsigned long long)request.size, result.value == 0 ? "installed" : "rejected",
                            (long long)result.value, getpid());
            }
        }
    }
    if (engine.trace && number == 244 && result.value < 0) {
        char path[DARWIN_PATH_MAX];
        uint64_t descriptor[18] = {0};
        uint16_t flags = 0;
        if (!guest_copy_string(memory, arch->saved_x[1], path, sizeof(path)) &&
            (!arch->saved_x[2] || !guest_copy_in(memory, arch->saved_x[2], descriptor, sizeof(descriptor)))) {
            if (descriptor[0] >= sizeof(flags)) guest_copy_in(memory, descriptor[1], &flags, sizeof(flags));
            dprintf(engine.diagnostic_fd, "elfrun Darwin spawn path=%s flags=%#x sections=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
                    path, flags, (unsigned long long)descriptor[0], (unsigned long long)descriptor[2],
                    (unsigned long long)descriptor[4], (unsigned long long)descriptor[6],
                    (unsigned long long)descriptor[8], (unsigned long long)descriptor[10],
                    (unsigned long long)descriptor[12], (unsigned long long)descriptor[14],
                    (unsigned long long)descriptor[16]);
            DarwinSpawnPortActions header;
            if (descriptor[4] >= sizeof(header) &&
                !guest_copy_in(memory, descriptor[5], &header, sizeof(header)) && header.count <= 16 &&
                descriptor[4] == sizeof(header) + (uint64_t)header.count * sizeof(DarwinSpawnPortAction)) {
                for (uint32_t i = 0; i < header.count; ++i) {
                    DarwinSpawnPortAction action;
                    if (guest_copy_in(memory, descriptor[5] + sizeof(header) + i * sizeof(action),
                                      &action, sizeof(action))) break;
                    dprintf(engine.diagnostic_fd, "elfrun Darwin spawn port action=%u which=%u port=%u\n",
                            action.type, action.which, action.name);
                }
            }
            DarwinSpawnMacExtension extension;
            if (descriptor[6] >= sizeof(header) &&
                !guest_copy_in(memory, descriptor[7], &header, sizeof(header)) && header.count <= 8 &&
                descriptor[6] == sizeof(header) + (uint64_t)header.count * sizeof(extension)) {
                for (uint32_t i = 0; i < header.count; ++i) {
                    if (guest_copy_in(memory, descriptor[7] + sizeof(header) + i * sizeof(extension),
                                      &extension, sizeof(extension))) break;
                    dprintf(engine.diagnostic_fd, "elfrun Darwin spawn policy=%.*s size=%llu\n",
                            (int)sizeof(extension.policy), extension.policy, (unsigned long long)extension.size);
                }
            }
        }
    }
    if (engine.trace && (number == 374 || number == 375) && arch->saved_x[2]) {
        DarwinKevent event;
        if (!guest_copy_in(memory, arch->saved_x[1], &event, sizeof(event)))
            dprintf(engine.diagnostic_fd, "elfrun kevent filter=%d ident=%#llx flags=%#x note=%#x options=%#llx\n",
                    event.filter, (unsigned long long)event.ident, (unsigned)event.flags, event.fflags,
                    (unsigned long long)arch->saved_x[7]);
    }
    if (engine.trace && (number == 374 || number == 375) && result.value > 0)
        trace_kevents(memory, arch->saved_x[3], (uint64_t)result.value);
    if (engine.trace && number == 368 && (arch->saved_x[0] == 0x40 || arch->saved_x[0] == 0x100) &&
        continuation.pc) {
        trace_kevents(memory, continuation.registers[3], continuation.registers[5]);
        for (uint64_t i = 0; i < continuation.registers[5]; ++i) {
            DarwinKevent event;
            if (guest_copy_in(memory, continuation.registers[3] + i * sizeof(event), &event, sizeof(event)))
                break;
            dprintf(engine.diagnostic_fd, "elfrun workqueue event filter=%d ident=%#llx flags=%#x note=%#x data=%lld\n",
                    event.filter, (unsigned long long)event.ident, (unsigned)event.flags, event.fflags,
                    (long long)event.data);
        }
    }
    if (engine.trace)
        dprintf(engine.diagnostic_fd,
                "elfrun Darwin %s(%lld)(%#llx,%#llx,%#llx,%#llx,%#llx,%#llx) tid=%d(p=%#x) pc=%#llx -> %lld worker=%d\n",
                darwin_syscall_name(number), (long long)number,
                (unsigned long long)arch->saved_x[0], (unsigned long long)arch->saved_x[1],
                (unsigned long long)arch->saved_x[2], (unsigned long long)arch->saved_x[3],
                (unsigned long long)arch->saved_x[4], (unsigned long long)arch->saved_x[5],
                task->tid, (unsigned)task->darwin.self_port,
                (unsigned long long)(next_pc - 4), (long long)result.value, getpid());
    if (state->exec_pending) {
        if (stayed_pinned) {
            lock_engine();
            aarch64_shadow_leave_locked(arch);
            unlock_engine();
        }
        return enter_exec(self, state);
    }
    if (result.exited == GUEST_EXIT_THREAD) {
        if (stayed_pinned) {
            lock_engine();
            aarch64_shadow_leave_locked(arch);
            unlock_engine();
        }
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        exit_thread(state, (int)result.value);
    }
    if (result.exited) {
        if (stayed_pinned) {
            lock_engine();
            aarch64_shadow_leave_locked(arch);
            unlock_engine();
        }
        int status = (int)result.value;
        if (ends_alone(task->process)) {
            kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
            kernel_process_end_request(task->process, (status & 0xff) << 8);
            kernel_process_end_apply(task->process);
            exit_thread(state, 0);
        }
        gdb_rsp_on_exit(task->process, status);
        darwin_guest_on_exit(status);
        report_stats();
        darwin_host_end(status);
    }
    const uint64_t carry = UINT64_C(1) << 29;
    if (number == DARWIN_SIGRETURN && !result.value) {
        // The trampoline restored x0, x1 and NZCV along with the other registers.
    } else if (result.value == -LINUX_ERESTARTNOINTR) {
        // Rewind to the svc #0x80 instruction so after snapshot thaw/restore the thread
        // seamlessly re-enters the blocking Darwin syscall/workqueue wait.
        // For WQOPS_THREAD_KEVENT_RETURN (0x100), the kevent changes were already applied
        // before parking in return_worker(), so resume as plain WQOPS_THREAD_RETURN (0x40).
        if (number == 368 && arch->saved_x[0] == 0x100) {
            arch->saved_x[0] = 0x40;
            arch->saved_x[1] = 0;
            arch->saved_x[2] = 0;
        }
        next_pc -= 4;
    } else if (number < 0) {
        arch->saved_x[0] = result.value < 0 ? KERN_NOT_SUPPORTED : (uint64_t)result.value;
    } else if ((number == 515 || number == 516 || number == 544) && (arch->saved_x[0] & 0x1000000u)) {
        arch->saved_nzcv &= ~carry;
        arch->saved_x[0] = result.value < 0 ? (uint64_t)-(int64_t)darwin_abi_errno((int)-result.value) :
                                             (uint64_t)result.value;
    } else if (result.value < 0) {
        arch->saved_nzcv |= carry;
        arch->saved_x[0] = (uint64_t)darwin_abi_errno((int)-result.value);
    } else {
        arch->saved_nzcv &= ~carry;
        arch->saved_x[0] = (uint64_t)result.value;
        arch->saved_x[1] = second_result;
    }
    if (continuation.pc) {
        darwin_thread_upcall(arch, &continuation);
        next_pc = continuation.pc;
    }
    // A sibling may have taken a shared signal since a masked wait returned.
    // Delivery also restores the saved mask when no handler runs.
    if (task->has_saved_mask || kernel_signal_deliverable(task)) {
        if (stayed_pinned) {
            lock_engine();
            aarch64_shadow_leave_locked(arch);
            unlock_engine();
            stayed_pinned = 0;
        }
        GuestContext regs = {.v = arch->saved_v};
        aarch64_shadow_save_context(&regs, arch, next_pc);
        kernel_thread_safe_point(&thread_host, task, &regs, NULL);
        next_pc = aarch64_shadow_load_context(arch, &regs);
    } else if (task->locks_held) {
        // A local kill may take SIGNAL even when the target blocks the signal.
        kernel_lock_release(task);
    }
    if (stayed_pinned) {
        if (!atomic_load_explicit(&arch->shadow_reentry, memory_order_relaxed)) {
            uintptr_t shadow = aarch64_shadow_lookup_pinned(self->shadow, arch, next_pc);
            if (shadow) return shadow;
        }
        lock_engine();
        aarch64_shadow_leave_locked(arch);
        uintptr_t shadow = aarch64_shadow_enter_locked(self->shadow, arch, next_pc);
        unlock_engine();
        if (!shadow) fatal_guest_stop(next_pc, next_pc, SIGSEGV, "invalid Darwin syscall continuation PC");
        return shadow;
    }
    uintptr_t shadow = enter_guest(self, arch, next_pc);
    if (!shadow) fatal_guest_stop(next_pc, next_pc, SIGSEGV, "invalid Darwin syscall continuation PC");
    return shadow;
}
uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *arch_state, uint64_t next_pc) {
    if (engine.darwin_image) return darwin_syscall((DarwinThread *)arch_state, next_pc);
    DarwinThread *state = (DarwinThread *)arch_state;
    KernelTask *task = &state->thread.task;
    GuestSyscall call = {.number = arch_state->saved_x[8]};
    // Stay pinned for quiet identity reads and nonblocking private futex
    // mismatches with resident memory. The dispatch loop checks for a kick
    // and looks up the continuation again before executing another instruction.
    int64_t value;
    if (engine.threaded && !darwin_host_abilities()->owns_process && !engine.trace && !arch_state->sync_hi &&
        !gdb_rsp_active() && !__atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE) &&
        !atomic_load_explicit(&arch_state->threaded.interrupt_pending, memory_order_relaxed) &&
        (kernel_syscall_fast(task, GUEST_AARCH64, call.number, &value) ||
         (call.number == 98 && !engine.lazy_host && kernel_syscall_quiet(task) &&
          kernel_futex_try_mismatch(darwin_guest_futex_table(task->process), task, arch_state->saved_x, &value)))) {
        __atomic_add_fetch(&engine.syscalls, 1, __ATOMIC_RELAXED);
        arch_state->saved_x[0] = (uint64_t)value;
        arch_state->threaded.pc = next_pc;
        return (uintptr_t)aarch64_threaded_entry;
    }
    for (int i = 0; i < 6; ++i) call.args[i] = arch_state->saved_x[i];

    // Out of translated code, the thread is the kernel's: the dispatcher takes the locks of the
    // call's class (core/syscall_table.c), and the calls this file answers itself take theirs.
    lock_engine();
    aarch64_shadow_leave_locked(arch_state);
    unlock_engine();
    kernel_current = task;
    FixedProcess *self = process_of(task->process);
    GuestMemory *memory = &self->space->memory;
    state->syscall_pc = next_pc;
    if (!kernel_seccomp_mode(task) && call.number == 113 && call.args[0] <= 7 && call.args[1]) {
        __atomic_add_fetch(&engine.syscalls, 1, __ATOMIC_RELAXED);
        GuestSyscallResult res = linux_aarch64_syscall(task, &call);
        kernel_lock_release(task);
        arch_state->saved_x[0] = (uint64_t)res.value;
        return enter_guest(self, arch_state, next_pc);
    }

    // The registers as the call found them, for what it changes (core/task/sys_signal.h).
    GuestContext regs;
    aarch64_shadow_save_context(&regs, arch_state, next_pc);
    call.regs = &regs;
    task->regs = &regs;

    __atomic_add_fetch(&engine.syscalls, 1, __ATOMIC_RELAXED);
    GuestSyscallResult result = {0};
    if (kernel_seccomp_check(task, GUEST_AARCH64, &call, &result)) {
        if (engine.seccomp_trace)
            dprintf(engine.diagnostic_fd, "vmia seccomp blocked pid=%d tid=%d syscall=%llu result=%lld\n",
                    getpid(), task->tid, call.number, result.value);
        goto syscall_exit;
    }
    call.seccomp_checked = 1;
    kernel_seccomp_sync_creds(task);
    int host_writes = 1;
    switch (call.number) {
    case 21:  // epoll_ctl
    case 22:  // epoll_pwait stages its output
    case 441: // epoll_pwait2 stages its output
    case 46:  // ftruncate
    case 47:  // fallocate
    case 57:  // close
    case 64:  // write
    case 66:  // writev
    case 68:  // pwrite64
    case 82:  // fsync
    case 83:  // fdatasync
    case 98:  // futex
    case 101: // nanosleep
    case 115: // clock_nanosleep
    case 124: // sched_yield
    case 129: // kill
    case 130: // tkill
    case 131: // tgkill
    case 135: // rt_sigprocmask
    case 172: // getpid
    case 173: // getppid
    case 178: // gettid
    case 206: // sendto
    case 211: // sendmsg
    case 215: // munmap
    case 226: // mprotect
    case 227: // msync
    case 233: // madvise
        host_writes = 0;
        break;
    case 63: // read
    case 65: // readv
        // Kernel files stage these reads and use the exact writeback hook after any blocking.
        host_writes = !task->process->files;
        break;
    case 73: // ppoll
        host_writes = !task->process->host->events || !task->process->host->events->poll;
        break;
    default:
        break;
    }
    if (host_writes) fixed_native_host_enter(self);

    switch (call.number) {
    case 73: // ppoll (check pending signals before blocking pause()/ppoll(0,0,0,0))
        if (call.args[1] == 0 && !call.args[2] && kernel_signal_deliverable(task)) {
            result.value = -LINUX_EINTR;
        } else {
            result = linux_aarch64_syscall(task, &call);
        }
        break;
    case 96:
        state->clear_tid = call.args[0];
        result.value = kernel_gettid(task);
        break;
    case 99: // set_robust_list
        if (call.args[1] != 24) result.value = -LINUX_EINVAL;
        else { state->robust_list_head = call.args[0]; result.value = 0; }
        break;
    case 100: { // get_robust_list
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL); // the thread list, guest memory
        int32_t pid = (int32_t)call.args[0];
        int32_t tid = kernel_ptable_pid_resolve(kernel_process_table(task->process), task->process->pid, pid);
        DarwinThread *t = (pid == 0) ? state : (tid > 0 ? find_thread_by_tid_locked(tid) : NULL);
        if (!t) { result.value = -LINUX_ESRCH; break; }
        uint64_t head = t->robust_list_head, len = 24;
        if (guest_memory_piece_prefix(memory, (GuestAddress){call.args[1]}, 8, GUEST_WRITE) != 8 ||
            guest_memory_piece_prefix(memory, (GuestAddress){call.args[2]}, 8, GUEST_WRITE) != 8) {
            result.value = -LINUX_EFAULT;
            break;
        }
        guest_memory_write(memory, call.args[1], &head, 8);
        guest_memory_write(memory, call.args[2], &len, 8);
        result.value = 0;
        break;
    }
    case 123: { // sched_getaffinity
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL); // the thread list, guest memory
        int32_t tid = kernel_ptable_pid_resolve(kernel_process_table(task->process), task->process->pid,
                                                (int32_t)call.args[0]);
        result.value = call.args[0] && (!tid || !find_thread_by_tid_locked(tid)) ? -LINUX_ESRCH
                      : fn_affinity(memory, call.args);
        break;
    }
    case 179:
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        result.value = fn_sysinfo(memory, call.args[0]);
        break;
    case 220:
    case 435: {
        // The thread list, the tables a child copies or shares, its tid words: as the dispatcher's
        // class of clone.
        kernel_lock_acquire(task, KSYS_LOCK_ALL);
        if (task->exiting) { result.exited = GUEST_EXIT_THREAD; break; }
        KernelCloneArgs request;
        int kind = call.number == 220 ? kernel_clone_decode(GUEST_AARCH64, call.args, &request)
                    : kernel_clone3_decode(task->process->memory, task->process->abi->task_size, call.args[0], call.args[1], &request);
        if (kind < 0) { result.value = kind; break; }
        // No pidfds without the instance's process table (core/task/pidfd.h).
        if (request.flags & KERNEL_CLONE_PIDFD) { result.value = -LINUX_EINVAL; break; }
        uint64_t flags = request.flags;
        // Sharing files or cwd alone does not suspend the parent. A guest window
        // can keep both processes in this host and share their kernel resources.
        if (kind == KERNEL_TASK_PROCESS && !engine.inprocess && (flags & inline_vfork_resources) &&
            !(flags & KERNEL_CLONE_VFORK)) {
            result.value = -LINUX_EOPNOTSUPP;
            break;
        }
        if (kind == KERNEL_TASK_PROCESS &&
            (flags & ~(inline_vfork_options | inline_vfork_resources)) == inline_vfork_required) {
            result.value = start_inline_vfork(state, &regs, &request);
            break;
        }
        if (kernel_vfork_active(task->process)) { result.value = -LINUX_ENOSYS; break; }
        if (kind == KERNEL_TASK_THREAD) {
            result.value = fn_clone_thread(state, next_pc, &request);
            break;
        }
        result.value = kernel_clone_guest(task, request, kind);
        // A fork into this host process (fixed_native_thread_fork) returns here in the parent only.
        if (result.value != 0 || engine.inprocess) break;
        fixed_native_fork_child(host_writes);
        state->clear_tid = (flags & KERNEL_CLONE_CHILD_CLEARTID) ? request.child_tid : 0;
        if (request.stack) task->process->abi->set_stack_pointer(&regs, request.stack);
        break;
    }
    default:
        result = linux_aarch64_syscall(task, &call);
        break;
    }

    if (host_writes) fixed_native_host_leave(self);
    if (engine.seccomp_trace && result.value == 0 &&
        ((call.number == 277 && call.args[0] == 1) ||
         (call.number == 167 && call.args[0] == 22 && call.args[1] == 2)))
        dprintf(engine.diagnostic_fd, "vmia seccomp installed pid=%d tid=%d mode=%d\n",
                getpid(), task->tid, kernel_seccomp_mode(task));

syscall_exit:
    if (engine.trace)
        dprintf(engine.diagnostic_fd,
                "vmia fixed_native syscall %llu(%#llx,%#llx,%#llx,%#llx,%#llx,%#llx) = %lld [tid=%d]\n",
                call.number, call.args[0], call.args[1], call.args[2], call.args[3],
                call.args[4], call.args[5], result.value, state->thread.tid);

    if (state->exec_pending && self->moved) leave_engine(state, &call, result);
    // execve replaced the program: the thread's state is the new program's, at its entry, and the
    // call ends as any other in those registers (a tracer's exit stop sees them).
    if (state->exec_pending) {
        state->exec_pending = 0;
        state->thread.task.darwin = (DarwinAbiThread){0};
        memset(arch_state->saved_x, 0, sizeof(arch_state->saved_x));
        memset(arch_state->virt_x, 0, sizeof(arch_state->virt_x));
        memset(arch_state->saved_v, 0, sizeof(arch_state->saved_v));
        arch_state->saved_nzcv = 0;
        arch_state->saved_fpcr = 0;
        arch_state->saved_fpsr = 0;
        arch_state->tls = 0;
        arch_state->ret_top = 0;
        arch_state->fixed_bias = self->fixed_bias;
        aarch64_set_guest_sp(arch_state, state->pending_sp.value);
        state->clear_tid = 0;
        state->robust_list_head = 0;
        lock_engine();
        aarch64_shadow_thread_attach(self->shadow, arch_state); // a guest window's x27 again
        unlock_engine();
        aarch64_shadow_save_context(&regs, arch_state, state->pending_entry.value);
        darwin_jit_write_protect(1); // the install wrote the new program's pages
    }

    // An inline vfork child's execve started its program in a host process of its own (the call's
    // result): the thread is its parent's again, under all of the locks.
    if (call.number == 221 && result.value > 0 && kernel_vfork_active(task->process)) {
        kernel_lock_widen(task, KSYS_LOCK_ALL);
        result.value = finish_inline_vfork(state, &regs, result.value, 0);
    }
    kernel_thread_syscall_end(&thread_host, task, &call, result);
    next_pc = aarch64_shadow_load_context(arch_state, &regs);
    uintptr_t shadow = enter_guest(self, arch_state, next_pc);
    if (!shadow) fatal_guest_stop(next_pc, next_pc, SIGSEGV, "invalid continuation PC");
    return shadow;
}

// Points the interrupted thread (in its ucontext) at the async signal trampoline, which delivers
// its signals at guest pc `guest_pc` (aarch64_shadow_handle_async_signal).
static void divert_to_signals(DarwinThread *state, ucontext_t *uc, uint64_t guest_pc) {
    state->arch.trap_arg = guest_pc;
    __darwin_arm_thread_state64_set_pc_fptr(uc->uc_mcontext->__ss,
                                            (void (*)(void))aarch64_shadow_async_signal_trampoline);
}

// DarwinSignalEngine.interrupt: guest code at an instruction boundary stops for the signals its
// thread can take now.
static void interrupt_guest(void *context) {
    ucontext_t *uc = context;
    DarwinThread *state = running_thread();
    uint64_t guest_pc;
    if (!state || (!atomic_load_explicit(&state->arch.shadow_reentry, memory_order_relaxed) &&
                   !kernel_signal_deliverable(&state->thread.task))) return;
    if (engine.threaded) {
        atomic_store_explicit(&state->arch.threaded.interrupt_pending, 1, memory_order_release);
        return;
    }
    if (aarch64_shadow_find_exact(process_of(state->thread.task.process)->shadow,
                                  __darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss), &guest_pc, NULL))
        divert_to_signals(state, uc, guest_pc);
}

// The guest's address of a host address a fault reported, as far as the host's address says: in a
// guest window, the guest's where the window holds it (else the engine finds it at the safe point:
// aarch64_shadow_fault_address).
static uint64_t host_to_guest_fault_addr(const FixedProcess *self, uintptr_t host_addr) {
    const GuestWindow *window = darwin_space_window(self->space);
    uintptr_t untagged = host_addr & UINT64_C(0x00ffffffffffffff);
    if (window) return guest_window_holds(window, untagged) ?
                       ((host_addr & UINT64_C(0xff00000000000000)) | guest_window_guest(window, untagged)) : host_addr;
    if (untagged >= self->reservation && untagged < self->reservation + self->reservation_size)
        return (uint64_t)((host_addr & UINT64_C(0xff00000000000000)) | (untagged - self->fixed_bias));
    return (uint64_t)host_addr;
}

enum { SEGV_MAPERR_ = 1, SEGV_ACCERR_ = 2, BUS_ADRERR_ = 2, ILL_ILLOPC_ = 1, TRAP_BRKPT_ = 1 };

// The Linux signal and code of a fault the host reported as `sig`, with syndrome `esr`, at guest
// address `guest_addr` of `memory`.
static void classify_fault(const GuestMemory *memory, int sig, unsigned esr, uint64_t guest_addr, int *linux_sig,
                           int *code) {
    unsigned ec = esr >> 26;
    *linux_sig = darwin_darwin_to_linux_sig(sig);
    *code = sig == SIGSEGV ? SEGV_MAPERR_ : sig == SIGBUS ? BUS_ADRERR_ : sig == SIGILL ? ILL_ILLOPC_ : TRAP_BRKPT_;
    if (sig == SIGBUS && (ec == 0x24 || ec == 0x20) && (esr & 0x3fu) != 0x21u &&
        memory && memory->region_count) {
        // On macOS XNU ARM64, permission faults on PROT_NONE / PROT_READ mappings deliver
        // SIGBUS instead of Linux's SIGSEGV. Classify against the guest VMA table so
        // protection faults deliver SIGSEGV while true past-EOF file faults stay SIGBUS.
        int is_write = (ec == 0x24) && ((esr & 0x40u) != 0);
        unsigned need = is_write ? GUEST_WRITE : (ec == 0x20 ? GUEST_EXEC : GUEST_READ);
        size_t nregs = memory->region_count;
        int matched = 0, perm_denied = 0;
        for (size_t i = 0; i < nregs; ++i) {
            const GuestRegion *entry = guest_region_at(memory, i);
            uint64_t lo = entry->start.value;
            if (guest_addr >= lo && guest_addr - lo < entry->size) {
                matched = 1;
                if ((entry->permissions & need) != need) perm_denied = 1;
                break;
            }
        }
        if (perm_denied || !matched) {
            *linux_sig = 11; // Linux SIGSEGV
            *code = perm_denied ? SEGV_ACCERR_ : SEGV_MAPERR_;
        }
    }
}

// AArch64ShadowHost.safe_point: core's (kernel_thread_safe_point). A fault of a guest window's
// thread comes at the guest's address (aarch64_shadow_fault_address), which says what Linux raises
// (classify_fault, under the SIGNAL class's locks the safe point holds on); one the guest cannot
// take ends its process, which ends alone (fn_signal_handler).
static void safe_point(AArch64ThreadState *arch_state, GuestContext *regs, const KernelGuestFault *fault) {
    DarwinThread *state = (DarwinThread *)arch_state;
    KernelTask *task = &state->thread.task;
    kernel_current = task;
    KernelGuestFault raised;
    if (fault) {
        raised = *fault;
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        if (state->fault_fatal) {
            raised.signal = state->fault_fatal;
            raised.precise = 0;
        } else if (state->fault_host_signal) {
            int signal = raised.signal, code = raised.code;
            classify_fault(&process_of(task->process)->space->memory, state->fault_host_signal, state->fault_esr,
                           raised.address, &signal, &code);
            raised.signal = signal;
            raised.code = code;
        }
        if (debug_option("darwin-diag-stderr")) {
            dprintf(engine.diagnostic_fd, "vmia darwin-fault pid=%d tid=%d sig=%d code=%d pc=%#llx addr=%#llx esr=%#x\n",
                    task->process->pid, task->tid, raised.signal, raised.code, (unsigned long long)regs->pc,
                    (unsigned long long)raised.address, state->fault_host_signal ? (unsigned)state->fault_esr : (unsigned)raised.esr);
            GuestMemory *memory = task->process->memory;
            for (size_t i = 0; i < memory->region_count; ++i) {
                const GuestRegion *region = guest_region_at(memory, i);
                uint64_t start = region->start.value;
                if (regs->pc - start >= region->size && raised.address - start >= region->size) continue;
                dprintf(engine.diagnostic_fd, "vmia darwin-fault region=%#llx size=%#llx perm=%x file=%d offset=%#llx\n",
                        (unsigned long long)start, (unsigned long long)region->size, region->permissions,
                        !!region->file, (unsigned long long)region->file_offset);
            }
        }
        state->fault_fatal = state->fault_host_signal = 0;
        fault = &raised;
    }
    kernel_thread_safe_point(&thread_host, task, regs, fault);
}

static void fn_signal_handler(int sig, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    _STRUCT_ARM_THREAD_STATE64 *ss = &uc->uc_mcontext->__ss;
    uintptr_t pc = __darwin_arm_thread_state64_get_pc(*ss);
    uintptr_t raw_addr = (uintptr_t)info->si_addr;
    unsigned esr = uc->uc_mcontext->__es.__esr;
    unsigned ec = esr >> 26;
    // The successor's threads check guest memory themselves: a fault there is the worker's own.
    DarwinGuestThread *faulting = darwin_guest_thread_current();
    if (faulting && faulting->engine_state) {
        signal(sig, SIG_DFL);
        return;
    }
    // A page of a chunked guest window's tables that translated code read first: made, and the read
    // goes again (arch/window.h).
    FixedProcess *self = running_process();
    if ((sig == SIGSEGV || sig == SIGBUS) && darwin_space_window(self->space) &&
        darwin_space_table_fault(self->space, raw_addr))
        return;
    uint64_t guest_addr = host_to_guest_fault_addr(self, raw_addr);
    int lazy_r = -999, lazy_cr = -999;
    if ((sig == SIGSEGV || sig == SIGBUS) && engine.lazy_host) {
        lazy_r = posix_snapshot_lazy_fault(engine.lazy_host, guest_addr);
        if (lazy_r > 0) return;
    }

    // A write to a watched code page can reach us as a level-3 translation
    // fault after eviction. Only the engine can say whether it owns the watch.
    unsigned dfsc = esr & 0x3fu;
    if ((sig == SIGSEGV || sig == SIGBUS) && ec == 0x24 && (esr & 0x40) &&
        ((dfsc & 0x3c) == 0x0c || dfsc == 0x07) && !in_engine_lock) {
        lock_engine();
        int handled = aarch64_shadow_write_fault(self->shadow, guest_addr, NULL);
        unlock_engine();
        if (handled) return;
    }

    // Concurrent lazy-fill race: another thread filled this lazy chunk while our fault was in flight.
    if ((sig == SIGSEGV || sig == SIGBUS) && engine.lazy_host && ec == 0x24) {
        unsigned need = (esr & 0x40u) ? GUEST_WRITE : GUEST_READ;
        if (guest_memory_prefix(&self->space->memory, (GuestAddress){guest_addr}, 1, need) == 1) {
            lazy_cr = posix_snapshot_lazy_chunk_ready(engine.lazy_host, guest_addr);
            if (lazy_cr > 0) return;
        }
    }

    uint64_t guest_pc = pc;
    int in_shadow = aarch64_shadow_find(self->shadow, pc, &guest_pc);
    // Defer handled guest faults in translated code straight to safe_point so classify_fault()
    // and kernel_signal_post() run in normal thread context under KSYS_LOCK_SIGNAL (with mm read
    // lock), avoiding unlocked memory->regions traversal and async-signal-unsafe mutex locks.
    DarwinThread *state = running_thread();
    if (state && in_shadow) {
        KernelTask *task = &state->thread.task;
        uint64_t segv_h = __atomic_load_n(&task->process->actions[11 - 1].handler, __ATOMIC_ACQUIRE);
        uint64_t bus_h = __atomic_load_n(&task->process->actions[7 - 1].handler, __ATOMIC_ACQUIRE);
        int segv_handled = segv_h != KERNEL_SIG_DFL && segv_h != KERNEL_SIG_IGN &&
                           !(task->signal_mask & (UINT64_C(1) << (11 - 1)));
        int bus_handled = bus_h != KERNEL_SIG_DFL && bus_h != KERNEL_SIG_IGN &&
                          !(task->signal_mask & (UINT64_C(1) << (7 - 1)));
        if (segv_handled || bus_handled) {
            int init_sig = (sig == SIGBUS && bus_handled) ? 7 : 11;
            state->fault_host_signal = sig;
            state->fault_esr = esr;
            aarch64_shadow_defer_fault(&state->arch, init_sig, 1 /* SEGV_MAPERR */,
                                       darwin_space_window(self->space) ? raw_addr : guest_addr);
            divert_to_signals(state, uc, guest_pc);
            return;
        }
        // A debugger's session sees the fault first, at the thread's safe point (gdb_rsp_take_fault).
        if (gdb_rsp_active()) {
            gdb_rsp_arm_fault(sig == SIGBUS ? 7 : 11);
            divert_to_signals(state, uc, guest_pc);
            return;
        }
    }
    int linux_sig, code;
    classify_fault(&self->space->memory, sig, esr, guest_addr, &linux_sig, &code);
    uint32_t guest_insn = 0;
    guest_copy_in(&self->space->memory, guest_pc, &guest_insn, sizeof(guest_insn));
    dprintf(engine.diagnostic_fd,
            "vmia: translated ARM64 stopped at %#llx (address %#llx raw=%#lx): signal %d host_pc=%#lx esr=%#x insn=%#08x lr=%#llx x0=%#llx x8=%#llx lazy=(%d,%d,act=%d,pref=%zu)\n",
            (unsigned long long)guest_pc, (unsigned long long)guest_addr, (unsigned long)raw_addr, sig, (unsigned long)pc, esr,
            guest_insn, (unsigned long long)ss->__lr, (unsigned long long)ss->__x[0], (unsigned long long)ss->__x[8],
            lazy_r, lazy_cr, engine.lazy_host && engine.lazy_host->lazy ? snapshot_lazy_active(engine.lazy_host->lazy) : -1,
            guest_memory_prefix(&self->space->memory, (GuestAddress){guest_addr}, 1, GUEST_READ));
    // A fault it cannot take ends a process that ends alone, at its safe point (deferred as a fault
    // its handler would take: the default action ends the process alone, HostProc.end_alone).
    if (state && in_shadow && ends_alone(state->thread.task.process)) {
        state->fault_fatal = linux_sig;
        aarch64_shadow_defer_fault(&state->arch, linux_sig, code, raw_addr);
        divert_to_signals(state, uc, guest_pc);
        return;
    }
    write_darwin_crash_report(linux_sig, guest_pc, guest_addr, "host_fault", uc, raw_addr, esr);
    terminate_by_signal(linux_sig);
}

// ---- The engine's host (engine/shadow/aarch64.h) ----------------------------------------------

static void request_reentry(AArch64ThreadState *state) {
    DarwinGuestThread *thread = &((DarwinThread *)state)->thread;
    if (!pthread_equal(thread->host, pthread_self())) darwin_guest_kick(thread);
}

static void on_shadow_leave(AArch64ThreadState *state) {
    (void)state;
    if (engine.rendezvous_waiters) pthread_cond_broadcast(&engine.rendezvous);
}

static int thread_restart_pending(const AArch64ThreadState *state) {
    const DarwinThread *thread = (const DarwinThread *)state;
    return __atomic_load_n(&thread->thread.task.darwin.restart_pending, __ATOMIC_ACQUIRE) != 0;
}

int fixed_native_darwin_rendezvous(KernelTask *caller) {
    FixedProcess *self = process_of(caller->process);
    DarwinThread *caller_thread = running_thread();
    const uint64_t deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + UINT64_C(1000000000);
    const struct timespec retry = {.tv_nsec = 1000000};
    int status = DARWIN_KERN_SUCCESS;
    // Hold only `engine.lock` (leaf), never the process's `mm` read lock, so a concurrent
    // KSYS_LOCK_ALL writer cannot deadlock kicked threads entering a safe point via lock_engine().
    // Enumerate `self->shadow->active` (maintained under `engine.lock`) rather than `process->tasks`.
    lock_engine_state();
    ++engine.rendezvous_waiters;
    for (;;) {
        size_t waiting = aarch64_shadow_rendezvous_kick_locked(self->shadow,
                                                               caller_thread ? &caller_thread->arch : NULL,
                                                               thread_restart_pending);
        if (!waiting) break;
        if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= deadline) {
            status = DARWIN_KERN_OPERATION_TIMED_OUT;
            break;
        }
        pthread_cond_timedwait_relative_np(&engine.rendezvous, &engine.lock, &retry);
    }
    --engine.rendezvous_waiters;
    unlock_engine_state();
    return status;
}

static uint64_t guest_recovery_pc(AArch64ThreadState *state, uint64_t pc) {
    return engine.darwin_image ? kernel_darwin_recover_pc(&((DarwinThread *)state)->thread.task, pc) : pc;
}

static void *allocate_code(size_t size) {
    void *code = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_ANON | MAP_PRIVATE | MAP_JIT, -1, 0);
    return code == MAP_FAILED ? NULL : code;
}

static void release_code(void *address, size_t size) { munmap(address, size); }

// ---- Shared translations (engine/shadow/aarch64.h, "Shared translations"; shadow_share.h) ---------
//
// Two host-side backing modes, which --debug shadow-share=MODE chooses:
// - auto (the default): Route A (dual-mapped Mach memory entry, shared across host fork),
//   automatically falling back to Route B if Hardened Runtime denies unsigned executable memory.
// - dual: force Route A (no fallback).
// - jit: Route B (MAP_JIT private banks + MAP_PRIVATE ShadowShareArea + on-disk cache).
// - off: disabled.
//
// On-disk persistence (engine/shadow/share_cache.h) activates whenever the launcher passes an open
// cache descriptor on WORKER_CACHE_READ_FD / WORKER_CACHE_WRITE_FD (ELFRUN_CACHE_DIR).
static DarwinSharedBanks shared_banks;
static ShadowSharedBanks shared_engine_banks;
static KernelLocalInstance *shared_instance;
static Instance *shared_base_instance;
static void *shared_private_area;
static _Atomic uint32_t shared_private_lock_word;
static int shared_cache_read_fd = -1;
static int shared_cache_write_fd = -1;
static uint64_t shared_cache_build[4];
static long shared_cache_loaded;

static void shared_lock(void) {
    if (shared_banks.mode == DARWIN_SHADOW_SHARE_JIT) {
        while (atomic_exchange_explicit(&shared_private_lock_word, 1, memory_order_acquire)) {}
        return;
    }
    kernel_ptable_lock_word(&shared_instance->processes, &shared_instance->shared->code_share.lock);
}
static int shared_try_lock(void) {
    if (shared_banks.mode == DARWIN_SHADOW_SHARE_JIT)
        return !atomic_exchange_explicit(&shared_private_lock_word, 1, memory_order_acquire);
    return kernel_ptable_try_lock_word(&shared_instance->processes, &shared_instance->shared->code_share.lock);
}
static void shared_unlock(void) {
    if (shared_banks.mode == DARWIN_SHADOW_SHARE_JIT) {
        atomic_store_explicit(&shared_private_lock_word, 0, memory_order_release);
        return;
    }
    kernel_ptable_unlock_word(&shared_instance->shared->code_share.lock);
}
static void shared_no_lock(void) {}

static int shared_image_identity(uint64_t slot, uint64_t generation, uint64_t identity[7], int *persistent) {
    KernelImageKey key;
    if (!shared_base_instance || kernel_image_identity(shared_base_instance, slot, generation, &key, persistent))
        return -1;
    const uint64_t words[7] = {key.dev, key.ino, key.size, (uint64_t)key.mtime_sec, (uint64_t)key.mtime_nsec,
                               (uint64_t)key.ctime_sec, (uint64_t)key.ctime_nsec};
    memcpy(identity, words, sizeof(words));
    return 0;
}

static const ExecHooks hooks;

static void shared_mapped_file(const GuestMemory *memory, uint64_t start, uint64_t size, uint64_t offset, int fd) {
    struct stat st;
    if (!shared_banks.base || memory->exec != &hooks || fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return;
    ShadowFileIdentity file = {
        .dev = (uint64_t)st.st_dev,
        .ino = (uint64_t)st.st_ino,
        .size = (uint64_t)st.st_size,
        .mtime_sec = st.st_mtimespec.tv_sec,
        .mtime_nsec = st.st_mtimespec.tv_nsec,
        .ctime_sec = st.st_ctimespec.tv_sec,
        .ctime_nsec = st.st_ctimespec.tv_nsec,
    };
    aarch64_shadow_mapped_file(memory->exec_backend, start, size, offset, &file);
}

static int darwin_worker_build(uint64_t build[4]) {
    char path[1024];
    uint32_t size = sizeof(path);
    struct stat st;
    if (_NSGetExecutablePath(path, &size) != 0 || stat(path, &st) != 0) return -1;
    build[0] = (uint64_t)st.st_dev;
    build[1] = (uint64_t)st.st_ino;
    build[2] = (uint64_t)st.st_size;
    build[3] = ((uint64_t)st.st_mtimespec.tv_sec << 20) ^ (uint64_t)st.st_mtimespec.tv_nsec;
    return 0;
}

typedef struct {
    int fd;
    off_t offset;
} DarwinCacheReader;

static int darwin_pread_exact(DarwinCacheReader *r, void *to, size_t size) {
    unsigned char *dst = to;
    while (size) {
        ssize_t n = pread(r->fd, dst, size, r->offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        r->offset += n;
        dst += (size_t)n;
        size -= (size_t)n;
    }
    return 0;
}

static int darwin_cache_read(void *context, void *to, size_t size) {
    DarwinCacheReader *r = context;
    uintptr_t addr = (uintptr_t)to;
    if (shared_banks.mode == DARWIN_SHADOW_SHARE_JIT &&
        addr - shared_banks.base < shared_banks.count * (size_t)SHADOW_SHARED_BANK_BYTES) {
        unsigned char buf[65536];
        unsigned char *dst = to;
        while (size) {
            size_t chunk = size < sizeof(buf) ? size : sizeof(buf);
            if (darwin_pread_exact(r, buf, chunk)) return -1;
            jit_publish(dst, buf, chunk);
            dst += chunk;
            size -= chunk;
        }
        return 0;
    }
    return darwin_pread_exact(r, to, size);
}

static int darwin_cache_write(void *context, const void *from, size_t size) {
    int fd = *(const int *)context;
    const unsigned char *src = from;
    while (size) {
        ssize_t n = write(fd, src, size);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        src += (size_t)n;
        size -= (size_t)n;
    }
    return 0;
}

static ShadowCacheBanks darwin_cache_banks(void *area, void (*lock)(void), void (*unlock)(void)) {
    ShadowCacheBanks cb = {
        .base = shared_banks.base,
        .count = shared_banks.count,
        .layout = {.code_end = SHADOW_SHARED_BANK_BYTES, .cell_bytes = 0,
                   .max_code_bytes = FN_MAX_TRANSLATION_WORDS * sizeof(uint32_t)},
        .empty_cell = 0,
        .code = shared_banks.writable,
        .cells = NULL,
        .area = area,
        .lock = lock,
        .unlock = unlock,
        .position_independent = 1,
    };
    memcpy(cb.build, shared_cache_build, sizeof(cb.build));
    return cb;
}

static void darwin_shared_cache_keep(void) {
    if (shared_cache_write_fd < 0 || !shared_banks.base || !shared_engine_banks.area) return;
    const ShadowShareArea *area = shared_engine_banks.area;
    if (area->format != SHADOW_SHARE_FORMAT || area->base != shared_banks.base ||
        area->bank_count != shared_banks.count ||
        (long)area->entry_count < shared_cache_loaded + SHADOW_CACHE_GROWTH + shared_cache_loaded / 16)
        return;
    // Serialize writes across forked workers using per-process POSIX record locks (fcntl F_SETLKW):
    // flock(2) is per open file description, which is shared across fork() and does not serialize workers.
    struct flock wlock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0};
    while (fcntl(shared_cache_write_fd, F_SETLKW, &wlock) != 0) {
        if (errno != EINTR) return;
    }
    struct flock wunlock = {.l_type = F_UNLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0};
    uint64_t code_bytes = 0;
    for (uint32_t i = 0; i < area->bank_count && i < SHADOW_SHARED_MAX_BANKS; ++i)
        if (area->banks[i].code > SHADOW_SHARED_HEADER_BYTES)
            code_bytes += area->banks[i].code - SHADOW_SHARED_HEADER_BYTES;
    // No more than any budget of the directory (core/util/cache_budget.h).
    const char *setting = debug_option("translation-cache-limit");
    const uint64_t cache_limit = setting ? strtoull(setting, NULL, 0) : CACHE_BUDGET_MOST;
    if (!code_bytes || code_bytes > cache_limit) {
        (void)fcntl(shared_cache_write_fd, F_SETLK, &wunlock);
        return;
    }
    // Skip redundant rewrites when another exiting worker already persisted equal or newer code.
    struct stat st;
    if (fstat(shared_cache_write_fd, &st) == 0 && (uint64_t)st.st_size >= sizeof(ShadowCacheHeader)) {
        ShadowCacheHeader prev;
        if (pread(shared_cache_write_fd, &prev, sizeof(prev), 0) == (ssize_t)sizeof(prev) &&
            prev.magic == SHADOW_CACHE_MAGIC && prev.total_bytes == (uint64_t)st.st_size) {
            uint64_t prev_code = 0;
            for (uint32_t i = 0; i < prev.bank_count && i < SHADOW_SHARED_MAX_BANKS; ++i)
                prev_code += prev.code_bytes[i];
            if (code_bytes < prev_code + (UINT64_C(4) << 20) &&
                !(shared_banks.mode == DARWIN_SHADOW_SHARE_JIT && code_bytes > prev_code)) {
                (void)fcntl(shared_cache_write_fd, F_SETLK, &wunlock);
                return;
            }
        }
    }
    if (ftruncate(shared_cache_write_fd, 0) != 0 || lseek(shared_cache_write_fd, 0, SEEK_SET) != 0) {
        (void)fcntl(shared_cache_write_fd, F_SETLK, &wunlock);
        return;
    }
    ShadowCacheBanks cb = darwin_cache_banks(shared_engine_banks.area, shared_lock, shared_unlock);
    ShadowCacheSaved saved =
        shadow_cache_save(&cb, shared_cache_loaded, cache_limit, darwin_cache_write, &shared_cache_write_fd);
    if (saved == SHADOW_CACHE_SAVED) {
        shared_cache_loaded = (long)area->entry_count;
    } else if (saved != SHADOW_CACHE_UNCHANGED) {
        ftruncate(shared_cache_write_fd, 0);
    }
    (void)fcntl(shared_cache_write_fd, F_SETLK, &wunlock);
}

static void darwin_shared_cache_load(void *area) {
    if (darwin_worker_build(shared_cache_build) != 0) return;
    if (getenv("ELFRUN_SHADOW_CACHE_READ") && fcntl(WORKER_CACHE_READ_FD, F_GETFD) >= 0)
        shared_cache_read_fd = WORKER_CACHE_READ_FD;
    if (getenv("ELFRUN_SHADOW_CACHE_WRITE") && fcntl(WORKER_CACHE_WRITE_FD, F_GETFD) >= 0)
        shared_cache_write_fd = WORKER_CACHE_WRITE_FD;
    if (shared_cache_read_fd >= 0) {
        struct stat st;
        if (fstat(shared_cache_read_fd, &st) == 0 && st.st_size > 0) {
            DarwinCacheReader reader = {.fd = shared_cache_read_fd, .offset = 0};
            ShadowCacheBanks cb = darwin_cache_banks(area, shared_no_lock, shared_no_lock);
            shared_cache_loaded = shadow_cache_load(&cb, darwin_cache_read, &reader, (uint64_t)st.st_size);
            if (shared_cache_loaded < 0) shared_cache_loaded = 0;
        }
    }
    if (shared_cache_write_fd >= 0) darwin_host_set_cleanup(darwin_shared_cache_keep);
}

static void write_code(void *destination, const void *source, size_t size) {
    if (!darwin_shared_write(&shared_banks, destination, source, size)) jit_publish(destination, source, size);
}

// The instance's shared banks for the engines of this host process, NULL when disabled.
static const ShadowSharedBanks *shared_banks_start(const DarwinGuestSpace *space) {
    (void)space;
    // --debug shadow-share=MODE; any other value than these is auto's.
    const char *setting = debug_option("shadow-share");
    DarwinShadowShareMode requested = DARWIN_SHADOW_SHARE_DUAL_MAP;
    int allow_fallback = 1;
    if (setting && *setting) {
        if (!strcmp(setting, "off")) return NULL;
        if (!strcmp(setting, "jit")) {
            requested = DARWIN_SHADOW_SHARE_JIT;
            allow_fallback = 0;
        } else if (!strcmp(setting, "dual")) {
            requested = DARWIN_SHADOW_SHARE_DUAL_MAP;
            allow_fallback = 0;
        }
    }
    // The process's instance is a local one (darwin_guest.c, shared_instance), whose first member
    // is the Instance.
    Instance *base_instance = darwin_guest_process()->instance;
    KernelLocalInstance *local = (KernelLocalInstance *)(void *)base_instance;
    if (!local || !local->shared) return NULL;
    // Secondary workers spawned via `elfrun run --instance` into an already-running instance do not
    // inherit PID 1's Mach memory entry; never overwrite PID 1's live code_share_area. Fall back to
    // Route B (private MAP_JIT + on-disk cache) when allowed, or skip sharing.
    const ShadowShareArea *shared_area = (const ShadowShareArea *)(const void *)local->shared->code_share_area.bytes;
    if (requested == DARWIN_SHADOW_SHARE_DUAL_MAP &&
        __atomic_load_n(&shared_area->format, __ATOMIC_ACQUIRE) != 0) {
        if (!allow_fallback) return NULL;
        requested = DARWIN_SHADOW_SHARE_JIT;
        allow_fallback = 0;
    }
    if (darwin_shared_banks_make(&shared_banks, 12, requested, allow_fallback)) return NULL;
    shared_base_instance = base_instance;
    shared_instance = local;
    void *area = local->shared->code_share_area.bytes;
    size_t area_bytes = sizeof(local->shared->code_share_area.bytes);
    if (shared_banks.mode == DARWIN_SHADOW_SHARE_JIT) {
        shared_private_area = mmap(NULL, area_bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (shared_private_area == MAP_FAILED) {
            shared_private_area = NULL;
            return NULL;
        }
        area = shared_private_area;
    }
    darwin_shared_cache_load(area);
    uint64_t token;
    arc4random_buf(&token, sizeof(token));
    shared_engine_banks = (ShadowSharedBanks){
        .base = shared_banks.base, .count = shared_banks.count, .token = token,
        .area = area, .area_bytes = area_bytes,
        .lock = shared_lock, .try_lock = shared_try_lock, .unlock = shared_unlock,
        .image_identity = shared_image_identity,
    };
    darwin_guest_set_mapped_file_hook(shared_mapped_file);
    if (debug_option("shadow-trace")) {
        dprintf(engine.diagnostic_fd >= 0 ? engine.diagnostic_fd : 2,
                "vmia-darwin-share: mode=%s banks=%zu base=%#lx loaded=%ld cache_r=%d cache_w=%d\n",
                shared_banks.mode == DARWIN_SHADOW_SHARE_DUAL_MAP ? "dual-map(A)" : "map-jit(B)",
                shared_banks.count, (unsigned long)shared_banks.base, shared_cache_loaded,
                shared_cache_read_fd, shared_cache_write_fd);
    }
    return &shared_engine_banks;
}

static void shared_fork_child(void) {
    atomic_store_explicit(&shared_private_lock_word, 0, memory_order_relaxed);
    if (!shared_banks.base) return;
    if (shared_banks.mode == DARWIN_SHADOW_SHARE_JIT) {
        // XNU drops MAP_JIT mappings on fork; rebuild private MAP_JIT banks and reload on-disk cache.
        size_t count = shared_banks.count;
        if (!shared_private_area ||
            darwin_shared_banks_make(&shared_banks, count, DARWIN_SHADOW_SHARE_JIT, 0) != 0) {
            memset(&shared_banks, 0, sizeof(shared_banks));
            engine.root.host.shared = NULL;
            return;
        }
        memset(shared_private_area, 0, sizeof(KernelCodeShareArea));
        shared_cache_loaded = 0;
        darwin_shared_cache_load(shared_private_area);
        shared_engine_banks.base = shared_banks.base;
    }
    aarch64_shadow_share_reattach(engine.root.shadow);
}

static void patch_code(uint32_t *site, uint32_t instruction) {
    if (darwin_shared_patch(&shared_banks, site, instruction)) return;
    darwin_jit_write_protect(0);
    __atomic_store_n(site, instruction, __ATOMIC_RELEASE);
    sys_icache_invalidate(site, sizeof(uint32_t));
    darwin_jit_write_protect(1);
}

static const GuestMemory *engine_memory(void) {
    return &(engine_process ? engine_process : running_process())->space->memory;
}

static int protect(uint64_t guest_address, size_t size, int writable) {
    return mprotect(guest_memory_data(engine_memory(), guest_address), size,
                    PROT_READ | (writable ? PROT_WRITE : 0)) ? -1 : 0;
}

static void protect_shared(uint64_t guest_address, size_t size, int writable) {
    mprotect(guest_memory_data(engine_memory(), guest_address), size, PROT_READ | (writable ? PROT_WRITE : 0));
}

int fixed_native_darwin_futex_wait_until(const GuestMemory *memory, uint64_t address, uint32_t expected,
                                        const KernelTimespec *deadline, uint32_t tid) {
    return darwin_futex_wait_until(darwin_guest_futex_table(kernel_current->process), memory, NULL,
                                   address, expected, deadline, tid);
}

static KernelTask *task_of_state(AArch64ThreadState *state) { return &((DarwinThread *)state)->thread.task; }

// The engine's host of every process, but for its memory, window and fixed bias (init_host); .watch
// and .ended are set as the engine starts (start_engine).
static AArch64ShadowHost shadow_host = {
    .monotonic_ns = host_clock_monotonic_ns, // the engine's pace: the host's clock
    .fixed_window_tail_bits = FN_DARWIN_WINDOW_TAIL_BITS,
    .darwin_syscalls = &engine.darwin_image,
    .cpu = &engine.cpu,
    .isa = &engine.isa,
    .restore_on_invalidate = 0,
    .allocate_code = allocate_code,
    .release_code = release_code,
    .write_code = write_code,
    .patch_code = patch_code,
    .protect = protect,
    .protect_shared = protect_shared,
    .lock = lock_engine,
    .unlock = unlock_engine,
    .trylock = trylock_engine,
    .wait = wait_engine,
    .wake = wake_engine,
    .request_reentry = request_reentry,
    .on_leave = on_shadow_leave,
    .recover_pc = guest_recovery_pc,
    .task = task_of_state,
    .fatal = fatal_guest_stop,
};

static const ExecHooks hooks = {
    .invalidate = fixed_native_invalidate,
    .host_block = fixed_native_host_block,
    .host_unblock = fixed_native_host_unblock,
    .copy_out = fixed_native_copy_out,
};

// The engine's host for `self`'s memory: a guest window's (--debug window; window_memory.h) code,
// threads' x27 and SP, and faults.
static void init_host(FixedProcess *self) {
    self->host = shadow_host;
    self->host.memory = &self->space->memory;
    self->host.fixed_bias = &self->fixed_bias;
    self->host.fixed_window_bits = &self->fixed_window_bits;
    self->host.window = darwin_space_window(self->space);
}

static int start_engine(DarwinGuestSpace *space, int diagnostic_fd, int trace) {
    FixedProcess *self = bind_space(space);
    self->process = darwin_guest_process();
    int diag = diagnostic_fd >= 0 ? fcntl(diagnostic_fd, F_DUPFD_CLOEXEC, 3) : -1;
    if (diag < 0) diag = open("/dev/null", O_WRONLY | O_CLOEXEC);
    engine.diagnostic_fd = diag;
    engine.trace = trace || engine.trace;
    engine.seccomp_trace = debug_option("seccomp-trace") != NULL;
    if (debug_option("darwin-virtual-frame"))
        kernel_darwin_windowserver_set_dump_path(debug_option("darwin-virtual-frame"));
    if (debug_option("darwin-virtual-events"))
        kernel_darwin_windowserver_script_events(debug_option("darwin-virtual-events"));
    self->threads = 1;
    engine.watch_enabled = !debug_option("shadow-unchecked");
    shadow_host.watch = engine.watch_enabled;
    shadow_host.safe_point = safe_point;
    shadow_host.host_amx = darwin_host_probe_amx();
    // A host that cannot generate code (host_abilities.h; iOS, or macOS without allow-jit) gives
    // the engine no code to allocate, write or patch: the one place the engine learns it
    // (refactor/32-no-jit.md, section 4.1): it selects the threaded tier then.
    int generates_code = darwin_host_abilities()->generate_code;
    if (!generates_code) {
        shadow_host.allocate_code = NULL;
        shadow_host.release_code = NULL;
        shadow_host.write_code = NULL;
        shadow_host.patch_code = NULL;
    }
    engine.threaded = aarch64_shadow_wants_threaded(&shadow_host);
    engine_locks_init();
    engine.active = 1;
    // The instance's shared banks, one set for the host process: every guest process's engine
    // starts with them (init_host copies shadow_host). They hold generated code, which a host
    // that cannot generate it has none of (the threaded tier shares nothing yet: 32-no-jit.md, M4).
    shadow_host.shared = generates_code ? shared_banks_start(space) : NULL;
    init_host(self);
    if (!(self->shadow = aarch64_shadow_init(&self->host))) return 125;
    // --debug gdb=PORT: the debugger's server (engine/shadow/gdb_rsp.h), which the first program
    // waits for (run_main); a fork child has none (gdb_rsp_fork_child).
    int gdb_port = gdb_rsp_port();
    if (gdb_port < 0 || (gdb_port > 0 && aarch64_shadow_gdb_init(self->shadow, gdb_port, engine.diagnostic_fd) != 0)) {
        dprintf(engine.diagnostic_fd, "vdebug: cannot serve a debugger on --debug gdb=%s\n", debug_option("gdb"));
        return 125;
    }
    exec_hooks_set(&space->memory, &hooks, self->shadow);

    static const DarwinSignalEngine signal_engine = {.interrupt = interrupt_guest};
    darwin_guest_set_signal_engine(&signal_engine);
    struct sigaction sa = {.sa_sigaction = fn_signal_handler, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&sa.sa_mask);
    const int fault_sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGTRAP};
    for (size_t i = 0; i < sizeof(fault_sigs) / sizeof(fault_sigs[0]); ++i)
        if (sigaction(fault_sigs[i], &sa, NULL)) return 125;
    start_siginfo_inspector();
    return 0;
}

static _Noreturn void run_main(DarwinThread *thread, uint64_t pc) {
    if (sigsetjmp(thread->host_return, 0) == RETURN_MOVED) {
        run_moved(thread, &thread->moving_call);
        pthread_exit(NULL);
    }
    enter_thread(thread);
    kernel_current = &thread->thread.task;
    if (gdb_rsp_active()) { // the debugger sees the program before its first instruction
        lock_engine();
        aarch64_shadow_gdb_stop_locked(engine.root.shadow, &thread->arch, &pc, 5, 0, &thread->thread.task);
        unlock_engine();
    }
    uintptr_t shadow = enter_guest(&engine.root, &thread->arch, pc);
    if (!shadow) {
        dprintf(engine.diagnostic_fd, "vmia: cannot translate continuation %#llx\n", (unsigned long long)pc);
        darwin_host_end(125);
    }
    darwin_jit_write_protect(1);
    aarch64_shadow_enter_asm(&thread->arch, shadow);
}

static void checkpoint_thread_state(void *opaque, KernelTask *task, KernelSnapshotThread *out) {
    (void)opaque;
    DarwinThread *thread = engine_thread((DarwinGuestThread *)task);
    out->tls = thread->arch.tls;
    out->clear_child_tid = thread->clear_tid;
}

// DarwinSnapshotEngine.prepare: the root process's memory, of which core/mm keeps all but that of a
// program at fixed addresses without a window (the host's own).
static const char *prepare_inprocess_snapshot(KernelProcess *process, KernelSnapshotSave *save, MmSpace *memory) {
    if (process->memory->exec != &hooks)
        return "a process that started a 32-bit ARM program cannot be snapshotted";
    FixedProcess *self = process_of(process);
    if (!self || !self->space || !darwin_space_managed(self->space))
        return "the program is at fixed addresses, in the host's own memory: a position-independent one can be "
               "snapshotted, or one in a guest window (--debug window)";
    *memory = darwin_space_mm(self->space);
    save->cpu = &engine.cpu;
    save->isa = &engine.isa;
    save->thread_state = checkpoint_thread_state;
    save->read_file_page = darwin_guest_read_page;
    save->compress_blocks = 1;
    return NULL;
}

static const char *prepare_snapshot(KernelSnapshotSave *save, MmSpace *memory) {
    return prepare_inprocess_snapshot(darwin_guest_process(), save, memory);
}

static DarwinSnapshotEngine snapshot_engine = {
    .prepare = prepare_snapshot,
    .prepare_process = prepare_inprocess_snapshot,
    .quiesce_relays = fixed_native_quiesce_relays,
};

static int start_snapshot_gate(int snapshots) {
    if (!snapshots) return 0;
    snapshot_engine.inprocess = engine.inprocess;
    snapshot_engine.diagnostic_fd = engine.diagnostic_fd;
    return darwin_snapshot_gate_start(&snapshot_engine);
}

const DarwinSnapshotEngine *fixed_native_snapshot_engine(void) {
    snapshot_engine.inprocess = engine.inprocess;
    snapshot_engine.diagnostic_fd = engine.diagnostic_fd;
    return &snapshot_engine;
}

int fixed_native_run(DarwinGuestSpace *space, GuestAddress sp, GuestAddress entry, int diagnostic_fd, int trace,
                     int snapshots) {
    if (bind_space(space)->moved) { // the first program is the successor's
        engine.diagnostic_fd = diagnostic_fd;
        engine.trace = trace;
        DarwinGuestThread *thread = darwin_guest_thread_current();
        thread->tid = darwin_guest_process()->pid;
        kernel_current = &thread->task;
        if (start_snapshot_gate(snapshots)) return 125;
        const FixedNativeMove move = {.thread = thread, .sp = sp, .entry = entry,
                                      .self = {.process = darwin_guest_process(), .task = &thread->task}};
        successor->run(&move);
        pthread_exit(NULL);
    }
    if (start_engine(space, diagnostic_fd, trace)) return 125;

    DarwinThread *main_thread = NULL;
    if (allocate_thread_state(&engine.root, &main_thread)) {
        dprintf(diagnostic_fd, "vmia: cannot allocate fixed_native thread state\n");
        return 125;
    }
    aarch64_set_guest_sp(&main_thread->arch, sp.value);
    // The thread that started the process, or called execve, goes on as this one: its signal
    // state with it, and the tid of the process's first thread.
    main_thread->thread.tid = darwin_guest_process()->pid;
    // No other thread of the guest runs yet: the thread list is this thread's.
    DarwinGuestThread *previous = darwin_guest_thread_current();
    if (previous) {
        main_thread->thread.task = previous->task;
        kernel_seccomp_retain(atomic_load(&main_thread->thread.task.seccomp));
        darwin_guest_thread_detach(previous);
    }
    darwin_guest_thread_attach(&main_thread->thread, pthread_self());
    if (start_snapshot_gate(snapshots)) return 125;
    run_main(main_thread, entry.value);
}

int fixed_native_run_from_context(DarwinGuestSpace *space, const GuestContext *regs, uint64_t tls,
                                  uint64_t clear_tid, int diagnostic_fd, int trace) {
    if (start_engine(space, diagnostic_fd, trace)) return 125;
    DarwinThread *main_thread = NULL;
    if (allocate_thread_state(&engine.root, &main_thread)) {
        dprintf(diagnostic_fd, "vmia: cannot allocate fixed_native thread state after hv fork\n");
        return 125;
    }
    if (regs->v) memcpy(main_thread->arch.saved_v, regs->v, GUEST_AARCH64_VECTOR_BYTES);
    uint64_t start_pc = aarch64_shadow_load_context(&main_thread->arch, regs);
    main_thread->arch.tls = tls;
    main_thread->clear_tid = clear_tid;
    main_thread->thread.tid = darwin_guest_process()->pid;
    DarwinGuestThread *previous = darwin_guest_thread_current();
    if (previous) {
        main_thread->thread.task = previous->task;
        kernel_seccomp_retain(atomic_load(&main_thread->thread.task.seccomp));
        darwin_guest_thread_detach(previous);
    }
    darwin_guest_thread_attach(&main_thread->thread, pthread_self());
    run_main(main_thread, start_pc);
}

static int restore_thread(KernelSnapshotRestore *restore, const KernelSnapshotThreadRecord *record, KernelTask **task) {
    if (!record->tid || record->tid > INT32_MAX) return -LINUX_EINVAL;
    DarwinThread *thread;
    if (allocate_thread_state(&engine.root, &thread)) return -LINUX_ENOMEM;
    int error = aarch64_shadow_thread_restore(&thread->arch, record->regs, record->regs_size,
                                              record->tls, &thread->start_pc);
    if (!error) error = kernel_snapshot_threads_add(restore->host, thread, record);
    if (error) return error; // this worker exits on an invalid restore
    thread->thread.tid = (int32_t)record->tid;
    thread->clear_tid = record->clear_child_tid;
    *task = &thread->thread.task;
    return 0;
}

static int restore_leader_ready(void *opaque, KernelSnapshotRestore *restore) {
    const WorkerStart *start = opaque;
    int error = 0;
    if (!error && start && start->standby) error = handoff_exchange("READY\n", 6, 'G');
    if (error == -LINUX_ECANCELED) snprintf(restore->message, sizeof(restore->message), "handoff cancelled");
    return error;
}


int fixed_native_restore(DarwinGuestSpace *memory_space, int diagnostic_fd, int trace, int image, int snapshots,
                         void (*resumed)(const void *context), const void *context) {
    const WorkerStart *start = context;
    const char *restore_url = start ? start->restore_url : NULL;
    int restore_lazy = start && start->restore_lazy;
    int multi = start && start->restore_member_count > 1;
    uint32_t member_idx = start ? start->restore_member : 0;
    uint32_t member_count = start ? start->restore_member_count : 1;

    atomic_store_explicit(&restore_in_progress, 1, memory_order_release);
    KernelProcess *gp = darwin_guest_process();
    KernelProcessTable *pt = gp ? kernel_cred_table(gp) : NULL;
    if (getenv("ELFRUN_DARWIN_INIT") != NULL ||
        (pt && pt->records && (pt->records->flags & KERNEL_PID_TABLE_DARWIN_BOOT)))
        engine.darwin_image = 1;
    if (engine.darwin_image && !darwin_guest_mach_host()) return 125;
    if (start_engine(memory_space, diagnostic_fd, trace)) return 125;
    select_signal_abi(&engine.root, gp);
    map_darwin_commpage(memory_space);
    GuestCpuModel host;
    if (guest_cpu_host(GUEST_AARCH64, &host)) return 125;
    MmSpace space = darwin_space_mm(memory_space);
    KernelSnapshotRestoredThreads threads = {0};
    KernelSnapshotRestore restore = {.memory = &space, .host_cpu = &host, .translator = &aarch64_isa_translator,
                                    .remap = start ? start->remap : NULL,
                                    .thread = restore_thread, .host = &threads};

    SnapshotSource *lazy_source = NULL;
    SnapshotLazy *lazy = NULL;
    PosixSnapshotLazyHost *lazy_host = NULL;
    PosixSnapshotFileSource *lazy_file = NULL;
    SnapshotHttpSource *lazy_http = NULL;
    SnapshotSequentialPrefetch *lazy_prefetch_state = NULL;
    SnapshotPrefetchPolicy *lazy_prefetch = NULL;
    int error = 0;

    if (multi || restore_url || restore_lazy) {
        lazy_source = calloc(1, sizeof(*lazy_source));
        if (!lazy_source) return 125;
        if (restore_url && !strncmp(restore_url, "tcp://", 6)) {
            SnapshotPostCopySource *pc_src = calloc(1, sizeof(*pc_src));
            char pc_err[256] = {0};
            if (!pc_src || posix_postcopy_connect_tcp(restore_url, lazy_source, pc_src, pc_err, sizeof(pc_err)) < 0) {
                dprintf(diagnostic_fd, "vmia: %s\n", pc_err[0] ? pc_err : "cannot connect to postcopy server");
                free(pc_src);
                return 125;
            }
        } else if (restore_url) {
            lazy_http = calloc(1, sizeof(*lazy_http));
            int allow_http = strncmp(restore_url, "http://", 7) == 0;
            if (!lazy_http || snapshot_source_http_init(lazy_source, lazy_http, NULL, restore_url, allow_http) < 0) {
                dprintf(diagnostic_fd, "vmia: cannot open remote snapshot: %s\n",
                        lazy_http && lazy_http->last_error[0] ? lazy_http->last_error : restore_url);
                return 125;
            }
        } else {
            lazy_file = calloc(1, sizeof(*lazy_file));
            int fd = dup(image);
            close(image);
            if (!lazy_file || fd < 0 || posix_snapshot_source_file_init(lazy_source, lazy_file, fd) < 0) {
                if (fd >= 0) close(fd);
                return 125;
            }
        }

        SnapshotSessionSource *sess_src = NULL;
        Instance *inst = darwin_guest_process()->instance;
        KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
        if (multi) {
            if (!coord || member_idx >= member_count || member_count > SNAPSHOT_SESSION_LIMIT) return 125;
            sess_src = calloc(1, sizeof(*sess_src));
            if (!sess_src || snapshot_session_read_source(lazy_source, sess_src) != 1 ||
                member_idx >= sess_src->session.members)
                return 125;
            if (member_idx > 0 && snapshot_coord_restore_wait_leader(coord, 60000, posix_snapshot_sleep_1ms) != 0)
                return 125;
        }

        if (restore_lazy) {
            lazy = calloc(1, sizeof(*lazy));
            lazy_host = calloc(1, sizeof(*lazy_host));
            SnapshotLazyOps *lazy_ops = calloc(1, sizeof(*lazy_ops));
            if (!lazy || !lazy_host || !lazy_ops ||
                posix_snapshot_lazy_host_init(lazy_host, &memory_space->memory, lazy_ops) < 0)
                return 125;
            snapshot_lazy_init(lazy, &memory_space->memory, lazy_source, lazy_ops, lazy_host, 0);
            if (restore_url && !strncmp(restore_url, "tcp://", 6)) {
                snapshot_lazy_set_on_drained(lazy, snapshot_postcopy_on_drained, lazy_source->context);
            } else if (restore_url) {
                (void)snapshot_lazy_set_primary_ref(lazy, restore_url, lazy_http ? lazy_http->etag : "");
                lazy_prefetch_state = calloc(1, sizeof(*lazy_prefetch_state));
                lazy_prefetch = calloc(1, sizeof(*lazy_prefetch));
                if (lazy_prefetch_state && lazy_prefetch) {
                    snapshot_prefetch_sequential_init(lazy_prefetch_state, UINT64_C(1) << 20, lazy_prefetch);
                    snapshot_lazy_set_policies(lazy, lazy_prefetch, NULL);
                }
            }
            restore.lazy = lazy;
            int bg = (restore_url && !strncmp(restore_url, "tcp://", 6)) ? 1 : 0;
            engine.lazy_host = lazy_host;
            if (posix_snapshot_lazy_start(lazy_host, lazy, bg) < 0) return 125;
        }
        restore.open_base_source = snapshot_http_open_base_source;

        darwin_guest_checkpoint_restore(&restore);
        if (multi) {
            SnapshotSessionMemberSpan span = sess_src->member_span[member_idx];
            SnapshotSubSource sub;
            SnapshotSource member_src;
            snapshot_source_sub_init(&member_src, &sub, lazy_source, span.offset, span.size);
            restore.session = &sess_src->session;
            restore.share_file = posix_snapshot_share_file;
            restore.required_pid = (int32_t)span.pid;
            restore.source_base = span.offset;
            error = kernel_snapshot_restore_source(&restore, &member_src);
            if (!error && !threads.count) error = -LINUX_EINVAL;
            error = posix_snapshot_restore_member_barrier(inst, &restore, member_idx, member_count, error, restore_leader_ready, (void *)start);
            snapshot_session_source_release(sess_src);
            free(sess_src);
        } else {
            if (restore_url) restore.required_pid = 0;
            error = kernel_snapshot_restore_source(&restore, lazy_source);
        }
        if (!error && lazy) {
            // lazy_host and pager thread were already started before restore so any concurrent
            // fault (e.g. from Mach/workqueue threads) is serviced as soon as pages are armed.
            (void)0;
        }
    } else {
        struct stat status;
        if (fstat(image, &status) || !S_ISREG(status.st_mode) || status.st_size <= 0) return 125;
        size_t size = (size_t)status.st_size;
        void *data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, image, 0);
        if (data == MAP_FAILED) return 125;
        close(image);
        darwin_guest_checkpoint_restore(&restore);
        // No other thread of the guest runs until run_main: the restore is this thread's.
        error = kernel_snapshot_restore(&restore, data, size);
        munmap(data, size);
    }

    if (!error && threads.count && !multi) error = restore_leader_ready((void *)start, &restore);
    if (error || !threads.count) {
        dprintf(diagnostic_fd, "vmia: cannot restore checkpoint: %s\n", error ? restore.message : "no guest thread");
        return 125;
    }
    kernel_snapshot_restore_release(&restore);
    engine.cpu = restore.cpu;
    engine.isa = restore.isa;
    engine.cpu_chosen = 1;
    darwin_guest_image(restore.brk_start, 0, restore.brk);
    DarwinGuestThread *bootstrap = darwin_guest_thread_current();
    if (bootstrap) darwin_guest_thread_detach(bootstrap);
    DarwinThread *main_thread = threads.threads[0].thread;
    darwin_guest_thread_attach(&main_thread->thread, pthread_self());
    for (size_t i = 1; i < threads.count; ++i) {
        DarwinThread *thread = threads.threads[i].thread;
        pthread_t host_thread;
        if (darwin_guest_create_host_thread(&host_thread, fn_thread_start, thread)) return 125;
        thread->joinable = 1;
        darwin_guest_thread_attach(&thread->thread, host_thread);
        atomic_fetch_add_explicit(&engine.root.threads, 1, memory_order_acq_rel);
        atomic_store_explicit(&thread->started, 1, memory_order_release);
    }
    kernel_snapshot_threads_release(&threads);
    if (darwin_guest_checkpoint_restored()) return 125;
    if (multi && member_idx > 0) {
        snapshot_engine.diagnostic_fd = engine.diagnostic_fd;
        if (darwin_snapshot_gate_start_peer(&snapshot_engine)) return 125;
    } else if (start_snapshot_gate(snapshots)) {
        return 125;
    }
    if (engine.darwin_image) start_siginfo_inspector();
    atomic_store_explicit(&restore_in_progress, 0, memory_order_release);
    if (resumed) resumed(context);
    run_main(main_thread, main_thread->start_pc);
}

// ---- Guest processes in this host process (refactor/22-single-process.md, section 15) ------------
//
// The engine's part of what the worker gives core (KernelInprocessOps): a process's address space (a
// window like its creator's) and the engine of it, which a closed one of an ended process is taken
// for where there is one; the fork of a thread into it; the load of a program; its first thread's
// host thread; and, as it ends, letting go of all of it. All under the creator's ALL locks (its
// clone), or of the ending process's (kernel_inprocess_end); the engine's own state under its lock.

void fixed_native_set_inprocess(KernelInprocess *inprocess) { engine.inprocess = inprocess; }

int fixed_native_process_new(KernelTask *creator, KernelInprocessChild *out) {
    FixedProcess *parent = process_of(creator->process);
    FixedProcess *self = calloc(1, sizeof(*self));
    if (!self) return -LINUX_ENOMEM;
    self->space = &self->own_space;
    int error = darwin_space_init_like(self->space, parent->space);
    if (error) {
        free(self);
        return error;
    }
    self->space->owner = self;
    GuestFdTable *files;
    KernelFiles *kernel_files;
    error = darwin_guest_process_new(creator->process, &self->space->memory, self->space, &self->process, &files,
                                     &kernel_files);
    if (error) {
        darwin_space_destroy(self->space);
        free(self);
        return error;
    }
    init_host(self);
    lock_engine_state();
    if (engine.closed_count) {
        self->shadow = engine.closed[--engine.closed_count];
        aarch64_shadow_rebind(self->shadow, &self->host);
    }
    unlock_engine_state();
    if (!self->shadow) self->shadow = aarch64_shadow_init(&self->host);
    if (self->shadow) exec_hooks_set(&self->space->memory, &hooks, self->shadow);
    if (!self->shadow || allocate_thread_state(self, &self->first)) {
        KernelInprocessChild partial = {.process = self->process, .host = self};
        fixed_native_process_release(&partial);
        return -LINUX_ENOMEM;
    }
    self->files = files;
    self->kernel_files = kernel_files;
    *out = (KernelInprocessChild){.process = self->process, .task = &self->first->thread.task, .files = files,
                                  .kernel_files = kernel_files, .host = self};
    return 0;
}

MmSpace fixed_native_mm(KernelProcess *process) { return darwin_space_mm(process_of(process)->space); }

void fixed_native_space_forked(KernelInprocessChild *child, KernelProcess *parent) {
    FixedProcess *self = child->host;
    darwin_space_forked(self->space, process_of(parent)->space); // a file it cannot keep: its pages stay
    darwin_guest_process_forked(child->process, parent);
}

int fixed_native_thread_fork(KernelTask *parent, KernelInprocessChild *child, const KernelCloneArgs *request) {
    DarwinThread *from = engine_thread((DarwinGuestThread *)(void *)parent);
    FixedProcess *self = child->host;
    DarwinThread *first = self->first;
    lock_engine_state();
    aarch64_shadow_thread_fork(&first->arch, &from->arch, self->shadow, request->stack);
    unlock_engine_state();
    if (request->flags & KERNEL_CLONE_SETTLS) first->arch.tls = request->tls;
    first->clear_tid = request->flags & KERNEL_CLONE_CHILD_CLEARTID ? request->child_tid : 0;
    first->robust_list_head = 0; // as Linux's copy_process
    first->start_pc = from->syscall_pc; // where fork returns, 0 in the child
    return 0;
}

int fixed_native_load(KernelInprocessChild *child, KernelProgram *program) {
    FixedProcess *self = child->host;
    const KernelCredentials *cred = kernel_task_cred(child->task);
    darwin_cfprefsd_prepare_home(child->kernel_files, cred->fsuid, cred->fsgid,
                                 program->darwin_macho, program->exec.envp, program->exec.envc,
                                 child->process->darwin.home, sizeof(child->process->darwin.home));
    kernel_darwin_set_env_meta(&child->process->darwin, program->exec.envp, program->exec.envc);
    GuestAddress sp = {0}, entry = {0};
    const char *error = fixed_native_install_program(self->space, program, &sp, &entry);
    kernel_program_release(program);
    *program = (KernelProgram){0};
    if (error) {
        if (engine.trace) dprintf(engine.diagnostic_fd, "vmia exec in-process: %s\n", error);
        return -LINUX_ENOMEM;
    }
    self->first->pending_sp = sp;
    self->first->pending_entry = entry;
    self->first->exec_pending = 1;
    return 0;
}

int64_t fixed_native_thread_start(KernelInprocessChild *child, int at_program) {
    FixedProcess *self = child->host;
    DarwinThread *first = self->first;
    if (!at_program) first->exec_pending = 0;
    first->thread.tid = child->task->tid;
    pthread_t host;
    int error = darwin_guest_create_host_thread(&host, fn_thread_start, first);
    if (error) return -darwin_linux_errno(error);
    first->joinable = 1;
    darwin_guest_thread_attach(&first->thread, host);
    atomic_fetch_add_explicit(&self->threads, 1, memory_order_acq_rel);
    atomic_store_explicit(&first->started, 1, memory_order_release);
    return child->task->tid;
}

void fixed_native_process_release(KernelInprocessChild *child) {
    FixedProcess *self = child->host;
    engine_process = self;
    lock_engine_state();
    if (self->shadow) {
        aarch64_shadow_close(self->shadow);
        AArch64ShadowSpace **grown = engine.closed_count < engine.closed_capacity ? engine.closed :
            realloc(engine.closed, (engine.closed_capacity * 2 + 4) * sizeof(*grown));
        if (grown) {
            if (grown != engine.closed) engine.closed_capacity = engine.closed_capacity * 2 + 4;
            engine.closed = grown;
            engine.closed[engine.closed_count++] = self->shadow;
        } // else it stays allocated, closed, for nobody
    }
    unlock_engine_state();
    engine_process = NULL;
    // Its first thread's storage: joined first when a host thread ran it (and may still be ending:
    // this one, the last). Bury only after darwin_guest_process_free() finishes so reap_buried()
    // -> pthread_join() never blocks on a thread waiting for relaying == 0.
    DarwinThread *first = self->first;
    darwin_space_destroy(self->space);
    if (self->process) darwin_guest_process_free(self->process);
    free(self);
    if (first) {
        if (first->joinable) bury(first);
        else free_thread_state(first);
    }
}

// The last thread of `self`, which ends alone, ended (exit_thread), with no lock held: core lets go
// of the process (kernel_inprocess_end), then of what the engine has of it
// (fixed_native_process_release, through the worker's KernelInprocessOps).
static void process_ended(FixedProcess *self, int status) {
    KernelInprocessChild child = {.process = self->process, .task = &self->first->thread.task,
                                  .files = self->files, .kernel_files = self->kernel_files, .host = self};
    kernel_inprocess_end(engine.inprocess, &child, status);
}
