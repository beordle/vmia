#include "fixed_native.h"
#include "checkpoint.h"
#include "session.h"
#include "syscall_entry.h"
#include "../core/checkpoint_abi.h"
#include "../core/mm.h"
#include "../perf/darwin/perf.h"
#include "../arch/aarch64/shadow_emit.h"
#include "../core/errno_map.h"
#include "../core/futex.h"
#include "../core/signal.h"
#include "../core/vdso.h"
#include "darwin_guest.h"
#include "fd_events.h"
#include "guest_futex.h"
#include "jit_publish.h"
#include "process.h"
#include "signal_frame.h"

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

static const uint64_t fn_hwcap = (UINT64_C(1) << 0) | (UINT64_C(1) << 1) |
    (UINT64_C(1) << 3) | (UINT64_C(1) << 4) | (UINT64_C(1) << 5) |
    (UINT64_C(1) << 6) | (UINT64_C(1) << 7);

extern void aarch64_shadow_async_signal_trampoline(void);

enum { FN_RT_QUEUE_CAP = 256 };

typedef struct DarwinThread {
    AArch64ThreadState arch; // Must be first so AArch64ThreadState* == DarwinThread*.
    void *dispatch_stack;
    void *signal_stack;
    pthread_t host_thread;
    uint64_t signal_mask;
    _Atomic uint64_t thread_pending;
    LinuxSignalfdSiginfo thread_pending_info[64];
    LinuxSignalfdSiginfo rt_queue[FN_RT_QUEUE_CAP];
    unsigned rt_count;
    _Atomic int async_kick;
    LinuxStackT altstack;
    int has_saved_sigmask;
    uint64_t saved_sigmask;
    uint64_t robust_list_head;
    uint64_t set_tid;
    uint64_t clear_tid;
    uint64_t pager_fault_pc, pager_fault_address;
    unsigned session_slot;
    int session_restoring;
    DarwinSessionWait session_wait;
    uint64_t start_pc;
    unsigned tid;
    struct DarwinThread *next_thread;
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
    GuestMemoryView image_view;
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
    uint64_t dispatcher_patches;
    uint64_t rwx_write_faults, invalidated_pages;
    unsigned next_tid, threads;
    DarwinThread *thread_list;
    int diagnostic_fd, trace, active, watch_enabled;
    int exec_pending;
    GuestAddress pending_sp, pending_entry, vdso;
} engine;

static _Thread_local DarwinThread *current_thread;
static _Thread_local size_t host_scopes, blocked_scopes;
static int checkpoint_fd = -1;
static int checkpoint_pager_stats_enabled;
static DarwinCheckpointIdentity checkpoint_identity;

int fixed_native_checkpoint_prepare(int fd, int elf, int saving) {
    int error = darwin_checkpoint_identity(elf, &checkpoint_identity);
    if (!error && saving) error = darwin_checkpoint_reserve();
    if (!error) checkpoint_fd = fd;
    return error;
}

static const unsigned virtual_registers[] = {18, 26, 27, 28};

static void export_registers(AArch64GuestRegisters *out, const AArch64ThreadState *in, uint64_t pc) {
    memcpy(out->x, in->saved_x, sizeof(out->x));
    for (size_t i = 0; i < sizeof(virtual_registers) / sizeof(*virtual_registers); ++i)
        out->x[virtual_registers[i]] = in->virt_x[i];
    out->sp = in->saved_sp;
    out->pc = pc;
    out->pstate = in->saved_nzcv;
    out->tls = in->tls;
    out->fpcr = (uint32_t)in->saved_fpcr;
    out->fpsr = (uint32_t)in->saved_fpsr;
    memcpy(out->v, in->saved_v, sizeof(out->v));
}

static void import_registers(AArch64ThreadState *out, const AArch64GuestRegisters *in) {
    memcpy(out->saved_x, in->x, sizeof(in->x));
    for (size_t i = 0; i < sizeof(virtual_registers) / sizeof(*virtual_registers); ++i)
        out->virt_x[i] = in->x[virtual_registers[i]];
    out->saved_sp = in->sp;
    out->saved_nzcv = in->pstate;
    out->tls = in->tls;
    out->saved_fpcr = in->fpcr;
    out->saved_fpsr = in->fpsr;
    memcpy(out->saved_v, in->v, sizeof(out->saved_v));
}

int fixed_native_active(void) {
    return engine.active;
}

int fixed_native_has_thread_pending(void) {
    if (!current_thread) return 0;
    uint64_t tp = atomic_load_explicit(&current_thread->thread_pending, memory_order_acquire);
    return (tp & ~current_thread->signal_mask) != 0;
}

static int host_permissions(unsigned guest) {
    return (guest & (GUEST_READ | GUEST_EXEC) ? PROT_READ : 0) |
           (guest & GUEST_WRITE ? PROT_WRITE : 0);
}

static void *source_mapping(size_t size, int protection) {
    if (darwin_checkpoint_arena_active()) return darwin_checkpoint_allocate(size, protection);
    return mmap(NULL, size, protection, MAP_PRIVATE | MAP_ANON, -1, 0);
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
        regions[i] = (GuestRegion){.start = {start}, .size = end - start, .permissions = seg.permissions};
    }
    if (top <= bottom) return "invalid interpreter segment range";
    unsigned char *storage = source_mapping(top - bottom, PROT_NONE);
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
        GuestRegion last = regions[program->region_count - 1];
        img_start = regions[0].start.value;
        img_end = last.start.value + last.size;
        engine.image_view = (GuestMemoryView){img_start, img_end, (unsigned char *)(fixed_bias + img_start)};
        memory->host_view = &engine.image_view;
    } else {
        uint64_t prog_bias = 0;
        const char *err = load_interpreter_segments(program, program_bytes, page, regions, &prog_bias);
        if (err) { free(regions); return err; }
        prog_view.entry.value += prog_bias;
        prog_view.phdr.value += prog_bias;
        engine.reservation = 0;
        engine.reservation_size = 0;
        engine.fixed_bias = 0;
        memory->host_view = NULL;
        img_start = regions[0].start.value;
        GuestRegion last = regions[program->region_count - 1];
        img_end = last.start.value + last.size;
    }
    memory->regions = regions;
    memory->region_count = count;
    memory->region_capacity = count + 1;

    uint64_t loader_bias = 0;
    if (interpreter_bytes) {
        const char *err = load_interpreter_segments(interpreter, interpreter_bytes, page,
                                                    regions + program->region_count, &loader_bias);
        if (err) return err;
    }

    GuestAddress vdso_addr = {0};
    unsigned char *vdso_page = source_mapping(page, PROT_READ | PROT_WRITE);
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
            engine.vdso = vdso_addr;
            regions[count] = (GuestRegion){.start = vdso_addr, .size = page, .permissions = GUEST_READ | GUEST_EXEC};
            memory->region_count = count + 1;
        } else {
            munmap(vdso_page, page);
        }
    }

    unsigned char *stack = source_mapping(page + FN_TRANSLATED_STACK_SIZE, PROT_NONE);
    if (stack == MAP_FAILED || mprotect(stack + page, FN_TRANSLATED_STACK_SIZE, PROT_READ | PROT_WRITE))
        return "cannot allocate guest stack";
    stack += page;
    memory->stack = (GuestRegion){.start = {(uintptr_t)stack}, .size = FN_TRANSLATED_STACK_SIZE,
                                 .permissions = GUEST_READ | GUEST_WRITE};
    unsigned char random[16];
    arc4random_buf(random, sizeof(random));
    if (guest_initial_stack(&prog_view, memory->stack, stack, page, (GuestAddress){loader_bias}, vdso_addr,
                            fn_hwcap, random, path, argc, argv, envc, envp, sp))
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
    DarwinCodeBank *b = atomic_load_explicit(&engine.banks, memory_order_acquire);
    while (b) {
        AArch64ShadowPage *p = b->pages;
        while (p) {
            AArch64ShadowPage *next = p->next_in_bank;
            aarch64_offset_map_free(p->offsets);
            free(p->stub_pcs);
            free(p->snapshot);
            free(p);
            p = next;
        }
        b->pages = NULL;
        b->used = FN_BANK_HEADER_SIZE;
        b = b->next;
    }
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion r = memory->regions[i];
        if (memory->host_view && r.start.value >= engine.image_view.start && r.start.value < engine.image_view.end)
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
    mm_clear_regions(memory);
    memory->stack = (GuestRegion){0};
    memory->host_view = NULL;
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

