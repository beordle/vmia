#include "fixed_native.h"
#include "../arch/aarch64/insn_isa.h"
#include "../engine/shadow/aarch64.h"
#include "../core/sha256.h"
#include "../core/exec_hooks.h"
#include "../core/errno_map.h"
#include "../core/sys_signal.h"
#include "../core/sys_task.h"
#include "../core/vdso.h"
#include "darwin_guest.h"
#include "guest_futex.h"
#include "jit_publish.h"
#include "process.h"

#include <errno.h>
#include <libkern/OSCacheControl.h>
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
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

enum { SHARED_NONE, SHARED_ARMED, SHARED_DROPPED };

enum {
    FN_GUARD_BYTES = 64 * 1024,
    FN_LOW_WINDOW = UINT64_C(1) << 32,
    FN_TRANSLATED_STACK_SIZE = 8 << 20,
    FN_DISPATCH_STACK_SIZE = 1 << 18,
    FN_SIGNAL_STACK_SIZE = 1 << 16,
    FN_BANK_BYTES = 64 << 20,
    FN_RESERVE_PAGE_BYTES = FN_PAGE_WORDS * 24 * sizeof(uint32_t),
    FN_PAGE_BUCKETS = 4096,
};

extern void aarch64_shadow_async_signal_trampoline(void);

typedef struct DarwinThread {
    AArch64ThreadState arch; // Must be first so AArch64ThreadState* == DarwinThread*.
    void *dispatch_stack;
    void *signal_stack;
    DarwinGuestThread thread;
    uint64_t robust_list_head;
    uint64_t set_tid;
    uint64_t clear_tid;
    uint64_t start_pc;
} DarwinThread;

typedef struct DarwinCodeBank {
    unsigned char *base;
    size_t capacity;
    size_t used;
    AArch64ShadowPage *pages;
    struct DarwinCodeBank *next;
} DarwinCodeBank;

typedef struct {
    uintptr_t page;
    int protected;
} FixedWatch;

typedef struct {
    uintptr_t patch_site;
    uint32_t orig_insn;
    uint64_t target_page;
} DirectPatch;

static _Atomic(AArch64ShadowPage *) shadow_table[FN_TABLE_SIZE];
static AArch64ShadowPage *page_buckets[FN_PAGE_BUCKETS];

static inline size_t page_bucket_index(uint64_t guest_page) {
    uint64_t k = guest_page >> FN_PAGE_SHIFT;
    return (size_t)((k ^ (k >> 12)) & (FN_PAGE_BUCKETS - 1));
}

static struct {
    GuestMemory *memory;
    pthread_mutex_t *lock;
    uintptr_t reservation;
    size_t reservation_size;
    uintptr_t fixed_bias;
    _Atomic(DarwinCodeBank *) banks;
    _Atomic(uint64_t) next_gen;
    FixedWatch *watches;
    size_t watch_count, watch_capacity;
    DirectPatch *patches;
    size_t patch_count, patch_capacity;
    size_t host_writers;
    uint64_t translated_pages, indirect_misses, direct_patches, syscalls;
    uint64_t rwx_write_faults, invalidated_pages, shared_code_drops;
    // Shared code: pages translated from a shared executable mapping, which another mapping of the
    // same object may write at another address (a dual-mapped JIT). While the engine holds such
    // pages (SHARED_ARMED) every writable shared mapping is read-only on the host, and a write to
    // one, a host write scope or any change of guest memory drops all of shared code. `shared`
    // holds the shared mappings as they were when it was armed; after a write dropped it
    // (SHARED_DROPPED) it tells a write another thread made at the same time to retry.
    GuestRegion *shared;
    size_t shared_count;
    int shared_state;
    unsigned next_tid, threads;
    int diagnostic_fd, trace, active, watch_enabled;
    int exec_pending;
    GuestAddress pending_sp, pending_entry;
    // The CPU the guest is shown and the instruction set it is held to (abi/isa_policy.h): the
    // default baseline, as far as the translator carries the host's features (guest_isa_choose).
    GuestCpuModel cpu;
    GuestIsaPolicy isa;
    int cpu_chosen;
} engine;

static _Thread_local size_t host_scopes, blocked_scopes;

// This engine's thread that runs `thread`, or NULL.
static DarwinThread *engine_thread(DarwinGuestThread *thread) {
    return thread ? (DarwinThread *)(void *)((char *)thread - offsetof(DarwinThread, thread)) : NULL;
}

// The engine's thread the calling host thread runs, or NULL.
static DarwinThread *running_thread(void) {
    return engine_thread(darwin_guest_thread_current());
}

