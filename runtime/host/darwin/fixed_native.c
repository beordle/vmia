#include "fixed_native.h"
#include "abi/darwin/macho.h"
#include "abi/darwin/sandbox.h"
#include "guest_primitives.h"
#include "../../arch/aarch64/insn_isa.h"
#include "../../engine/shadow/aarch64.h"
#include "../../engine/shadow/gdb_rsp.h"
#include "../../engine/shadow/share_cache.h"
#include "core/task/exec_hooks.h"
#include "core/task/image.h"
#include "core/task/darwin_workqueue.h"
#include "host/posix/errno_map.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_process.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_task.h"
#include "core/task/seccomp.h"
#include "core/task/vdso.h"
#include "core/task/vfork.h"
#include "core/host_memory.h"
#include "core/instance/object.h"
#include "darwin_guest.h"
#include "checkpoint_channel.h"
#include "window_memory.h"
#include "guest_futex.h"
#include "host_abilities.h"
#include "jit_publish.h"
#include "process.h"
#include "shadow_share.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <dispatch/dispatch.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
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

enum {
    FN_GUARD_BYTES = 64 * 1024,
    FN_LOW_WINDOW = UINT64_C(1) << 32,
    FN_DARWIN_WINDOW_BITS = 36,
    FN_DARWIN_WINDOW_TAIL_BITS = 30, // ARM64 commpage nesting region
    FN_TRANSLATED_STACK_SIZE = 8 << 20,
    FN_DISPATCH_STACK_SIZE = 1 << 18,
    FN_SIGNAL_STACK_SIZE = 1 << 16,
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
    // point it was left for (raise_window_fault).
    int fault_fatal;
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
    AArch64ShadowSpace *shadow; // the engine of space->memory
    AArch64ShadowHost host;     // what the engine asks of this process's memory
    // A fixed-address program's low window outside core/mm (in the host's own memory only).
    uintptr_t reservation;
    size_t reservation_size;
    uintptr_t fixed_bias;
    unsigned fixed_window_bits;
    unsigned threads;     // its live threads
    DarwinThread *first;  // a process made here: its first thread, which core knows as its first task
    KernelProcess *process;
    GuestFdTable *files;  // a process made here: its descriptors and file state (darwin_guest.c's)
    KernelFiles *kernel_files;
} FixedProcess;

typedef struct {
    KernelVforkChild child;
    uint64_t tls, clear_tid, robust_list;
} DarwinInlineVfork;

// The engine's state of the host process: its lock (the process lock, which all of its guest processes
// share), its settings, the CPU it shows, and the guest processes it runs.
static struct {
    FixedProcess root;
    pthread_mutex_t *lock;
    // What a thread that waits for another's translation sleeps on, with `lock`
    // (AArch64ShadowHost.wait).
    pthread_cond_t translated;
    uint64_t syscalls;
    int diagnostic_fd, trace, seccomp_trace, active, watch_enabled;
    int darwin_image;
    dispatch_source_t memory_pressure_source;
    int forked_child;
    // Guest processes in this host process (fixed_native_set_inprocess), or NULL.
    KernelInprocess *inprocess;
    // The engine spaces of guest processes that ended, closed, for the next ones (aarch64_shadow_close,
    // aarch64_shadow_rebind), and the threads that ended, to be joined (bury). Under `lock`.
    AArch64ShadowSpace **closed;
    size_t closed_count, closed_capacity;
    DarwinThread *buried;
    // The CPU the guest is shown and the instruction set it is held to (abi/isa_policy.h): the
    // default baseline, as far as the translator carries the host's features (guest_isa_choose).
    GuestCpuModel cpu;
    GuestIsaPolicy isa;
    int cpu_chosen;
} engine;


// This engine's thread that runs `thread`, or NULL.
static DarwinThread *engine_thread(DarwinGuestThread *thread) {
    return thread ? (DarwinThread *)(void *)((char *)thread - offsetof(DarwinThread, thread)) : NULL;
}

// The engine's thread the calling host thread runs, or NULL.
static DarwinThread *running_thread(void) {
    return engine_thread(darwin_guest_thread_current());
}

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
            if (pages_of.end > pages_of.address + end && (end & mask)) memset(pages + end, 0, (size_t)(page - (end & mask)));
            return;
        }
        // The zeroed pages again, which the failed map may have taken, for the copy.
        darwin_space_map(space, (void *)(uintptr_t)guest, size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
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
                                             uint64_t *bias, int fixed) {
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
    unsigned char *storage = map_guest_pages(self, fixed ? (void *)(uintptr_t)bottom : NULL, top - bottom, PROT_NONE,
                                             MAP_PRIVATE | MAP_ANON | (fixed ? MAP_FIXED : 0), -1, 0);
    if (storage == MAP_FAILED) return "cannot reserve interpreter backing";
    if ((uintptr_t)storage < bottom || (fixed && (uintptr_t)storage != bottom)) {
        unmap_guest_pages(self, storage, top - bottom);
        return "interpreter image cannot be placed at usable address";
    }
    unsigned char *host = darwin_space_at(space, (uintptr_t)storage);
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
            mprotect(host + (previous_end - bottom), regions[i].start.value - previous_end, PROT_NONE)) {
            unmap_guest_pages(self, storage, top - bottom);
            kernel_objects_unlisted(memory, object);
            return "cannot protect the gap between interpreter segments";
        }
        previous_end = regions[i].start.value + regions[i].size;
    }
    for (size_t i = 0; i < image->region_count; ++i) {
        GuestRegion *region = &regions[i];
        unsigned char *page_bytes = host + (region->start.value - bottom);
        // The regions name the image where the instance does (the direct way's, or its copy's).
        if (kernel_object_valid(object)) {
            region->object = object;
            region->offset = region->start.value - bottom;
        }
        if (!shared && mprotect(page_bytes, region->size, PROT_READ | PROT_WRITE)) {
            unmap_guest_pages(self, storage, top - bottom);
            if (kernel_object_valid(object)) kernel_objects_unlisted(memory, object);
            return "cannot prepare interpreter segment";
        }
        if (!shared) fill_segment(space, (uintptr_t)storage + (region->start.value - bottom), image, i, file, &direct, page);
        if (mprotect(page_bytes, region->size, host_permissions(region->permissions))) {
            unmap_guest_pages(self, storage, top - bottom);
            if (kernel_object_valid(object)) kernel_objects_unlisted(memory, object);
            return "cannot protect interpreter segment";
        }
        region->start.value += load_bias;
    }
    *bias = load_bias;
    return NULL;
}

