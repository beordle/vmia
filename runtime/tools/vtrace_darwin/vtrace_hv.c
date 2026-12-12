// Execute the standalone Darwin loader and syscall bridge on Apple Silicon vCPUs.
#include "vtrace.h"
#include "host/darwin/hv_aarch64_vm.h"

#include <errno.h>
#include <inttypes.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum {
    PT_COUNT = 256, PAC_BATCH = 512, MAX_RANGES = 2048, MAX_PAGES = 65536,
    DARWIN_PAC_CODE = 0x900,
    MACH_VM_ALLOCATE = -10, MACH_VM_DEALLOCATE = -12, MACH_VM_PROTECT = -14, MACH_VM_MAP = -15,
};

static HvApi hypervisor;
static const uint64_t pt_ipa = UINT64_C(0x200004000);
static uint64_t next_ipa = UINT64_C(0x400000000);
static const uint64_t va_limit = UINT64_C(1) << 47;
static const uint64_t ipa_limit = UINT64_C(1) << 40;
static const uint64_t enter_guest_pc = HV_EL1_BASE + 0x404;
static const uint64_t tlbi_pc = HV_EL1_BASE + 0x408;
static const uint64_t tlbi_return_pc = HV_EL1_BASE + 0x414;
static uint64_t *pt;
static size_t pt_used;
static pthread_rwlock_t address_space = PTHREAD_RWLOCK_INITIALIZER;
static pthread_mutex_t mapping_gate = PTHREAD_MUTEX_INITIALIZER;
static uint64_t mapping_generation;
static hv_vcpu_t *live_vcpus;
static uint32_t vcpu_count;
static uint32_t reserved_vcpus;
static uint32_t max_vcpus;
static const uint16_t key_regs[] = {
    HV_SYS_APIAKEYLO_EL1, HV_SYS_APIAKEYHI_EL1, HV_SYS_APIBKEYLO_EL1, HV_SYS_APIBKEYHI_EL1,
    HV_SYS_APDAKEYLO_EL1, HV_SYS_APDAKEYHI_EL1, HV_SYS_APDBKEYLO_EL1, HV_SYS_APDBKEYHI_EL1,
};
static uint64_t guest_pac_keys[sizeof(key_regs) / sizeof(key_regs[0])];

static _Thread_local hv_vcpu_t cpu;
static _Thread_local hv_vcpu_exit_t *exit_info;
static _Thread_local uint64_t seen_mapping_generation;

extern const unsigned char vtrace_pac_start[], vtrace_pac_end[];
__asm__(".text\n.p2align 2\n.globl _vtrace_pac_start, _vtrace_pac_end\n"
        "_vtrace_pac_start:\n"
        "1: ldp x2, x3, [x0]\n"
        "ldr x4, [x0, #16]\n"
        "cbz x4, 2f\n"
        "pacda x2, x3\n"
        "b 3f\n"
        "2: pacia x2, x3\n"
        "3: str x2, [x0]\n"
        "add x0, x0, #24\n"
        "subs x1, x1, #1\n"
        "b.ne 1b\n"
        "hvc #1\n"
        "_vtrace_pac_end:\n");

typedef struct {
    uint64_t value, modifier, use_data;
} PacRequest;

static PacRequest *pac_requests;
static void *pac_targets[PAC_BATCH];
static size_t pac_count;

typedef struct {
    uint64_t low, high;
    int executable, shared;
} GuestRange;

typedef struct {
    uint64_t address;
    uint64_t *entry;
    void *copy;
} MappedPage;

static GuestRange ranges[MAX_RANGES];
static size_t range_count;
static MappedPage mapped[MAX_PAGES];
static size_t mapped_count;

static void invalidate(uint64_t start, uint64_t length);

static _Noreturn void fail(const char *message) {
    fprintf(stderr, "vtrace_darwin: HV %s\n", message);
    _exit(125);
}

static void require(hv_return_t status, const char *op);