static int host_permissions(unsigned guest) {
    return (guest & (GUEST_READ | GUEST_EXEC) ? PROT_READ : 0) |
           (guest & GUEST_WRITE ? PROT_WRITE : 0);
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

static const char *load_interpreter_segments(const ElfImage *image, const unsigned char *bytes, size_t page,
                                             GuestRegion *regions, uint64_t *bias) {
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
        regions[i] = (GuestRegion){{start}, end - start, seg.permissions};
    }
    if (top <= bottom) return "invalid interpreter segment range";
    unsigned char *storage = mmap(NULL, top - bottom, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (storage == MAP_FAILED) return "cannot reserve interpreter backing";
    if ((uintptr_t)storage < bottom) {
        munmap(storage, top - bottom);
        return "interpreter image cannot be placed at usable address";
    }
    uint64_t load_bias = (uintptr_t)storage - bottom;
    for (size_t i = 0; i < image->region_count; ++i) {
        GuestRegion *region = &regions[i];
        uint64_t delta = image->regions[i].start.value - region->start.value;
        const struct ElfFileSegment *file = &image->file_segments[i];
        unsigned char *page_bytes = storage + (region->start.value - bottom);
        if (mprotect(page_bytes, region->size, PROT_READ | PROT_WRITE)) {
            munmap(storage, top - bottom);
            return "cannot prepare interpreter segment";
        }
        if (file->size) {
            if (file->offset >= delta && (file->offset & mask) == delta)
                copy_segment(page_bytes, bytes + (file->offset - delta), file->size + delta, page);
            else
                copy_segment(page_bytes + delta, bytes + file->offset, file->size, page);
        }
        if (mprotect(page_bytes, region->size, host_permissions(region->permissions))) {
            munmap(storage, top - bottom);
            return "cannot protect interpreter segment";
        }
        region->start.value += load_bias;
    }
    *bias = load_bias;
    return NULL;
}

const char *fixed_native_install(GuestMemory *memory, const ElfImage *program, const unsigned char *program_bytes,
                                 const ElfImage *interpreter, const unsigned char *interpreter_bytes,
                                 const char *path, size_t argc, char **argv, size_t envc, char **envp,
                                 GuestAddress *sp, GuestAddress *entry) {
    size_t page = memory->page_size;
    if (page != FN_PAGE_SIZE) return "fixed native engine requires 16 KiB host pages";
    uint64_t mask = page - 1;
    size_t count = program->region_count + interpreter->region_count;
    GuestRegion *regions = calloc(count + 1, sizeof(*regions));
    if (!regions) return "cannot allocate ELF region table";

    ElfImage prog_view = *program;
    uint64_t img_start = 0, img_end = 0;
    if (program->fixed) {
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
            regions[i] = (GuestRegion){{start}, end - start, seg.permissions};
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
        for (size_t i = 0; i < program->region_count; ++i) {
            GuestRegion *region = &regions[i];
            uint64_t delta = program->regions[i].start.value - region->start.value;
            const struct ElfFileSegment *file = &program->file_segments[i];
            unsigned char *page_bytes = (unsigned char *)(fixed_bias + region->start.value);
            if (mprotect(page_bytes, region->size, PROT_READ | PROT_WRITE)) {
                munmap(reservation, reserve_size);
                free(regions);
                return "cannot prepare fixed ELF segment";
            }
            if (file->size) {
                if (file->offset >= delta && (file->offset & mask) == delta)
                    copy_segment(page_bytes, program_bytes + (file->offset - delta), file->size + delta, page);
                else
                    copy_segment(page_bytes + delta, program_bytes + file->offset, file->size, page);
            }
            if (mprotect(page_bytes, region->size, host_permissions(region->permissions))) {
                munmap(reservation, reserve_size);
                free(regions);
                return "cannot protect fixed ELF segment";
            }
        }

        engine.reservation = (uintptr_t)reservation;
        engine.reservation_size = reserve_size;
        engine.fixed_bias = fixed_bias;
        memory->fixed_start = regions[0].start.value;
        GuestRegion last = regions[program->region_count - 1];
        memory->fixed_end = last.start.value + last.size;
        memory->fixed_backing = (unsigned char *)(fixed_bias + memory->fixed_start);
        img_start = memory->fixed_start;
        img_end = memory->fixed_end;
    } else {
        uint64_t prog_bias = 0;
        const char *err = load_interpreter_segments(program, program_bytes, page, regions, &prog_bias);
        if (err) { free(regions); return err; }
        prog_view.entry.value += prog_bias;
        prog_view.phdr.value += prog_bias;
        engine.reservation = 0;
        engine.reservation_size = 0;
        engine.fixed_bias = 0;
        memory->fixed_start = 0;
        memory->fixed_end = 0;
        memory->fixed_backing = NULL;
        img_start = regions[0].start.value;
        GuestRegion last = regions[program->region_count - 1];
        img_end = last.start.value + last.size;
    }
    memory->regions = regions;
    memory->region_count = count;

    uint64_t loader_bias = 0;
    if (interpreter_bytes) {
        const char *err = load_interpreter_segments(interpreter, interpreter_bytes, page,
                                                    regions + program->region_count, &loader_bias);
        if (err) return err;
    }

    GuestAddress vdso_addr = {0};
    unsigned char *vdso_page = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (vdso_page != MAP_FAILED) {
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
            vdso_addr.value = (uintptr_t)vdso_page;
            darwin_guest_process()->vdso_sigreturn = guest_vdso_arm64_sigreturn(vdso_addr).value;
            regions[count] = (GuestRegion){vdso_addr, page, GUEST_READ | GUEST_EXEC};
            memory->region_count = count + 1;
        } else {
            munmap(vdso_page, page);
        }
    }

    unsigned char *stack = mmap(NULL, page + FN_TRANSLATED_STACK_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (stack == MAP_FAILED || mprotect(stack + page, FN_TRANSLATED_STACK_SIZE, PROT_READ | PROT_WRITE))
        return "cannot allocate guest stack";
    stack += page;
    memory->stack = (GuestRegion){{(uintptr_t)stack}, FN_TRANSLATED_STACK_SIZE, GUEST_READ | GUEST_WRITE};
    unsigned char random[16];
    arc4random_buf(random, sizeof(random));
    // The guest is shown the CPU the translator's ID registers also show.
    if (!engine.cpu_chosen &&
        guest_isa_choose(&aarch64_isa_translator, guest_cpu_default_baseline(GUEST_AARCH64), &engine.cpu, &engine.isa,
                         NULL))
        return "cannot read the host CPU's features";
    engine.cpu_chosen = 1;
    GuestCpuAux cpu_aux;
    guest_cpu_auxv(&engine.cpu, &cpu_aux);
    if (guest_initial_stack(&prog_view, memory->stack, stack, page, (GuestAddress){loader_bias}, vdso_addr,
                            &cpu_aux, random, path, argc, argv, envc, envp, sp))
        return "guest arguments exceed stack capacity";
    *entry = interpreter_bytes ? (GuestAddress){interpreter->entry.value + loader_bias} : prog_view.entry;
    darwin_guest_image(img_start, img_end - img_start, img_end);
    return NULL;
}

void fixed_native_set_pending_exec(GuestAddress sp, GuestAddress entry) {
    engine.pending_sp = sp;
    engine.pending_entry = entry;
    engine.exec_pending = 1;
}

void fixed_native_reset(GuestMemory *memory) {
    for (size_t i = 0; i < FN_TABLE_SIZE; ++i)
        atomic_store_explicit(&shadow_table[i], NULL, memory_order_release);
    memset(page_buckets, 0, sizeof(page_buckets));
    engine.watch_count = 0;
    engine.patch_count = 0;
    engine.shared_count = 0;
    engine.shared_state = SHARED_NONE;
    DarwinCodeBank *b = atomic_load_explicit(&engine.banks, memory_order_acquire);
    while (b) {
        AArch64ShadowPage *p = b->pages;
        while (p) {
            AArch64ShadowPage *next = p->next_in_bank;
            free(p);
            p = next;
        }
        b->pages = NULL;
        b->used = FN_BANK_HEADER_SIZE;
        b = b->next;
    }
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion r = memory->regions[i];
        if (engine.reservation && r.start.value >= memory->fixed_start && r.start.value < memory->fixed_end)
            continue;
        munmap((void *)(uintptr_t)r.start.value, (size_t)r.size);
    }
    if (engine.reservation) {
        munmap((void *)engine.reservation, engine.reservation_size);
        engine.reservation = 0;
        engine.reservation_size = 0;
        engine.fixed_bias = 0;
    }
    if (memory->stack.size) {
        munmap((void *)(uintptr_t)(memory->stack.start.value - memory->page_size),
               (size_t)memory->stack.size + memory->page_size);
    }
    free(memory->regions);
    memory->regions = NULL;
    memory->region_count = 0;
    memory->stack = (GuestRegion){0};
    memory->fixed_start = 0;
    memory->fixed_end = 0;
    memory->fixed_backing = NULL;
}

static size_t table_index(uint64_t guest_page) {
    return (size_t)((guest_page >> FN_PAGE_SHIFT) & (FN_TABLE_SIZE - 1));
}