static const char *install_program_impl(DarwinGuestSpace *space, const KernelProgram *image,
                                        const ElfImage *program, const KernelImageFile *program_file,
                                        const ElfImage *interpreter, const KernelImageFile *interpreter_file,
                                        const char *path, size_t argc, char **argv, size_t envc, char **envp,
                                        GuestAddress *sp, GuestAddress *entry) {
    FixedProcess *self = bind_space(space);
    GuestMemory *memory = &space->memory;
    KernelProcess *process = self->process ? self->process : darwin_guest_process();
    engine.darwin_image = image ? image->darwin_macho : 0;
    kernel_darwin_set_platform_code(process, DARWIN_PLATFORM_CODE_UNKNOWN);
    kernel_darwin_workqueue_proc_reset(process);
    kernel_darwin_reset(&process->darwin, &darwin_guest_primitives, engine.darwin_image);
    if (image && engine.darwin_image)
        memcpy(process->darwin.executable_uuid, image->darwin_executable.uuid,
               sizeof(image->darwin_executable.uuid));
    size_t page = memory->page_size;
    if (page != FN_PAGE_SIZE) return "fixed native engine requires 16 KiB host pages";
    // The checkpoint reservation's guest addresses are the host's, and a fixed-address program's are
    // low, where macOS keeps its own memory; a guest window holds one at its own addresses.
    if (program->fixed && darwin_space_identity(space))
        return "checkpoint requires a PIE guest, or a guest window (ELFRUN_WINDOW)";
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
        const char *err = load_interpreter_segments(self, program, program_file, page, regions, &prog_bias,
                                                    program->fixed);
        if (err) { free(regions); return err; }
        prog_view.entry.value += prog_bias;
        prog_view.phdr.value += prog_bias;
        img_start = regions[0].start.value;
        GuestRegion last = regions[program->region_count - 1];
        img_end = last.start.value + last.size;
    }
    memory->regions = regions;
    memory->region_count = count;

    uint64_t loader_bias = 0;
    int has_interpreter = interpreter_file && interpreter_file->bytes && interpreter_file->bytes->data;
    if (has_interpreter) {
        const char *err = load_interpreter_segments(self, interpreter, interpreter_file, page,
                                                    regions + program->region_count, &loader_bias, 0);
        if (err) return err;
    }

    GuestAddress vdso_addr = {0};
    process->vdso_sigreturn = 0;
    unsigned char *vdso_guest = engine.darwin_image ? MAP_FAILED :
        map_guest_pages(self, NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (vdso_guest != MAP_FAILED) {
        unsigned char *vdso_page = darwin_space_at(space, (uintptr_t)vdso_guest);
        if (guest_vdso_build(vdso_page, page, GUEST_AARCH64, 0xd4000001u) == 0) {
            uint64_t freq = 0, cnt = 0;
            __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
            struct timespec mono_ts = {0}, rt_ts = {0};
            clock_gettime(CLOCK_UPTIME_RAW, &mono_ts);
            __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(cnt));
            clock_gettime(CLOCK_REALTIME, &rt_ts);
            uint64_t mono_ns = (uint64_t)mono_ts.tv_sec * UINT64_C(1000000000) + (uint64_t)mono_ts.tv_nsec;
            uint64_t rt_ns = (uint64_t)rt_ts.tv_sec * UINT64_C(1000000000) + (uint64_t)rt_ts.tv_nsec;
            guest_vdso_set_clock(vdso_page, freq, cnt, mono_ns, rt_ns);
            mprotect(vdso_page, page, PROT_READ);
            vdso_addr.value = (uintptr_t)vdso_guest;
            process->vdso_sigreturn = guest_vdso_arm64_sigreturn(vdso_addr).value;
            regions[count] = (GuestRegion){.start = vdso_addr, .size = page, .permissions = GUEST_READ | GUEST_EXEC};
            memory->region_count = count + 1;
        } else {
            unmap_guest_pages(self, vdso_guest, page);
        }
    }

    unsigned char *stack = map_guest_pages(self, NULL, page + FN_TRANSLATED_STACK_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (stack == MAP_FAILED ||
        mprotect(darwin_space_at(space, (uintptr_t)stack + page), FN_TRANSLATED_STACK_SIZE, PROT_READ | PROT_WRITE))
        return "cannot allocate guest stack";
    stack += page;
    memory->stack = (GuestRegion){.start = {(uintptr_t)stack}, .size = FN_TRANSLATED_STACK_SIZE, .permissions = GUEST_READ | GUEST_WRITE};
    // Where core/mm keeps the memory, its guard page is a mapping it knows of: nothing is placed over
    // it, and a snapshot has it.
    if (darwin_space_managed(space)) {
        regions[memory->region_count++] = (GuestRegion){.start = {(uintptr_t)stack - page}, .size = page,
                                                       .permissions = GUEST_ANONYMOUS};
        qsort(regions, memory->region_count, sizeof(*regions), compare_regions);
    }
    uint64_t random[4];
    arc4random_buf(random, sizeof(random));
    uint64_t boot_salt[2] = {0};
    if (image && engine.darwin_image && image->darwin_executable.has_cdhash) {
        arc4random_buf(boot_salt, sizeof(boot_salt));
        KernelProcessTable *table = kernel_cred_table(process);
        if (table) kernel_ptable_darwin_boot_salt(table, boot_salt);
    }
    // The guest is shown the CPU the translator's ID registers also show.
    GuestCpuBaseline baseline = darwin_guest_checkpointable() ? GUEST_CPU_ARMV8_CRYPTO_LSE :
                                guest_cpu_default_baseline(GUEST_AARCH64);
    if (!engine.cpu_chosen && guest_isa_choose(&aarch64_isa_translator, baseline, &engine.cpu, &engine.isa, NULL))
        return "cannot read the host CPU's features";
    engine.cpu_chosen = 1;
    if (engine.darwin_image) engine.isa.enforced = 0;
    GuestCpuAux cpu_aux;
    guest_cpu_auxv(&engine.cpu, &cpu_aux);
    unsigned char *stack_host = darwin_space_at(space, (uintptr_t)stack);
    int stack_error = (image && engine.darwin_image)
        ? darwin_macho_stack(memory->stack, stack_host, prog_view.phdr.value, has_interpreter,
                             path, argc, argv, envc, envp, page, random,
                             &image->darwin_executable, boot_salt, sp)
        : guest_initial_stack(&prog_view, memory->stack, stack_host, page,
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
                                         signature->team_id[0] ? signature->team_id : NULL);
        if (engine.darwin_image) {
            process->darwin.storage_folders = image->darwin_storage_folders;
            if (image->darwin_platform_exec)
                kernel_darwin_set_platform_code(process, DARWIN_PLATFORM_CODE_EXEC);
            kernel_ptable_darwin_responsibility_on_exec(kernel_cred_table(process), process->pid, 0);
        }
        const char *trace_proc = getenv("ELFRUN_TRACE_PROC");
        if (trace_proc && *trace_proc && path && strstr(path, trace_proc)) engine.trace = 1;
        if (engine.darwin_image && engine.trace)
            dprintf(engine.diagnostic_fd, "elfrun Mach-O path=%s worker=%d header=%#llx dyld_bias=%#llx entry=%#llx\n",
                    path, getpid(), (unsigned long long)prog_view.phdr.value, (unsigned long long)loader_bias,
                    (unsigned long long)entry->value);
    }
    darwin_guest_image(img_start, img_end - img_start, img_end);
    return NULL;
}

const char *fixed_native_install(DarwinGuestSpace *space, const ElfImage *program, const KernelImageFile *program_file,
                                 const ElfImage *interpreter, const KernelImageFile *interpreter_file,
                                 const char *path, size_t argc, char **argv, size_t envc, char **envp,
                                 GuestAddress *sp, GuestAddress *entry) {
    return install_program_impl(space, NULL, program, program_file, interpreter, interpreter_file,
                                path, argc, argv, envc, envp, sp, entry);
}

const char *fixed_native_install_program(DarwinGuestSpace *space, const KernelProgram *image,
                                         GuestAddress *sp, GuestAddress *entry) {
    KernelImageFile program_file = kernel_program_image(image);
    KernelImageFile interpreter_file = kernel_program_interpreter_image(image);
    return install_program_impl(space, image, &image->image, &program_file, &image->interpreter,
                                image->interpreter_contents.data ? &interpreter_file : NULL,
                                image->exec.path, image->exec.argc, image->exec.argv,
                                image->exec.envc, image->exec.envp, sp, entry);
}

int64_t fixed_native_console_write(const void *buffer, size_t length) {
    ssize_t written = write(engine.diagnostic_fd, buffer, length);
    return written < 0 ? -darwin_linux_errno(errno) : written;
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
    if (self == &engine.root && engine.memory_pressure_source) {
        dispatch_source_cancel(engine.memory_pressure_source);
        dispatch_release(engine.memory_pressure_source);
        engine.memory_pressure_source = NULL;
    }
    aarch64_shadow_reset(self->shadow);
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion r = memory->regions[i];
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
    free(memory->regions);
    memory->regions = NULL;
    memory->region_count = 0;
    memory->stack = (GuestRegion){0};
    memory->fixed_start = 0;
    memory->fixed_end = 0;
    memory->fixed_backing = NULL;
    darwin_space_reset(space);
}

static void fixed_native_invalidate(void *backend, uint64_t start, size_t size) {
    if (!engine.active) return;
    aarch64_shadow_invalidate(backend, start, size);
}

static void fixed_native_host_enter(FixedProcess *self) {
    if (engine.active) aarch64_shadow_host_enter(self->shadow);
}

static void fixed_native_host_leave(FixedProcess *self) {
    if (engine.active) aarch64_shadow_host_leave(self->shadow);
}

static void fixed_native_host_block(void *backend) {
    if (engine.active) aarch64_shadow_host_block(backend);
}

static void fixed_native_host_unblock(void *backend) {
    if (engine.active) aarch64_shadow_host_unblock(backend);
}

static size_t fixed_native_copy_out(void *backend, const GuestMemory *memory, const GuestRegion *region,
                                    GuestAddress dst, const void *src, size_t size) {
    return aarch64_shadow_copy_out(backend, memory, region, dst, src, size);
}