// Block new entrants, then kick the current readers out of HVF before changing their page tables.
// A reader may have acquired its lock without entering HVF yet, so retry the kick until it leaves.
static void lock_mappings_for_write(void) {
    pthread_mutex_lock(&mapping_gate);
    int error;
    while ((error = pthread_rwlock_trywrlock(&address_space)) == EBUSY) {
        require(hypervisor.vcpus_exit(live_vcpus, vcpu_count), "interrupt vCPUs for mapping change");
        const struct timespec delay = {.tv_nsec = 1000 * 1000};
        nanosleep(&delay, NULL);
    }
    if (error) fail("cannot lock guest mappings");
}

static void unlock_mappings_for_write(void) {
    pthread_rwlock_unlock(&address_space);
    pthread_mutex_unlock(&mapping_gate);
}

static uint64_t page_start(uint64_t address) { return address & ~(uint64_t)(HV_PAGE_SIZE - 1); }

static uint64_t page_end(uint64_t start, uint64_t length) {
    if (!length || start >= va_limit || length > va_limit - start) return 0;
    return page_start(start + length + HV_PAGE_SIZE - 1);
}

static void append_range(GuestRange range) {
    if (range_count == MAX_RANGES) fail("mapping table exhausted");
    ranges[range_count++] = range;
}

static void forget_range(uint64_t start, uint64_t end) {
    for (size_t i = 0; i < range_count;) {
        GuestRange range = ranges[i];
        if (range.high <= start || end <= range.low) {
            ++i;
            continue;
        }
        ranges[i] = ranges[--range_count];
        if (range.low < start) append_range((GuestRange){range.low, start, range.executable, range.shared});
        if (end < range.high) append_range((GuestRange){end, range.high, range.executable, range.shared});
    }
}

void vtrace_hv_track(uint64_t start, size_t length, int executable, int shared) {
    if (!g_vtrace.opts.use_hv) return;
    uint64_t end = page_end(start, length);
    if (!end) return;
    start = page_start(start);
    invalidate(start, end - start);
    forget_range(start, end);
    append_range((GuestRange){start, end, executable, shared});
}

static void require(hv_return_t status, const char *op) {
    if (status != HV_OK) {
        fprintf(stderr, "vtrace_darwin: HV %s failed (%#x)\n", op, status);
        _exit(125);
    }
}

static uint64_t *pte_for(uint64_t address, int create) {
    return hv_aarch64_page_entry(pt, pt_ipa, PT_COUNT, &pt_used, pt, address, create);
}

static void *anonymous(size_t bytes);

static void map_page(uint64_t address, const void *backing, int writable, int executable, int user, int shared) {
    if (next_ipa == ipa_limit) fail("physical address space exhausted");
    uint64_t flags = HV_MEM_READ | (writable ? HV_MEM_WRITE : 0) | (executable ? HV_MEM_EXEC : 0);
    hv_return_t status = hypervisor.vm_map((void *)backing, next_ipa, HV_PAGE_SIZE, flags);
    void *copy = NULL;
    if (status != HV_OK && shared && !writable && !executable) {
        // Some read-only Mach shared mappings cannot be pinned by HVF.
        copy = anonymous(HV_PAGE_SIZE);
        memcpy(copy, backing, HV_PAGE_SIZE);
        status = hypervisor.vm_map(copy, next_ipa, HV_PAGE_SIZE, flags);
    }
    if (status != HV_OK) {
        fprintf(stderr, "vtrace_darwin: HV map page failed (%#x), guest VA=%#" PRIx64
                        ", backing=%p, IPA=%#" PRIx64 ", flags=%#" PRIx64 "\n",
                status, address, backing, next_ipa, flags);
        _exit(125);
    }
    uint64_t pte = next_ipa | PTE_VALID | PTE_PAGE | PTE_AF | PTE_SH_INNER;
    next_ipa += HV_PAGE_SIZE;
    if (user) pte |= PTE_PXN | (writable ? PTE_AP_EL0_RW : PTE_AP_EL0_RO);
    else if (!writable) pte |= 1ULL << 7;
    if (!executable || !user) pte |= PTE_UXN;
    uint64_t *entry = pte_for(address, 1);
    if (!entry) fail("page table exhausted");
    *entry = pte;
    if (user) {
        if (mapped_count == MAX_PAGES) fail("mapped page table exhausted");
        mapped[mapped_count++] = (MappedPage){address, entry, copy};
    }
}

