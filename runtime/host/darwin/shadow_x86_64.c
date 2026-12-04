#include "shadow_x86_64.h"

#include <cpuid.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "abi/guest_abi.h"
#include "arch/x86_64/shadow_abi.h"
#include "core/errno_map.h"
#include "engine/shadow/x86_64_internal.h"

typedef struct {
    unsigned char *execution;
    unsigned char *writable;
    size_t size;
} CodeBank;

static CodeBank banks[X86_MAX_BANKS];
static pthread_key_t state_key;
static X86ThreadState state;
static sigjmp_buf xsave_probe_return;
static GuestHostCpu darwin_cpu;

static void xsave_probe_fault(int signal) {
    (void)signal;
    siglongjmp(xsave_probe_return, 1);
}

static uint32_t probe_xsave(void) {
    struct sigaction action = {.sa_handler = xsave_probe_fault}, previous;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGILL, &action, &previous)) return 0;
    volatile uint32_t enabled = 0;
    if (!sigsetjmp(xsave_probe_return, 1)) {
        uint32_t low, high;
        _Alignas(64) unsigned char area[X86_XSAVE_BYTES] = {0};
        __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
        uint32_t mask = low & 7u; // x87, SSE, AVX
        if ((mask & 3u) == 3u) {
            __asm__ volatile("xsave64 %0" : "+m"(area) : "a"(mask), "d"(0) : "memory");
            __asm__ volatile("xrstor64 %0" :: "m"(area), "a"(mask), "d"(0) : "memory");
            enabled = mask;
        }
    }
    sigaction(SIGILL, &previous, NULL);
    return enabled;
}

static int check_rosetta_xstate(void) {
    guest_host_cpu_probe(&darwin_cpu);
    if (darwin_cpu.xstate.features) return 0;
    int translated = 0;
    size_t size = sizeof(translated);
    if (sysctlbyname("sysctl.proc_translated", &translated, &size, NULL, 0) || translated != 1) return 0;

    // Darwin Rosetta can implement XGETBV and XSAVE while hiding OSXSAVE in leaf 1.
    // This describes the engine's save area, independently of the advertised guest CPU.
    unsigned a, b, c, d;
    unsigned mask = probe_xsave();
    if (!mask) return 0;
    GuestX86Xstate *area = &darwin_cpu.xstate;
    area->features = mask;
    area->size = GUEST_X86_XSTATE_LEGACY + GUEST_X86_XSTATE_HEADER;
    if (mask & 4u) {
        __cpuid_count(0xd, 2, a, b, c, d);
        if (!a || b < area->size || b > X86_XSAVE_BYTES || a > X86_XSAVE_BYTES - b) return 0;
        area->offset[2] = b;
        area->bytes[2] = a;
        area->size = b + a;
    }
    guest_host_cpu_adopt(&darwin_cpu);
    return 1;
}

static CodeBank *bank_for(void *address) {
    for (size_t i = 0; i < X86_MAX_BANKS; ++i) {
        CodeBank *bank = &banks[i];
        if (bank->execution && (uintptr_t)address - (uintptr_t)bank->execution < bank->size)
            return bank;
    }
    abort();
}

static void *allocate_code(uintptr_t address, size_t size) {
    CodeBank *bank = banks;
    while (bank < banks + X86_MAX_BANKS && bank->execution) ++bank;
    if (bank == banks + X86_MAX_BANKS) return NULL;

    // Reserve without overwriting an existing mapping, then install the alias over our reservation.
    mach_port_t task = mach_task_self();
    mach_vm_address_t execution = address;
    if (mach_vm_allocate(task, &execution, size, address ? VM_FLAGS_FIXED : VM_FLAGS_ANYWHERE))
        return NULL;
    void *writable = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (writable == MAP_FAILED) {
        mach_vm_deallocate(task, execution, size);
        return NULL;
    }
    vm_prot_t current, maximum;
    if (mach_vm_remap(task, &execution, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, task,
                      (uintptr_t)writable, FALSE, &current, &maximum, VM_INHERIT_NONE) ||
        mprotect((void *)(uintptr_t)execution, size, PROT_NONE)) {
        mach_vm_deallocate(task, execution, size);
        munmap(writable, size);
        return NULL;
    }
    *bank = (CodeBank){(unsigned char *)(uintptr_t)execution, writable, size};
    return bank->execution;
}