static void report_stats(void) {
    AArch64ShadowSpace *shadow = running_process()->shadow;
    if (!shadow || (!engine.trace && !getenv("ELFRUN_SYSCALL_STATS"))) return;
    const AArch64ShadowStats *stats = aarch64_shadow_stats(shadow);
    dprintf(engine.diagnostic_fd,
            "elfrun fixed_native pages=%llu indirect_misses=%llu direct_patches=%llu syscalls=%llu\n",
            (unsigned long long)stats->translated_pages,
            (unsigned long long)stats->indirect_misses,
            (unsigned long long)stats->direct_patches,
            (unsigned long long)engine.syscalls);
    dprintf(engine.diagnostic_fd, "elfrun reclaimed JIT banks=%llu\n",
            (unsigned long long)stats->reclaimed_banks);
    dprintf(engine.diagnostic_fd, "elfrun translated invalidated_blocks=%llu\n",
            (unsigned long long)stats->invalidated_pages);
    char line[1024];
    aarch64_shadow_format_stats(shadow, line, sizeof(line));
    dprintf(engine.diagnostic_fd, "elfrun shadow %s\n", line);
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

static _Noreturn void end_alone(DarwinThread *state, int signal);

// The guest cannot go on (AArch64ShadowHost.fatal, called without the lock): the process dies as of
// `linux_sig`, the host process with it unless the process ends alone.
static void fatal_guest_stop(uint64_t guest_pc, uint64_t fault_addr, int linux_sig, const char *reason) __attribute__((noreturn));
static void fatal_guest_stop(uint64_t guest_pc, uint64_t fault_addr, int linux_sig, const char *reason) {
    dprintf(engine.diagnostic_fd, "elfrun: translated ARM64 stopped at %#llx (address %#llx): %s\n",
            (unsigned long long)guest_pc, (unsigned long long)fault_addr, reason);
    DarwinThread *state = running_thread();
    if (engine.trace && engine.darwin_image) {
        const GuestMemory *memory = &running_process()->space->memory;
        if (state) {
            dprintf(engine.diagnostic_fd, "elfrun Darwin stop tid=%d lr=%#llx tls=%#llx cache=%#llx worker=%d\n",
                    state->thread.tid, (unsigned long long)state->arch.saved_x[30], (unsigned long long)state->arch.tls,
                    (unsigned long long)darwin_guest_process()->darwin.shared_cache_base, getpid());
            trace_darwin_frames(memory, "stop", state->arch.saved_x[29]);
        }
        uint32_t instruction;
        if (!guest_copy_in(memory, guest_pc, &instruction, sizeof(instruction)))
            dprintf(engine.diagnostic_fd, "elfrun Darwin stop worker=%d instruction=%#010x\n", getpid(), instruction);
    }
    if (state && ends_alone(state->thread.task.process)) {
        pthread_mutex_lock(engine.lock);
        end_alone(state, linux_sig);
    }
    report_stats();
    darwin_host_end(128 + linux_sig);
}

static int64_t fn_affinity(const GuestMemory *memory, const uint64_t args[6]) {
    int ncpu = 1;
    size_t ncpu_sz = sizeof(ncpu);
    if (sysctlbyname("hw.ncpu", &ncpu, &ncpu_sz, NULL, 0) || ncpu < 1) ncpu = 1;
    uint64_t mask = (ncpu >= 64) ? ~UINT64_C(0) : ((UINT64_C(1) << ncpu) - 1u);
    if (args[1] < sizeof(mask)) return -22;
    if (guest_memory_prefix(memory, (GuestAddress){args[2]}, sizeof(mask), GUEST_WRITE) != sizeof(mask))
        return -14;
    memcpy(guest_memory_data(memory, args[2]), &mask, sizeof(mask));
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
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(info), GUEST_WRITE) != sizeof(info))
        return -14;
    size_t size = sizeof(info.total);
    if (sysctlbyname("hw.memsize", &info.total, &size, NULL, 0)) return -darwin_linux_errno(errno);
    memcpy(guest_memory_data(memory, address), &info, sizeof(info));
    return 0;
}

static int writable_tid(const GuestMemory *memory, uint64_t address) {
    return !(address & 3) &&
           guest_memory_prefix(memory, (GuestAddress){address}, sizeof(uint32_t), GUEST_WRITE) == sizeof(uint32_t);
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

// The threads that ended are joined and their storage goes, a host thread at a time: each ends after
// it let go of the lock, which the caller holds, and touches its storage no more.
static void reap_buried(void) {
    while (engine.buried) {
        DarwinThread *st = engine.buried;
        engine.buried = st->next_buried;
        pthread_join(st->thread.host, NULL);
        free_thread_state(st);
    }
}

// The guest thread of `st` ended (with the lock held): its storage goes once its host thread is gone,
// which then lets go of the lock and exits. The worker's first host thread is never joined: its
// storage stays.
static void bury(DarwinThread *st) {
    if (!st->joinable) return;
    st->next_buried = engine.buried;
    engine.buried = st;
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
    aarch64_shadow_thread_attach(self->shadow, &st->arch);
    *out = st;
    return 0;
}

static DarwinThread *find_thread_by_tid_locked(int32_t tid) {
    return engine_thread(darwin_guest_thread_find(tid));
}

// The host thread runs the guest thread on its own alternate stack, for the host's handlers.
static void enter_thread(DarwinThread *st) {
    stack_t alt = {.ss_sp = st->signal_stack, .ss_size = FN_SIGNAL_STACK_SIZE};
    if (sigaltstack(&alt, NULL)) darwin_host_end(125);
    darwin_guest_thread_enter(&st->thread);
}

static void *fn_thread_start(void *opaque) {
    DarwinThread *st = opaque;
    enter_thread(st);
    pthread_mutex_lock(engine.lock);
    FixedProcess *self = process_of(st->thread.task.process);
    const GuestMemory *memory = &self->space->memory;
    if (st->set_tid && writable_tid(memory, st->set_tid))
        publish_tid(memory, st->set_tid, (uint32_t)kernel_gettid(&st->thread.task));
    // A new process's first thread starts its program (fixed_native_load), with SP the window's.
    if (st->exec_pending) {
        st->exec_pending = 0;
        aarch64_set_guest_sp(&st->arch, st->pending_sp.value);
        st->start_pc = st->pending_entry.value;
    }
    uintptr_t shadow = aarch64_shadow_enter_locked(self->shadow, &st->arch, st->start_pc);
    pthread_mutex_unlock(engine.lock);
    if (!shadow) fatal_guest_stop(st->start_pc, st->start_pc, SIGSEGV, "invalid thread start PC");
    darwin_jit_write_protect(1);
    aarch64_shadow_enter_asm(&st->arch, shadow);
}

// Both guest ABIs enter the same ARM64 worker with the same process and thread bookkeeping.
static int start_guest_thread(FixedProcess *self, DarwinThread *child, const KernelTask *parent) {
    kernel_task_clone(&child->thread.task, parent);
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
    ++self->threads;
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
    int result = start_guest_thread(self, child, parent);
    if (!result) {
        child->thread.task.darwin = *thread;
        if (engine.trace) trace_kevents(&self->space->memory, start->registers[3], start->registers[5]);
    }
    return result;
}

static void relay_memory_pressure(void *context) {
    dispatch_source_t source = context;
    uint32_t notes = (uint32_t)dispatch_source_get_data(source);
    pthread_mutex_lock(engine.lock);
    KernelTask *task = darwin_guest_process()->tasks;
    if (task && engine.memory_pressure_source == source) {
        kernel_current = task;
        kernel_darwin_memory_pressure(task, &darwin_guest_host, &darwin_guest_primitives, notes);
        kernel_current = NULL;
    }
    pthread_mutex_unlock(engine.lock);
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
    KernelTask *task = darwin_guest_process()->tasks;
    if (!task || !engine.active || !engine.darwin_image) return;
    kernel_current = task;
    kernel_darwin_poll_mach(task, &darwin_guest_host, &darwin_guest_primitives);
    kernel_darwin_workqueue_proc_ready(task, &darwin_guest_host, &darwin_guest_primitives);
    kernel_current = NULL;
}

int fixed_native_ingest_mach(uint32_t name, uintptr_t receiver, const void *message, uint32_t capacity) {
    int accepted = 0;
    pthread_mutex_lock(engine.lock);
    KernelTask *task = darwin_guest_process()->tasks;
    if (task && engine.darwin_image) {
        kernel_current = task;
        accepted = kernel_darwin_ingest_mach(task, &darwin_guest_host, &darwin_guest_primitives,
                                            name, receiver, message, capacity);
        kernel_current = NULL;
    }
    pthread_mutex_unlock(engine.lock);
    return accepted;
}

static int64_t fn_clone_thread(DarwinThread *parent, uint64_t next_pc, const KernelCloneArgs *request) {
    uint64_t flags = request->flags;
    FixedProcess *self = process_of(parent->thread.task.process);
    const GuestMemory *memory = &self->space->memory;
    if (request->stack < 16 || (request->stack & 15) ||
        guest_memory_prefix(memory, (GuestAddress){request->stack - 16}, 16, GUEST_WRITE) != 16 ||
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
    int error = start_guest_thread(self, child, &parent->thread.task);
    if (error) return error;
    int64_t visible = kernel_gettid(&child->thread.task);
    if (flags & KERNEL_CLONE_PARENT_SETTID) publish_tid(memory, request->parent_tid, (uint32_t)visible);
    return visible;
}

// Ends the process as killed by Linux signal `signal`, as the host's default action does.
static _Noreturn void terminate_by_signal(int signal) {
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
        guest_memory_prefix(parent->memory, (GuestAddress){request->stack - 16}, 16, GUEST_WRITE) != 16))
        return -LINUX_EFAULT;

    DarwinInlineVfork *state_save = calloc(1, sizeof(*state_save));
    if (!state_save) return -LINUX_ENOMEM;
    KernelProcessTable *table = kernel_process_table(parent);
    unsigned options = request->flags & KERNEL_CLONE_CLEAR_SIGHAND ? KERNEL_CHILD_CLEAR_SIGHAND : 0;
    int32_t pid = kernel_ptable_add_child(table, 0, task->tid, (int)(request->flags & KERNEL_CSIGNAL), 0, options);
    error = pid < 0 ? pid : kernel_ptable_set_cred(table, pid, kernel_task_cred(task));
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
        error = kernel_vfork_start(task, &state_save->child, darwin_guest_host_of(parent),
                                   darwin_guest_sockets_of(parent), request->flags, NULL);
    if (error) {
        pthread_sigmask(SIG_SETMASK, &previous, NULL);
        if (pid > 0) kernel_ptable_discard(table, pid);
        free(state_save);
        return error;
    }
    state_save->child.host.operation = darwin_inline_child_operation;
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
    // process that runs several guest processes forks none).
    // The inherited dispatch source belongs to the parent's libdispatch queues.
    engine.memory_pressure_source = NULL;
    engine.forked_child = 1;
    pthread_mutex_init(engine.lock, NULL);
    pthread_cond_init(&engine.translated, NULL);
    pthread_mutex_lock(engine.lock);
    aarch64_shadow_forked(engine.root.shadow, host_writes);
    shared_fork_child();
    engine.root.threads = 1;
    engine.buried = NULL; // the parent's to join
    state->joinable = 0;  // no thread here may join the one this is now
    state->clear_tid = state->robust_list_head = 0;
    stack_t alt = {.ss_sp = state->signal_stack, .ss_size = FN_SIGNAL_STACK_SIZE};
    sigaltstack(&alt, NULL);
    if (engine.darwin_image) kernel_darwin_fork(&darwin_guest_process()->darwin);
    // The instance service takes the process lock rebuilt above.
    darwin_guest_after_fork_ready();
}