static void *anonymous(size_t bytes) {
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) _exit(125);
    return p;
}

static int map_fault(uint64_t address, uint64_t esr) {
    uint64_t page = page_start(address);
    if (page >= va_limit) return -1;
    const uint64_t *entry = pte_for(page, 0);
    if (entry && *entry) {
        // A different vCPU can install this mapping while we wait for the write lock.
        unsigned fault_status = (unsigned)(esr & 0x3f);
        return fault_status >= 4 && fault_status <= 7 ? 0 : -1;
    }

    // XNU's two ARM64 commpages are readable by user programs.
    if (page == UINT64_C(0xfffffc000) || page == UINT64_C(0xfffff4000)) {
        void *copy = anonymous(HV_PAGE_SIZE);
        memcpy(copy, (const void *)(uintptr_t)page, HV_PAGE_SIZE);
        map_page(page, copy, 0, 0, 1, 0);
        return 0;
    }

    const GuestRange *range = NULL;
    for (size_t i = 0; i < range_count; ++i) {
        if (page >= ranges[i].low && page < ranges[i].high) {
            range = &ranges[i];
            break;
        }
    }
    if (!range) return -1;

    mach_vm_address_t region = page;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t name = MACH_PORT_NULL;
    kern_return_t status = mach_vm_region(mach_task_self(), &region, &size, VM_REGION_BASIC_INFO_64,
                                          (vm_region_info_t)&info, &count, &name);
    if (name != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), name);
    if (status != KERN_SUCCESS || region > page || page - region >= size ||
        !(info.protection & VM_PROT_READ)) return -1;
    map_page(page, (const void *)(uintptr_t)page, info.protection & VM_PROT_WRITE, range->executable, 1, range->shared);
    return 0;
}

static uint64_t get_sys(uint16_t reg) {
    uint64_t value = 0;
    require(hypervisor.get_sys(cpu, reg, &value), "get_sys");
    return value;
}

static uint64_t get_reg(uint32_t reg) {
    uint64_t value = 0;
    require(hypervisor.get_reg(cpu, reg, &value), "get_reg");
    return value;
}

void vtrace_hv_flush_pac(void) {
    if (!pac_count) return;
    uint64_t saved[5], pc = get_reg(HV_REG_PC), cpsr = get_reg(HV_REG_CPSR);
    for (size_t i = 0; i < 5; ++i) saved[i] = get_reg((uint32_t)i);
    require(hypervisor.set_reg(cpu, HV_REG_X0, HV_EL1_BASE + HV_PAGE_SIZE), "pac arg0");
    require(hypervisor.set_reg(cpu, HV_REG_X1, pac_count), "pac arg1");
    require(hypervisor.set_reg(cpu, HV_REG_PC, HV_EL1_BASE + DARWIN_PAC_CODE), "pac entry");
    require(hypervisor.vcpu_run(cpu), "pac execute");
    if (exit_info->reason != HV_EXIT_EXCEPTION ||
        exit_info->exception.syndrome >> 26 != 0x16 ||
        (exit_info->exception.syndrome & 0xffff) != 1) {
        fprintf(stderr,"PAC routine failed reason=%u esr=%#llx pc=%#llx\n",
                exit_info->reason, (unsigned long long)exit_info->exception.syndrome, (unsigned long long)get_reg(HV_REG_PC));
        _exit(125);
    }
    for (size_t i = 0; i < 5; ++i) require(hypervisor.set_reg(cpu, (uint32_t)i, saved[i]), "restore pac regs");
    require(hypervisor.set_reg(cpu, HV_REG_CPSR, cpsr), "restore pac cpsr");
    require(hypervisor.set_reg(cpu, HV_REG_PC, pc), "restore pac pc");
    for (size_t i = 0; i < pac_count; ++i) __builtin_memcpy(pac_targets[i], &pac_requests[i].value, sizeof(uint64_t));
    pac_count = 0;
}

