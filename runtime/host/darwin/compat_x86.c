#include "core/util/debug_options.h"
#include "core/event/kernel_lock.h"
#include "core/guest.h"
#include "core/mm/mm.h"
#include "core/task/task.h"
#include "core/util/debug_options.h"
#include "engine/shadow/x86_64_internal.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <unicorn/unicorn.h>
#include <unicorn/x86.h>

enum { PAGE_BYTES = 4096, GDT_ENTRIES = 15, SLICE_BLOCKS = 1024 };
static const uint64_t gdt_address = UINT64_C(0xfffff000);
static const uint64_t bootstrap_address = UINT64_C(0xffffe000);

typedef struct {
    uc_engine *engine;
    uc_context *initial;
    uint64_t gdt[PAGE_BYTES / sizeof(uint64_t)];
    X86ShadowSignal signal;
    unsigned interrupt;
    unsigned remaining_blocks;
    int interrupted;
    uint64_t memory_epoch;
    const X86ThreadState *state; // the thread's, as it runs 32-bit code (darwin_x86_run_compat)
    pid_t pid;
    unsigned long slices;
    int trace;
} CompatCpu;

static pthread_key_t cpu_key;
static pthread_once_t cpu_once = PTHREAD_ONCE_INIT;

static void checked(uc_err error, const char *operation) {
    if (!error) return;
    fprintf(stderr, "vmia: x86 compatibility CPU %s: %s\n", operation, uc_strerror(error));
    _exit(126);
}

static uint16_t selector(uc_engine *engine, int reg) {
    uint16_t value;
    checked(uc_reg_read(engine, reg, &value), "read selector");
    return value;
}

static void set_selector(uc_engine *engine, int reg, uint16_t value) {
    checked(uc_reg_write(engine, reg, &value), "write selector");
}

static int leaving_compat(uc_engine *engine) {
    return selector(engine, UC_X86_REG_CS) == X86_USER_CS;
}

static void start_block(uc_engine *engine, uint64_t address, uint32_t size, void *data) {
    (void)address;
    (void)size;
    CompatCpu *cpu = data;
    if (leaving_compat(engine) || !cpu->remaining_blocks) uc_emu_stop(engine);
    else --cpu->remaining_blocks;
}

static void interrupt(uc_engine *engine, uint32_t vector, void *data) {
    CompatCpu *cpu = data;
    cpu->interrupt = vector;
    cpu->interrupted = 1;
    uc_emu_stop(engine);
}

static const GuestRegion *mapped_region(const GuestMemory *memory, uint64_t address) {
    if (address - memory->stack.start.value < memory->stack.size) return &memory->stack;
    size_t index;
    return mm_find_region(memory, address, &index) ? guest_region_at(memory, index) : NULL;
}