void fixed_native_invalidate(uint64_t start, size_t size) {
    if (!engine.active || !size) return;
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

void fixed_native_host_enter(void) {
    if (!engine.active) return;
    ++host_scopes;
    ++engine.host_writers;
    for (size_t i = 0; i < engine.watch_count; ++i)
        if (release_watch(&engine.watches[i])) abort();
}

void fixed_native_host_leave(void) {
    if (!engine.active) return;
    if (!engine.host_writers || !host_scopes) abort();
    --host_scopes;
    --engine.host_writers;
}

void fixed_native_host_block(void) {
    if (!engine.active) return;
    if (blocked_scopes) abort();
    blocked_scopes = host_scopes;
    engine.host_writers -= host_scopes;
    host_scopes = 0;
}

void fixed_native_host_unblock(void) {
    if (!engine.active) return;
    host_scopes = blocked_scopes;
    engine.host_writers += blocked_scopes;
    blocked_scopes = 0;
    if (!host_scopes) return;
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
    uint64_t guest_page = guest_addr & ~(uint64_t)(FN_PAGE_SIZE - 1);
    for (size_t i = 0; i < engine.watch_count; ++i) {
        if (engine.watches[i].page != guest_page) continue;
        if (guest_memory_access_prefix(engine.memory, (GuestAddress){guest_addr}, 1, GUEST_WRITE) != 1)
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
            return (r.permissions & (GUEST_EXEC | GUEST_WRITE)) == GUEST_EXEC;
    }
    return 0;
}

static AArch64ShadowPage *translate_page_locked(uint64_t guest_page) {
    const uint32_t *source = guest_memory_data(engine.memory, guest_page);
    int immutable = page_is_immutable(engine.memory, guest_page);
    int writable = guest_memory_access_prefix(engine.memory, (GuestAddress){guest_page}, FN_PAGE_SIZE, GUEST_WRITE) == FN_PAGE_SIZE;
    if (writable) arm_watch(guest_page);

    size_t bucket = page_bucket_index(guest_page);
    for (AArch64ShadowPage *p = page_buckets[bucket]; p; p = p->next_in_bucket) {
        if (p->guest_page == guest_page && p->immutable == immutable &&
            !memcmp(source, p->snapshot, FN_PAGE_SIZE)) {
            atomic_store_explicit(&shadow_table[table_index(guest_page)], p, memory_order_release);
            return p;
        }
    }

    uint32_t *snapshot = malloc(FN_PAGE_SIZE);
    if (!snapshot) return NULL;
    memcpy(snapshot, source, FN_PAGE_SIZE);

    DarwinCodeBank *bank = atomic_load_explicit(&engine.banks, memory_order_relaxed);
    if (!bank || bank->capacity - bank->used < FN_RESERVE_PAGE_BYTES) {
        bank = allocate_bank();
        if (!bank) { free(snapshot); return NULL; }
    }

    uintptr_t shadow_base = (uintptr_t)(bank->base + bank->used);
    AArch64TranslateRequest req = {
        .source = snapshot, .guest_page = guest_page,
        .bank_base = (uintptr_t)bank->base, .shadow_base = shadow_base,
        .fixed_bias = engine.fixed_bias, .redirect_low_window = (engine.fixed_bias != 0),
        .immutable = immutable,
    };
    AArch64TranslateResult res;
    if (aarch64_translate_page(&req, &res)) {
        free(snapshot);
        return NULL;
    }

    size_t shadow_bytes = (res.code_bytes + 15u) & ~(size_t)15u;
    AArch64ShadowPage *page = calloc(1, sizeof(*page));
    if (!page) {
        free(res.code); aarch64_offset_map_free(res.offsets); free(res.stub_pcs); free(snapshot);
        return NULL;
    }

    jit_publish((void *)shadow_base, res.code, res.code_bytes);
    free(res.code);
    bank->used += shadow_bytes;

    uint64_t gen = atomic_fetch_add_explicit(&engine.next_gen, 1, memory_order_acq_rel) + 1;
    *page = (AArch64ShadowPage){
        .guest_page = guest_page, .shadow_base = shadow_base,
        .offsets = res.offsets, .generation = gen,
        .shadow_bytes = shadow_bytes, .main_code_bytes = res.main_code_bytes,
        .stub_pcs = res.stub_pcs, .stub_pc_count = res.stub_pc_count,
        .snapshot = snapshot, .immutable = immutable, .next_in_bank = bank->pages,
        .next_in_bucket = page_buckets[bucket],
    };
    bank->pages = page;
    page_buckets[bucket] = page;
    ++engine.translated_pages;

    atomic_store_explicit(&shadow_table[table_index(guest_page)], page, memory_order_release);
    return page;
}

static uintptr_t enter_guest_pc_locked(AArch64ThreadState *state, uint64_t guest_pc) {
    if (guest_pc & 3) return 0;
    uint64_t guest_page = guest_pc & ~(uint64_t)(FN_PAGE_SIZE - 1);
    if (guest_memory_access_prefix(engine.memory, (GuestAddress){guest_page}, FN_PAGE_SIZE, GUEST_EXEC) != FN_PAGE_SIZE)
        return 0;
    size_t idx = table_index(guest_page);
    AArch64ShadowPage *page = atomic_load_explicit(&shadow_table[idx], memory_order_acquire);
    if (!page || page->guest_page != guest_page) {
        PerfSpan span = perf_begin(PERF_TRANSLATE_PAGE);
        uint64_t translated = engine.translated_pages;
        page = translate_page_locked(guest_page);
        perf_end(translated == engine.translated_pages && page ? PERF_REUSE_PAGE : PERF_TRANSLATE_PAGE,
                 span, 0, 0);
        if (!page) return 0;
    }
    if (state) state->seen_gen = atomic_load_explicit(&engine.next_gen, memory_order_acquire);
    size_t word = (size_t)((guest_pc - guest_page) >> 2);
    return page->shadow_base + aarch64_offset_bytes(&page->offsets, word);
}

static void report_stats(void) {
    if (!engine.trace && !getenv("ELFRUN_SYSCALL_STATS")) return;
    dprintf(engine.diagnostic_fd,
            "elfrun fixed_native pages=%llu indirect_misses=%llu direct_patches=%llu syscalls=%llu dispatcher_patches=%llu\n",
            (unsigned long long)engine.translated_pages,
            (unsigned long long)engine.indirect_misses,
            (unsigned long long)engine.direct_patches,
            (unsigned long long)engine.syscalls,
            (unsigned long long)engine.dispatcher_patches);
    dprintf(engine.diagnostic_fd,
            "elfrun translated RWX writes=%llu invalidated_blocks=%llu\n",
            (unsigned long long)engine.rwx_write_faults,
            (unsigned long long)engine.invalidated_pages);
}

static void fatal_guest_stop(uint64_t guest_pc, uint64_t fault_addr, int linux_sig, const char *reason) __attribute__((noreturn));
static void fatal_guest_stop(uint64_t guest_pc, uint64_t fault_addr, int linux_sig, const char *reason) {
    dprintf(engine.diagnostic_fd, "elfrun: translated ARM64 stopped at %#llx (address %#llx): %s\n",
            (unsigned long long)guest_pc, (unsigned long long)fault_addr, reason);
    report_stats();
    _exit(128 + linux_sig);
}

uintptr_t aarch64_shadow_resolve_indirect(AArch64ThreadState *state, uint64_t guest_pc) {
    perf_process_lock(engine.lock);
    PerfSpan span = perf_begin(PERF_INDIRECT_BRANCH);
    ++engine.indirect_misses;
    uintptr_t shadow = enter_guest_pc_locked(state, guest_pc);
    perf_end(PERF_INDIRECT_BRANCH, span, 0, 0);
    perf_process_unlock(engine.lock);
    if (!shadow) fatal_guest_stop(guest_pc, guest_pc, SIGSEGV, "invalid instruction fetch");
    return shadow;
}

static void patch_shadow_branch(uintptr_t site, uint32_t instruction) {
    pthread_jit_write_protect_np(0);
    __atomic_store_n((uint32_t *)site, instruction, __ATOMIC_RELEASE);
    sys_icache_invalidate((void *)site, sizeof(instruction));
    pthread_jit_write_protect_np(1);
}

static void link_shadow_dispatch(uintptr_t dispatch_site) {
    for (DarwinCodeBank *bank = atomic_load_explicit(&engine.banks, memory_order_relaxed); bank; bank = bank->next) {
        uintptr_t base = (uintptr_t)bank->base;
        if (dispatch_site - base >= bank->used) continue;
        // The bank's dispatcher uses the guest PC, so target invalidation
        // only needs to clear the shared table entry.
        int64_t delta = (int64_t)(base + FN_BANK_INDIRECT) - (int64_t)dispatch_site;
        uint32_t branch = aarch64_encode_b(delta / 4);
        if (__atomic_load_n((uint32_t *)dispatch_site, __ATOMIC_RELAXED) != branch) {
            patch_shadow_branch(dispatch_site, branch);
            ++engine.dispatcher_patches;
        }
        return;
    }
}

uintptr_t aarch64_shadow_resolve_direct(AArch64ThreadState *state, uintptr_t patch_site,
                                        uint64_t guest_pc, uintptr_t dispatch_site) {
    perf_process_lock(engine.lock);
    PerfSpan span = perf_begin(PERF_DIRECT_BRANCH);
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
                    patch_shadow_branch(patch_site, patched);
                    ++engine.direct_patches;
                }
            }
        } else {
            link_shadow_dispatch(dispatch_site);
        }
    } else if (shadow) {
        link_shadow_dispatch(dispatch_site);
    }
    perf_end(PERF_DIRECT_BRANCH, span, 0, 0);
    perf_process_unlock(engine.lock);
    if (!shadow) fatal_guest_stop(guest_pc, guest_pc, SIGSEGV, "invalid instruction fetch");
    return shadow;
}