void vtrace_hv_queue_pac(void *target, uint64_t value, uint64_t modifier, int data) {
    pac_targets[pac_count] = target;
    pac_requests[pac_count++] = (PacRequest){value, modifier, (uint64_t)data};
    if (pac_count == sizeof(pac_targets) / sizeof(pac_targets[0])) vtrace_hv_flush_pac();
}

static const uint64_t nzcv_mask = 0xf0000000;
static _Thread_local AArch64ThreadState sys_state;

static void invalidate(uint64_t start, uint64_t length) {
    uint64_t end = page_end(start, length);
    if (!end) return;
    start = page_start(start);
    size_t before = mapped_count;
    for (size_t i = 0; i < mapped_count;) {
        MappedPage page = mapped[i];
        if (page.address < start || page.address >= end) {
            ++i;
            continue;
        }
        require(hypervisor.vm_unmap(*page.entry & HV_PAGE_ADDRESS_MASK, HV_PAGE_SIZE), "unmap");
        *page.entry = 0;
        if (page.copy) munmap(page.copy, HV_PAGE_SIZE);
        mapped[i] = mapped[--mapped_count];
    }
    if (before != mapped_count) ++mapping_generation;
}

static void change_execute(uint64_t start, uint64_t length, int executable) {
    uint64_t end = page_end(start, length);
    if (!end) return;
    start = page_start(start);
    size_t existing = range_count;
    for (size_t i = 0; i < existing; ++i) {
        GuestRange range = ranges[i];
        if (range.high <= start || end <= range.low || range.executable == executable) continue;
        uint64_t low = range.low > start ? range.low : start;
        uint64_t high = range.high < end ? range.high : end;
        ranges[i] = (GuestRange){low, high, executable, range.shared};
        if (range.low < low) append_range((GuestRange){range.low, low, range.executable, range.shared});
        if (high < range.high) append_range((GuestRange){high, range.high, range.executable, range.shared});
    }
}

