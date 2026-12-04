#include "fixed_elf.h"
#include "../perf/darwin/perf.h"
#include "darwin_guest.h"
#include "fixed_aot.h"
#include "guest_futex.h"
#include "process.h"

#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unicorn/unicorn.h>
#include <unistd.h>

enum { TRANSLATED_STACK_SIZE = 8 << 20, BLOCKS_PER_SLICE = 2048 };
#ifndef UC_ELFRUN_BLOCK_BUDGET
enum { MAX_ENTRY_HOOKS = 16 };
enum { AOT_ENTRY_INDEX_BITS = 11, AOT_ENTRY_INDEX_WORDS = (1 << AOT_ENTRY_INDEX_BITS) / 64 };
#endif
// Cortex-A57 features in Unicorn's AArch64 backend. Cryptographic libraries
// select instructions using Linux AT_HWCAP rather than the host CPU.
static const uint64_t translated_hwcap = (UINT64_C(1) << 0) | (UINT64_C(1) << 1) |
    (UINT64_C(1) << 3) | (UINT64_C(1) << 4) | (UINT64_C(1) << 5) |
    (UINT64_C(1) << 6) | (UINT64_C(1) << 7);
static const uint64_t fixed_limit = UINT64_C(1) << 32;

static int host_permissions(unsigned guest) {
    return (guest & (GUEST_READ | GUEST_EXEC) ? PROT_READ : 0) |
           (guest & GUEST_WRITE ? PROT_WRITE : 0);
}

static void copy_segment(void *destination, const void *source, size_t size, size_t page) {
    // Copy aligned pages from the in-memory ELF snapshot. The trailing partial
    // page uses memcpy so bytes outside the segment stay zero-filled.
    size_t complete = size & ~(page - 1);
    if (size >= (1 << 20) && !(((uintptr_t)destination | (uintptr_t)source) & (page - 1)) &&
        mach_vm_copy(mach_task_self(), (uintptr_t)source, complete, (uintptr_t)destination) == KERN_SUCCESS) {
        destination = (unsigned char *)destination + complete;
        source = (const unsigned char *)source + complete;
        size -= complete;
    }
    memcpy(destination, source, size);
}