void aarch64_shadow_handle_trap(AArch64ThreadState *state, uint64_t guest_pc, uint64_t kind) {
    (void)state;
    if (kind == FN_TRAP_RAW_SVC) fatal_guest_stop(guest_pc, 0, SIGILL, "expected Linux SVC");
    if (kind == FN_TRAP_BRK) fatal_guest_stop(guest_pc, guest_pc, SIGTRAP, "guest BRK");
    fatal_guest_stop(guest_pc, guest_pc, SIGILL, "unsupported instruction");
}

static int64_t fn_affinity(const GuestMemory *memory, const uint64_t args[6]) {
    if ((int32_t)args[0] && (int32_t)args[0] != getpid()) return -3;
    int ncpu = 1;
    size_t ncpu_sz = sizeof(ncpu);
    if (sysctlbyname("hw.ncpu", &ncpu, &ncpu_sz, NULL, 0) || ncpu < 1) ncpu = 1;
    uint64_t mask = (ncpu >= 64) ? ~UINT64_C(0) : ((UINT64_C(1) << ncpu) - 1u);
    if (args[1] < sizeof(mask)) return -22;
    if (guest_memory_access_prefix(memory, (GuestAddress){args[2]}, sizeof(mask), GUEST_WRITE) != sizeof(mask))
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
    if (guest_memory_access_prefix(memory, (GuestAddress){address}, sizeof(info), GUEST_WRITE) != sizeof(info))
        return -14;
    size_t size = sizeof(info.total);
    if (sysctlbyname("hw.memsize", &info.total, &size, NULL, 0)) return -darwin_linux_errno(errno);
    memcpy(guest_memory_data(memory, address), &info, sizeof(info));
    return 0;
}

static int writable_tid(const GuestMemory *memory, uint64_t address) {
    return !(address & 3) &&
           guest_memory_access_prefix(memory, (GuestAddress){address}, sizeof(uint32_t), GUEST_WRITE) == sizeof(uint32_t);
}

static void publish_tid(const GuestMemory *memory, uint64_t address, uint32_t tid) {
    uint32_t *storage = guest_memory_data(memory, address);
    __atomic_store_n(storage, tid, __ATOMIC_RELEASE);
}

static int allocate_thread_state(DarwinThread **out) {
    DarwinThread *st = NULL;
    if (posix_memalign((void **)&st, 64, sizeof(*st))) return -1;
    memset(st, 0, sizeof(*st));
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
    st->altstack = (LinuxStackT){.ss_sp = 0, .ss_flags = LINUX_SS_DISABLE, ._pad = 0, .ss_size = 0};
    atomic_init(&st->thread_pending, 0);
    atomic_init(&st->async_kick, 0);
    *out = st;
    return 0;
}

static void register_thread_locked(DarwinThread *t) {
    t->next_thread = engine.thread_list;
    engine.thread_list = t;
}

static void unregister_thread_locked(DarwinThread *t) {
    DarwinThread **link = &engine.thread_list;
    while (*link) {
        if (*link == t) { *link = t->next_thread; t->next_thread = NULL; return; }
        link = &(*link)->next_thread;
    }
}

static DarwinThread *find_thread_by_tid_locked(unsigned tid) {
    for (DarwinThread *t = engine.thread_list; t; t = t->next_thread)
        if (t->tid == tid) return t;
    return NULL;
}

static int64_t resume_timed_poll(const AArch64ThreadState *arch, uint64_t deadline) {
    uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    uint64_t remaining = deadline > now ? deadline - now : 0;
    int64_t timeout = remaining > INT64_MAX ? INT64_MAX : (int64_t)remaining;
    uint64_t args[6];
    memcpy(args, arch->saved_x, sizeof(args));
    fixed_native_host_enter();
    int64_t result = linux_guest_resume_ppoll(engine.memory, &darwin_guest_host, args, timeout);
    fixed_native_host_leave();
    return result;
}

static int enter_restored_wait(DarwinThread *st) {
    int error = darwin_session_restore_ready(engine.memory, &st->session_wait);
    perf_process_unlock(engine.lock);
    if (!error) error = darwin_session_restore_barrier();
    perf_process_lock(engine.lock);
    if (!error && st->session_wait.kind == DARWIN_WAIT_TIMED_POLL)
        st->arch.saved_x[0] = resume_timed_poll(&st->arch, st->session_wait.deadline);
    else if (!error && st->session_wait.kind)
        st->arch.saved_x[0] = darwin_session_resume_wait(engine.memory, &st->session_wait, darwin_guest_session_hooks());
    return error;
}

static void *fn_thread_start(void *opaque) {
    DarwinThread *st = opaque;
    current_thread = st;
    darwin_session_thread_slot = st->session_slot;
    perf_worker_thread(st->tid);
    st->host_thread = pthread_self();
    darwin_guest_inherit_signal_mask(st->signal_mask);
    stack_t alt = {.ss_sp = st->signal_stack, .ss_size = FN_SIGNAL_STACK_SIZE};
    if (sigaltstack(&alt, NULL)) _exit(125);
    perf_process_lock(engine.lock);
    if (st->set_tid && writable_tid(engine.memory, st->set_tid))
        publish_tid(engine.memory, st->set_tid, st->tid);
    if (st->session_restoring && enter_restored_wait(st)) _exit(125);
    uintptr_t shadow = enter_guest_pc_locked(&st->arch, st->start_pc);
    perf_process_unlock(engine.lock);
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
        guest_memory_access_prefix(memory, (GuestAddress){args[1] - 16}, 16, GUEST_WRITE) != 16 ||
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
    child->signal_mask = darwin_guest_signal_mask();
    child->set_tid = (flags & CHILD_SETTID) ? args[4] : 0;
    child->clear_tid = (flags & CHILD_CLEARTID) ? args[4] : 0;
    child->start_pc = next_pc;
    if (darwin_session) {
        int result = darwin_session_add_thread(&child->session_slot, &child->tid);
        if (result) {
            munmap(child->dispatch_stack, FN_DISPATCH_STACK_SIZE);
            munmap(child->signal_stack, FN_SIGNAL_STACK_SIZE);
            free(child);
            return result;
        }
    } else child->tid = ++engine.next_tid;

    pthread_t thread;
    int err = pthread_create(&thread, NULL, fn_thread_start, child);
    if (err) {
        if (darwin_session) darwin_session_exit_thread(child->session_slot);
        munmap(child->dispatch_stack, FN_DISPATCH_STACK_SIZE);
        munmap(child->signal_stack, FN_SIGNAL_STACK_SIZE);
        free(child);
        return -darwin_linux_errno(err);
    }
    child->host_thread = thread;
    register_thread_locked(child);
    pthread_detach(thread);
    ++engine.threads;
    if (flags & PARENT_SETTID) publish_tid(memory, args[2], child->tid);
    return child->tid;
}

static void fn_arch_to_mcontext(const AArch64ThreadState *arch, uint64_t pc,
                                _STRUCT_MCONTEXT64 *mc, uint64_t *x18_out) {
    memset(mc, 0, sizeof(*mc));
    for (int i = 0; i < 29; ++i) mc->__ss.__x[i] = arch->saved_x[i];
    mc->__ss.__x[18] = arch->virt_x[0];
    mc->__ss.__x[26] = arch->virt_x[1];
    mc->__ss.__x[27] = arch->virt_x[2];
    mc->__ss.__x[28] = arch->virt_x[3];
    mc->__ss.__fp = arch->saved_x[29];
    mc->__ss.__lr = arch->saved_x[30];
    mc->__ss.__sp = arch->saved_sp;
    mc->__ss.__pc = pc;
    mc->__ss.__cpsr = (uint32_t)arch->saved_nzcv;
    memcpy(mc->__ns.__v, arch->saved_v, sizeof(arch->saved_v));
    mc->__ns.__fpcr = (uint32_t)arch->saved_fpcr;
    mc->__ns.__fpsr = (uint32_t)arch->saved_fpsr;
    *x18_out = arch->virt_x[0];
}

static void fn_mcontext_to_arch(const _STRUCT_MCONTEXT64 *mc, uint64_t x18,
                                AArch64ThreadState *arch, uint64_t *pc_out) {
    for (int i = 0; i < 29; ++i) arch->saved_x[i] = mc->__ss.__x[i];
    arch->virt_x[0] = x18;
    arch->virt_x[1] = mc->__ss.__x[26];
    arch->virt_x[2] = mc->__ss.__x[27];
    arch->virt_x[3] = mc->__ss.__x[28];
    arch->saved_x[29] = mc->__ss.__fp;
    arch->saved_x[30] = mc->__ss.__lr;
    arch->saved_sp = mc->__ss.__sp;
    arch->saved_nzcv = mc->__ss.__cpsr;
    memcpy(arch->saved_v, mc->__ns.__v, sizeof(arch->saved_v));
    arch->saved_fpcr = mc->__ns.__fpcr;
    arch->saved_fpsr = mc->__ns.__fpsr;
    *pc_out = mc->__ss.__pc;
}

static void fn_terminate_by_signal(int lsig) {
    report_stats();
    int dsig = darwin_linux_to_darwin_sig(lsig);
    if (dsig > 0) {
        signal(dsig, SIG_DFL);
        sigset_t unblock;
        sigemptyset(&unblock);
        sigaddset(&unblock, dsig);
        pthread_sigmask(SIG_UNBLOCK, &unblock, NULL);
        raise(dsig);
    }
    _exit(128 + (lsig & 0x7f));
}