// ---- The end of a thread, and of a process --------------------------------------------------------

static void process_ended(FixedProcess *self, int status);

// The calling guest thread ends, with the lock held, which it lets go of: its robust list and its
// clear-tid word as Linux's exit does them, its record. The last thread of the root ends the host
// process; the last of a process that ends alone ends that process (kernel_inprocess_end), and the
// host process goes on.
static _Noreturn void exit_thread(DarwinThread *state, int status) {
    KernelTask *task = &state->thread.task;
    FixedProcess *self = process_of(task->process);
    const GuestMemory *memory = &self->space->memory;
    if (state->robust_list_head)
        darwin_futex_exit_robust_list(memory, state->robust_list_head, (uint32_t)state->thread.tid);
    if (state->clear_tid && writable_tid(memory, state->clear_tid)) {
        publish_tid(memory, state->clear_tid, 0);
        darwin_futex_wake_word(memory, state->clear_tid, 1);
    }
    aarch64_shadow_thread_exit(&state->arch);
    int last = --self->threads == 0;
    if (last && !ends_alone(task->process)) {
        darwin_guest_on_exit(status);
        report_stats();
        darwin_host_end(status);
    }
    darwin_guest_thread_detach(&state->thread);
    // The first thread's storage is core's first task of the process until the process goes.
    if (state != self->first) bury(state);
    pthread_mutex_unlock(engine.lock);
    if (last) process_ended(self, status);
    pthread_exit(NULL);
}

// The guest process of `state` ends alone with `signal` (its wait status), as a fault it cannot
// take or an exit_group ends it: its other threads end as they reach the kernel, and this one now.
// With the lock held.
static _Noreturn void end_alone(DarwinThread *state, int signal) {
    KernelProcess *process = process_of(state->thread.task.process)->process;
    kernel_process_end_request(process, signal);
    kernel_process_end_apply(process);
    exit_thread(state, signal);
}

// AArch64ShadowHost.ended: at its safe point, the thread's process ends it (another thread's execve,
// or the process's end alone).
static void end_at_safe_point(AArch64ThreadState *state) __attribute__((noreturn));
static void end_at_safe_point(AArch64ThreadState *state) { exit_thread((DarwinThread *)state, 0); }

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
    uintptr_t shadow = aarch64_shadow_enter_locked(self->shadow, arch, entry);
    pthread_mutex_unlock(engine.lock);
    if (!shadow) fatal_guest_stop(entry, entry, SIGSEGV, "invalid exec entry PC");
    darwin_jit_write_protect(1);
    return shadow;
}