static DarwinCodeBank *allocate_bank(void) {
    unsigned char *mem = mmap(NULL, FN_BANK_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC,
                              MAP_ANON | MAP_PRIVATE | MAP_JIT, -1, 0);
    if (mem == MAP_FAILED) return NULL;
    DarwinCodeBank *bank = calloc(1, sizeof(*bank));
    if (!bank) { munmap(mem, FN_BANK_BYTES); return NULL; }
    uint32_t header[FN_BANK_HEADER_SIZE / 4];
    if (aarch64_build_bank_header(header, sizeof(header))) {
        free(bank);
        munmap(mem, FN_BANK_BYTES);
        return NULL;
    }
    jit_publish(mem, header, sizeof(header));
    bank->base = mem;
    bank->capacity = FN_BANK_BYTES;
    bank->used = FN_BANK_HEADER_SIZE;
    bank->next = atomic_load_explicit(&engine.banks, memory_order_relaxed);
    atomic_store_explicit(&engine.banks, bank, memory_order_release);
    return bank;
}

static void evict_page_from_table(uint64_t guest_page) {
    size_t idx = table_index(guest_page);
    AArch64ShadowPage *cur = atomic_load_explicit(&shadow_table[idx], memory_order_relaxed);
    if (cur && cur->guest_page == guest_page) {
        atomic_store_explicit(&shadow_table[idx], NULL, memory_order_release);
        ++engine.invalidated_pages;
    }
}

static int release_watch(FixedWatch *watch) {
    if (!watch->protected) return 0;
    evict_page_from_table(watch->page);
    void *host = guest_memory_data(engine.memory, watch->page);
    if (mprotect(host, FN_PAGE_SIZE, PROT_READ | PROT_WRITE)) return -1;
    watch->protected = 0;
    return 0;
}

static void drop_watch_range(uint64_t start, size_t size) {
    uint64_t mask = FN_PAGE_SIZE - 1;
    uint64_t first = start & ~mask;
    uint64_t last = (size - 1 > UINT64_MAX - start ? UINT64_MAX : start + size - 1) & ~mask;
    for (size_t i = 0; i < engine.watch_count; ++i)
        if (engine.watches[i].page >= first && engine.watches[i].page <= last)
            engine.watches[i].protected = 0;
}

static void invalidate_locked(uint64_t start, size_t size);

static void protect_shared(GuestRegion region, int writable) {
    mprotect(guest_memory_data(engine.memory, region.start.value), (size_t)region.size,
             PROT_READ | (writable ? PROT_WRITE : 0));
}

// Shared code is about to be translated: makes every writable shared mapping read-only, unless
// that is done already or a thread is in a host write scope (as arm_watch). 0, or -1 without
// memory for the list.
//
// Mirror: engine/shadow/x86_64.c arm_shared_locked; the same scheme on the x86-64 engine.
static int arm_shared_locked(void) {
    if (engine.shared_state == SHARED_ARMED || !engine.watch_enabled || engine.host_writers) return 0;
    const GuestMemory *memory = engine.memory;
    size_t count = 0;
    for (size_t i = 0; i < memory->region_count; ++i) count += !!(memory->regions[i].permissions & GUEST_SHARED);
    GuestRegion *list = realloc(engine.shared, count * sizeof(*list));
    if (!list) return -1;
    engine.shared = list;
    engine.shared_count = 0;
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion region = memory->regions[i];
        if (!(region.permissions & GUEST_SHARED)) continue;
        list[engine.shared_count++] = region;
        if (region.permissions & GUEST_WRITE) protect_shared(region, 0);
    }
    engine.shared_state = SHARED_ARMED;
    return 0;
}

// Makes the writable shared mappings writable again and drops every page of shared code. `keep`:
// the list stays, to retry writes that faulted at the same time; otherwise guest memory is about to
// change and the list goes.
static void unprotect_shared_locked(void) {
    if (engine.shared_state != SHARED_ARMED) return;
    for (size_t i = 0; i < engine.shared_count; ++i)
        if (engine.shared[i].permissions & GUEST_WRITE) protect_shared(engine.shared[i], 1);
}

static void drop_shared_locked(int keep) {
    if (engine.shared_state == SHARED_ARMED) {
        unprotect_shared_locked();
        for (size_t i = 0; i < engine.shared_count; ++i)
            if (engine.shared[i].permissions & GUEST_EXEC)
                invalidate_locked(engine.shared[i].start.value, (size_t)engine.shared[i].size);
        ++engine.shared_code_drops;
    }
    if (!keep) engine.shared_count = 0;
    engine.shared_state = keep && engine.shared_count ? SHARED_DROPPED : SHARED_NONE;
}

static int in_shared_locked(uint64_t address) {
    for (size_t i = 0; i < engine.shared_count; ++i) {
        GuestRegion region = engine.shared[i];
        if ((region.permissions & GUEST_WRITE) && address - region.start.value < region.size) return 1;
    }
    return 0;
}

static void fixed_native_invalidate(uint64_t start, size_t size) {
    if (!engine.active) return;
    // Any change may add or remove a mapping of the objects shared code comes from.
    if (engine.shared_state != SHARED_NONE) drop_shared_locked(0);
    invalidate_locked(start, size);
}

static void invalidate_locked(uint64_t start, size_t size) {
    if (!size) return;
    uint64_t mask = FN_PAGE_SIZE - 1;
    uint64_t first = start & ~mask;
    uint64_t last = (size - 1 > UINT64_MAX - start ? UINT64_MAX : start + size - 1) & ~mask;
    drop_watch_range(start, size);
    if (engine.patch_count) {
        int toggled = 0;
        for (size_t i = 0; i < engine.patch_count; ++i) {
            if (engine.patches[i].target_page >= first && engine.patches[i].target_page <= last) {
                if (!toggled) { pthread_jit_write_protect_np(0); toggled = 1; }
                uint32_t *site = (uint32_t *)engine.patches[i].patch_site;
                __atomic_store_n(site, engine.patches[i].orig_insn, __ATOMIC_RELEASE);
                sys_icache_invalidate(site, sizeof(uint32_t));
                engine.patches[i] = engine.patches[--engine.patch_count];
                --i;
            }
        }
        if (toggled) pthread_jit_write_protect_np(1);
    }
    if ((last - first) / FN_PAGE_SIZE < FN_TABLE_SIZE) {
        for (uint64_t page = first;; page += FN_PAGE_SIZE) {
            evict_page_from_table(page);
            if (page == last) break;
        }
    } else {
        for (size_t i = 0; i < FN_TABLE_SIZE; ++i) {
            AArch64ShadowPage *cur = atomic_load_explicit(&shadow_table[i], memory_order_relaxed);
            if (cur && cur->guest_page >= first && cur->guest_page <= last) {
                atomic_store_explicit(&shadow_table[i], NULL, memory_order_release);
                ++engine.invalidated_pages;
            }
        }
    }
}

static void fixed_native_host_enter(void) {
    if (!engine.active) return;
    ++host_scopes;
    ++engine.host_writers;
    if (engine.shared_state == SHARED_ARMED) drop_shared_locked(1);
    for (size_t i = 0; i < engine.watch_count; ++i)
        if (release_watch(&engine.watches[i])) abort();
}