static int fn_dequeue_signal_locked(DarwinThread *state, LinuxSigAction *action,
                                    uint64_t *prev_mask, LinuxSignalfdSiginfo *info_out) {
    darwin_guest_drain_host_signals();
    uint64_t mask = darwin_guest_signal_mask();
    state->signal_mask = mask;
    for (;;) {
        uint64_t tp = atomic_load_explicit(&state->thread_pending, memory_order_acquire);
        uint64_t ready_std = tp & UINT64_C(0x7fffffff) & ~mask;
        if (ready_std) {
            unsigned idx = (unsigned)__builtin_ctzll(ready_std);
            uint64_t bit = UINT64_C(1) << idx;
            atomic_fetch_and_explicit(&state->thread_pending, ~bit, memory_order_acq_rel);
            int number = (int)(idx + 1);
            *action = darwin_guest_get_sigaction(number);
            if (action->handler == 1 && number != 9 && number != 19) continue;
            *prev_mask = state->has_saved_sigmask ? state->saved_sigmask : mask;
            state->has_saved_sigmask = 0;
            if (info_out) *info_out = state->thread_pending_info[idx];
            if (action->handler > 1) {
                if (action->flags & LINUX_SA_RESETHAND) darwin_guest_reset_sigaction(number);
                uint64_t next_mask = mask | action->mask | ((action->flags & LINUX_SA_NODEFER) ? 0 : bit);
                darwin_guest_inherit_signal_mask(next_mask);
                state->signal_mask = darwin_guest_signal_mask();
            }
            return number;
        }
        // Check queued real-time signals (32..64) in FIFO order, honoring mask.
        if (state->rt_count) {
            unsigned pick = state->rt_count;
            for (unsigned i = 0; i < state->rt_count; ++i) {
                int s = (int)state->rt_queue[i].ssi_signo;
                if (s >= 32 && s <= 64 && !(mask & (UINT64_C(1) << (unsigned)(s - 1)))) {
                    pick = i;
                    break;
                }
            }
            if (pick < state->rt_count) {
                LinuxSignalfdSiginfo qinfo = state->rt_queue[pick];
                int number = (int)qinfo.ssi_signo;
                uint64_t bit = UINT64_C(1) << (unsigned)(number - 1);
                if (pick + 1 < state->rt_count)
                    memmove(&state->rt_queue[pick], &state->rt_queue[pick + 1],
                            (state->rt_count - pick - 1) * sizeof(state->rt_queue[0]));
                --state->rt_count;
                int still_has = 0;
                for (unsigned i = 0; i < state->rt_count; ++i)
                    if ((int)state->rt_queue[i].ssi_signo == number) { still_has = 1; break; }
                if (!still_has)
                    atomic_fetch_and_explicit(&state->thread_pending, ~bit, memory_order_acq_rel);
                *action = darwin_guest_get_sigaction(number);
                if (action->handler == 1) continue;
                *prev_mask = state->has_saved_sigmask ? state->saved_sigmask : mask;
                state->has_saved_sigmask = 0;
                if (info_out) *info_out = qinfo;
                if (action->handler > 1) {
                    if (action->flags & LINUX_SA_RESETHAND) darwin_guest_reset_sigaction(number);
                    uint64_t next_mask = mask | action->mask | ((action->flags & LINUX_SA_NODEFER) ? 0 : bit);
                    darwin_guest_inherit_signal_mask(next_mask);
                    state->signal_mask = darwin_guest_signal_mask();
                }
                return number;
            }
        }
        int number = darwin_guest_next_signal_info(action, prev_mask, info_out);
        if (!number) {
            if (state->has_saved_sigmask) {
                darwin_guest_inherit_signal_mask(state->saved_sigmask);
                state->signal_mask = darwin_guest_signal_mask();
                state->has_saved_sigmask = 0;
            }
            return 0;
        }
        if (state->has_saved_sigmask) {
            *prev_mask = state->saved_sigmask;
            state->has_saved_sigmask = 0;
        }
        state->signal_mask = darwin_guest_signal_mask();
        return number;
    }
}

static int fn_has_deliverable_signal_locked(DarwinThread *state) {
    darwin_guest_drain_host_signals();
    uint64_t mask = darwin_guest_signal_mask();
    uint64_t pend = atomic_load_explicit(&state->thread_pending, memory_order_acquire) |
                    darwin_guest_pending_signals();
    return (pend & ~mask) != 0;
}

static void fn_deliver_signal(DarwinThread *state, uint64_t *next_pc,
                              int can_restart, uint64_t orig_x0) {
    AArch64ThreadState *arch = &state->arch;
    LinuxSigAction action;
    uint64_t prev_mask;
    LinuxSignalfdSiginfo info;
    int number;
    while ((number = fn_dequeue_signal_locked(state, &action, &prev_mask, &info))) {
        if (!action.handler) {
            if (number == 17 || number == 18 || number == 23 || number == 28) continue;
            if (number == 19 || number == 20 || number == 21 || number == 22) {
                int dsig = darwin_linux_to_darwin_sig(number);
                if (dsig > 0) {
                    signal(dsig, SIG_DFL);
                    raise(dsig);
                }
                continue;
            }
            fn_terminate_by_signal(number);
        }
        if (action.handler == 1) continue;
        if (can_restart && (action.flags & LINUX_SA_RESTART)) {
            arch->saved_x[0] = orig_x0;
            *next_pc -= 4;
        }
        _STRUCT_MCONTEXT64 mc;
        uint64_t x18 = 0;
        fn_arch_to_mcontext(arch, *next_pc, &mc, &x18);
        if (darwin_signal_enter_ex(engine.memory, &mc, x18, number, &action, prev_mask,
                                   guest_vdso_arm64_sigreturn(engine.vdso), &info, &state->altstack))
            fn_terminate_by_signal(11);
        fn_mcontext_to_arch(&mc, x18, arch, next_pc);
        return;
    }
}

static void session_safepoint(DarwinThread *st, uint64_t pc, const DarwinSessionWait *wait) {
    if (!darwin_session_freezing()) return;
    for (DarwinThread *other = engine.thread_list; other; other = other->next_thread) {
        if (other == st || atomic_exchange_explicit(&other->async_kick, 1, memory_order_acq_rel)) continue;
        (void)pthread_kill(other->host_thread, SIGURG);
    }
    DarwinCheckpointState state = {.vdso = engine.vdso.value};
    if (!st->session_slot) {
        int error = darwin_guest_checkpoint_state(&state);
        if (error) {
            dprintf(engine.diagnostic_fd, "elfrun: checkpoint guest state: %s\n", strerror(error));
            darwin_session_fail(error);
            return;
        }
    }
    DarwinSessionThread record = {.tid = st->tid, .signal_mask = st->signal_mask,
        .clear_tid = st->clear_tid, .robust_list = st->robust_list_head,
        .wait = wait ? *wait : darwin_session_wait_record()};
    export_registers(&record.registers, &st->arch, pc);
    darwin_session_park(&record, engine.memory, &state, darwin_guest_session_files(), darwin_guest_session_hooks());
}

uintptr_t aarch64_shadow_handle_async_signal(AArch64ThreadState *arch_state, uint64_t guest_pc) {
    DarwinThread *state = (DarwinThread *)arch_state;
    perf_process_lock(engine.lock);
    session_safepoint(state, guest_pc, NULL);
    fn_deliver_signal(state, &guest_pc, 0, 0);
    uintptr_t shadow = enter_guest_pc_locked(arch_state, guest_pc);
    perf_process_unlock(engine.lock);
    if (!shadow) fatal_guest_stop(guest_pc, guest_pc, SIGSEGV, "invalid async signal target PC");
    return shadow;
}

static int64_t fn_sigaltstack_locked(DarwinThread *state, uint64_t ss_addr, uint64_t old_addr) {
    int on_stack = darwin_signal_on_altstack(state->arch.saved_sp, &state->altstack);
    if (old_addr) {
        LinuxStackT old = state->altstack;
        if (on_stack) old.ss_flags |= LINUX_SS_ONSTACK;
        if (guest_memory_access_prefix(engine.memory, (GuestAddress){old_addr}, sizeof(old), GUEST_WRITE) != sizeof(old))
            return -LINUX_EFAULT;
        memcpy(guest_memory_data(engine.memory, old_addr), &old, sizeof(old));
    }
    if (ss_addr) {
        LinuxStackT next;
        if (guest_memory_access_prefix(engine.memory, (GuestAddress){ss_addr}, sizeof(next), GUEST_READ) != sizeof(next))
            return -LINUX_EFAULT;
        memcpy(&next, guest_memory_data(engine.memory, ss_addr), sizeof(next));
        if (next.ss_flags & ~(LINUX_SS_DISABLE | LINUX_SS_ONSTACK)) return -LINUX_EINVAL;
        if (on_stack) return -LINUX_EPERM;
        if (next.ss_flags & LINUX_SS_DISABLE) {
            state->altstack = (LinuxStackT){.ss_sp = 0, .ss_flags = LINUX_SS_DISABLE, ._pad = 0, .ss_size = 0};
        } else {
            if (next.ss_size < LINUX_MINSIGSTKSZ_ARM64) return -LINUX_ENOMEM;
            state->altstack = (LinuxStackT){.ss_sp = next.ss_sp, .ss_flags = 0, ._pad = 0, .ss_size = next.ss_size};
        }
    }
    return 0;
}