static uintptr_t darwin_syscall(DarwinThread *state, uint64_t next_pc) {
    AArch64ThreadState *arch = &state->arch;
    KernelTask *task = &state->thread.task;
    int64_t number = (int64_t)arch->saved_x[16];
    pthread_mutex_lock(engine.lock);
    aarch64_shadow_leave_locked(arch);
    FixedProcess *self = process_of(task->process);
    const GuestMemory *memory = &self->space->memory;
    const GuestHost *own_host = darwin_guest_host_of(task->process);
    kernel_current = task;
    task->syscall_host = own_host;
    ++engine.syscalls;

    DarwinThreadStart continuation = {0};
    uint32_t message_id = (uint32_t)(arch->saved_x[4] >> 32);
    if (engine.trace && number == -47 && (message_id == DARWIN_BOOTSTRAP_LOOKUP || message_id == 0x40000324) &&
        !(arch->saved_x[1] & UINT64_C(0x100000000))) {
        char buffer[DARWIN_BOOTSTRAP_MESSAGE_MAX];
        uint32_t length = (uint32_t)(arch->saved_x[2] >> 32);
        if (length <= sizeof(buffer) && !guest_copy_in(memory, arch->saved_x[0], buffer, length)) {
            for (uint32_t i = 0; i + 10 < length; ++i) {
                if (memcmp(buffer + i, "com.apple.", 10)) continue;
                const char *end = memchr(buffer + i, 0, length - i);
                if (end) dprintf(engine.diagnostic_fd, "elfrun guest bootstrap lookup %.*s\n",
                                 (int)(end - (buffer + i)), buffer + i);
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
    if (engine.trace && number == -47 && (message_id & 0xff000000u) == 0x40000000u)
        dprintf(engine.diagnostic_fd, "elfrun XPC msg2 begin id=%#x destination=%u reply=%u worker=%d\n",
                message_id, (unsigned)arch->saved_x[3], (unsigned)(arch->saved_x[3] >> 32), getpid());
    // A guest exec can replace the address space once the caller is the only guest thread.
    GuestSyscallResult result = {.value = -LINUX_EOPNOTSUPP};
    uint64_t second_result = arch->saved_x[1];
    enum DarwinPlatformCode old_platform_code = task->process->darwin.platform_code;
    if (number != 59 || fixed_native_exec_ready())
        result = kernel_darwin_syscall(task, own_host, &darwin_guest_primitives,
                                      number, arch->saved_x, &arch->tls, &second_result, &continuation);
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
                "elfrun Darwin syscall %lld(%#llx,%#llx,%#llx,%#llx,%#llx,%#llx) pc=%#llx -> %lld worker=%d\n",
                (long long)number, (unsigned long long)arch->saved_x[0], (unsigned long long)arch->saved_x[1],
                (unsigned long long)arch->saved_x[2], (unsigned long long)arch->saved_x[3],
                (unsigned long long)arch->saved_x[4], (unsigned long long)arch->saved_x[5],
                (unsigned long long)(next_pc - 4), (long long)result.value, getpid());
    if (state->exec_pending) return enter_exec(self, state);
    if (result.exited == GUEST_EXIT_THREAD) exit_thread(state, (int)result.value);
    if (result.exited) {
        int status = (int)result.value;
        if (ends_alone(task->process)) end_alone(state, (status & 0xff) << 8);
        gdb_rsp_on_exit(status);
        darwin_guest_on_exit(status);
        report_stats();
        darwin_host_end(status);
    }
    const uint64_t carry = UINT64_C(1) << 29;
    if (number < 0) {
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
    uintptr_t shadow = aarch64_shadow_enter_locked(self->shadow, arch, next_pc);
    pthread_mutex_unlock(engine.lock);
    if (!shadow) fatal_guest_stop(next_pc, next_pc, SIGSEGV, "invalid Darwin syscall continuation PC");
    return shadow;
}
uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *arch_state, uint64_t next_pc) {
    if (engine.darwin_image) return darwin_syscall((DarwinThread *)arch_state, next_pc);
    DarwinThread *state = (DarwinThread *)arch_state;
    KernelTask *task = &state->thread.task;
    GuestSyscall call = {.number = arch_state->saved_x[8]};
    for (int i = 0; i < 6; ++i) call.args[i] = arch_state->saved_x[i];

    pthread_mutex_lock(engine.lock);
    aarch64_shadow_leave_locked(arch_state);
    FixedProcess *self = process_of(task->process);
    GuestMemory *memory = &self->space->memory;
    const GuestHost *own_host = darwin_guest_host_of(task->process);
    state->syscall_pc = next_pc;
    if (!kernel_seccomp_mode(task) && call.number == 113 && call.args[0] <= 7 && call.args[1]) {
        ++engine.syscalls;
        kernel_current = task; // whose memory the clock goes to
        GuestSyscallResult res = linux_aarch64_syscall(task, own_host, &call);
        arch_state->saved_x[0] = (uint64_t)res.value;
        uintptr_t shadow = aarch64_shadow_enter_locked(self->shadow, arch_state, next_pc);
        pthread_mutex_unlock(engine.lock);
        return shadow;
    }

    // The registers as the call found them, for what it changes (core/task/sys_signal.h).
    GuestContext regs;
    aarch64_shadow_save_context(&regs, arch_state, next_pc);
    call.regs = &regs;
    task->regs = &regs;
    kernel_current = task;

    const GuestHost *guest_host = kernel_vfork_host(task->process, own_host);
    ++engine.syscalls;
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
        host_writes = !guest_host->kernel_files;
        break;
    case 73: // ppoll
        host_writes = !guest_host->events || !guest_host->events->poll;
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
            result = linux_aarch64_syscall(task, guest_host, &call);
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
        int32_t pid = (int32_t)call.args[0];
        int32_t tid = kernel_ptable_pid_resolve(kernel_process_table(task->process), task->process->pid, pid);
        DarwinThread *t = (pid == 0) ? state : (tid > 0 ? find_thread_by_tid_locked(tid) : NULL);
        if (!t) { result.value = -LINUX_ESRCH; break; }
        uint64_t head = t->robust_list_head, len = 24;
        if (guest_memory_prefix(memory, (GuestAddress){call.args[1]}, 8, GUEST_WRITE) != 8 ||
            guest_memory_prefix(memory, (GuestAddress){call.args[2]}, 8, GUEST_WRITE) != 8) {
            result.value = -LINUX_EFAULT;
            break;
        }
        memcpy(guest_memory_data(memory, call.args[1]), &head, 8);
        memcpy(guest_memory_data(memory, call.args[2]), &len, 8);
        result.value = 0;
        break;
    }
    case 178:
        result.value = kernel_gettid(task);
        break;
    case 123: { // sched_getaffinity
        int32_t tid = kernel_ptable_pid_resolve(kernel_process_table(task->process), task->process->pid,
                                                (int32_t)call.args[0]);
        result.value = call.args[0] && (!tid || !find_thread_by_tid_locked(tid)) ? -LINUX_ESRCH
                      : fn_affinity(memory, call.args);
        break;
    }
    case 179:
        result.value = fn_sysinfo(memory, call.args[0]);
        break;
    case 220:
    case 435: {
        KernelCloneArgs request;
        int kind = call.number == 220 ? kernel_clone_decode(GUEST_AARCH64, call.args, &request)
                    : kernel_clone3_decode(task->process->memory, task->process->abi->task_size, call.args[0], call.args[1], &request);
        if (kind < 0) { result.value = kind; break; }
        // No pidfds without the instance's process table (core/task/pidfd.h).
        if (request.flags & KERNEL_CLONE_PIDFD) { result.value = -LINUX_EINVAL; break; }
        uint64_t flags = request.flags;
        if (kind == KERNEL_TASK_PROCESS &&
            ((flags & inline_vfork_resources) ||
             (flags & ~inline_vfork_options) == inline_vfork_required)) {
            result.value = start_inline_vfork(state, &regs, &request);
            break;
        }
        if (kernel_vfork_active(task->process)) { result.value = -LINUX_ENOSYS; break; }
        if (kind == KERNEL_TASK_THREAD) {
            result.value = fn_clone_thread(state, next_pc, &request);
            break;
        }
        kernel_lock_acquire(task, KSYS_LOCK_ALL);
        if (task->exiting) { result.exited = GUEST_EXIT_THREAD; break; }
        result.value = kernel_clone_guest(task, guest_host, request, kind);
        // A fork into this host process (fixed_native_thread_fork) returns here in the parent only.
        if (result.value != 0 || engine.inprocess) break;
        fixed_native_fork_child(host_writes);
        state->clear_tid = (flags & KERNEL_CLONE_CHILD_CLEARTID) ? request.child_tid : 0;
        if (request.stack) task->process->abi->set_stack_pointer(&regs, request.stack);
        break;
    }
    default:
        result = linux_aarch64_syscall(task, guest_host, &call);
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
                "elfrun fixed_native syscall %llu(%#llx,%#llx,%#llx,%#llx,%#llx,%#llx) = %lld [tid=%d]\n",
                call.number, call.args[0], call.args[1], call.args[2], call.args[3],
                call.args[4], call.args[5], result.value, state->thread.tid);

    if (state->exec_pending) return enter_exec(self, state);

    int child_signal = kernel_vfork_killed(task->process);
    if (call.number == 221 && result.value > 0 && kernel_vfork_active(task->process)) {
        result.value = finish_inline_vfork(state, &regs, result.value, 0);
    } else if ((result.exited || child_signal) && kernel_vfork_active(task->process)) {
        result.value = finish_inline_vfork(state, &regs, 0, child_signal ? child_signal : ((int)result.value & 255) << 8);
        result.exited = 0;
    }
    if (result.exited) {
        int status = (int)result.value;
        if (result.exited == GUEST_EXIT_PROCESS && ends_alone(task->process))
            end_alone(state, (status & 0xff) << 8); // exit_group of a process that ends alone
        if (result.exited == GUEST_EXIT_PROCESS) {
            gdb_rsp_on_exit(status);
            darwin_guest_on_exit(status);
            report_stats();
            darwin_host_end(status);
        }
        exit_thread(state, status);
    }

    // The engine answers some calls itself: the registers go to core/ whoever answered.
    task->regs = &regs;
    if (kernel_syscall_exit(task, call.number, result.value))
        kernel_signal_park(task, &regs); // the process is frozen (kernel_signal_freeze)
    task->regs = NULL;
    // A signal's default action ended its process alone (kernel_process_end_apply), or another
    // thread's execve ends it.
    if (task->exiting) exit_thread(state, 0);
    next_pc = aarch64_shadow_load_context(arch_state, &regs);
    uintptr_t shadow = aarch64_shadow_enter_locked(self->shadow, arch_state, next_pc);
    pthread_mutex_unlock(engine.lock);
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
    if (state && (atomic_load_explicit(&state->arch.shadow_reentry, memory_order_relaxed) ||
                  kernel_signal_deliverable(&state->thread.task)) &&
        aarch64_shadow_find_exact(process_of(state->thread.task.process)->shadow,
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
        memory && memory->regions) {
        // On macOS XNU ARM64, permission faults on PROT_NONE / PROT_READ mappings deliver
        // SIGBUS instead of Linux's SIGSEGV. Classify against the guest VMA table so
        // protection faults deliver SIGSEGV while true past-EOF file faults stay SIGBUS.
        int is_write = (ec == 0x24) && ((esr & 0x40u) != 0);
        unsigned need = is_write ? GUEST_WRITE : (ec == 0x20 ? GUEST_EXEC : GUEST_READ);
        const GuestRegion *regs = memory->regions;
        size_t nregs = memory->region_count;
        int matched = 0, perm_denied = 0;
        for (size_t i = 0; i < nregs; ++i) {
            uint64_t lo = regs[i].start.value;
            if (guest_addr >= lo && guest_addr - lo < regs[i].size) {
                matched = 1;
                if ((regs[i].permissions & need) != need) perm_denied = 1;
                break;
            }
        }
        if (perm_denied || !matched) {
            *linux_sig = 11; // Linux SIGSEGV
            *code = perm_denied ? SEGV_ACCERR_ : SEGV_MAPERR_;
        }
    }
}

// AArch64ShadowHost.fault: a fault of a guest window's thread at its safe point, at the guest's
// address (aarch64_shadow_fault_address), which says what Linux raises.
static void raise_window_fault(AArch64ThreadState *arch_state, int signal, int code, uint64_t guest_address) {
    DarwinThread *state = (DarwinThread *)arch_state;
    if (state->fault_fatal) { // its process ends alone, and with it this thread, past the safe point
        KernelProcess *process = process_of(state->thread.task.process)->process;
        kernel_process_end_request(process, state->fault_fatal);
        kernel_process_end_apply(process);
        state->fault_fatal = 0;
        return;
    }
    if (state->fault_host_signal)
        classify_fault(&process_of(state->thread.task.process)->space->memory, state->fault_host_signal,
                       state->fault_esr, guest_address, &signal, &code);
    state->fault_host_signal = 0;
    LinuxSignalfdSiginfo fault = {.ssi_signo = (uint32_t)signal, .ssi_code = code, .ssi_addr = guest_address};
    kernel_signal_post(state->thread.task.process, &state->thread.task, HOST_SIGNAL_THREAD, &fault);
}

static void fn_signal_handler(int sig, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    _STRUCT_ARM_THREAD_STATE64 *ss = &uc->uc_mcontext->__ss;
    uintptr_t pc = __darwin_arm_thread_state64_get_pc(*ss);
    uintptr_t raw_addr = (uintptr_t)info->si_addr;
    unsigned esr = uc->uc_mcontext->__es.__esr;
    unsigned ec = esr >> 26;
    // A page of a chunked guest window's tables that translated code read first: made, and the read
    // goes again (arch/window.h).
    FixedProcess *self = running_process();
    if ((sig == SIGSEGV || sig == SIGBUS) && darwin_space_window(self->space) &&
        darwin_space_table_fault(self->space, raw_addr))
        return;
    uint64_t guest_addr = host_to_guest_fault_addr(self, raw_addr);

    if ((sig == SIGSEGV || sig == SIGBUS) && ec == 0x24 && (esr & 0x40) && (esr & 0x3c) == 0x0c) {
        pthread_mutex_lock(engine.lock);
        int handled = aarch64_shadow_write_fault(self->shadow, guest_addr, NULL);
        pthread_mutex_unlock(engine.lock);
        if (handled) return;
    }

    uint64_t guest_pc = pc;
    int in_shadow = aarch64_shadow_find(self->shadow, pc, &guest_pc);
    int linux_sig, code;
    classify_fault(&self->space->memory, sig, esr, guest_addr, &linux_sig, &code);
    // A fault the guest's handler takes, which it does not block (Linux's force_sig would end
    // the process for one it blocks or ignores, as below): the handler runs at the faulting
    // instruction.
    DarwinThread *state = running_thread();
    if (state && in_shadow) {
        KernelTask *task = &state->thread.task;
        uint64_t handler = kernel_signal_action(task->process, linux_sig)->handler;
        if (handler != KERNEL_SIG_DFL && handler != KERNEL_SIG_IGN &&
            !(task->signal_mask & UINT64_C(1) << (linux_sig - 1))) {
            if (darwin_space_window(self->space)) {
                // Its guest address is the engine's to find, from the instruction and the guest's
                // registers, at the safe point the thread goes to (raise_window_fault).
                state->fault_host_signal = sig;
                state->fault_esr = esr;
                aarch64_shadow_defer_fault(&state->arch, linux_sig, code, raw_addr);
                divert_to_signals(state, uc, guest_pc);
                return;
            }
            LinuxSignalfdSiginfo fault = {.ssi_signo = (uint32_t)linux_sig, .ssi_code = code, .ssi_addr = guest_addr};
            kernel_signal_post(task->process, task, HOST_SIGNAL_THREAD, &fault);
            divert_to_signals(state, uc, guest_pc);
            return;
        }
        if (gdb_rsp_active()) {
            gdb_rsp_arm_fault(linux_sig);
            divert_to_signals(state, uc, guest_pc);
            return;
        }
    }
    uint32_t guest_insn = 0;
    guest_copy_in(&self->space->memory, guest_pc, &guest_insn, sizeof(guest_insn));
    dprintf(engine.diagnostic_fd,
            "elfrun: translated ARM64 stopped at %#llx (address %#llx): signal %d host_pc=%#lx esr=%#x insn=%#08x lr=%#llx x0=%#llx x8=%#llx\n",
            (unsigned long long)guest_pc, (unsigned long long)guest_addr, sig, (unsigned long)pc, esr,
            guest_insn, (unsigned long long)ss->__lr, (unsigned long long)ss->__x[0], (unsigned long long)ss->__x[8]);
    // A fault it cannot take ends a process that ends alone, at its safe point (deferred as a fault
    // its handler would take: the default action ends the process alone, HostProc.end_alone).
    if (state && in_shadow && ends_alone(state->thread.task.process)) {
        state->fault_fatal = linux_sig;
        aarch64_shadow_defer_fault(&state->arch, linux_sig, code, raw_addr);
        divert_to_signals(state, uc, guest_pc);
        return;
    }
    terminate_by_signal(linux_sig);
}

// ---- The engine's host (engine/shadow/aarch64.h) ----------------------------------------------

static void request_reentry(AArch64ThreadState *state) {
    DarwinGuestThread *thread = &((DarwinThread *)state)->thread;
    if (!pthread_equal(thread->host, pthread_self())) darwin_guest_kick(thread);
}

int fixed_native_darwin_rendezvous(KernelTask *caller) {
    const uint64_t deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + UINT64_C(1000000000);
    const struct timespec retry = {.tv_nsec = 1000000};
    for (;;) {
        int waiting = 0;
        for (KernelTask *task = caller->process->tasks; task; task = task->next_task) {
            if (task == caller || !task->darwin.restart_pending) continue;
            DarwinThread *thread = find_thread_by_tid_locked(task->tid);
            // A thread already outside translated code cannot access guest data from the range.
            // The shadow engine applies its pending PC change before it resumes guest code.
            if (!thread || !thread->arch.shadow_link) continue;
            atomic_store_explicit(&thread->arch.shadow_reentry, 1, memory_order_relaxed);
            request_reentry(&thread->arch);
            waiting = 1;
        }
        if (!waiting) return DARWIN_KERN_SUCCESS;
        if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= deadline) return DARWIN_KERN_OPERATION_TIMED_OUT;
        pthread_cond_timedwait_relative_np(&engine.translated, engine.lock, &retry);
    }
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
// Two host-side backing modes controlled by ELFRUN_SHADOW_SHARE:
// - default / "1" / "share" / "auto": Route A (dual-mapped Mach memory entry, shared across host
//   fork), automatically falling back to Route B if Hardened Runtime denies unsigned executable
//   memory.
// - "dual" / "a": force Route A (no fallback).
// - "jit" / "b": Route B (MAP_JIT private banks + MAP_PRIVATE ShadowShareArea + on-disk cache).
// - "0" / "off" / "none": disabled.
//
// On-disk persistence (engine/shadow/share_cache.h) activates whenever the launcher passes an open
// directory descriptor on WORKER_CACHE_DIR_FD (ELFRUN_CACHE_DIR).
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

static void shared_mapped_file(void *backend, uint64_t start, uint64_t size, uint64_t offset, int fd) {
    struct stat st;
    if (!shared_banks.base || !backend || fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return;
    ShadowFileIdentity file = {
        .dev = (uint64_t)st.st_dev,
        .ino = (uint64_t)st.st_ino,
        .size = (uint64_t)st.st_size,
        .mtime_sec = st.st_mtimespec.tv_sec,
        .mtime_nsec = st.st_mtimespec.tv_nsec,
        .ctime_sec = st.st_ctimespec.tv_sec,
        .ctime_nsec = st.st_ctimespec.tv_nsec,
    };
    aarch64_shadow_mapped_file((AArch64ShadowSpace *)backend, start, size, offset, &file);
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
    if ((long)area->entry_count < shared_cache_loaded + SHADOW_CACHE_GROWTH + shared_cache_loaded / 16) return;
    // Serialize writes across forked workers using flock on the inherited staging file descriptor.
    if (flock(shared_cache_write_fd, LOCK_EX) != 0) return;
    if (shared_banks.mode == DARWIN_SHADOW_SHARE_JIT) {
        struct stat st;
        uint64_t code_bytes = 0;
        for (uint32_t i = 0; i < area->bank_count; ++i)
            if (area->banks[i].code > SHADOW_SHARED_HEADER_BYTES)
                code_bytes += area->banks[i].code - SHADOW_SHARED_HEADER_BYTES;
        if (fstat(shared_cache_write_fd, &st) == 0 && (uint64_t)st.st_size >= code_bytes + sizeof(ShadowCacheHeader)) {
            flock(shared_cache_write_fd, LOCK_UN);
            return;
        }
    }
    if (ftruncate(shared_cache_write_fd, 0) != 0 || lseek(shared_cache_write_fd, 0, SEEK_SET) != 0) {
        flock(shared_cache_write_fd, LOCK_UN);
        return;
    }
    ShadowCacheBanks cb = darwin_cache_banks(shared_engine_banks.area, shared_lock, shared_unlock);
    ShadowCacheSaved saved =
        shadow_cache_save(&cb, shared_cache_loaded, UINT64_C(256) << 20, darwin_cache_write, &shared_cache_write_fd);
    if (saved == SHADOW_CACHE_SAVED) {
        shared_cache_loaded = (long)area->entry_count;
    } else if (saved != SHADOW_CACHE_UNCHANGED) {
        ftruncate(shared_cache_write_fd, 0);
    }
    flock(shared_cache_write_fd, LOCK_UN);
}

static void darwin_shared_cache_load(void *area) {
    if (darwin_worker_build(shared_cache_build) != 0) return;
    if (fcntl(WORKER_CACHE_READ_FD, F_GETFD) >= 0) shared_cache_read_fd = WORKER_CACHE_READ_FD;
    if (fcntl(WORKER_CACHE_WRITE_FD, F_GETFD) >= 0) shared_cache_write_fd = WORKER_CACHE_WRITE_FD;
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
    const char *setting = getenv("ELFRUN_SHADOW_SHARE");
    DarwinShadowShareMode requested = DARWIN_SHADOW_SHARE_DUAL_MAP;
    int allow_fallback = 1;
    if (setting && *setting) {
        if (!strcmp(setting, "0") || !strcmp(setting, "off") || !strcmp(setting, "none")) return NULL;
        if (!strcmp(setting, "jit") || !strcmp(setting, "b") || !strcmp(setting, "B")) {
            requested = DARWIN_SHADOW_SHARE_JIT;
            allow_fallback = 0;
        } else if (!strcmp(setting, "dual") || !strcmp(setting, "a") || !strcmp(setting, "A")) {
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
    if (darwin_shared_banks_make(&shared_banks, 4, requested, allow_fallback)) return NULL;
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
    const char *trace_env = getenv("ELFRUN_SHADOW_TRACE");
    if (trace_env && *trace_env && strcmp(trace_env, "0")) {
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

// The process whose engine a host thread works in outside its own process (the end of another), or
// NULL: the running thread's (running_process). The engine's protect calls name no space.
static _Thread_local FixedProcess *engine_process;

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
    return darwin_futex_wait_until(memory, engine.lock, address, expected, deadline, tid);
}

static void lock_engine(void) { pthread_mutex_lock(engine.lock); }
static void unlock_engine(void) { pthread_mutex_unlock(engine.lock); }
static int trylock_engine(void) { return !pthread_mutex_trylock(engine.lock); }
static void wait_engine(void) { pthread_cond_wait(&engine.translated, engine.lock); }
static void wake_engine(void) { pthread_cond_broadcast(&engine.translated); }

static KernelTask *task_of_state(AArch64ThreadState *state) { return &((DarwinThread *)state)->thread.task; }

// The engine's host of every process, but for its memory, window and fixed bias (init_host); .watch
// and .ended are set as the engine starts (start_engine).
static AArch64ShadowHost shadow_host = {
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

// The engine's host for `self`'s memory: a guest window's (ELFRUN_WINDOW; window_memory.h) code,
// threads' x27 and SP, and faults.
static void init_host(FixedProcess *self) {
    self->host = shadow_host;
    self->host.memory = &self->space->memory;
    self->host.fixed_bias = &self->fixed_bias;
    self->host.fixed_window_bits = &self->fixed_window_bits;
    self->host.window = darwin_space_window(self->space);
    self->host.fault = self->host.window ? raise_window_fault : NULL;
}

static int start_engine(DarwinGuestSpace *space, pthread_mutex_t *lock, int diagnostic_fd, int trace) {
    FixedProcess *self = bind_space(space);
    self->process = darwin_guest_process();
    engine.lock = lock;
    pthread_cond_init(&engine.translated, NULL);
    engine.diagnostic_fd = diagnostic_fd;
    engine.trace = trace;
    engine.seccomp_trace = getenv("ELFRUN_SECCOMP_TRACE") != NULL;
    unsetenv("ELFRUN_SECCOMP_TRACE");
    self->threads = 1;
    engine.active = 1;
    const char *watch_env = getenv("ELFRUN_CODE_WRITE_WATCH");
    engine.watch_enabled = !watch_env || strcmp(watch_env, "0") != 0;
    shadow_host.watch = engine.watch_enabled;
    shadow_host.ended = end_at_safe_point;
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
    // The instance's shared banks, one set for the host process: every guest process's engine
    // starts with them (init_host copies shadow_host). They hold generated code, which a host
    // that cannot generate it has none of (the threaded tier shares nothing yet: 32-no-jit.md, M4).
    shadow_host.shared = generates_code ? shared_banks_start(space) : NULL;
    init_host(self);
    if (!(self->shadow = aarch64_shadow_init(&self->host))) return 125;
    const char *gdb_env = getenv("ELFRUN_GDB");
    if (gdb_env && *gdb_env) {
        int gdb_port = atoi(gdb_env);
        if (gdb_port > 0 && aarch64_shadow_gdb_init(self->shadow, gdb_port, engine.diagnostic_fd) != 0) {
            dprintf(engine.diagnostic_fd, "vdebug: failed to bind 127.0.0.1:%d\n", gdb_port);
            return 125;
        }
    }
    exec_hooks_set(&space->memory, &hooks, self->shadow);

    static const DarwinSignalEngine signal_engine = {.interrupt = interrupt_guest};
    darwin_guest_set_signal_engine(&signal_engine);
    struct sigaction sa = {.sa_sigaction = fn_signal_handler, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&sa.sa_mask);
    const int fault_sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGTRAP};
    for (size_t i = 0; i < sizeof(fault_sigs) / sizeof(fault_sigs[0]); ++i)
        if (sigaction(fault_sigs[i], &sa, NULL)) return 125;
    return 0;
}

static _Noreturn void run_main(DarwinThread *thread, uint64_t pc) {
    enter_thread(thread);
    pthread_mutex_lock(engine.lock);
    if (gdb_rsp_active()) {
        aarch64_shadow_gdb_stop_locked(engine.root.shadow, &thread->arch, &pc, 5, 0,
                                       kernel_gettid(&thread->thread.task));
    }
    uintptr_t shadow = aarch64_shadow_enter_locked(engine.root.shadow, &thread->arch, pc);
    pthread_mutex_unlock(engine.lock);
    if (!shadow) {
        dprintf(engine.diagnostic_fd, "elfrun: cannot translate continuation %#llx\n", (unsigned long long)pc);
        darwin_host_end(125);
    }
    darwin_jit_write_protect(1);
    aarch64_shadow_enter_asm(&thread->arch, shadow);
}

static int write_checkpoint(void *opaque, const void *data, size_t size) {
    int fd = *(const int *)opaque;
    if (!size) return 0;
    if (size >= CHECKPOINT_STREAM_CANCEL) return -LINUX_EOVERFLOW;
    uint32_t count = (uint32_t)size;
    int error = checkpoint_channel_send(fd, &count, sizeof(count));
    if (!error) error = checkpoint_channel_send(fd, data, size);
    return error ? -darwin_linux_errno(error) : 0;
}

static void checkpoint_thread_state(void *opaque, KernelTask *task, uint64_t *tls, uint64_t *clear_tid) {
    (void)opaque;
    DarwinThread *thread = engine_thread((DarwinGuestThread *)task);
    *tls = thread->arch.tls;
    *clear_tid = thread->clear_tid;
}

static int checkpoint_published(void) {
    const char ready = CHECKPOINT_READY;
    ssize_t count;
    do { count = send(WORKER_CHECKPOINT_CONTROL_FD, &ready, 1, MSG_NOSIGNAL); } while (count < 0 && errno == EINTR);
    if (count != 1) return 0;
    char reply;
    // A save signal can arrive again while the launcher is publishing the first image.
    do { count = read(WORKER_CHECKPOINT_CONTROL_FD, &reply, 1); }
    while ((count < 0 && errno == EINTR) || (count == 1 && reply == CHECKPOINT_SAVE));
    return count == 1 && reply == CHECKPOINT_COMMIT;
}

static void capture_checkpoint(int image) {
    MmSpace space = darwin_space_mm(engine.root.space);
    KernelSnapshotSave save = {.memory = &space, .cpu = &engine.cpu, .isa = &engine.isa,
                               .thread_state = checkpoint_thread_state, .read_file_page = darwin_guest_read_page};
    darwin_guest_checkpoint_save(&save);
    KernelTask control = {.process = save.process};
    kernel_current = &control;
    SnapshotWriter writer;
    snapshot_writer_init(&writer, write_checkpoint, &image);
    int error = kernel_snapshot_take(&control, &save, &writer);
    snapshot_writer_release(&writer);
    uint32_t end = error ? CHECKPOINT_STREAM_CANCEL : 0;
    int stream_error = checkpoint_channel_send(image, &end, sizeof(end));
    if (!error) {
        uint32_t status = 0;
        if (!stream_error) stream_error = checkpoint_channel_read(image, &status, sizeof(status));
        if (stream_error || status) {
            snprintf(save.message, sizeof(save.message), "cannot write snapshot: %s",
                     strerror(stream_error ? stream_error : (int)status));
        } else {
            // The launcher synced its image before agreeing to publish it.
            if (checkpoint_published()) darwin_host_end(0);
            snprintf(save.message, sizeof(save.message), "publication was not confirmed, guest resumed");
        }
    }
    dprintf(engine.diagnostic_fd, "elfrun: cannot checkpoint: %s\n", save.message);
    kernel_snapshot_resume(&control);
    kernel_current = NULL;
    darwin_guest_checkpoint_rejected();
}

static void *checkpoint_control(void *opaque) {
    int image = (int)(intptr_t)opaque;
    for (;;) {
        char action;
        ssize_t count = read(WORKER_CHECKPOINT_CONTROL_FD, &action, 1);
        if (count < 0 && errno == EINTR) continue;
        if (count != 1) break;
        if (action == CHECKPOINT_SAVE) capture_checkpoint(image);
    }
    close(WORKER_CHECKPOINT_CONTROL_FD);
    close(image);
    return NULL;
}

int fixed_native_run(DarwinGuestSpace *space, GuestAddress sp, GuestAddress entry,
                     pthread_mutex_t *lock, int diagnostic_fd, int trace, int checkpoint) {
    if (start_engine(space, lock, diagnostic_fd, trace)) return 125;

    DarwinThread *main_thread = NULL;
    if (allocate_thread_state(&engine.root, &main_thread)) {
        dprintf(diagnostic_fd, "elfrun: cannot allocate fixed_native thread state\n");
        return 125;
    }
    aarch64_set_guest_sp(&main_thread->arch, sp.value);
    // The thread that started the process, or called execve, goes on as this one: its signal
    // state with it, and the tid of the process's first thread.
    main_thread->thread.tid = darwin_guest_process()->pid;
    pthread_mutex_lock(lock);
    DarwinGuestThread *previous = darwin_guest_thread_current();
    if (previous) {
        main_thread->thread.task = previous->task;
        kernel_seccomp_retain(atomic_load(&main_thread->thread.task.seccomp));
        darwin_guest_thread_detach(previous);
    }
    darwin_guest_thread_attach(&main_thread->thread, pthread_self());
    pthread_mutex_unlock(lock);
    if (checkpoint >= 0) {
        pthread_t control;
        int error = darwin_guest_create_host_thread(&control, checkpoint_control, (void *)(intptr_t)checkpoint);
        if (error) return 125;
        pthread_detach(control);
    }
    run_main(main_thread, entry.value);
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

int fixed_native_restore(DarwinGuestSpace *memory_space, pthread_mutex_t *lock, int diagnostic_fd, int trace,
                         int image) {
    struct stat status;
    if (fstat(image, &status) || !S_ISREG(status.st_mode) || status.st_size <= 0) return 125;
    size_t size = (size_t)status.st_size;
    void *data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, image, 0);
    if (data == MAP_FAILED) return 125;
    close(image);
    if (start_engine(memory_space, lock, diagnostic_fd, trace)) return 125;
    GuestCpuModel host;
    if (guest_cpu_host(GUEST_AARCH64, &host)) return 125;
    MmSpace space = darwin_space_mm(memory_space);
    KernelSnapshotRestoredThreads threads = {0};
    KernelSnapshotRestore restore = {.memory = &space, .host_cpu = &host, .translator = &aarch64_isa_translator,
                                    .thread = restore_thread, .host = &threads};
    darwin_guest_checkpoint_restore(&restore);
    pthread_mutex_lock(lock);
    int error = kernel_snapshot_restore(&restore, data, size);
    munmap(data, size);
    if (error || !threads.count) {
        dprintf(diagnostic_fd, "elfrun: cannot restore checkpoint: %s\n", error ? restore.message : "no guest thread");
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
        ++engine.root.threads;
    }
    kernel_snapshot_threads_release(&threads);
    if (darwin_guest_checkpoint_restored()) return 125;
    pthread_mutex_unlock(lock);
    run_main(main_thread, main_thread->start_pc);
}

// ---- Guest processes in this host process (refactor/22-single-process.md, section 15) ------------
//
// The engine's part of what the worker gives core (KernelInprocessOps): a process's address space (a
// window like its creator's) and the engine of it, which a closed one of an ended process is taken
// for where there is one; the fork of a thread into it; the load of a program; its first thread's
// host thread; and, as it ends, letting go of all of it. All with the process lock held but the
// release of a process that ended alone (process_ended), which takes it.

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
    if (engine.closed_count) {
        self->shadow = engine.closed[--engine.closed_count];
        aarch64_shadow_rebind(self->shadow, &self->host);
    } else {
        self->shadow = aarch64_shadow_init(&self->host);
    }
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
    aarch64_shadow_thread_fork(&first->arch, &from->arch, self->shadow, request->stack);
    if (request->flags & KERNEL_CLONE_SETTLS) first->arch.tls = request->tls;
    first->clear_tid = request->flags & KERNEL_CLONE_CHILD_CLEARTID ? request->child_tid : 0;
    first->robust_list_head = 0; // as Linux's copy_process
    first->start_pc = from->syscall_pc; // where fork returns, 0 in the child
    return 0;
}

int fixed_native_load(KernelInprocessChild *child, KernelProgram *program) {
    FixedProcess *self = child->host;
    GuestAddress sp = {0}, entry = {0};
    const char *error = fixed_native_install_program(self->space, program, &sp, &entry);
    kernel_program_release(program);
    *program = (KernelProgram){0};
    if (error) {
        if (engine.trace) dprintf(engine.diagnostic_fd, "elfrun exec in-process: %s\n", error);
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
    ++self->threads;
    return child->task->tid;
}

// Whether this host thread lets go of a process that ended alone (process_ended): outside the
// process lock, which the release takes.
static _Thread_local int ending_alone;

void fixed_native_process_release(KernelInprocessChild *child) {
    FixedProcess *self = child->host;
    if (ending_alone) pthread_mutex_lock(engine.lock);
    engine_process = self;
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
    engine_process = NULL;
    // Its first thread's storage: joined first when a host thread ran it (and may still be ending:
    // this one, the last).
    if (self->first) {
        if (self->first->joinable) bury(self->first);
        else free_thread_state(self->first);
    }
    darwin_space_destroy(self->space);
    if (self->process) darwin_guest_process_free(self->process);
    free(self);
    if (ending_alone) pthread_mutex_unlock(engine.lock);
}

// The last thread of `self`, which ends alone, ended (exit_thread), with no lock held: core lets go
// of the process (kernel_inprocess_end), then of what the engine has of it
// (fixed_native_process_release, through the worker's KernelInprocessOps).
static void process_ended(FixedProcess *self, int status) {
    KernelInprocessChild child = {.process = self->process, .task = &self->first->thread.task,
                                  .files = self->files, .kernel_files = self->kernel_files, .host = self};
    ending_alone = 1;
    kernel_inprocess_end(engine.inprocess, &child, status);
    ending_alone = 0;
}