static void fixed_native_host_leave(void) {
    if (!engine.active) return;
    if (!engine.host_writers || !host_scopes) abort();
    --host_scopes;
    --engine.host_writers;
}

static void fixed_native_host_block(void) {
    if (!engine.active) return;
    if (blocked_scopes) abort();
    blocked_scopes = host_scopes;
    engine.host_writers -= host_scopes;
    host_scopes = 0;
}

static void fixed_native_host_unblock(void) {
    if (!engine.active) return;
    host_scopes = blocked_scopes;
    engine.host_writers += blocked_scopes;
    blocked_scopes = 0;
    if (!host_scopes) return;
    if (engine.shared_state == SHARED_ARMED) drop_shared_locked(1);
    for (size_t i = 0; i < engine.watch_count; ++i)
        if (release_watch(&engine.watches[i])) abort();
}

static int arm_watch(uint64_t guest_page) {
    if (!engine.watch_enabled || engine.host_writers) return 0;
    size_t i;
    for (i = 0; i < engine.watch_count; ++i)
        if (engine.watches[i].page == guest_page) break;
    if (i == engine.watch_count) {
        if (engine.watch_count == engine.watch_capacity) {
            size_t cap = engine.watch_capacity ? engine.watch_capacity * 2 : 32;
            FixedWatch *next = realloc(engine.watches, cap * sizeof(*next));
            if (!next) return 0;
            engine.watches = next;
            engine.watch_capacity = cap;
        }
        engine.watches[engine.watch_count++] = (FixedWatch){.page = guest_page, .protected = 0};
    }
    FixedWatch *watch = &engine.watches[i];
    if (!watch->protected) {
        void *host = guest_memory_data(engine.memory, guest_page);
        if (mprotect(host, FN_PAGE_SIZE, PROT_READ)) return 0;
        watch->protected = 1;
    }
    return 1;
}

static int handle_write_watch_fault(uint64_t guest_addr) {
    if (engine.shared_state != SHARED_NONE && in_shared_locked(guest_addr)) {
        // A write to a writable shared mapping (or a retry of one that faulted with it).
        drop_shared_locked(1);
        return 1;
    }
    uint64_t guest_page = guest_addr & ~(uint64_t)(FN_PAGE_SIZE - 1);
    for (size_t i = 0; i < engine.watch_count; ++i) {
        if (engine.watches[i].page != guest_page) continue;
        if (guest_memory_prefix(engine.memory, (GuestAddress){guest_addr}, 1, GUEST_WRITE) != 1)
            return 0;
        if (!engine.watches[i].protected) return 1;
        if (release_watch(&engine.watches[i])) return 0;
        ++engine.rwx_write_faults;
        return 1;
    }
    return 0;
}

static int page_is_immutable(const GuestMemory *memory, uint64_t guest_page) {
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion r = memory->regions[i];
        uint64_t off = guest_page - r.start.value;
        if (off < r.size && FN_PAGE_SIZE <= r.size - off)
            // Shared code can change through another mapping.
            return (r.permissions & (GUEST_EXEC | GUEST_WRITE | GUEST_SHARED)) == GUEST_EXEC;
    }
    return 0;
}

static AArch64ShadowPage *translate_page_locked(uint64_t guest_page) {
    const uint32_t *source = guest_memory_data(engine.memory, guest_page);
    int immutable = page_is_immutable(engine.memory, guest_page);
    int writable = guest_memory_prefix(engine.memory, (GuestAddress){guest_page}, FN_PAGE_SIZE, GUEST_WRITE) == FN_PAGE_SIZE;
    if (writable) arm_watch(guest_page);
    if (guest_memory_prefix(engine.memory, (GuestAddress){guest_page}, 1, GUEST_SHARED) == 1 && arm_shared_locked())
        return NULL;

    size_t bucket = page_bucket_index(guest_page);
    unsigned char digest[SHA256_DIGEST_BYTES] = {0};
    if (immutable) sha256(source, FN_PAGE_SIZE, digest);
    for (AArch64ShadowPage *p = page_buckets[bucket]; p; p = p->next_in_bucket) {
        if (p->guest_page == guest_page && aarch64_page_same_source(p, source, immutable, digest)) {
            atomic_store_explicit(&shadow_table[table_index(guest_page)], p, memory_order_release);
            return p;
        }
    }

    // A page the guest cannot write is translated in place (see AArch64ShadowPage.snapshot).
    uint32_t *snapshot = NULL;
    if (!immutable) {
        snapshot = malloc(FN_PAGE_SIZE);
        if (!snapshot) return NULL;
        memcpy(snapshot, source, FN_PAGE_SIZE);
    }

    DarwinCodeBank *bank = atomic_load_explicit(&engine.banks, memory_order_relaxed);
    if (!bank || bank->capacity - bank->used < FN_RESERVE_PAGE_BYTES) {
        bank = allocate_bank();
        if (!bank) { free(snapshot); return NULL; }
    }

    uintptr_t shadow_base = (uintptr_t)(bank->base + bank->used);
    AArch64TranslateRequest req = {
        .source = immutable ? source : snapshot, .guest_page = guest_page,
        .bank_base = (uintptr_t)bank->base, .shadow_base = shadow_base,
        .fixed_bias = engine.fixed_bias, .redirect_low_window = (engine.fixed_bias != 0),
        .immutable = immutable, .cpu = &engine.cpu, .isa = &engine.isa,
    };
    AArch64TranslateResult res;
    if (aarch64_translate_page(&req, &res)) {
        free(snapshot);
        return NULL;
    }

    size_t shadow_bytes = (res.code_bytes + 15u) & ~(size_t)15u;
    AArch64ShadowPage *page = calloc(1, sizeof(*page));
    if (!page) {
        free(res.code); free(res.offset_map); free(res.stub_pcs); free(snapshot);
        return NULL;
    }

    jit_publish((void *)shadow_base, res.code, res.code_bytes);
    free(res.code);
    bank->used += shadow_bytes;

    uint64_t gen = atomic_fetch_add_explicit(&engine.next_gen, 1, memory_order_acq_rel) + 1;
    *page = (AArch64ShadowPage){
        .guest_page = guest_page, .shadow_base = shadow_base,
        .offset_map = res.offset_map, .generation = gen,
        .shadow_bytes = shadow_bytes, .main_code_bytes = res.main_code_bytes,
        .stub_pcs = res.stub_pcs, .stub_pc_count = res.stub_pc_count,
        .snapshot = snapshot, .immutable = immutable, .next_in_bank = bank->pages,
        .next_in_bucket = page_buckets[bucket],
    };
    memcpy(page->digest, digest, sizeof(page->digest));
    bank->pages = page;
    page_buckets[bucket] = page;
    ++engine.translated_pages;

    atomic_store_explicit(&shadow_table[table_index(guest_page)], page, memory_order_release);
    return page;
}