static bool map_memory(uc_engine *engine, uc_mem_type type, uint64_t address, int size,
                       int64_t value, void *data) {
    (void)size;
    (void)value;
    CompatCpu *cpu = data;
    if (type == UC_MEM_FETCH_UNMAPPED && leaving_compat(engine)) return false;

    const GuestMemory *memory = x86_shadow_host(cpu->state)->memory;
    const GuestRegion *region = mapped_region(memory, address);
    unsigned required = type == UC_MEM_FETCH_UNMAPPED ? GUEST_EXEC :
                        type == UC_MEM_WRITE_UNMAPPED ? GUEST_WRITE : GUEST_READ;
    if (region && (region->permissions & required) && address < gdt_address &&
        (type == UC_MEM_FETCH_UNMAPPED || type == UC_MEM_READ_UNMAPPED ||
         type == UC_MEM_WRITE_UNMAPPED)) {
        uint64_t start = region->start.value;
        uint64_t end = start + region->size;
        if (end > gdt_address) end = gdt_address;
        // The guest's fixed-image backing can interrupt a coalesced VM region.
        if (memory->fixed_backing) {
            if (address < memory->fixed_start && end > memory->fixed_start) end = memory->fixed_start;
            if (address >= memory->fixed_start && start < memory->fixed_start) start = memory->fixed_start;
            if (address < memory->fixed_end && end > memory->fixed_end) end = memory->fixed_end;
            if (address >= memory->fixed_end && start < memory->fixed_end) start = memory->fixed_end;
        }
        // A new adjacent guest mapping can coalesce with one the CPU already mapped.
        // Fill only the uncovered interval containing the faulting address.
        uc_mem_region *mapped;
        uint32_t count;
        checked(uc_mem_regions(engine, &mapped, &count), "list guest mappings");
        for (uint32_t i = 0; i < count; ++i) {
            if (mapped[i].end < address && mapped[i].end + 1 > start) start = mapped[i].end + 1;
            if (mapped[i].begin > address && mapped[i].begin < end) end = mapped[i].begin;
        }
        uc_free(mapped);
        unsigned permissions = ((region->permissions & GUEST_READ) ? UC_PROT_READ : 0) |
                               ((region->permissions & GUEST_WRITE) ? UC_PROT_WRITE : 0) |
                               ((region->permissions & GUEST_EXEC) ? UC_PROT_EXEC : 0);
        checked(uc_mem_map_ptr(engine, start, end - start, permissions,
                              guest_memory_data(memory, start)), "map guest memory");
        return true;
    }
    cpu->signal = (X86ShadowSignal){.signal = 11, .code = region ? 2 : 1, .address = address};
    return false;
}

static uint64_t descriptor(uint32_t base, uint32_t limit, unsigned access, unsigned flags) {
    return (limit & UINT64_C(0xffff)) | ((base & UINT64_C(0xffffff)) << 16) |
           ((uint64_t)access << 40) | ((limit & UINT64_C(0xf0000)) << 32) |
           ((uint64_t)flags << 52) | ((base & UINT64_C(0xff000000)) << 32);
}

static void write_gdt(CompatCpu *cpu, const X86ThreadState *state) {
    uint64_t gdt[GDT_ENTRIES] = {0, UINT64_C(0x00cf9b000000ffff), UINT64_C(0x00cf93000000ffff)};
    gdt[X86_USER32_CS >> 3] = UINT64_C(0x00cffb000000ffff);
    gdt[X86_USER_DS >> 3] = UINT64_C(0x00cff3000000ffff);
    // Unicorn receives the far branch in its compatibility CPU. The next block runs through
    // the x86-64 shadow engine, before Unicorn executes an instruction from this selector.
    gdt[X86_USER_CS >> 3] = gdt[X86_USER32_CS >> 3];
    if (state) {
        for (size_t i = 0; i < 3; ++i) {
            const uint32_t *tls = state->compat_tls[i];
            if (tls[2]) {
                unsigned flags = 4u | (tls[2] & 0x10u ? 8u : 0) | (tls[2] & 0x40u ? 1u : 0);
                gdt[X86_TLS_FIRST + i] = descriptor(tls[0], tls[1], tls[2] & 8u ? 0xf1u : 0xf3u, flags);
            }
        }
    }
    // Guest writes stay disabled. Updating the backing directly avoids two address-space
    // rebuilds that uc_mem_write performs when writing through a read-only mapping.
    memcpy(cpu->gdt, gdt, sizeof(gdt));
}

static void free_cpu(void *data) {
    CompatCpu *cpu = data;
    uc_context_free(cpu->initial);
    uc_close(cpu->engine);
    free(cpu);
}

static void init_key(void) {
    if (pthread_key_create(&cpu_key, free_cpu)) _exit(126);
}