static void dispatch(void) {
    for (unsigned i = 0; i < 8; ++i) sys_state.saved_x[i] = get_reg(i);
    sys_state.saved_x[16] = get_reg(16);
    sys_state.saved_nzcv = get_sys(HV_SYS_SPSR_EL1) & nzcv_mask;
    int64_t number = (int64_t)sys_state.saved_x[16];
    const uint64_t *args = sys_state.saved_x;
    if (!number) number = (int64_t)*args++;
    uint64_t a0 = args[0], a1 = args[1], a2 = args[2], a3 = args[3];
    uint32_t message = number == -47 ? (uint32_t)(args[4] >> 32) : 0;
    int changes_memory = number == SYS_mmap || number == SYS_munmap || number == SYS_mprotect ||
                         number == MACH_VM_ALLOCATE || number == MACH_VM_DEALLOCATE ||
                         number == MACH_VM_PROTECT || number == MACH_VM_MAP ||
                         (message >= 4800 && message <= 4835);
    // Blocking waits and I/O must leave other guest threads free to run.
    if (changes_memory) lock_mappings_for_write();
    if (number == SYS_munmap || number == SYS_mprotect || (number == SYS_mmap && (a3 & MAP_FIXED)))
        invalidate(a0, a1);
    if (number == MACH_VM_DEALLOCATE || number == MACH_VM_PROTECT) invalidate(a1, a2);

    vtrace_handle_darwin_svc(&sys_state, get_sys(HV_SYS_ELR_EL1) - 4);

    uint64_t result = sys_state.saved_x[0];
    if (!(sys_state.saved_nzcv & (1ULL << 29))) {
        if (number == SYS_mmap) {
            vtrace_hv_track(result, a1, (a2 & PROT_EXEC) != 0, a3 & MAP_SHARED);
        } else if (number == SYS_munmap) {
            forget_range(page_start(a0), page_end(a0, a1));
        } else if (number == SYS_mprotect) {
            change_execute(a0, a1, (a2 & PROT_EXEC) != 0);
        }
    }
    if (result == 0) {
        if ((number == MACH_VM_ALLOCATE || number == MACH_VM_MAP) && a1 && a2) {
            uint64_t address;
            memcpy(&address, (const void *)(uintptr_t)a1, sizeof(address));
            vtrace_hv_track(address, a2, 0, 0);
        } else if (number == MACH_VM_DEALLOCATE) {
            forget_range(page_start(a1), page_end(a1, a2));
        } else if (number == MACH_VM_PROTECT && !a3) {
            change_execute(a1, a2, (args[4] & VM_PROT_EXECUTE) != 0);
        }
    }
    if (changes_memory) unlock_mappings_for_write();
    require(hypervisor.set_reg(cpu, HV_REG_X0, result), "syscall x0");
    require(hypervisor.set_reg(cpu, HV_REG_X0 + 1, sys_state.saved_x[1]), "syscall x1");
    require(hypervisor.set_sys(cpu, HV_SYS_SPSR_EL1, sys_state.saved_nzcv & nzcv_mask), "syscall flags");
    require(hypervisor.set_sys(cpu, HV_SYS_TPIDRRO_EL0, sys_state.tls), "syscall TLS");
}

static int handle_counter(uint64_t syndrome) {
    // S3_4_C15_C10_6 (ACNTVCT_EL0) is the serial counter selected by the host commpage.
    uint64_t reg = (syndrome >> 5) & 31;
    if ((syndrome & ~(31ULL << 5)) != UINT64_C(0x623d3c15)) return 0;
    uint64_t ticks;
    __asm__ volatile("mrs %0, S3_4_C15_C10_6" : "=r"(ticks));
    if (reg != 31) require(hypervisor.set_reg(cpu, (uint32_t)reg, ticks), "counter result");
    require(hypervisor.set_reg(cpu, HV_REG_PC, get_reg(HV_REG_PC) + 4), "counter resume");
    return 1;
}

static void run_slice(void) {
    pthread_mutex_lock(&mapping_gate);
    pthread_rwlock_rdlock(&address_space);
    pthread_mutex_unlock(&mapping_gate);
    if (seen_mapping_generation != mapping_generation) {
        uint64_t mode = get_reg(HV_REG_CPSR);
        uint64_t pc = get_reg(HV_REG_PC);
        // A kick can leave the vCPU in EL0. Re-enter through the TLB flush trampoline
        // after another thread has unmapped a page. A kick within that trampoline can also
        // interrupt it after TLBI, so restart the trampoline while preserving ELR and SPSR.
        if ((mode & 15) == 0) {
            require(hypervisor.set_sys(cpu, HV_SYS_ELR_EL1, pc), "save resume PC");
            require(hypervisor.set_sys(cpu, HV_SYS_SPSR_EL1, mode), "save resume state");
            require(hypervisor.set_reg(cpu, HV_REG_CPSR, 0x3c5), "enter EL1");
        }
        if ((mode & 15) == 0 || (pc >= enter_guest_pc && pc <= tlbi_return_pc)) {
            require(hypervisor.set_reg(cpu, HV_REG_PC, tlbi_pc), "flush stale translations");
        }
        seen_mapping_generation = mapping_generation;
    }
    hv_return_t status = hypervisor.vcpu_run(cpu);
    pthread_rwlock_unlock(&address_space);
    require(status, "run vCPU");
}