static uintptr_t enter_guest_pc_locked(AArch64ThreadState *state, uint64_t guest_pc) {
    if (guest_pc & 3) return 0;
    uint64_t guest_page = guest_pc & ~(uint64_t)(FN_PAGE_SIZE - 1);
    if (guest_memory_prefix(engine.memory, (GuestAddress){guest_page}, FN_PAGE_SIZE, GUEST_EXEC) != FN_PAGE_SIZE)
        return 0;
    size_t idx = table_index(guest_page);
    AArch64ShadowPage *page = atomic_load_explicit(&shadow_table[idx], memory_order_acquire);
    if (!page || page->guest_page != guest_page) {
        page = translate_page_locked(guest_page);
        if (!page) return 0;
    }
    if (state) state->seen_gen = atomic_load_explicit(&engine.next_gen, memory_order_acquire);
    size_t word = (size_t)((guest_pc - guest_page) >> 2);
    return page->shadow_base + page->offset_map[word];
}

static void report_stats(void) {
    if (!engine.trace && !getenv("ELFRUN_SYSCALL_STATS")) return;
    dprintf(engine.diagnostic_fd,
            "elfrun fixed_native pages=%llu indirect_misses=%llu direct_patches=%llu syscalls=%llu\n",
            (unsigned long long)engine.translated_pages,
            (unsigned long long)engine.indirect_misses,
            (unsigned long long)engine.direct_patches,
            (unsigned long long)engine.syscalls);
    dprintf(engine.diagnostic_fd,
            "elfrun translated RWX writes=%llu invalidated_blocks=%llu shared_drops=%llu\n",
            (unsigned long long)engine.rwx_write_faults,
            (unsigned long long)engine.invalidated_pages, (unsigned long long)engine.shared_code_drops);
}

static void fatal_guest_stop(uint64_t guest_pc, uint64_t fault_addr, int linux_sig, const char *reason) __attribute__((noreturn));
static void fatal_guest_stop(uint64_t guest_pc, uint64_t fault_addr, int linux_sig, const char *reason) {
    dprintf(engine.diagnostic_fd, "elfrun: translated ARM64 stopped at %#llx (address %#llx): %s\n",
            (unsigned long long)guest_pc, (unsigned long long)fault_addr, reason);
    report_stats();
    _exit(128 + linux_sig);
}

uintptr_t aarch64_shadow_resolve_indirect(AArch64ThreadState *state, uint64_t guest_pc) {
    pthread_mutex_lock(engine.lock);
    ++engine.indirect_misses;
    uintptr_t shadow = enter_guest_pc_locked(state, guest_pc);
    pthread_mutex_unlock(engine.lock);
    if (!shadow) fatal_guest_stop(guest_pc, guest_pc, SIGSEGV, "invalid instruction fetch");
    return shadow;
}

uintptr_t aarch64_shadow_resolve_direct(AArch64ThreadState *state, uintptr_t patch_site, uint64_t guest_pc) {
    pthread_mutex_lock(engine.lock);
    uintptr_t shadow = enter_guest_pc_locked(state, guest_pc);
    uint64_t target_page = guest_pc & ~(uint64_t)(FN_PAGE_SIZE - 1);
    if (shadow && page_is_immutable(engine.memory, target_page)) {
        int64_t delta = (int64_t)shadow - (int64_t)patch_site;
        if (!(delta & 3) && delta >= -(1LL << 27) && delta < (1LL << 27)) {
            uint32_t orig = __atomic_load_n((uint32_t *)patch_site, __ATOMIC_RELAXED);
            uint32_t patched = aarch64_encode_b(delta / 4);
            if (orig != patched) {
                if (engine.patch_count == engine.patch_capacity) {
                    size_t cap = engine.patch_capacity ? engine.patch_capacity * 2 : 1024;
                    DirectPatch *next = realloc(engine.patches, cap * sizeof(*next));
                    if (next) { engine.patches = next; engine.patch_capacity = cap; }
                }
                if (engine.patch_count < engine.patch_capacity) {
                    engine.patches[engine.patch_count++] = (DirectPatch){
                        .patch_site = patch_site, .orig_insn = orig, .target_page = target_page,
                    };
                    pthread_jit_write_protect_np(0);
                    __atomic_store_n((uint32_t *)patch_site, patched, __ATOMIC_RELEASE);
                    sys_icache_invalidate((void *)patch_site, sizeof(uint32_t));
                    pthread_jit_write_protect_np(1);
                    ++engine.direct_patches;
                }
            }
        }
    }
    pthread_mutex_unlock(engine.lock);
    if (!shadow) fatal_guest_stop(guest_pc, guest_pc, SIGSEGV, "invalid instruction fetch");
    return shadow;
}

uintptr_t aarch64_shadow_handle_trap(AArch64ThreadState *state, uint64_t guest_pc, uint64_t kind) {
    uint64_t pc;
    pthread_mutex_lock(engine.lock);
    uintptr_t shadow = 0;
    if (!aarch64_shadow_trap_signal(&((DarwinThread *)state)->thread.task, state, guest_pc, kind, &pc))
        shadow = enter_guest_pc_locked(state, pc);
    pthread_mutex_unlock(engine.lock);
    if (shadow) return shadow;
    if (kind == FN_TRAP_RAW_SVC) fatal_guest_stop(guest_pc, 0, SIGILL, "expected Linux SVC");
    if (kind == FN_TRAP_BRK) fatal_guest_stop(guest_pc, guest_pc, SIGTRAP, "guest BRK");
    if (kind == FN_TRAP_ILLEGAL) fatal_guest_stop(guest_pc, guest_pc, SIGILL, "an instruction the guest's CPU lacks");
    fatal_guest_stop(guest_pc, guest_pc, SIGILL, "unsupported instruction");
}