static int64_t fn_kill_locked(DarwinThread *state, int kind, int32_t tgid, int32_t tid, int32_t sig) {
    if (sig < 0 || sig > 64) return -LINUX_EINVAL;
    if (kind == 1 || kind == 2) {
        // tkill(tid, sig) or tgkill(tgid, tid, sig)
        if (kind == 2 && tgid <= 0) return -LINUX_EINVAL;
        if (tid <= 0) return -LINUX_EINVAL;
        if (kind == 2 && tgid != getpid()) return -LINUX_ESRCH;
        DarwinThread *target = find_thread_by_tid_locked((unsigned)tid);
        if (!target) return -LINUX_ESRCH;
        if (sig == 0) return 0;
        if (sig == 9) fn_terminate_by_signal(9);
        unsigned idx = (unsigned)(sig - 1);
        LinuxSignalfdSiginfo qinfo = {
            .ssi_signo = (uint32_t)sig,
            .ssi_code = LINUX_SI_TKILL,
            .ssi_pid = (uint32_t)getpid(),
            .ssi_uid = guest_effective_uid(),
        };
        if (sig >= 32) {
            if (target->rt_count < FN_RT_QUEUE_CAP)
                target->rt_queue[target->rt_count++] = qinfo;
        } else {
            target->thread_pending_info[idx] = qinfo;
        }
        atomic_fetch_or_explicit(&target->thread_pending, UINT64_C(1) << idx, memory_order_release);
        kernel_signal_notify_waiters(darwin_guest_signal_state());
        darwin_futex_interrupt_tid(target->tid);
        if (target != state) {
            atomic_store_explicit(&target->async_kick, 1, memory_order_release);
            pthread_kill(target->host_thread, SIGURG);
        }
        return 0;
    }
    // kill(pid, sig)
    if (tgid == 0 || tgid == getpid()) {
        if (sig == 0) return 0;
        if (sig == 9) fn_terminate_by_signal(9);
        kernel_signal_queue(darwin_guest_signal_state(), sig, (uint32_t)getpid(),
                            guest_effective_uid(), LINUX_SI_USER);
        darwin_futex_interrupt_all();
        uint64_t bit = UINT64_C(1) << (unsigned)(sig - 1);
        if (state->signal_mask & bit) {
            for (DarwinThread *t = engine.thread_list; t; t = t->next_thread) {
                if (t != state && !(t->signal_mask & bit)) {
                    atomic_store_explicit(&t->async_kick, 1, memory_order_release);
                    pthread_kill(t->host_thread, SIGURG);
                    break;
                }
            }
        }
        return 0;
    }
    if (tgid < 0) return -LINUX_ESRCH;
    int dsig = sig ? darwin_linux_to_darwin_sig(sig) : 0;
    if (sig > 31) return 0;
    return kill((pid_t)tgid, dsig) ? -darwin_linux_errno(errno) : 0;
}

static int64_t fn_rt_sigqueueinfo_locked(DarwinThread *state, int is_tg,
                                         int32_t tgid, int32_t tid, int32_t sig, uint64_t uinfo_addr) {
    if (sig < 0 || sig > 64) return -LINUX_EINVAL;
    if (tgid <= 0 || (is_tg && tid <= 0)) return -LINUX_EINVAL;
    unsigned char raw[128];
    if (guest_memory_access_prefix(engine.memory, (GuestAddress){uinfo_addr}, sizeof(raw), GUEST_READ) != sizeof(raw))
        return -LINUX_EFAULT;
    memcpy(raw, guest_memory_data(engine.memory, uinfo_addr), sizeof(raw));
    int32_t si_code = 0, si_pid = 0;
    uint32_t si_uid = 0;
    uint64_t si_ptr = 0;
    memcpy(&si_code, raw + 8, sizeof(si_code));
    memcpy(&si_pid, raw + 16, sizeof(si_pid));
    memcpy(&si_uid, raw + 20, sizeof(si_uid));
    memcpy(&si_ptr, raw + 24, sizeof(si_ptr));
    if (tgid != getpid() && (si_code >= 0 || si_code == LINUX_SI_TKILL))
        return -LINUX_EPERM;
    if (tgid == getpid()) {
        DarwinThread *target = is_tg ? find_thread_by_tid_locked((unsigned)tid) : state;
        if (!target) return -LINUX_ESRCH;
        if (sig == 0) return 0;
        if (sig == 9) fn_terminate_by_signal(9);
        unsigned idx = (unsigned)(sig - 1);
        LinuxSignalfdSiginfo qinfo = {
            .ssi_signo = (uint32_t)sig,
            .ssi_code = si_code,
            .ssi_pid = (uint32_t)(si_pid ? si_pid : getpid()),
            .ssi_uid = si_uid,
            .ssi_int = (int32_t)si_ptr,
            .ssi_ptr = si_ptr,
        };
        if (sig >= 32) {
            if (target->rt_count < FN_RT_QUEUE_CAP)
                target->rt_queue[target->rt_count++] = qinfo;
        } else {
            target->thread_pending_info[idx] = qinfo;
        }
        atomic_fetch_or_explicit(&target->thread_pending, UINT64_C(1) << idx, memory_order_release);
        kernel_signal_notify_waiters(darwin_guest_signal_state());
        darwin_futex_interrupt_tid(target->tid);
        if (target != state) {
            atomic_store_explicit(&target->async_kick, 1, memory_order_release);
            pthread_kill(target->host_thread, SIGURG);
        }
        return 0;
    }
    if (sig == 0) return kill((pid_t)tgid, 0) ? -darwin_linux_errno(errno) : 0;
    if (sig > 31) return kill((pid_t)tgid, 0) ? -darwin_linux_errno(errno) : 0;
    int dsig = darwin_linux_to_darwin_sig(sig);
    return kill((pid_t)tgid, dsig) ? -darwin_linux_errno(errno) : 0;
}

static int64_t fn_sigtimedwait_locked(DarwinThread *state, const uint64_t args[6]) {
    if (args[3] != sizeof(uint64_t)) return -LINUX_EINVAL;
    uint64_t wanted = 0;
    if (guest_memory_access_prefix(engine.memory, (GuestAddress){args[0]}, sizeof(wanted), GUEST_READ) != sizeof(wanted))
        return -LINUX_EFAULT;
    memcpy(&wanted, guest_memory_data(engine.memory, args[0]), sizeof(wanted));
    wanted &= ~((UINT64_C(1) << 8) | (UINT64_C(1) << 18));

    int has_timeout = (args[2] != 0);
    struct timespec abs_dl = {0, 0};
    if (has_timeout) {
        int64_t ts[2];
        if (guest_memory_access_prefix(engine.memory, (GuestAddress){args[2]}, sizeof(ts), GUEST_READ) != sizeof(ts))
            return -LINUX_EFAULT;
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return -LINUX_EINVAL;
        clock_gettime(CLOCK_REALTIME, &abs_dl);
        abs_dl.tv_sec += (time_t)ts[0];
        abs_dl.tv_nsec += (long)ts[1];
        if (abs_dl.tv_nsec >= 1000000000L) { abs_dl.tv_sec += 1; abs_dl.tv_nsec -= 1000000000L; }
    }

    KernelSignalState *ss = darwin_guest_signal_state();
    for (;;) {
        darwin_guest_drain_host_signals();
        LinuxSignalfdSiginfo info = {0};
        int got = 0;
        uint64_t tp = atomic_load_explicit(&state->thread_pending, memory_order_acquire);
        if (tp & wanted) {
            unsigned idx = (unsigned)__builtin_ctzll(tp & wanted);
            atomic_fetch_and_explicit(&state->thread_pending, ~(UINT64_C(1) << idx), memory_order_acq_rel);
            info = state->thread_pending_info[idx];
            got = (int)(idx + 1);
        } else {
            got = kernel_signal_dequeue_set(ss, wanted, &info);
        }
        if (got) {
            if (args[1]) {
                struct { int32_t signo, err, code, pad, pid; uint32_t uid; unsigned char rest[104]; } si;
                memset(&si, 0, sizeof(si));
                si.signo = got;
                si.code = info.ssi_code;
                si.pid = (int32_t)info.ssi_pid;
                si.uid = info.ssi_uid;
                if (guest_memory_access_prefix(engine.memory, (GuestAddress){args[1]}, sizeof(si), GUEST_WRITE) != sizeof(si))
                    return -LINUX_EFAULT;
                memcpy(guest_memory_data(engine.memory, args[1]), &si, sizeof(si));
            }
            return got;
        }
        uint64_t other_unblocked = (tp | darwin_guest_pending_signals()) & ~state->signal_mask & ~wanted;
        if (other_unblocked) return -LINUX_EINTR;
        if (has_timeout) {
            struct timespec now;
            clock_gettime(CLOCK_REALTIME, &now);
            if (now.tv_sec > abs_dl.tv_sec ||
                (now.tv_sec == abs_dl.tv_sec && now.tv_nsec >= abs_dl.tv_nsec))
                return -LINUX_EAGAIN;
        }
        pthread_mutex_lock(&ss->lock);
        perf_process_unlock(engine.lock);
        struct timespec step;
        clock_gettime(CLOCK_REALTIME, &step);
        step.tv_nsec += 5000000L; // 5ms poll ceiling so host cross-process signals are drained promptly
        if (step.tv_nsec >= 1000000000L) { step.tv_sec += 1; step.tv_nsec -= 1000000000L; }
        if (has_timeout && (abs_dl.tv_sec < step.tv_sec ||
            (abs_dl.tv_sec == step.tv_sec && abs_dl.tv_nsec < step.tv_nsec)))
            step = abs_dl;
        pthread_cond_timedwait(&ss->changed, &ss->lock, &step);
        pthread_mutex_unlock(&ss->lock);
        perf_process_lock(engine.lock);
    }
}