static CompatCpu *thread_cpu(void) {
    if (pthread_once(&cpu_once, init_key)) _exit(126);
    CompatCpu *cpu = pthread_getspecific(cpu_key);
    if (cpu) return cpu;
    cpu = calloc(1, sizeof(*cpu));
    if (!cpu || pthread_setspecific(cpu_key, cpu)) _exit(126);
    checked(uc_open(UC_ARCH_X86, UC_MODE_32, &cpu->engine), "initialize");
    cpu->trace = debug_option("compat-trace") != NULL;
    uc_engine *engine = cpu->engine;
    checked(uc_mem_map_ptr(engine, gdt_address, PAGE_BYTES, UC_PROT_READ, cpu->gdt), "map guest GDT");
    write_gdt(cpu, NULL);
    uc_x86_mmr gdt = {.base = gdt_address, .limit = GDT_ENTRIES * 8 - 1};
    checked(uc_reg_write(engine, UC_X86_REG_GDTR, &gdt), "set guest GDTR");

    // Start at CPL 3 so the emulated program cannot modify its descriptor table or CPU mode.
    const uint8_t iret = 0xcf;
    uint32_t sp = bootstrap_address + 128;
    const uint32_t frame[] = {(uint32_t)bootstrap_address, X86_USER32_CS, 0x202, sp, X86_USER_DS};
    checked(uc_mem_map(engine, bootstrap_address, PAGE_BYTES, UC_PROT_READ | UC_PROT_EXEC), "map CPU bootstrap");
    checked(uc_mem_write(engine, bootstrap_address, &iret, sizeof(iret)), "write CPU bootstrap");
    checked(uc_mem_write(engine, sp, frame, sizeof(frame)), "write CPU bootstrap stack");
    set_selector(engine, UC_X86_REG_CS, 8);
    set_selector(engine, UC_X86_REG_SS, 16);
    checked(uc_reg_write(engine, UC_X86_REG_ESP, &sp), "set CPU bootstrap stack");
    checked(uc_emu_start(engine, bootstrap_address, 0, 0, 1), "enter guest privilege level");
    set_selector(engine, UC_X86_REG_DS, X86_USER_DS);
    set_selector(engine, UC_X86_REG_ES, X86_USER_DS);
    checked(uc_mem_unmap(engine, bootstrap_address, PAGE_BYTES), "unmap CPU bootstrap");
    checked(uc_context_alloc(engine, &cpu->initial), "allocate CPU context");
    checked(uc_context_save(engine, cpu->initial), "save initial CPU context");

    uc_hook hook;
    checked(uc_hook_add(engine, &hook, UC_HOOK_MEM_INVALID, map_memory, cpu, 1, 0), "install memory hook");
    checked(uc_hook_add(engine, &hook, UC_HOOK_BLOCK, start_block, cpu, 1, 0), "install far branch hook");
    checked(uc_hook_add(engine, &hook, UC_HOOK_INTR, interrupt, cpu, 1, 0), "install interrupt hook");
    return cpu;
}

static void refresh_mappings(CompatCpu *cpu) {
    uc_engine *engine = cpu->engine;
    pid_t pid = getpid();
    int forked = pid != cpu->pid;
    cpu->pid = pid;
    X86CompatMappingChange changes[X86_COMPAT_MAPPING_HISTORY];
    size_t change_count = x86_shadow_compat_mapping_changes(cpu->state->engine, &cpu->memory_epoch, changes);
    const GuestMemory *memory = x86_shadow_host(cpu->state)->memory;
    uc_mem_region *regions;
    uint32_t count;
    checked(uc_mem_regions(engine, &regions, &count), "list guest mappings");
    for (uint32_t i = 0; i < count; ++i) {
        uc_mem_region region = regions[i];
        if (region.begin == gdt_address) continue;
        int changed = forked;
        for (size_t j = 0; !changed && j < change_count; ++j)
            changed = region.begin < changes[j].end && region.end >= changes[j].start;
        if (changed) {
            checked(uc_mem_unmap(engine, region.begin, region.end - region.begin + 1), "unmap guest memory");
        } else if (region.perms & UC_PROT_EXEC) {
            const GuestRegion *mapped = mapped_region(memory, region.begin);
            if (!mapped || (mapped->permissions & (GUEST_WRITE | GUEST_SHARED)))
                checked(uc_ctl_remove_cache(engine, region.begin, region.end + 1), "invalidate mutable code");
        }
    }
    uc_free(regions);
}