static int64_t fn_affinity(const GuestMemory *memory, const uint64_t args[6]) {
    if ((int32_t)args[0] && (int32_t)args[0] != getpid()) return -3;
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

static int allocate_thread_state(DarwinThread **out) {
    DarwinThread *st = NULL;
    if (posix_memalign((void **)&st, 64, sizeof(*st))) return -1;
    memset(st, 0, sizeof(*st));
    st->thread.task = (KernelTask){.process = darwin_guest_process()};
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
    st->arch.fixed_bias = engine.fixed_bias;
    st->arch.table_base = (uintptr_t)shadow_table;
    *out = st;
    return 0;
}

static DarwinThread *find_thread_by_tid_locked(int32_t tid) {
    return engine_thread(darwin_guest_thread_find(tid));
}

// The host thread runs the guest thread on its own alternate stack, for the host's handlers.
static void enter_thread(DarwinThread *st) {
    stack_t alt = {.ss_sp = st->signal_stack, .ss_size = FN_SIGNAL_STACK_SIZE};
    if (sigaltstack(&alt, NULL)) _exit(125);
    darwin_guest_thread_enter(&st->thread);
}

static void *fn_thread_start(void *opaque) {
    DarwinThread *st = opaque;
    enter_thread(st);
    pthread_mutex_lock(engine.lock);
    if (st->set_tid && writable_tid(engine.memory, st->set_tid))
        publish_tid(engine.memory, st->set_tid, (uint32_t)st->thread.tid);
    uintptr_t shadow = enter_guest_pc_locked(&st->arch, st->start_pc);
    pthread_mutex_unlock(engine.lock);
    if (!shadow) _exit(139);
    pthread_jit_write_protect_np(1);
    aarch64_shadow_enter_asm(&st->arch, shadow);
}

static int64_t fn_clone_thread(DarwinThread *parent, uint64_t next_pc, const uint64_t args[6]) {
    enum {
        SHARED_THREAD = 0x10f00, SYSVSEM = 0x40000, SETTLS = 0x80000, PARENT_SETTID = 0x100000,
        CHILD_CLEARTID = 0x200000, DETACHED = 0x400000, CHILD_SETTID = 0x1000000,
    };
    uint64_t flags = args[0];
    if ((flags & SHARED_THREAD) != SHARED_THREAD ||
        (flags & ~(SHARED_THREAD | SYSVSEM | SETTLS | PARENT_SETTID | CHILD_CLEARTID | DETACHED | CHILD_SETTID)))
        return -38;
    const GuestMemory *memory = engine.memory;
    if (args[1] < 16 || (args[1] & 15) ||
        guest_memory_prefix(memory, (GuestAddress){args[1] - 16}, 16, GUEST_WRITE) != 16 ||
        ((flags & PARENT_SETTID) && !writable_tid(memory, args[2])) ||
        ((flags & (CHILD_SETTID | CHILD_CLEARTID)) && !writable_tid(memory, args[4])))
        return -14;
    if (engine.next_tid >= INT32_MAX) return -11;
    DarwinThread *child = NULL;
    if (allocate_thread_state(&child)) return -12;
    memcpy(child->arch.virt_x, parent->arch.virt_x, sizeof(child->arch.virt_x));
    memcpy(child->arch.saved_x, parent->arch.saved_x, sizeof(child->arch.saved_x));
    memcpy(child->arch.saved_v, parent->arch.saved_v, sizeof(child->arch.saved_v));
    child->arch.saved_x[0] = 0;
    child->arch.saved_sp = args[1];
    child->arch.saved_nzcv = parent->arch.saved_nzcv;
    child->arch.saved_fpcr = parent->arch.saved_fpcr;
    child->arch.saved_fpsr = parent->arch.saved_fpsr;
    child->arch.tls = (flags & SETTLS) ? args[3] : parent->arch.tls;
    kernel_task_clone(&child->thread.task, &parent->thread.task);
    child->set_tid = (flags & CHILD_SETTID) ? args[4] : 0;
    child->clear_tid = (flags & CHILD_CLEARTID) ? args[4] : 0;
    child->start_pc = next_pc;
    child->thread.tid = (int32_t)++engine.next_tid;

    pthread_t thread;
    int err = darwin_guest_create_host_thread(&thread, fn_thread_start, child);
    if (err) {
        munmap(child->dispatch_stack, FN_DISPATCH_STACK_SIZE);
        munmap(child->signal_stack, FN_SIGNAL_STACK_SIZE);
        free(child);
        return -darwin_linux_errno(err);
    }
    darwin_guest_thread_attach(&child->thread, thread);
    pthread_detach(thread);
    ++engine.threads;
    if (flags & PARENT_SETTID) publish_tid(memory, args[2], (uint32_t)child->thread.tid);
    return child->thread.tid;
}

// Ends the process as killed by Linux signal `signal`, as the host's default action does.
static _Noreturn void terminate_by_signal(int signal) {
    report_stats();
    darwin_guest_process()->host->proc->default_action(signal);
    _exit(128 + signal);
}

// Delivers the signals the thread can take where its guest code stopped at `pc` (a system call
// ended there, or a host signal interrupted it), its registers in arch: handlers entered, the
// interrupted call restarted or failed. Returns where the guest goes on.
static uint64_t deliver_signals(DarwinThread *state, uint64_t pc) {
    GuestContext regs;
    aarch64_shadow_save_context(&regs, &state->arch, pc);
    state->thread.task.regs = &regs;
    kernel_signal_deliver(&state->thread.task);
    return aarch64_shadow_load_context(&state->arch, &regs);
}

uintptr_t aarch64_shadow_handle_async_signal(AArch64ThreadState *arch_state, uint64_t guest_pc) {
    DarwinThread *state = (DarwinThread *)arch_state;
    pthread_mutex_lock(engine.lock);
    guest_pc = deliver_signals(state, guest_pc);
    uintptr_t shadow = enter_guest_pc_locked(arch_state, guest_pc);
    pthread_mutex_unlock(engine.lock);
    if (!shadow) fatal_guest_stop(guest_pc, guest_pc, SIGSEGV, "invalid async signal target PC");
    return shadow;
}

uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *arch_state, uint64_t next_pc) {
    DarwinThread *state = (DarwinThread *)arch_state;
    KernelTask *task = &state->thread.task;
    GuestSyscall call = {.number = arch_state->saved_x[8]};
    for (int i = 0; i < 6; ++i) call.args[i] = arch_state->saved_x[i];

    if (call.number == 113 && (call.args[0] <= 7) && call.args[1]) {
        pthread_mutex_lock(engine.lock);
        ++engine.syscalls;
        GuestSyscallResult res = linux_aarch64_syscall(task, &darwin_guest_host, &call);
        arch_state->saved_x[0] = (uint64_t)res.value;
        uintptr_t shadow = enter_guest_pc_locked(arch_state, next_pc);
        pthread_mutex_unlock(engine.lock);
        return shadow;
    }

    // The registers as the call found them, for what it changes (core/sys_signal.h).
    GuestContext regs;
    aarch64_shadow_save_context(&regs, arch_state, next_pc);
    call.regs = &regs;

    pthread_mutex_lock(engine.lock);
    ++engine.syscalls;
    int host_writes = 1;
    switch (call.number) {
    case 21:  // epoll_ctl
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
    default:
        break;
    }
    if (host_writes) fixed_native_host_enter();

    GuestSyscallResult result = {0};
    switch (call.number) {
    case 73: // ppoll (check pending signals before blocking pause()/ppoll(0,0,0,0))
        if (call.args[1] == 0 && !call.args[2] && kernel_signal_deliverable(task)) {
            result.value = -LINUX_EINTR;
        } else {
            result = linux_aarch64_syscall(task, &darwin_guest_host, &call);
        }
        break;
    case 96:
        state->clear_tid = call.args[0];
        result.value = state->thread.tid;
        break;
    case 99: // set_robust_list
        if (call.args[1] != 24) result.value = -LINUX_EINVAL;
        else { state->robust_list_head = call.args[0]; result.value = 0; }
        break;
    case 100: { // get_robust_list
        int32_t pid = (int32_t)call.args[0];
        DarwinThread *t = (pid == 0) ? state : (pid > 0 ? find_thread_by_tid_locked(pid) : NULL);
        if (!t) { result.value = -LINUX_ESRCH; break; }
        uint64_t head = t->robust_list_head, len = 24;
        if (guest_memory_prefix(engine.memory, (GuestAddress){call.args[1]}, 8, GUEST_WRITE) != 8 ||
            guest_memory_prefix(engine.memory, (GuestAddress){call.args[2]}, 8, GUEST_WRITE) != 8) {
            result.value = -LINUX_EFAULT;
            break;
        }
        memcpy(guest_memory_data(engine.memory, call.args[1]), &head, 8);
        memcpy(guest_memory_data(engine.memory, call.args[2]), &len, 8);
        result.value = 0;
        break;
    }
    case 178:
        result.value = state->thread.tid;
        break;
    case 123:
        result.value = fn_affinity(engine.memory, call.args);
        break;
    case 179:
        result.value = fn_sysinfo(engine.memory, call.args[0]);
        break;
    case 220: {
        int is_fork_like = (call.args[0] == 17 && !call.args[1]) ||
                           (call.args[0] == 0x4111 || call.args[0] == 0x4011); // musl posix_spawn vfork-clone
        if (is_fork_like) {
            result = linux_aarch64_syscall(task, &darwin_guest_host, &call);
            if (result.value == 0) {
                // Child process after fork(): macOS does not preserve MAP_JIT across fork(),
                // and any contended pthread_mutex_t carries stale parent waiter/owner state.
                // Re-initialize engine.lock, shadow tables/banks, and thread accounting cleanly.
                pthread_mutex_init(engine.lock, NULL);
                pthread_mutex_lock(engine.lock);
                engine.host_writers = host_writes ? 1 : 0;
                host_scopes = host_writes ? 1 : 0;
                blocked_scopes = 0;
                unprotect_shared_locked();
                engine.shared_count = 0;
                engine.shared_state = SHARED_NONE;
                for (size_t i = 0; i < FN_TABLE_SIZE; ++i)
                    atomic_store_explicit(&shadow_table[i], NULL, memory_order_release);
                memset(page_buckets, 0, sizeof(page_buckets));
                atomic_store_explicit(&engine.banks, NULL, memory_order_release);
                engine.watch_count = 0;
                engine.patch_count = 0;
                engine.threads = 1;
                engine.next_tid = (unsigned)getpid();
                state->thread.tid = (int32_t)engine.next_tid;
                state->clear_tid = 0;
                state->robust_list_head = 0;
                if (call.args[1]) regs.sp = call.args[1];
                stack_t alt = {.ss_sp = state->signal_stack, .ss_size = FN_SIGNAL_STACK_SIZE};
                sigaltstack(&alt, NULL);
            }
        } else {
            result.value = fn_clone_thread(state, next_pc, call.args);
        }
        break;
    }
    default:
        result = linux_aarch64_syscall(task, &darwin_guest_host, &call);
        break;
    }

    if (engine.trace)
        dprintf(engine.diagnostic_fd,
                "elfrun fixed_native syscall %llu(%#llx,%#llx,%#llx,%#llx,%#llx,%#llx) = %lld [tid=%d]\n",
                call.number, call.args[0], call.args[1], call.args[2], call.args[3],
                call.args[4], call.args[5], result.value, state->thread.tid);

    if (host_writes) fixed_native_host_leave();

    if (engine.exec_pending) {
        engine.exec_pending = 0;
        task->regs = NULL;
        memset(arch_state->saved_x, 0, sizeof(arch_state->saved_x));
        memset(arch_state->virt_x, 0, sizeof(arch_state->virt_x));
        memset(arch_state->saved_v, 0, sizeof(arch_state->saved_v));
        arch_state->saved_nzcv = 0;
        arch_state->saved_fpcr = 0;
        arch_state->saved_fpsr = 0;
        arch_state->tls = 0;
        arch_state->fixed_bias = engine.fixed_bias;
        arch_state->saved_sp = engine.pending_sp.value;
        state->clear_tid = 0;
        state->robust_list_head = 0;
        uintptr_t shadow = enter_guest_pc_locked(arch_state, engine.pending_entry.value);
        pthread_mutex_unlock(engine.lock);
        if (!shadow) fatal_guest_stop(engine.pending_entry.value, engine.pending_entry.value, SIGSEGV, "invalid exec entry PC");
        pthread_jit_write_protect_np(1);
        return shadow;
    }

    if (result.exited) {
        int status = (int)result.value;
        if (call.number == 94) {
            report_stats();
            _exit(status);
        }
        if (state->robust_list_head)
            darwin_futex_exit_robust_list(engine.memory, state->robust_list_head, (uint32_t)state->thread.tid);
        if (state->clear_tid && writable_tid(engine.memory, state->clear_tid)) {
            publish_tid(engine.memory, state->clear_tid, 0);
            darwin_futex_wake(state->clear_tid, 1, 0, UINT32_MAX);
        }
        darwin_guest_thread_detach(&state->thread);
        if (--engine.threads == 0) {
            report_stats();
            _exit(status);
        }
        pthread_mutex_unlock(engine.lock);
        pthread_exit(NULL);
    }

    // The engine answers some calls itself: the registers go to core/ whoever answered.
    task->regs = &regs;
    kernel_syscall_exit(task, call.number, result.value);
    next_pc = aarch64_shadow_load_context(arch_state, &regs);
    uintptr_t shadow = enter_guest_pc_locked(arch_state, next_pc);
    pthread_mutex_unlock(engine.lock);
    if (!shadow) fatal_guest_stop(next_pc, next_pc, SIGSEGV, "invalid continuation PC");
    return shadow;
}