static int64_t fn_sigsuspend_locked(DarwinThread *state, const uint64_t args[6]) {
    if (args[1] != sizeof(uint64_t)) return -LINUX_EINVAL;
    uint64_t temp_mask = 0;
    if (guest_memory_access_prefix(engine.memory, (GuestAddress){args[0]}, sizeof(temp_mask), GUEST_READ) != sizeof(temp_mask))
        return -LINUX_EFAULT;
    memcpy(&temp_mask, guest_memory_data(engine.memory, args[0]), sizeof(temp_mask));
    state->saved_sigmask = darwin_guest_signal_mask();
    state->has_saved_sigmask = 1;
    darwin_guest_inherit_signal_mask(temp_mask);
    state->signal_mask = darwin_guest_signal_mask();
    KernelSignalState *ss = darwin_guest_signal_state();
    for (;;) {
        if (fn_has_deliverable_signal_locked(state)) return -LINUX_EINTR;
        pthread_mutex_lock(&ss->lock);
        perf_process_unlock(engine.lock);
        struct timespec step;
        clock_gettime(CLOCK_REALTIME, &step);
        step.tv_nsec += 5000000L;
        if (step.tv_nsec >= 1000000000L) { step.tv_sec += 1; step.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&ss->changed, &ss->lock, &step);
        pthread_mutex_unlock(&ss->lock);
        perf_process_lock(engine.lock);
    }
}

static void save_checkpoint(DarwinThread *thread, uint64_t next_pc) {
    if (engine.threads != 1 || thread->clear_tid || thread->robust_list_head || thread->has_saved_sigmask ||
        !(thread->altstack.ss_flags & LINUX_SS_DISABLE) || thread->rt_count ||
        atomic_load_explicit(&thread->thread_pending, memory_order_acquire)) {
        dprintf(engine.diagnostic_fd, "elfrun: checkpoint requires a single quiescent guest thread\n");
        _exit(125);
    }
    DarwinCheckpointState state = {.vdso = engine.vdso.value, .signal_mask = thread->signal_mask};
    export_registers(&state.registers, &thread->arch, next_pc);
    state.registers.x[0] = 0;
    int error = darwin_guest_checkpoint_state(&state);
    if (!error) error = darwin_checkpoint_save(checkpoint_fd, &checkpoint_identity, engine.memory, &state);
    if (error) dprintf(engine.diagnostic_fd, "elfrun: save checkpoint: %s\n", strerror(error));
    _exit(error ? 125 : 0);
}

uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *arch_state, uint64_t next_pc) {
    DarwinThread *state = (DarwinThread *)arch_state;
    GuestSyscall call = {.number = arch_state->saved_x[8]};
    for (int i = 0; i < 6; ++i) call.args[i] = arch_state->saved_x[i];
    PerfSpan syscall_span = perf_begin(PERF_GUEST_SYSCALL);

    if (call.number == 113 && (call.args[0] <= 7) && call.args[1]) {
        perf_process_lock(engine.lock);
        ++engine.syscalls;
        GuestSyscallResult res = linux_aarch64_syscall(engine.memory, &darwin_guest_host, &call);
        arch_state->saved_x[0] = (uint64_t)res.value;
        uintptr_t shadow = enter_guest_pc_locked(arch_state, next_pc);
        perf_process_unlock(engine.lock);
        perf_end(PERF_GUEST_SYSCALL, syscall_span, call.number, 0);
        return shadow;
    }

    perf_process_lock(engine.lock);
    ++engine.syscalls;
    if (call.number == VMIA_CHECKPOINT_SYSCALL && checkpoint_fd >= 0) save_checkpoint(state, next_pc);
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
    case VMIA_DARWIN_PAGER_STATS_SYSCALL: {
        DarwinPagerStats stats;
        GuestAddress out = {call.args[0]};
        if (!checkpoint_pager_stats_enabled) result.value = -LINUX_ENOSYS;
        else if (guest_memory_access_prefix(engine.memory, out, sizeof(stats), GUEST_WRITE) != sizeof(stats))
            result.value = -LINUX_EFAULT;
        else {
            int error = darwin_checkpoint_pager_stats(&stats);
            if (error) result.value = -darwin_linux_errno(error);
            else memcpy(guest_memory_data(engine.memory, out.value), &stats, sizeof(stats));
        }
        break;
    }
    case 73: // ppoll (check pending signals before blocking pause()/ppoll(0,0,0,0))
        if (call.args[1] == 0 && !call.args[2] && fn_has_deliverable_signal_locked(state)) {
            result.value = -LINUX_EINTR;
        } else {
            result = linux_aarch64_syscall(engine.memory, &darwin_guest_host, &call);
        }
        break;
    case 96:
        state->clear_tid = call.args[0];
        result.value = state->tid;
        break;
    case 98: { // futex with per-TID ownership and pre-sleep signal check
        uint32_t fcmd = (uint32_t)call.args[1] & ~(uint32_t)(KERNEL_FUTEX_PRIVATE_FLAG | KERNEL_FUTEX_CLOCK_REALTIME);
        if ((fcmd == KERNEL_FUTEX_WAIT || fcmd == KERNEL_FUTEX_WAIT_BITSET) &&
            fn_has_deliverable_signal_locked(state)) {
            result.value = -LINUX_EINTR;
        } else {
            result.value = darwin_futex_tid(engine.memory, engine.lock, call.args, state->tid);
        }
        break;
    }
    case 99: // set_robust_list
        if (call.args[1] != 24) result.value = -LINUX_EINVAL;
        else { state->robust_list_head = call.args[0]; result.value = 0; }
        break;
    case 100: { // get_robust_list
        int32_t pid = (int32_t)call.args[0];
        DarwinThread *t = (pid == 0) ? state : (pid > 0 ? find_thread_by_tid_locked((unsigned)pid) : NULL);
        if (!t) { result.value = -LINUX_ESRCH; break; }
        uint64_t head = t->robust_list_head, len = 24;
        if (guest_memory_access_prefix(engine.memory, (GuestAddress){call.args[1]}, 8, GUEST_WRITE) != 8 ||
            guest_memory_access_prefix(engine.memory, (GuestAddress){call.args[2]}, 8, GUEST_WRITE) != 8) {
            result.value = -LINUX_EFAULT;
            break;
        }
        memcpy(guest_memory_data(engine.memory, call.args[1]), &head, 8);
        memcpy(guest_memory_data(engine.memory, call.args[2]), &len, 8);
        result.value = 0;
        break;
    }
    case 178:
        result.value = state->tid;
        break;
    case 123:
        result.value = fn_affinity(engine.memory, call.args);
        break;
    case 129: // kill
        result.value = fn_kill_locked(state, 0, (int32_t)call.args[0], 0, (int32_t)call.args[1]);
        break;
    case 130: // tkill
        result.value = fn_kill_locked(state, 1, getpid(), (int32_t)call.args[0], (int32_t)call.args[1]);
        break;
    case 131: // tgkill
        result.value = fn_kill_locked(state, 2, (int32_t)call.args[0], (int32_t)call.args[1], (int32_t)call.args[2]);
        break;
    case 132: // sigaltstack
        result.value = fn_sigaltstack_locked(state, call.args[0], call.args[1]);
        break;
    case 133: // rt_sigsuspend
        result.value = fn_sigsuspend_locked(state, call.args);
        break;
    case 135: // rt_sigprocmask
        result = linux_aarch64_syscall(engine.memory, &darwin_guest_host, &call);
        state->signal_mask = darwin_guest_signal_mask();
        break;
    case 136: { // rt_sigpending
        if (call.args[1] != sizeof(uint64_t)) { result.value = -LINUX_EINVAL; break; }
        uint64_t pend = (atomic_load_explicit(&state->thread_pending, memory_order_acquire) |
                         darwin_guest_pending_signals()) & state->signal_mask;
        if (guest_memory_access_prefix(engine.memory, (GuestAddress){call.args[0]}, sizeof(pend), GUEST_WRITE) != sizeof(pend)) {
            result.value = -LINUX_EFAULT;
            break;
        }
        memcpy(guest_memory_data(engine.memory, call.args[0]), &pend, sizeof(pend));
        result.value = 0;
        break;
    }
    case 137: // rt_sigtimedwait
        result.value = fn_sigtimedwait_locked(state, call.args);
        break;
    case 138: // rt_sigqueueinfo
        result.value = fn_rt_sigqueueinfo_locked(state, 0, (int32_t)call.args[0], 0,
                                                 (int32_t)call.args[1], call.args[2]);
        break;
    case 240: // rt_tgsigqueueinfo
        result.value = fn_rt_sigqueueinfo_locked(state, 1, (int32_t)call.args[0], (int32_t)call.args[1],
                                                 (int32_t)call.args[2], call.args[3]);
        break;
    case 139: { // rt_sigreturn
        _STRUCT_MCONTEXT64 mc;
        uint64_t x18 = 0, mask = 0;
        fn_arch_to_mcontext(arch_state, next_pc, &mc, &x18);
        if (darwin_signal_return(engine.memory, &mc, &x18, &mask)) fn_terminate_by_signal(11);
        darwin_guest_inherit_signal_mask(mask);
        state->signal_mask = darwin_guest_signal_mask();
        fn_mcontext_to_arch(&mc, x18, arch_state, &next_pc);
        result.value = (int64_t)arch_state->saved_x[0];
        break;
    }
    case 179:
        result.value = fn_sysinfo(engine.memory, call.args[0]);
        break;
    case 220: {
        if (checkpoint_fd >= 0) { result.value = -LINUX_ENOSYS; break; }
        int is_fork_like = (call.args[0] == 17 && !call.args[1]) ||
                           (call.args[0] == 0x4111 || call.args[0] == 0x4011); // musl posix_spawn vfork-clone
        if (is_fork_like) {
            if (darwin_session && (!darwin_session_saving() || engine.threads != 1)) {
                result.value = -LINUX_ENOTSUP;
                break;
            }
            result = linux_aarch64_syscall(engine.memory, &darwin_guest_host, &call);
            if (result.value == 0) {
                // Child process after fork(): macOS does not preserve MAP_JIT across fork(),
                // and any contended pthread_mutex_t carries stale parent waiter/owner state.
                // Re-initialize engine.lock, shadow tables/banks, and thread accounting cleanly.
                if (darwin_guest_process_lock_init(engine.lock))
                    fatal_guest_stop(next_pc, next_pc, SIGABRT, "cannot reset process lock after fork");
                perf_worker_fork((unsigned)getpid());
                syscall_span = (PerfSpan){0};
                perf_process_lock(engine.lock);
                engine.host_writers = host_writes ? 1 : 0;
                host_scopes = host_writes ? 1 : 0;
                blocked_scopes = 0;
                for (size_t i = 0; i < FN_TABLE_SIZE; ++i)
                    atomic_store_explicit(&shadow_table[i], NULL, memory_order_release);
                memset(page_buckets, 0, sizeof(page_buckets));
                atomic_store_explicit(&engine.banks, NULL, memory_order_release);
                engine.watch_count = 0;
                engine.patch_count = 0;
                engine.threads = 1;
                engine.thread_list = state;
                state->next_thread = NULL;
                state->host_thread = pthread_self();
                atomic_store_explicit(&state->thread_pending, 0, memory_order_release);
                state->rt_count = 0;
                atomic_store_explicit(&state->async_kick, 0, memory_order_release);
                state->tid = engine.next_tid = darwin_session_pid();
                state->session_slot = 0;
                syscall_entry_set_pid(state->tid);
                state->clear_tid = 0;
                state->robust_list_head = 0;
                if (call.args[1]) arch_state->saved_sp = call.args[1];
                stack_t alt = {.ss_sp = state->signal_stack, .ss_size = FN_SIGNAL_STACK_SIZE};
                sigaltstack(&alt, NULL);
            }
        } else {
            result.value = fn_clone_thread(state, next_pc, call.args);
        }
        break;
    }
    default:
        result = linux_aarch64_syscall(engine.memory, &darwin_guest_host, &call);
        break;
    }

    if (engine.trace)
        dprintf(engine.diagnostic_fd,
                "elfrun fixed_native syscall %llu(%#llx,%#llx,%#llx,%#llx,%#llx,%#llx) = %lld [tid=%u]\n",
                call.number, call.args[0], call.args[1], call.args[2], call.args[3],
                call.args[4], call.args[5], result.value, state->tid);

    if (host_writes) fixed_native_host_leave();

    if (engine.exec_pending) {
        engine.exec_pending = 0;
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
        state->altstack = (LinuxStackT){.ss_sp = 0, .ss_flags = LINUX_SS_DISABLE, ._pad = 0, .ss_size = 0};
        atomic_store_explicit(&state->thread_pending, 0, memory_order_release);
        state->rt_count = 0;
        uintptr_t shadow = enter_guest_pc_locked(arch_state, engine.pending_entry.value);
        perf_process_unlock(engine.lock);
        perf_end(PERF_GUEST_SYSCALL, syscall_span, call.number, 0);
        if (!shadow) fatal_guest_stop(engine.pending_entry.value, engine.pending_entry.value, SIGSEGV, "invalid exec entry PC");
        pthread_jit_write_protect_np(1);
        return shadow;
    }

    if (result.exited) {
        int status = (int)result.value;
        if (call.number == 94) {
            perf_worker_flush();
            report_stats();
            _exit(status);
        }
        if (state->robust_list_head)
            darwin_futex_exit_robust_list(engine.memory, state->robust_list_head, state->tid);
        if (state->clear_tid && writable_tid(engine.memory, state->clear_tid)) {
            publish_tid(engine.memory, state->clear_tid, 0);
            if (darwin_session) {
                uint64_t args[6] = {state->clear_tid, 1, 1};
                darwin_session_futex_io(engine.memory, args, darwin_guest_session_hooks());
            } else darwin_futex_wake(state->clear_tid, 1, 0, UINT32_MAX);
        }
        if (darwin_session) darwin_session_exit_thread(state->session_slot);
        unregister_thread_locked(state);
        if (--engine.threads == 0) {
            perf_worker_flush();
            report_stats();
            _exit(status);
        }
        perf_process_unlock(engine.lock);
        perf_worker_flush();
        pthread_exit(NULL);
    }

    int can_restart = 0;
    if (result.value == -LINUX_EINTR) {
        switch (call.number) {
        case 32: case 63: case 64: case 65: case 66: case 202: case 203:
        case 206: case 207: case 211: case 212: case 242: case 260:
            can_restart = 1;
            break;
        default:
            break;
        }
    }
    if (result.value == DARWIN_SESSION_FROZEN) {
        do {
            DarwinSessionWait wait = darwin_session_wait_record();
            session_safepoint(state, next_pc, NULL);
            result.value = darwin_session_resume_wait(engine.memory, &wait, darwin_guest_session_hooks());
        } while (result.value == DARWIN_SESSION_FROZEN);
    }
    uint64_t poll_deadline = call.number == 73 && result.value == -LINUX_EINTR && darwin_session_saving() ?
                             darwin_event_take_interrupted_poll_deadline() : 0;
    int rewind_poll = call.number == 73 && !call.args[2] && result.value == -LINUX_EINTR &&
                      darwin_session_freezing() && !fn_has_deliverable_signal_locked(state);
    if (call.args[2] && poll_deadline && result.value == -LINUX_EINTR && !fn_has_deliverable_signal_locked(state)) {
        DarwinSessionWait wait = {.kind = DARWIN_WAIT_TIMED_POLL, .deadline = poll_deadline};
        session_safepoint(state, next_pc, &wait);
        result.value = resume_timed_poll(arch_state, poll_deadline);
    }
    if (rewind_poll) {
        // Poll observes readiness without consuming it. Re-enter the original
        // syscall after the checkpoint interruption with its guest arguments.
        next_pc -= 4;
    } else arch_state->saved_x[0] = (uint64_t)result.value;
    session_safepoint(state, next_pc, NULL);
    fn_deliver_signal(state, &next_pc, can_restart, call.args[0]);
    uintptr_t shadow = enter_guest_pc_locked(arch_state, next_pc);
    perf_process_unlock(engine.lock);
    perf_end(PERF_GUEST_SYSCALL, syscall_span, call.number, call.number == 98 ? call.args[1] : 0);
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
                    uint32_t moff = aarch64_offset_bytes(&p->offsets, mid);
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

static void fn_host_signal_handler(int sig, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    uintptr_t pc = __darwin_arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
    int is_kick = (sig == SIGURG && current_thread &&
                   atomic_exchange_explicit(&current_thread->async_kick, 0, memory_order_acq_rel));
    if (darwin_session_saving() && sig == SIGUSR2) is_kick = 1;
    if (!is_kick) {
        int lsig = darwin_darwin_to_linux_sig(sig);
        if (lsig >= 1 && lsig <= 64)
            darwin_guest_record_host_signal(lsig, info ? info->si_pid : 0);
    }
    uint64_t gpc = 0;
    if (current_thread && find_shadow_guest_pc_exact(pc, &gpc)) {
        current_thread->arch.trap_arg = gpc;
        __darwin_arm_thread_state64_set_pc_fptr(uc->uc_mcontext->__ss,
                                                (void (*)(void))aarch64_shadow_async_signal_trampoline);
    }
}

static uint64_t host_to_guest_fault_addr(uintptr_t host_addr) {
    if (host_addr >= engine.reservation && host_addr < engine.reservation + engine.reservation_size)
        return (uint64_t)(host_addr - engine.fixed_bias);
    return (uint64_t)host_addr;
}