static int commit_code(void *address, size_t size, int cells) {
    return mprotect(address, size, PROT_READ | (cells ? PROT_WRITE : PROT_EXEC));
}

static unsigned char *writable_code(void *address, size_t size) {
    (void)size;
    CodeBank *bank = bank_for(address);
    return bank->writable + ((unsigned char *)address - bank->execution);
}

static void release_code(void *address, size_t size) {
    CodeBank *bank = bank_for(address);
    munmap(bank->writable, size);
    munmap(address, size);
    *bank = (CodeBank){0};
}

static void refresh_code(void *address, size_t size) {
    // Rosetta keeps its translation of an executable view across writes through an alias.
    if (mprotect(address, size, PROT_READ) || mprotect(address, size, PROT_READ | PROT_EXEC))
        abort();
}

static void *allocate_tables(size_t size) {
    void *tables = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return tables == MAP_FAILED ? NULL : tables;
}

static void clear_tables(void *address, size_t size) {
    if (mmap(address, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED)
        abort();
}

static int protect_page(uint64_t page, int writable) {
    return mprotect((void *)(uintptr_t)page, guest_abi_x86_64.page_size,
                    PROT_READ | (writable ? PROT_WRITE : 0));
}

static _Noreturn void fault(uint64_t rip, X86ShadowFault kind) {
    int signal = kind == X86_SHADOW_FAULT_ILLEGAL ? SIGILL : SIGSEGV;
    fprintf(stderr, "elfrun: x86_64 guest fault (%s) at 0x%llx\n",
            kind == X86_SHADOW_FAULT_INTERNAL ? "translation failed" : kind == X86_SHADOW_FAULT_ILLEGAL
                ? "illegal instruction" : "invalid execution address", (unsigned long long)rip);
    _exit(kind == X86_SHADOW_FAULT_INTERNAL ? 126 : 128 + signal);
}

static int random_bytes(void *buffer, size_t size) {
    arc4random_buf(buffer, size);
    return 0;
}

const char *darwin_x86_shadow_init(const GuestMemory *memory, const X86InsnPolicy *policy) {
    int plain_xsave = check_rosetta_xstate();
    if (pthread_key_create(&state_key, NULL) || state_key > INT32_MAX / sizeof(void *) ||
        pthread_setspecific(state_key, &state))
        return "cannot allocate a Darwin thread state slot";

    // Verify that the pthread slot is also visible to generated x86 instructions before entering.
    X86ThreadState *slot;
    __asm__ volatile("movq %%gs:(,%1,8),%0" : "=r"(slot) : "r"(state_key));
    if (slot != &state) return "Darwin pthread slot is unavailable through x86 GS";
    x86_darwin_state_offset = (uint32_t)(state_key * sizeof(void *));
    X86ShadowHost host = {
        .memory = memory,
        .allocate_code = allocate_code,
        .commit_code = commit_code,
        .writable_code = writable_code,
        .release_code = release_code,
        .refresh_code = refresh_code,
        .allocate_tables = allocate_tables,
        .clear_tables = clear_tables,
        .protect_page = protect_page,
        .fault = fault,
        .plain_xsave = plain_xsave,
        .policy = *policy,
        .insn = {.random = random_bytes},
        .trace = getenv("ELFRUN_SHADOW_TRACE") != NULL,
    };
    return x86_shadow_init(&host) ? "cannot start the x86_64 shadow engine" : NULL;
}

const char *darwin_x86_shadow_enter(uint64_t rip, uint64_t rsp) {
    const size_t size = 1 << 20;
    unsigned char *stack = allocate_tables(size);
    if (!stack || mprotect(stack, guest_abi_x86_64.page_size, PROT_NONE))
        return "cannot allocate the x86_64 dispatch stack";
    x86_shadow_thread_init(&state, stack + size, rip, rsp);
    x86_64_shadow_enter_asm(&state, x86_shadow_continue(&state));
}

int64_t darwin_x86_arch_prctl(const GuestMemory *memory, uint64_t request, uint64_t argument) {
    switch (request) {
    case 0x1002: // ARCH_SET_FS
        if (argument >= (UINT64_C(1) << 47)) return -LINUX_EPERM;
        state.fs_base = argument;
        return 0;
    case 0x1003: // ARCH_GET_FS
        return guest_copy_out(memory, argument, &state.fs_base, sizeof(state.fs_base));
    default:
        return -LINUX_EINVAL;
    }
}