static _Noreturn void enter_vcpu(uint64_t pc, uint64_t sp, const AArch64ThreadState *initial) {
    pthread_mutex_lock(&mapping_gate);
    require(hypervisor.vcpu_create(&cpu, &exit_info, NULL), "create vCPU");
    live_vcpus[vcpu_count++] = cpu;
    pthread_mutex_unlock(&mapping_gate);

    // Darwin uses top-byte-ignore for data addresses and retains the top byte for instruction addresses.
    uint64_t apple_tbi = (1ULL << 37) | (1ULL << 51);
    uint64_t enable_pac = (1ULL << 30) | (1ULL << 27) | (1ULL << 13);
    // Plain arm64 callers use unsigned indirect branches, including calls into the arm64e cache.
    // Enable instruction-key A only for a main executable that uses the arm64e ABI.
    if (g_vtrace.main_arm64e) enable_pac |= 1ULL << 31;
    hv_aarch64_prepare_vcpu(&hypervisor, cpu, HV_EL1_BASE, HV_PAGE_SHIFT, apple_tbi, enable_pac);
    if ((get_sys(HV_SYS_TCR_EL1) & apple_tbi) != apple_tbi ||
        (get_sys(HV_SYS_SCTLR_EL1) & enable_pac) != enable_pac)
        fail("cannot configure Darwin pointer authentication");
    for (size_t i = 0; i < sizeof(guest_pac_keys) / sizeof(guest_pac_keys[0]); ++i)
        require(hypervisor.set_sys(cpu, key_regs[i], guest_pac_keys[i]), "set guest PAC key");
    require(hypervisor.set_sys(cpu, HV_SYS_TTBR0_EL1, pt_ipa), "set guest page tables");
    require(hypervisor.set_sys(cpu, HV_SYS_ELR_EL1, pc), "set guest entry");
    require(hypervisor.set_sys(cpu, HV_SYS_SP_EL0, sp), "set guest stack");
    require(hypervisor.set_sys(cpu, HV_SYS_SPSR_EL1, 0), "set guest mode");
    if (initial) {
        for (unsigned i = 0; i < 8; ++i)
            require(hypervisor.set_reg(cpu, i, initial->saved_x[i]), "set pthread arguments");
        sys_state.tls = initial->tls;
        require(hypervisor.set_sys(cpu, HV_SYS_TPIDRRO_EL0, initial->tls), "set pthread TLS");
    }
    require(hypervisor.set_reg(cpu, HV_REG_PC, enter_guest_pc), "enter guest");

    for (;;) {
        run_slice();
        if (exit_info->reason == HV_EXIT_CANCELED) continue;
        unsigned kind = (unsigned)(exit_info->exception.syndrome >> 26);
        if (exit_info->reason != HV_EXIT_EXCEPTION) fail("unexpected vCPU exit");
        if (kind == 0x18 && handle_counter(exit_info->exception.syndrome)) continue;
        if (kind != 0x16 || (exit_info->exception.syndrome & 0xffff) != HV_EXCEPTION_HVC_IMMEDIATE) {
            fprintf(stderr, "vtrace_darwin: HV exception syndrome=%#llx pc=%#llx\n",
                    (unsigned long long)exit_info->exception.syndrome, (unsigned long long)get_reg(HV_REG_PC));
            _exit(125);
        }

        uint64_t esr = get_sys(HV_SYS_ESR_EL1);
        uint64_t far = get_sys(HV_SYS_FAR_EL1);
        kind = (unsigned)(esr >> 26);
        if (kind == 0x15 && (esr & 0xffff) == 0x80) {
            dispatch();
        } else {
            int handled = 0;
            if (kind == 0x20 || kind == 0x24) {
                lock_mappings_for_write();
                handled = map_fault(far, esr) == 0;
                unlock_mappings_for_write();
            }
            if (!handled) {
                fprintf(stderr, "vtrace_darwin: HV guest trap esr=%#llx pc=%#llx far=%#llx\n",
                        (unsigned long long)esr, (unsigned long long)get_sys(HV_SYS_ELR_EL1), (unsigned long long)far);
                _exit(125);
            }
        }
        require(hypervisor.set_reg(cpu, HV_REG_PC, tlbi_pc), "resume guest");
    }
}