static void fn_signal_handler(int sig, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    _STRUCT_ARM_THREAD_STATE64 *ss = &uc->uc_mcontext->__ss;
    uintptr_t pc = __darwin_arm_thread_state64_get_pc(*ss);
    uintptr_t raw_addr = (uintptr_t)info->si_addr;
    unsigned esr = uc->uc_mcontext->__es.__esr;
    unsigned ec = esr >> 26;
    uint64_t guest_addr = host_to_guest_fault_addr(raw_addr);
    uint64_t guest_pc = pc;
    int in_shadow = find_shadow_guest_pc(pc, &guest_pc);

    unsigned fault_class = esr & 0x3c;
    if (current_thread && in_shadow && engine.memory->prepare_access &&
        (sig == SIGSEGV || sig == SIGBUS) && ec == 0x24 && (fault_class == 0x04 || fault_class == 0x0c)) {
        unsigned access = esr & 0x40 ? GUEST_WRITE : GUEST_READ;
        int retry = current_thread->pager_fault_pc != pc || current_thread->pager_fault_address != guest_addr;
        pthread_mutex_lock(engine.lock);
        int result = darwin_checkpoint_fault(guest_addr, access, retry);
        pthread_mutex_unlock(engine.lock);
        if (result > 0) {
            current_thread->pager_fault_pc = pc;
            current_thread->pager_fault_address = guest_addr;
            return;
        }
    }

    if ((sig == SIGSEGV || sig == SIGBUS) && ec == 0x24 && (esr & 0x40) && (esr & 0x3c) == 0x0c) {
        pthread_mutex_lock(engine.lock);
        int handled = handle_write_watch_fault(guest_addr);
        pthread_mutex_unlock(engine.lock);
        if (handled) return;
    }

    int linux_sig = darwin_darwin_to_linux_sig(sig);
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
        if (perm_denied || !matched) linux_sig = 11; // Linux SIGSEGV
    }
    if (current_thread && in_shadow && darwin_guest_get_sigaction(linux_sig).handler > 1) {
        darwin_guest_record_host_signal(linux_sig, getpid());
        current_thread->arch.trap_arg = guest_pc;
        __darwin_arm_thread_state64_set_pc_fptr(uc->uc_mcontext->__ss,
                                                (void (*)(void))aarch64_shadow_async_signal_trampoline);
        return;
    }
    dprintf(engine.diagnostic_fd,
            "elfrun: translated ARM64 stopped at %#llx (address %#llx): signal %d host_pc=%#lx esr=%#x\n",
            (unsigned long long)guest_pc, (unsigned long long)guest_addr, sig, (unsigned long)pc, esr);
    fn_terminate_by_signal(linux_sig);
}

static void apply_session_thread(DarwinThread *st, const DarwinSessionThread *record, unsigned slot) {
    import_registers(&st->arch, &record->registers);
    st->start_pc = record->registers.pc;
    st->tid = record->tid;
    st->signal_mask = record->signal_mask;
    st->clear_tid = record->clear_tid;
    st->robust_list_head = record->robust_list;
    st->session_slot = slot;
    st->session_wait = record->wait;
    st->session_restoring = 1;
}

static int run(GuestMemory *memory, GuestAddress sp, GuestAddress entry, pthread_mutex_t *lock,
               int diagnostic_fd, int trace, const DarwinCheckpointState *restored,
               const DarwinSessionThread *session_threads, unsigned session_count) {
    engine.memory = memory;
    engine.lock = lock;
    engine.diagnostic_fd = diagnostic_fd;
    checkpoint_pager_stats_enabled = session_count && getenv(WORKER_SESSION_PAGER_STATS_ENV) != NULL;
    engine.trace = trace;
    engine.next_tid = darwin_session_pid();
    syscall_entry_set_pid(engine.next_tid);
    engine.threads = 1;
    engine.active = 1;
    const char *watch_env = getenv("ELFRUN_CODE_WRITE_WATCH");
    engine.watch_enabled = !watch_env || strcmp(watch_env, "0") != 0;

    DarwinThread *main_thread = NULL;
    if (allocate_thread_state(&main_thread)) {
        dprintf(diagnostic_fd, "elfrun: cannot allocate fixed_native thread state\n");
        return 125;
    }
    current_thread = main_thread;
    main_thread->host_thread = pthread_self();
    main_thread->tid = engine.next_tid;
    main_thread->arch.saved_sp = sp.value;
    main_thread->signal_mask = darwin_guest_signal_mask();
    if (restored) {
        import_registers(&main_thread->arch, &restored->registers);
        main_thread->signal_mask = restored->signal_mask;
    }
    engine.thread_list = main_thread;

    stack_t alt = {.ss_sp = main_thread->signal_stack, .ss_size = FN_SIGNAL_STACK_SIZE};
    if (sigaltstack(&alt, NULL)) return 125;
    struct sigaction sa = {.sa_sigaction = fn_signal_handler, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&sa.sa_mask);
    const int fault_sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGTRAP};
    for (size_t i = 0; i < sizeof(fault_sigs) / sizeof(fault_sigs[0]); ++i)
        if (sigaction(fault_sigs[i], &sa, NULL)) return 125;

    struct sigaction hsa = {.sa_sigaction = fn_host_signal_handler, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&hsa.sa_mask);
    const int async_sigs[] = {
        SIGHUP, SIGINT, SIGQUIT, SIGABRT, SIGUSR1, SIGUSR2, SIGPIPE, SIGALRM,
        SIGTERM, SIGURG, SIGVTALRM, SIGPROF, SIGXCPU, SIGXFSZ, SIGSYS,
    };
    for (size_t i = 0; i < sizeof(async_sigs) / sizeof(async_sigs[0]); ++i)
        (void)sigaction(async_sigs[i], &hsa, NULL);
    // SIGCHLD and SIGWINCH are default-ignored on Linux and must not spuriously interrupt syscalls with EINTR.
    struct sigaction hsa_restart = {.sa_sigaction = fn_host_signal_handler,
                                    .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART};
    sigemptyset(&hsa_restart.sa_mask);
    (void)sigaction(SIGCHLD, &hsa_restart, NULL);
    (void)sigaction(SIGWINCH, &hsa_restart, NULL);

    perf_process_lock(lock);
    if (session_count) {
        apply_session_thread(main_thread, &session_threads[0], 0);
        for (unsigned i = 1; i < session_count; ++i) {
            DarwinThread *child;
            int error = allocate_thread_state(&child);
            if (!error) {
                apply_session_thread(child, &session_threads[i], i);
                error = pthread_create(&child->host_thread, NULL, fn_thread_start, child);
                if (!error) {
                    register_thread_locked(child);
                    pthread_detach(child->host_thread);
                    ++engine.threads;
                }
            }
            if (error) {
                darwin_session_fail(error);
                perf_process_unlock(lock);
                return 125;
            }
        }
        if (enter_restored_wait(main_thread)) {
            perf_process_unlock(lock);
            return 125;
        }
    }
    uintptr_t shadow_entry = enter_guest_pc_locked(&main_thread->arch, entry.value);
    perf_process_unlock(lock);
    if (!shadow_entry) {
        dprintf(diagnostic_fd, "elfrun: cannot translate entry point %#llx\n", (unsigned long long)entry.value);
        return 125;
    }
    pthread_jit_write_protect_np(1);
    aarch64_shadow_enter_asm(&main_thread->arch, shadow_entry);
}

int fixed_native_run(GuestMemory *memory, GuestAddress sp, GuestAddress entry,
                     pthread_mutex_t *lock, int diagnostic_fd, int trace) {
    return run(memory, sp, entry, lock, diagnostic_fd, trace, NULL, NULL, 0);
}

int fixed_native_restore(GuestMemory *memory, pthread_mutex_t *lock, int diagnostic_fd, int trace) {
    DarwinCheckpointState state;
    int error = darwin_checkpoint_restore(checkpoint_fd, &checkpoint_identity, memory, &state);
    close(checkpoint_fd);
    checkpoint_fd = -1;
    if (!error) error = darwin_guest_restore_checkpoint_state(&state);
    if (error) {
        dprintf(diagnostic_fd, "elfrun: restore checkpoint: %s\n", strerror(error));
        return 125;
    }
    engine.vdso.value = state.vdso;
    return run(memory, (GuestAddress){state.registers.sp}, (GuestAddress){state.registers.pc},
               lock, diagnostic_fd, trace, &state, NULL, 0);
}


int fixed_native_restore_session(GuestMemory *memory, pthread_mutex_t *lock, int diagnostic_fd, int trace) {
    DarwinCheckpointState state;
    DarwinSessionThread threads[DARWIN_SESSION_THREADS];
    unsigned count;
    int error = darwin_session_restore_worker(memory, &state, darwin_guest_session_files(), threads, &count);
    if (!error) error = darwin_guest_restore_checkpoint_state(&state);
    if (error) {
        dprintf(diagnostic_fd, "elfrun: restore session guest %u: %s\n", darwin_session_pid(), strerror(error));
        darwin_session_fail(error);
        return 125;
    }
    engine.vdso.value = state.vdso;
    return run(memory, (GuestAddress){threads[0].registers.sp}, (GuestAddress){threads[0].registers.pc},
               lock, diagnostic_fd, trace, NULL, threads, count);
}

uint64_t fixed_native_hwcap(void) { return fn_hwcap; }