// FXSAVE keeps ST registers in stack order and the abridged tag in physical order.
static void load_fpu(uc_engine *engine, X86ThreadState *state) {
    const unsigned char *area = x86_xsave_area(state);
    uint64_t present;
    memcpy(&present, area + 512, sizeof(present));
    uint16_t control = 0x37f, status = 0, tags = 0xffff;
    if (present & 1) {
        memcpy(&control, area, sizeof(control));
        memcpy(&status, area + 2, sizeof(status));
        for (unsigned i = 0; i < 8; ++i) {
            unsigned physical = (i + (status >> 11)) & 7;
            checked(uc_reg_write(engine, UC_X86_REG_FP0 + physical, area + 32 + 16 * i), "load x87 register");
            if (area[4] & (1u << physical)) tags &= ~(3u << (2 * physical));
        }
    }
    checked(uc_reg_write(engine, UC_X86_REG_FPCW, &control), "load x87 control word");
    checked(uc_reg_write(engine, UC_X86_REG_FPSW, &status), "load x87 status word");
    checked(uc_reg_write(engine, UC_X86_REG_FPTAG, &tags), "load x87 tags");
    uint32_t mxcsr = 0x1f80;
    memcpy(&mxcsr, area + 24, sizeof(mxcsr));
    checked(uc_reg_write(engine, UC_X86_REG_MXCSR, &mxcsr), "load MXCSR");
    if (present & 2)
        for (unsigned i = 0; i < 8; ++i)
            checked(uc_reg_write(engine, UC_X86_REG_XMM0 + i, area + 160 + 16 * i), "load XMM register");
}

static void save_fpu(uc_engine *engine, X86ThreadState *state) {
    unsigned char *area = x86_xsave_area(state);
    uint64_t present;
    memcpy(&present, area + 512, sizeof(present));
    if (!(present & 2)) memset(area + 160, 0, 256);
    uint16_t status, tags;
    checked(uc_reg_read(engine, UC_X86_REG_FPCW, area), "save x87 control word");
    checked(uc_reg_read(engine, UC_X86_REG_FPSW, &status), "save x87 status word");
    checked(uc_reg_read(engine, UC_X86_REG_FPTAG, &tags), "save x87 tags");
    memcpy(area + 2, &status, sizeof(status));
    area[4] = 0;
    memset(area + 6, 0, 18); // The compatibility CPU API does not expose the last x87 instruction.
    checked(uc_reg_read(engine, UC_X86_REG_MXCSR, area + 24), "save MXCSR");
    for (unsigned i = 0; i < 8; ++i) {
        unsigned physical = (i + (status >> 11)) & 7;
        if ((tags >> (2 * physical) & 3u) != 3) area[4] |= 1u << physical;
        checked(uc_reg_read(engine, UC_X86_REG_FP0 + physical, area + 32 + 16 * i), "save x87 register");
        checked(uc_reg_read(engine, UC_X86_REG_XMM0 + i, area + 160 + 16 * i), "save XMM register");
    }
    present |= 3;
    memcpy(area + 512, &present, sizeof(present));
}