static void enter_pthread(AArch64ThreadState *state, uint64_t pc) {
    // The registration syscall stores a user address. The pthread start arguments retain
    // their original pointer-authentication bits and libpthread consumes them in the guest.
    enter_vcpu(pc & (va_limit - 1), state->saved_sp, state);
}

static void finish_pthread(void) {
    pthread_mutex_lock(&mapping_gate);
    for (uint32_t i = 0; i < vcpu_count; ++i) {
        if (live_vcpus[i] == cpu) {
            live_vcpus[i] = live_vcpus[--vcpu_count];
            break;
        }
    }
    require(hypervisor.vcpu_destroy(cpu), "destroy pthread vCPU");
    --reserved_vcpus;
    pthread_mutex_unlock(&mapping_gate);
}

static void release_pthread_stack(uint64_t address, size_t size) {
    lock_mappings_for_write();
    invalidate(address, size);
    forget_range(page_start(address), page_end(address, size));
    munmap((void *)(uintptr_t)address, size);
    unlock_mappings_for_write();
}

int vtrace_hv_start_thread(const uint64_t args[8]) {
    static const VtraceThreadEngine engine = {
        .run = enter_pthread,
        .finish = finish_pthread,
        .release_stack = release_pthread_stack,
    };
    pthread_mutex_lock(&mapping_gate);
    if (reserved_vcpus == max_vcpus) {
        pthread_mutex_unlock(&mapping_gate);
        return EAGAIN;
    }
    ++reserved_vcpus;
    pthread_mutex_unlock(&mapping_gate);

    int error = vtrace_pthread_start(args, &engine);
    if (error) {
        pthread_mutex_lock(&mapping_gate);
        --reserved_vcpus;
        pthread_mutex_unlock(&mapping_gate);
    }
    return error;
}

_Noreturn void vtrace_hv_run(uint64_t pc, uint64_t sp) {
    if (hv_aarch64_api_load(&hypervisor)) fail("cannot load Hypervisor.framework");
    require(hypervisor.vm_create(NULL), "create VM");
    require(hypervisor.vm_get_max_vcpu_count(&max_vcpus), "get vCPU limit");
    if (!max_vcpus) fail("no vCPUs available");
    reserved_vcpus = 1;
    live_vcpus = calloc(max_vcpus, sizeof(*live_vcpus));
    if (!live_vcpus) fail("cannot allocate vCPU table");
    pt = anonymous(PT_COUNT * HV_PAGE_SIZE);
    pt_used = 1;
    require(hypervisor.vm_map(pt, pt_ipa, PT_COUNT * HV_PAGE_SIZE, HV_MEM_READ | HV_MEM_WRITE), "map page tables");
    uint32_t *vector = anonymous(HV_PAGE_SIZE);
    hv_aarch64_init_vectors(vector);
    // Other vector slots terminate with a diagnosable exception in the Darwin syscall bridge.
    for (size_t i = 0; i < 16; ++i) vector[i * 32] = HV_EXCEPTION_HVC;
    memcpy((char *)vector + DARWIN_PAC_CODE, vtrace_pac_start, (size_t)(vtrace_pac_end - vtrace_pac_start));
    map_page(HV_EL1_BASE, vector, 0, 1, 0, 0);
    pac_requests = anonymous(HV_PAGE_SIZE);
    map_page(HV_EL1_BASE + HV_PAGE_SIZE, pac_requests, 1, 0, 0, 0);
    arc4random_buf(guest_pac_keys, sizeof(guest_pac_keys));
    enter_vcpu(pc, sp, NULL);
}