static int find_shadow_guest_pc(uintptr_t host_pc, uint64_t *guest_pc_out) {
    for (DarwinCodeBank *b = atomic_load_explicit(&engine.banks, memory_order_acquire); b; b = b->next) {
        if (host_pc < (uintptr_t)b->base + FN_BANK_HEADER_SIZE || host_pc >= (uintptr_t)b->base + b->capacity)
            continue;
        for (AArch64ShadowPage *p = b->pages; p; p = p->next_in_bank) {
            if (host_pc >= p->shadow_base && host_pc < p->shadow_base + p->shadow_bytes) {
                *guest_pc_out = aarch64_shadow_guest_pc(p, host_pc);
                return 1;
            }
        }
    }
    return 0;
}

static int find_shadow_guest_pc_exact(uintptr_t host_pc, uint64_t *guest_pc_out) {
    for (DarwinCodeBank *b = atomic_load_explicit(&engine.banks, memory_order_acquire); b; b = b->next) {
        if (host_pc < (uintptr_t)b->base + FN_BANK_HEADER_SIZE || host_pc >= (uintptr_t)b->base + b->capacity)
            continue;
        for (AArch64ShadowPage *p = b->pages; p; p = p->next_in_bank) {
            if (host_pc >= p->shadow_base && host_pc < p->shadow_base + p->main_code_bytes) {
                uint32_t off = (uint32_t)(host_pc - p->shadow_base);
                size_t lo = 0, hi = FN_PAGE_WORDS;
                while (lo < hi) {
                    size_t mid = lo + (hi - lo) / 2;
                    uint32_t moff = p->offset_map[mid];
                    if (moff == off) {
                        *guest_pc_out = p->guest_page + mid * 4u;
                        return 1;
                    }
                    if (moff < off) lo = mid + 1;
                    else hi = mid;
                }
                return 0;
            }
        }
    }
    return 0;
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
    if (state && kernel_signal_deliverable(&state->thread.task) &&
        find_shadow_guest_pc_exact(__darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss), &guest_pc))
        divert_to_signals(state, uc, guest_pc);
}