void darwin_x86_run_compat(X86ThreadState *state) {
    CompatCpu *cpu = thread_cpu();
    uc_engine *engine = cpu->engine;
    cpu->state = state;
    cpu->signal = (X86ShadowSignal){0};
    cpu->interrupted = 0;
    checked(uc_context_restore(engine, cpu->initial), "reset CPU context");
    write_gdt(cpu, state);
    static const int registers[] = {
        UC_X86_REG_EAX, UC_X86_REG_ECX, UC_X86_REG_EDX, UC_X86_REG_EBX,
        UC_X86_REG_ESP, UC_X86_REG_EBP, UC_X86_REG_ESI, UC_X86_REG_EDI,
    };
    static const int segments[] = {
        UC_X86_REG_ES, UC_X86_REG_CS, UC_X86_REG_SS,
        UC_X86_REG_DS, UC_X86_REG_FS, UC_X86_REG_GS,
    };
    for (size_t i = 0; i < 8; ++i) {
        uint32_t value = (uint32_t)(&state->saved_rax)[i];
        checked(uc_reg_write(engine, registers[i], &value), "load general register");
    }
    for (size_t i = 0; i < 6; ++i) {
        uint16_t value = state->segment_selectors[i];
        if (!value && (i == 0 || i == 3)) value = X86_USER_DS;
        if (i == 1 || i == 2) continue;
        set_selector(engine, segments[i], value);
    }
    uint32_t flags = (uint32_t)state->saved_rflags & ~0x100u;
    checked(uc_reg_write(engine, UC_X86_REG_EFLAGS, &flags), "load EFLAGS");
    load_fpu(engine, state);
    KernelTask *task = kernel_current;
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    refresh_mappings(cpu);
    uint32_t start = (uint32_t)state->saved_rip;
    // The block hook also bounds a slice, without adding a hook to each guest instruction.
    cpu->remaining_blocks = SLICE_BLOCKS;
    uc_err result = uc_emu_start(engine, start, 0, 0, 0);
    kernel_lock_release(task);

    for (size_t i = 0; i < 8; ++i) {
        uint32_t value;
        checked(uc_reg_read(engine, registers[i], &value), "save general register");
        (&state->saved_rax)[i] = value;
    }
    for (size_t i = 0; i < 6; ++i) state->segment_selectors[i] = selector(engine, segments[i]);
    uint32_t pc;
    checked(uc_reg_read(engine, UC_X86_REG_EIP, &pc), "save EIP");
    checked(uc_reg_read(engine, UC_X86_REG_EFLAGS, &flags), "save EFLAGS");
    save_fpu(engine, state);
    state->saved_rip = pc;
    state->saved_rflags = flags;
    if (cpu->trace) {
        unsigned long slice = ++cpu->slices;
        if (slice <= 32 || slice % 1024 == 0)
            fprintf(stderr, "vmia: x86 compatibility slice %lu pc %#x -> %#x cs %#x eax %#x "
                    "interrupt %d result %s address %#llx\n", slice, start, pc, state->segment_selectors[1],
                    (unsigned)state->saved_rax, cpu->interrupted ? (int)cpu->interrupt : -1,
                    uc_strerror(result), (unsigned long long)cpu->signal.address);
    }
    if (state->segment_selectors[1] == X86_USER_CS) return;
    if (cpu->interrupted && cpu->interrupt == 0x80) {
        state->saved_rax = (uint32_t)x86_shadow_compat_syscall(state);
        return;
    }
    if (cpu->interrupted) {
        cpu->signal = (X86ShadowSignal){.signal = 11, .code = 0x80};
        if (cpu->interrupt == 0) cpu->signal = (X86ShadowSignal){.signal = 8, .code = 1, .address = pc};
        if (cpu->interrupt == 3) cpu->signal = (X86ShadowSignal){.signal = 5, .code = 1, .address = pc};
        if (cpu->interrupt == 6) cpu->signal = (X86ShadowSignal){.signal = 4, .code = 2, .address = pc};
    } else if (result == UC_ERR_INSN_INVALID) {
        cpu->signal = (X86ShadowSignal){.signal = 4, .code = 2, .address = pc};
    } else if (result && !cpu->signal.signal) {
        cpu->signal = (X86ShadowSignal){.signal = 11, .code = 0x80};
    }
    if (cpu->signal.signal) x86_shadow_raise(state, cpu->signal);
}