static const char *load_segments(const ElfImage *image, const unsigned char *bytes, size_t page,
                                 GuestRegion *regions, uint64_t *bias, unsigned char **backing) {
    uint64_t mask = page - 1;
    uint64_t bottom = UINT64_MAX, top = 0;
    for (size_t index = 0; index < image->region_count; ++index) {
        GuestRegion segment = image->regions[index];
        uint64_t end = segment.start.value + segment.size;
        if (end > UINT64_MAX - mask) return "ELF segment page range overflows";
        uint64_t start = segment.start.value & ~mask;
        end = (end + mask) & ~mask;
        if (index && top > start) return "ELF segments overlap at worker page granularity";
        if (start < bottom) bottom = start;
        top = end;
        regions[index] = (GuestRegion){.start = {start}, .size = end - start, .permissions = segment.permissions};
    }
    if (top <= bottom || (image->fixed && top > fixed_limit))
        return "unsupported fixed ELF address range";
    unsigned char *storage = mmap(NULL, top - bottom, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (storage == MAP_FAILED) return "cannot reserve ELF backing";
    if (!image->fixed && (uintptr_t)storage < bottom) {
        munmap(storage, top - bottom);
        return "interpreter image cannot be placed at a usable address";
    }
    uint64_t load_bias = image->fixed ? 0 : (uintptr_t)storage - bottom;
    for (size_t index = 0; index < image->region_count; ++index) {
        GuestRegion *region = &regions[index];
        uint64_t delta = image->regions[index].start.value - region->start.value;
        const struct ElfFileSegment *file = &image->file_segments[index];
        unsigned char *page_bytes = storage + (region->start.value - bottom);
        if (mprotect(page_bytes, region->size, PROT_READ | PROT_WRITE)) goto fail;
        if (file->size) {
            // Linux exposes the leading bytes of a file-backed partial page.
            if (file->offset >= delta && (file->offset & mask) == delta)
                copy_segment(page_bytes, bytes + (file->offset - delta), file->size + delta, page);
            else
                copy_segment(page_bytes + delta, bytes + file->offset, file->size, page);
        }
        if (mprotect(page_bytes, region->size, host_permissions(region->permissions))) goto fail;
        region->start.value += load_bias;
    }
    if (backing) *backing = storage;
    if (bias) *bias = load_bias;
    return NULL;
fail:
    munmap(storage, top - bottom);
    return "cannot install ELF segment backing";
}

static GuestMemoryView image_view;

const char *fixed_elf_install(GuestMemory *memory, const ElfImage *program, const unsigned char *program_bytes,
                              const ElfImage *interpreter, const unsigned char *interpreter_bytes,
                              const char *path, size_t argc, char **argv, size_t envc, char **envp,
                              GuestAddress *sp, GuestAddress *entry) {
    size_t count = program->region_count + interpreter->region_count;
    GuestRegion *regions = calloc(count, sizeof(*regions));
    if (!regions) return "cannot allocate ELF region table";
    uint64_t loader_bias = 0;
    unsigned char *program_storage;
    size_t page = memory->page_size;
    const char *error = load_segments(program, program_bytes, page, regions, NULL, &program_storage);
    if (error) { free(regions); return error; }
    GuestRegion last = regions[program->region_count - 1];
    image_view = (GuestMemoryView){regions[0].start.value, last.start.value + last.size, program_storage};
    memory->host_view = &image_view;
    memory->regions = regions;
    memory->region_count = count;
    memory->region_capacity = count;
    if (interpreter_bytes) {
        error = load_segments(interpreter, interpreter_bytes, page, regions + program->region_count,
                              &loader_bias, NULL);
        if (error) return error;
    }
    unsigned char *stack = mmap(NULL, page + TRANSLATED_STACK_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (stack == MAP_FAILED || mprotect(stack + page, TRANSLATED_STACK_SIZE, PROT_READ | PROT_WRITE))
        return "cannot allocate translated guest stack";
    stack += page;
    memory->stack = (GuestRegion){.start = {(uintptr_t)stack}, .size = TRANSLATED_STACK_SIZE,
                                 .permissions = GUEST_READ | GUEST_WRITE};
    unsigned char random[16];
    arc4random_buf(random, sizeof(random));
    if (guest_initial_stack(program, memory->stack, stack, page, (GuestAddress){loader_bias}, (GuestAddress){0},
                            translated_hwcap, random, path, argc, argv, envc, envp, sp))
        return "guest arguments exceed stack capacity";
    *entry = interpreter_bytes ? (GuestAddress){interpreter->entry.value + loader_bias} : program->entry;
    darwin_guest_image(image_view.start, image_view.end - image_view.start, image_view.end);
    return NULL;
}

typedef struct FixedTask FixedTask;
typedef struct {
    FixedTask *task;
    uc_context *registers;
    uint64_t signal_mask, set_tid, clear_tid;
    unsigned tid;
} FixedThread;

struct FixedTask {
    GuestMemory *memory;
    uc_engine *cpu;
    FixedAot *aot;
    uc_err aot_error;
#ifndef UC_ELFRUN_BLOCK_BUDGET
    uc_hook block_hooks[MAX_ENTRY_HOOKS];
    uint64_t aot_entry_index[AOT_ENTRY_INDEX_WORDS];
    size_t block_hook_count;
    bool slice_hook;
#endif
    pthread_mutex_t *lock;
    uint64_t fault;
    uint64_t fast_clocks;
    unsigned next_tid, threads;
    uint32_t blocks_left;
    int interrupt, diagnostic_fd, trace;
};

static GuestRegion mapped_region(const GuestMemory *memory, uint64_t address) {
    if (address >= memory->stack.start.value && address - memory->stack.start.value < memory->stack.size)
        return memory->stack;
    for (size_t index = 0; index < memory->region_count; ++index) {
        GuestRegion region = memory->regions[index];
        if (address >= region.start.value && address - region.start.value < region.size) return region;
    }
    return (GuestRegion){0};
}

static bool map_backing(uc_engine *cpu, uc_mem_type type, uint64_t address, int size, int64_t value, void *opaque) {
    (void)size;
    (void)value;
    FixedTask *state = opaque;
    state->fault = address;
    GuestRegion region = mapped_region(state->memory, address);
    unsigned need = type == UC_MEM_FETCH_UNMAPPED ? GUEST_EXEC :
                    type == UC_MEM_WRITE_UNMAPPED ? GUEST_WRITE : GUEST_READ;
    if (!(region.permissions & need)) return false;
    unsigned permissions = (region.permissions & GUEST_READ ? UC_PROT_READ : 0) |
                           (region.permissions & GUEST_WRITE ? UC_PROT_WRITE : 0) |
                           (region.permissions & GUEST_EXEC ? UC_PROT_EXEC : 0);
    unsigned char *backing = guest_memory_data(state->memory, region.start.value);
#ifdef UC_ELFRUN_DATA_STORES
    const GuestMemory *memory = state->memory;
    const GuestMemoryView *view = memory->host_view;
    bool image_data = view && region.start.value >= view->start &&
                      region.start.value < view->end && region.size <= view->end - region.start.value;
    bool private_data = image_data || (region.flags & GUEST_MAP_ANONYMOUS) ||
                        region.start.value == memory->stack.start.value;
    if (private_data && permissions == (UC_PROT_READ | UC_PROT_WRITE))
        return uc_elfrun_mem_map_data(cpu, region.start.value, region.size, backing) == UC_ERR_OK;
#endif
    return uc_mem_map_ptr(cpu, region.start.value, region.size, permissions, backing) == UC_ERR_OK;
}

static void interrupt(uc_engine *cpu, uint32_t number, void *opaque) {
    FixedTask *state = opaque;
    uint64_t pc;
    uint32_t instruction = 0;
    // The ARM64 exception hook reports PC after SVC.
    if (number == 2 && !uc_reg_read(cpu, UC_ARM64_REG_PC, &pc) && pc >= sizeof(instruction))
        uc_mem_read(cpu, pc - sizeof(instruction), &instruction, sizeof(instruction));
    if (instruction == UINT32_C(0xd4000001)) {
        GuestSyscall call = {0};
        // Clock reads neither release the process lock nor modify the CPU or
        // its mappings. Finish them in the hook and let Unicorn keep running.
        if (!uc_reg_read(cpu, UC_ARM64_REG_X8, &call.number) && call.number == 113 &&
            !uc_reg_read(cpu, UC_ARM64_REG_X0, &call.args[0]) && !uc_reg_read(cpu, UC_ARM64_REG_X1, &call.args[1])) {
            GuestSyscallResult result = linux_aarch64_syscall(state->memory, &darwin_guest_host, &call);
            if (!uc_reg_write(cpu, UC_ARM64_REG_X0, &result.value)) {
                ++state->fast_clocks;
                return;
            }
        }
    }
    state->interrupt = instruction == UINT32_C(0xd4000001) ? 1 : -1;
    uc_emu_stop(cpu);
}

#ifndef UC_ELFRUN_BLOCK_BUDGET
static unsigned aot_index_slot(uint64_t address) {
    return ((uint32_t)(address >> 2) * UINT32_C(0x9e3779b1)) >> (32 - AOT_ENTRY_INDEX_BITS);
}
#endif

static void count_block(uc_engine *cpu, uint64_t address, uint32_t size, void *opaque) {
    (void)size;
    FixedTask *task = opaque;
#ifdef UC_ELFRUN_BLOCK_BUDGET
    unsigned blocks = 0; // The engine already charges blocks it executes.
    const FixedAotLoop *loop = fixed_aot_find(task->aot, task->memory, cpu, address, &blocks);
#else
    unsigned blocks = 1;
    const FixedAotLoop *loop = NULL;
    if (task->aot) {
        unsigned slot = aot_index_slot(address);
        if (task->aot_entry_index[slot / 64] & (UINT64_C(1) << (slot % 64)))
            loop = fixed_aot_find(task->aot, task->memory, cpu, address, &blocks);
    }
#endif
    // The single-register PC write redirects Unicorn at this block boundary.
    // Until the budget expires the running thread stays in the engine.
    if (loop) task->aot_error = fixed_aot_run(task->aot, loop, task->memory, cpu, address, task->blocks_left, &blocks);
    if (task->threads > 1)
        task->blocks_left = blocks < task->blocks_left ? task->blocks_left - blocks : 0;
    if (task->aot_error || !task->blocks_left) uc_emu_stop(cpu);
}

static uc_err add_slice_hook(FixedTask *task) {
#ifdef UC_ELFRUN_BLOCK_BUDGET
    // The engine enforces its own budget at translated block boundaries.
    (void)task;
#else
    if (task->slice_hook) return UC_ERR_OK;
    // Existing TBs lack the global callback. Flush before a second guest
    // thread becomes runnable so a CPU-bound first thread must yield slices.
    uc_err error = uc_ctl_flush_tb(task->cpu);
    uc_hook hook;
    if (!error) error = uc_hook_add(task->cpu, &hook, UC_HOOK_BLOCK, count_block, task, 1, 0);
    if (error) return error;
    for (size_t i = 0; i < task->block_hook_count; ++i) uc_hook_del(task->cpu, task->block_hooks[i]);
    task->block_hook_count = 0;
    task->slice_hook = true;
#endif
    return UC_ERR_OK;
}

#ifdef UC_ELFRUN_BLOCK_BUDGET
static bool aot_entry_address(uint64_t pc, void *opaque) {
    FixedTask *task = opaque;
    return fixed_aot_has_entry(task->aot, pc);
}
#endif

static uc_err install_entry_hooks(FixedTask *task) {
#ifdef UC_ELFRUN_BLOCK_BUDGET
    if (!task->aot) return UC_ERR_OK;
    uc_err error = uc_elfrun_set_block_filter(task->cpu, aot_entry_address, task);
    if (error) return error;
    uc_hook hook;
    return uc_hook_add(task->cpu, &hook, UC_HOOK_BLOCK, count_block, task, 1, 0);
#else
    uint64_t entries[FIXED_AOT_LOOP_LIMIT];
    size_t count = fixed_aot_entries(task->aot, entries, FIXED_AOT_LOOP_LIMIT);
    for (size_t i = 0; i < count; ++i) {
        unsigned slot = aot_index_slot(entries[i]);
        task->aot_entry_index[slot / 64] |= UINT64_C(1) << (slot % 64);
    }
    if (count > MAX_ENTRY_HOOKS) return add_slice_hook(task);
    for (size_t i = 0; i < count; ++i) {
        uc_err error = uc_hook_add(task->cpu, &task->block_hooks[i], UC_HOOK_BLOCK, count_block, task,
                                   entries[i], entries[i]);
        if (error) return error;
        ++task->block_hook_count;
    }
    return UC_ERR_OK;
#endif
}

static uc_err unmap_cpu_range(uc_engine *cpu, uint64_t start, uint64_t size) {
    uc_mem_region *regions;
    uint32_t count;
    uc_err error = uc_mem_regions(cpu, &regions, &count);
    if (error) return error;
    uint64_t end = start + size;
    for (uint32_t index = 0; index < count && !error; ++index) {
        uc_mem_region region = regions[index];
        if (region.end < start || region.begin >= end) continue;
        if (region.perms & UC_PROT_EXEC)
            error = uc_ctl_remove_cache(cpu, region.begin, region.end);
        if (!error) error = uc_mem_unmap(cpu, region.begin, region.end - region.begin + 1);
    }
    uc_free(regions);
    return error;
}

static uc_err discard_cpu_code(const GuestMemory *memory, uc_engine *cpu, uint64_t start, uint64_t size) {
    // MADV_DONTNEED replaces backing at the same host VA and keeps permissions.
    // Data mappings can stay installed in Unicorn. Only executable bytes need
    // their translated instructions removed.
    uint64_t end = start + size;
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion region = memory->regions[i];
        uint64_t page_end = region.start.value + region.size;
        if ((region.permissions & GUEST_EXEC) && start < page_end && region.start.value < end)
            return uc_ctl_remove_cache(cpu, start, end);
    }
    return UC_ERR_OK;
}

static int64_t affinity(const GuestMemory *memory, const uint64_t args[6]) {
    if ((int32_t)args[0] && (int32_t)args[0] != getpid()) return -3;
    // All guest threads currently share one Unicorn execution engine. Expose
    // that capacity to libuv and other pools that size from sched_getaffinity.
    uint64_t mask = 1;
    if (args[1] < sizeof(mask)) return -22;
    if (guest_memory_prefix(memory, (GuestAddress){args[2]}, sizeof(mask), GUEST_WRITE) != sizeof(mask))
        return -14;
    memcpy(guest_memory_data(memory, args[2]), &mask, sizeof(mask));
    return sizeof(mask);
}

static int64_t memory_info(const GuestMemory *memory, uint64_t address) {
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
    return !(address & (sizeof(uint32_t) - 1)) &&
           guest_memory_prefix(memory, (GuestAddress){address}, sizeof(uint32_t), GUEST_WRITE) == sizeof(uint32_t);
}

static void publish_tid(const GuestMemory *memory, uint64_t address, uint32_t tid) {
    uint32_t *storage = guest_memory_data(memory, address);
    __atomic_store_n(storage, tid, __ATOMIC_RELEASE);
}

static void *run_thread(void *opaque);

static int64_t clone_thread(const FixedThread *parent, const uint64_t args[6]) {
    enum {
        SHARED_THREAD = 0x10f00, SYSVSEM = 0x40000, SETTLS = 0x80000, PARENT_SETTID = 0x100000,
        CHILD_CLEARTID = 0x200000, DETACHED = 0x400000, CHILD_SETTID = 0x1000000,
    };
    uint64_t flags = args[0];
    if ((flags & SHARED_THREAD) != SHARED_THREAD ||
        (flags & ~(SHARED_THREAD | SYSVSEM | SETTLS | PARENT_SETTID | CHILD_CLEARTID | DETACHED | CHILD_SETTID)))
        return -38;
    FixedTask *task = parent->task;
    const GuestMemory *memory = task->memory;
    if (args[1] < 16 || (args[1] & 15) ||
        guest_memory_prefix(memory, (GuestAddress){args[1] - 16}, 16, GUEST_WRITE) != 16 ||
        ((flags & PARENT_SETTID) && !writable_tid(memory, args[2])) ||
        ((flags & (CHILD_SETTID | CHILD_CLEARTID)) && !writable_tid(memory, args[4])))
        return -14;
    if (task->next_tid >= INT32_MAX) return -11;
    if (add_slice_hook(task)) return -12;
    FixedThread *child = calloc(1, sizeof(*child));
    if (!child) return -12;
    *child = (FixedThread){
        .task = task, .tid = ++task->next_tid, .signal_mask = darwin_guest_signal_mask(),
        .set_tid = flags & CHILD_SETTID ? args[4] : 0,
        .clear_tid = flags & CHILD_CLEARTID ? args[4] : 0,
    };
    uc_engine *cpu = task->cpu;
    uint64_t zero = 0;
    uc_err error = uc_context_alloc(cpu, &child->registers);
    if (!error) error = uc_context_save(cpu, child->registers);
    if (!error) error = uc_context_reg_write(child->registers, UC_ARM64_REG_X0, &zero);
    if (!error) error = uc_context_reg_write(child->registers, UC_ARM64_REG_SP, &args[1]);
    if (!error && (flags & SETTLS)) error = uc_context_reg_write(child->registers, UC_ARM64_REG_TPIDR_EL0, &args[3]);
    pthread_t thread;
    int spawn = error ? ENOMEM : pthread_create(&thread, NULL, run_thread, child);
    if (spawn) {
        if (child->registers) uc_context_free(child->registers);
        free(child);
        return -darwin_linux_errno(spawn);
    }
    pthread_detach(thread);
    ++task->threads;
    if (flags & PARENT_SETTID) publish_tid(memory, args[2], child->tid);
    return child->tid;
}

static GuestSyscallResult fixed_syscall(FixedThread *thread, const GuestSyscall *call) {
    GuestMemory *memory = thread->task->memory;
    switch (call->number) {
    case 96:
        thread->clear_tid = call->args[0];
        return (GuestSyscallResult){.value = thread->tid};
    case 178: return (GuestSyscallResult){.value = thread->tid};
    case 123: return (GuestSyscallResult){.value = affinity(memory, call->args)};
    case 179: return (GuestSyscallResult){.value = memory_info(memory, call->args[0])};
    case 220: return (GuestSyscallResult){.value = clone_thread(thread, call->args)};
    case 221: case 279:
        return (GuestSyscallResult){.value = -38}; // Translated exec and memfd require separate transitions.
    default: return linux_aarch64_syscall(memory, &darwin_guest_host, call);
    }
}

static void yield_task(FixedTask *task) {
    // An existing waiter gets the fair-share process lock. With no waiter the
    // running guest can continue without going through Darwin's sched_yield.
    perf_process_unlock(task->lock);
    perf_process_lock(task->lock);
}

static void fixed_report(const FixedTask *task) {
#ifdef UC_ELFRUN_HOT_TRACES
    if (getenv(WORKER_HOT_TRACES_ENV) && (task->trace || getenv("ELFRUN_SYSCALL_STATS"))) {
        uc_elfrun_trace_stats stats;
        uc_elfrun_read_trace_stats(task->cpu, &stats);
        dprintf(task->diagnostic_fd,
                "elfrun translated traces samples=%llu promotions=%llu compiled=%llu side_exits=%llu demotions=%llu\n",
                stats.samples, stats.promotions, stats.compilations, stats.side_exits, stats.demotions);
    }
#endif
#ifdef UC_ELFRUN_FORWARD_REGIONS
    if (task->trace || getenv("ELFRUN_SYSCALL_STATS"))
        dprintf(task->diagnostic_fd, "elfrun translated folded_branches=%llu\n",
                uc_elfrun_folded_branch_count(task->cpu));
#endif
#ifdef UC_ELFRUN_CODE_STATS
    if (task->trace || getenv("ELFRUN_SYSCALL_STATS")) {
        uint64_t writes, blocks;
        uc_elfrun_code_stats(task->cpu, &writes, &blocks);
        dprintf(task->diagnostic_fd, "elfrun translated RWX writes=%llu invalidated_blocks=%llu\n", writes, blocks);
    }
#endif
#ifdef UC_ELFRUN_PAIR_STATS
    if (task->trace || getenv("ELFRUN_SYSCALL_STATS")) {
        uc_elfrun_pair_stats stats;
        uc_elfrun_read_pair_stats(task->cpu, &stats);
        dprintf(task->diagnostic_fd,
                "elfrun translated GPR pairs loads=%llu stores=%llu slow_loads=%llu slow_stores=%llu\n",
                (unsigned long long)stats.emitted_loads, (unsigned long long)stats.emitted_stores,
                (unsigned long long)stats.slow_loads, (unsigned long long)stats.slow_stores);
    }
#endif
    if (!task->trace) return;
    fixed_aot_report(task->aot, task->diagnostic_fd);
    dprintf(task->diagnostic_fd, "elfrun translated fast_clocks=%llu\n", task->fast_clocks);
}

static uc_err run_slice(FixedTask *task, uint64_t *pc) {
    uc_engine *cpu = task->cpu;
    task->blocks_left = BLOCKS_PER_SLICE;
    task->aot_error = UC_ERR_OK;
    uc_err error;
#ifdef UC_ELFRUN_BLOCK_BUDGET
    if (task->threads > 1)
        error = uc_emu_start_blocks(cpu, *pc, UINT64_MAX, &task->blocks_left);
    else
#endif
        error = uc_emu_start(cpu, *pc, UINT64_MAX, 0, 0);
    uc_err read_error = uc_reg_read(cpu, UC_ARM64_REG_PC, pc);
    if (error) return error;
    return read_error ? read_error : task->aot_error;
}

static void *run_thread(void *opaque) {
    FixedThread *thread = opaque;
    FixedTask *task = thread->task;
    GuestMemory *memory = task->memory;
    uc_engine *cpu = task->cpu;
    uc_context *registers = thread->registers;
    darwin_guest_inherit_signal_mask(thread->signal_mask);
    perf_process_lock(task->lock);
    if (thread->set_tid && writable_tid(memory, thread->set_tid))
        publish_tid(memory, thread->set_tid, thread->tid);
    int status = 125, exited = 0;
    unsigned consecutive_syscalls = 0;
    uc_err error = UC_ERR_OK;
    while (!error) {
        uint64_t pc;
        error = uc_context_restore(cpu, registers);
        if (!error) error = uc_reg_read(cpu, UC_ARM64_REG_PC, &pc);
        if (error) break;
        task->interrupt = 0;
        task->fault = 0;
        // An engine is shared by the process. Run bounded slices so siblings can
        // take turns, and keep their registers outside the engine during host I/O.
        error = run_slice(task, &pc);
        if (error || task->interrupt < 0) {
            status = task->interrupt < 0 || error == UC_ERR_INSN_INVALID ? 128 + SIGILL : 128 + SIGSEGV;
            dprintf(task->diagnostic_fd, "elfrun: translated ARM64 stopped at %#llx (address %#llx): %s\n",
                    pc, task->fault, error ? uc_strerror(error) : "expected Linux SVC");
            break;
        }
        error = uc_context_save(cpu, registers);
        if (error) break;
        if (!task->interrupt) {
            consecutive_syscalls = 0;
            if (task->threads > 1) yield_task(task);
            continue;
        }
        GuestSyscall call;
        uc_reg_read(cpu, UC_ARM64_REG_X8, &call.number);
        for (int index = 0; index < 6; ++index)
            uc_reg_read(cpu, UC_ARM64_REG_X0 + index, &call.args[index]);
        GuestSyscallResult result = fixed_syscall(thread, &call);
        if (task->trace)
            dprintf(task->diagnostic_fd, "elfrun translated syscall %llu(%#llx,%#llx,%#llx,%#llx,%#llx,%#llx) = %lld [tid=%u]\n",
                    call.number, call.args[0], call.args[1], call.args[2], call.args[3],
                    call.args[4], call.args[5], result.value, thread->tid);
        if (result.exited) {
            status = (int)result.value;
            exited = 1;
            if (call.number == 94) {
                fixed_report(task);
                _exit(status);
            }
            break;
        }
        if (result.value >= 0 && (call.number == 215 || call.number == 226 ||
                                  (call.number == 222 && (call.args[3] & 0x10)) ||
                                  (call.number == 233 && call.args[2] == 4))) {
            size_t mask = memory->page_size - 1;
            uint64_t size = (call.args[1] + mask) & ~mask;
            if (size) {
                fixed_aot_invalidate(task->aot, call.args[0], size);
                error = call.number == 233 ? discard_cpu_code(memory, cpu, call.args[0], size)
                                           : unmap_cpu_range(cpu, call.args[0], size);
            }
        }
        if (!error) error = uc_context_reg_write(registers, UC_ARM64_REG_X0, &result.value);
        // A clock or nonblocking I/O loop can trap before every instruction
        // slice expires. Give siblings a turn at syscall boundaries too.
        if (!error && ++consecutive_syscalls == 8) {
            consecutive_syscalls = 0;
            if (task->threads > 1) yield_task(task);
        }
    }
    if (error && status == 125)
        dprintf(task->diagnostic_fd, "elfrun: ARM64 translation: %s\n", uc_strerror(error));
    if (!exited) {
        fixed_report(task);
        _exit(status);
    }
    if (thread->clear_tid && writable_tid(memory, thread->clear_tid)) {
        publish_tid(memory, thread->clear_tid, 0);
        darwin_futex_wake(thread->clear_tid, 1, 0, UINT32_MAX);
    }
    uc_context_free(registers);
    free(thread);
    if (--task->threads == 0) {
        fixed_report(task);
        _exit(status);
    }
    perf_process_unlock(task->lock);
    return NULL;
}

int fixed_elf_run(GuestMemory *memory, GuestAddress sp, GuestAddress entry,
                  pthread_mutex_t *lock, int diagnostic_fd, int trace) {
    FixedTask *task = calloc(1, sizeof(*task));
    FixedThread *main = calloc(1, sizeof(*main));
    if (!task || !main) { free(task); free(main); return 125; }
    *task = (FixedTask){.memory = memory, .lock = lock, .next_tid = (unsigned)getpid(),
                        .threads = 1, .diagnostic_fd = diagnostic_fd, .trace = trace};
    *main = (FixedThread){.task = task, .tid = task->next_tid, .signal_mask = darwin_guest_signal_mask()};
    uc_err error = uc_open(UC_ARCH_ARM64, UC_MODE_ARM, &task->cpu);
    uc_hook memory_hook, svc_hook;
    uc_engine *cpu = task->cpu;
    if (!error) error = uc_ctl_set_cpu_model(cpu, UC_CPU_ARM64_A57);
    if (!error && getenv("ELFRUN_FIXED_AOT")) {
        int pack = getenv(WORKER_AOT_FD_ENV) ? WORKER_AOT_FD : -1;
        task->aot = fixed_aot_compile(memory, cpu, pack);
    }
    if (getenv(WORKER_AOT_EXPORT_ENV)) {
        int failed = error || fixed_aot_write_pack(task->aot, memory, STDOUT_FILENO);
        if (failed) dprintf(diagnostic_fd, "elfrun: cannot produce AOT pack\n");
        if (cpu) uc_close(cpu);
        fixed_aot_destroy(task->aot);
        free(main);
        free(task);
        return failed ? 125 : 0;
    }
#ifdef UC_ELFRUN_FORWARD_REGIONS
    if (!error && !task->aot) error = uc_elfrun_enable_forward_regions(cpu);
#endif
#ifdef UC_ELFRUN_HOT_TRACES
    if (!error && !task->aot && getenv(WORKER_HOT_TRACES_ENV))
        error = uc_elfrun_enable_hot_traces(cpu);
#endif
    if (!error) error = install_entry_hooks(task);
    if (!error) error = uc_hook_add(cpu, &memory_hook, UC_HOOK_MEM_UNMAPPED, map_backing, task, 1, 0);
    if (!error) error = uc_hook_add(cpu, &svc_hook, UC_HOOK_INTR, interrupt, task, 1, 0);
    if (!error) error = uc_reg_write(cpu, UC_ARM64_REG_SP, &sp.value);
    if (!error) error = uc_reg_write(cpu, UC_ARM64_REG_PC, &entry.value);
    if (!error) error = uc_context_alloc(cpu, &main->registers);
    if (!error) error = uc_context_save(cpu, main->registers);
    if (error) {
        dprintf(diagnostic_fd, "elfrun: initialize ARM64 translation: %s\n", uc_strerror(error));
        if (main->registers) uc_context_free(main->registers);
        if (cpu) uc_close(cpu);
        fixed_aot_destroy(task->aot);
        free(main);
        free(task);
        return 125;
    }
    run_thread(main);
    pthread_exit(NULL);
}