static uint64_t host_to_guest_fault_addr(uintptr_t host_addr) {
    if (host_addr >= engine.reservation && host_addr < engine.reservation + engine.reservation_size)
        return (uint64_t)(host_addr - engine.fixed_bias);
    return (uint64_t)host_addr;
}

static void fn_signal_handler(int sig, siginfo_t *info, void *context) {
    enum { SEGV_MAPERR_ = 1, SEGV_ACCERR_ = 2, BUS_ADRERR_ = 2, ILL_ILLOPC_ = 1, TRAP_BRKPT_ = 1 };
    ucontext_t *uc = context;
    _STRUCT_ARM_THREAD_STATE64 *ss = &uc->uc_mcontext->__ss;
    uintptr_t pc = __darwin_arm_thread_state64_get_pc(*ss);
    uintptr_t raw_addr = (uintptr_t)info->si_addr;
    unsigned esr = uc->uc_mcontext->__es.__esr;
    unsigned ec = esr >> 26;
    uint64_t guest_addr = host_to_guest_fault_addr(raw_addr);

    if ((sig == SIGSEGV || sig == SIGBUS) && ec == 0x24 && (esr & 0x40) && (esr & 0x3c) == 0x0c) {
        pthread_mutex_lock(engine.lock);
        int handled = handle_write_watch_fault(guest_addr);
        pthread_mutex_unlock(engine.lock);
        if (handled) return;
    }

    uint64_t guest_pc = pc;
    int in_shadow = find_shadow_guest_pc(pc, &guest_pc);
    int linux_sig = darwin_darwin_to_linux_sig(sig);
    int code = sig == SIGSEGV ? SEGV_MAPERR_ : sig == SIGBUS ? BUS_ADRERR_ : sig == SIGILL ? ILL_ILLOPC_ : TRAP_BRKPT_;
    if (sig == SIGBUS && (ec == 0x24 || ec == 0x20) && (esr & 0x3fu) != 0x21u &&
        engine.memory && engine.memory->regions) {
        // On macOS XNU ARM64, permission faults on PROT_NONE / PROT_READ mappings deliver
        // SIGBUS instead of Linux's SIGSEGV. Classify against the guest VMA table so
        // protection faults deliver SIGSEGV while true past-EOF file faults stay SIGBUS.
        int is_write = (ec == 0x24) && ((esr & 0x40u) != 0);
        unsigned need = is_write ? GUEST_WRITE : (ec == 0x20 ? GUEST_EXEC : GUEST_READ);
        const GuestRegion *regs = engine.memory->regions;
        size_t nregs = engine.memory->region_count;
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
            linux_sig = 11; // Linux SIGSEGV
            code = perm_denied ? SEGV_ACCERR_ : SEGV_MAPERR_;
        }
    }
    // A fault the guest's handler takes, which it does not block (Linux's force_sig would end
    // the process for one it blocks or ignores, as below): the handler runs at the faulting
    // instruction.
    DarwinThread *state = running_thread();
    if (state && in_shadow) {
        KernelTask *task = &state->thread.task;
        uint64_t handler = kernel_signal_action(task->process, linux_sig)->handler;
        if (handler != KERNEL_SIG_DFL && handler != KERNEL_SIG_IGN &&
            !(task->signal_mask & UINT64_C(1) << (linux_sig - 1))) {
            LinuxSignalfdSiginfo fault = {.ssi_signo = (uint32_t)linux_sig, .ssi_code = code, .ssi_addr = guest_addr};
            kernel_signal_post(task->process, task, HOST_SIGNAL_THREAD, &fault);
            divert_to_signals(state, uc, guest_pc);
            return;
        }
    }
    dprintf(engine.diagnostic_fd,
            "elfrun: translated ARM64 stopped at %#llx (address %#llx): signal %d host_pc=%#lx esr=%#x\n",
            (unsigned long long)guest_pc, (unsigned long long)guest_addr, sig, (unsigned long)pc, esr);
    terminate_by_signal(linux_sig);
}

int fixed_native_run(GuestMemory *memory, GuestAddress sp, GuestAddress entry,
                     pthread_mutex_t *lock, int diagnostic_fd, int trace) {
    engine.memory = memory;
    engine.lock = lock;
    engine.diagnostic_fd = diagnostic_fd;
    engine.trace = trace;
    engine.next_tid = (unsigned)getpid();
    engine.threads = 1;
    engine.active = 1;
    static const ExecHooks hooks = {
        .invalidate = fixed_native_invalidate,
        .host_block = fixed_native_host_block,
        .host_unblock = fixed_native_host_unblock,
    };
    exec_hooks_set(&hooks);
    const char *watch_env = getenv("ELFRUN_CODE_WRITE_WATCH");
    engine.watch_enabled = !watch_env || strcmp(watch_env, "0") != 0;

    DarwinThread *main_thread = NULL;
    if (allocate_thread_state(&main_thread)) {
        dprintf(diagnostic_fd, "elfrun: cannot allocate fixed_native thread state\n");
        return 125;
    }
    main_thread->arch.saved_sp = sp.value;
    // The thread that started the process, or called execve, goes on as this one: its signal
    // state with it, and the tid of the process's first thread.
    main_thread->thread.tid = (int32_t)engine.next_tid;
    pthread_mutex_lock(lock);
    DarwinGuestThread *previous = darwin_guest_thread_current();
    if (previous) {
        main_thread->thread.task = previous->task;
        darwin_guest_thread_detach(previous);
    }
    darwin_guest_thread_attach(&main_thread->thread, pthread_self());
    pthread_mutex_unlock(lock);
    enter_thread(main_thread);

    // The host's fault signals are the engine's; the guest's handlers get them where it can.
    static const DarwinSignalEngine signal_engine = {.interrupt = interrupt_guest};
    darwin_guest_set_signal_engine(&signal_engine);
    struct sigaction sa = {.sa_sigaction = fn_signal_handler, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&sa.sa_mask);
    const int fault_sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGTRAP};
    for (size_t i = 0; i < sizeof(fault_sigs) / sizeof(fault_sigs[0]); ++i)
        if (sigaction(fault_sigs[i], &sa, NULL)) return 125;

    pthread_mutex_lock(lock);
    uintptr_t shadow_entry = enter_guest_pc_locked(&main_thread->arch, entry.value);
    pthread_mutex_unlock(lock);
    if (!shadow_entry) {
        dprintf(diagnostic_fd, "elfrun: cannot translate entry point %#llx\n", (unsigned long long)entry.value);
        return 125;
    }
    pthread_jit_write_protect_np(1);
    aarch64_shadow_enter_asm(&main_thread->arch, shadow_entry);
}
