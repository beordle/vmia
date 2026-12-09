// Apple Hypervisor.framework AArch64 hardware execution backend (Phase 1+2+3).
// Supports:
//   - Native EL0 hardware execution with 16 KiB Stage-1 demand-paged MMU
//   - Multi-threading (clone/clone3 CLONE_THREAD -> pthread + hv_vcpu_create)
//   - execve (address-space reset + Stage-1 PTE flush + TLBI)
//   - fork/vfork (fresh hv_vm_create + hv_vcpu_create in child Mach task)
//   - Dynamic munmap/mprotect PTE invalidation + SIGSEGV delivery
//   - Bidirectional hv <-> shadow snapshot/restore live migration
#include "host/darwin/hv_aarch64.h"

#include "abi/aarch64/context.h"
#include "abi/cpu_model.h"
#include "abi/guest_abi.h"
#include "abi/isa_policy.h"
#include "arch/aarch64/insn_isa.h"
#include "core/event/kernel_lock.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/snapshot/snapshot.h"
#include "core/task/guest_thread.h"
#include "core/task/program.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"
#include "engine/shadow/aarch64.h"
#include "engine/shadow/gdb_rsp.h"
#include "host/darwin/aarch64_guest.h"
#include "host/darwin/darwin_guest.h"
#include "host/darwin/fixed_native.h"
#include "host/darwin/snapshot_gate.h"
#include "host/posix/errno_map.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// ---- Hypervisor.framework ABI constants (Apple Silicon arm64) -----------------------------------

typedef int32_t hv_return_t;
typedef uint64_t hv_vcpu_t;
typedef uint64_t hv_ipa_t;
typedef uint64_t hv_memory_flags_t;
typedef void *hv_vm_config_t;
typedef void *hv_vcpu_config_t;

enum {
    HV_OK = 0,
    HV_MEM_READ = 1ULL << 0,
    HV_MEM_WRITE = 1ULL << 1,
    HV_MEM_EXEC = 1ULL << 2,

    HV_EXIT_CANCELED = 0,
    HV_EXIT_EXCEPTION = 1,
    HV_EXIT_VTIMER = 2,

    HV_REG_X0 = 0,
    HV_REG_X30 = 30,
    HV_REG_PC = 31,
    HV_REG_FPCR = 32,
    HV_REG_FPSR = 33,
    HV_REG_CPSR = 34,

    HV_SYS_SCTLR_EL1 = 0xC080,
    HV_SYS_MDSCR_EL1 = 0x8012,
    HV_SYS_CPACR_EL1 = 0xC082,
    HV_SYS_TTBR0_EL1 = 0xC100,
    HV_SYS_TTBR1_EL1 = 0xC101,
    HV_SYS_TCR_EL1 = 0xC102,
    HV_SYS_SPSR_EL1 = 0xC200,
    HV_SYS_ELR_EL1 = 0xC201,
    HV_SYS_SP_EL0 = 0xC208,
    HV_SYS_ESR_EL1 = 0xC290,
    HV_SYS_FAR_EL1 = 0xC300,
    HV_SYS_MAIR_EL1 = 0xC510,
    HV_SYS_VBAR_EL1 = 0xC600,
    HV_SYS_CNTKCTL_EL1 = 0xC708,
    HV_SYS_TPIDR_EL0 = 0xDE82,
    HV_SYS_TPIDRRO_EL0 = 0xDE83,
    HV_SYS_SP_EL1 = 0xE208,
};

typedef struct {
    uint64_t syndrome;
    uint64_t virtual_address;
    uint64_t physical_address;
} hv_vcpu_exit_exception_t;

typedef struct {
    uint32_t reason;
    hv_vcpu_exit_exception_t exception;
} hv_vcpu_exit_t;

typedef unsigned char hv_simd_q_t __attribute__((ext_vector_type(16)));

typedef hv_return_t (*HvVmCreateFn)(hv_vm_config_t);
typedef hv_return_t (*HvVmDestroyFn)(void);
typedef hv_return_t (*HvVmMapFn)(void *, hv_ipa_t, size_t, hv_memory_flags_t);
typedef hv_return_t (*HvVmUnmapFn)(hv_ipa_t, size_t);
typedef hv_return_t (*HvVcpuCreateFn)(hv_vcpu_t *, hv_vcpu_exit_t **, hv_vcpu_config_t);
typedef hv_return_t (*HvVcpuDestroyFn)(hv_vcpu_t);
typedef hv_return_t (*HvVcpuRunFn)(hv_vcpu_t);
typedef hv_return_t (*HvVcpusExitFn)(hv_vcpu_t *, uint32_t);
typedef hv_return_t (*HvVcpuGetRegFn)(hv_vcpu_t, uint32_t, uint64_t *);
typedef hv_return_t (*HvVcpuSetRegFn)(hv_vcpu_t, uint32_t, uint64_t);
typedef hv_return_t (*HvVcpuGetSysRegFn)(hv_vcpu_t, uint16_t, uint64_t *);
typedef hv_return_t (*HvVcpuSetSysRegFn)(hv_vcpu_t, uint16_t, uint64_t);
typedef hv_return_t (*HvVcpuGetSimdFn)(hv_vcpu_t, uint32_t, hv_simd_q_t *);
typedef hv_return_t (*HvVcpuSetSimdFn)(hv_vcpu_t, uint32_t, hv_simd_q_t);

// ---- Memory & 16 KiB Stage-1 Page Table Layout --------------------------------------------------

enum {
    HV_PAGE_SIZE = 16384,
    HV_PT_ENTRIES = 2048,
    HV_MAX_THREADS = 128,

    HV_EL1_BASE = 0x200000000ULL,     // 8 GiB: 16 KiB EL1 vector table (VA == IPA)
    HV_PT_POOL_IPA = 0x200004000ULL,  // 8 GiB + 16 KiB: Stage-1 page table pool
    HV_PT_POOL_PAGES = 256,           // 4 MiB of 16 KiB page tables
    HV_GUEST_IPA_BASE = 0x201000000ULL, // 8 GiB + 16 MiB: dynamic guest page IPAs (within 36-bit IPA)

    PTE_VALID = 1ULL << 0,
    PTE_TABLE = 1ULL << 1,
    PTE_PAGE  = 1ULL << 1,
    PTE_ATTR_NORMAL = 0ULL << 2,
    PTE_AP_EL1_RW = 0ULL << 6,
    PTE_AP_EL0_RW = 1ULL << 6,
    PTE_AP_EL0_RO = 3ULL << 6,
    PTE_SH_INNER = 3ULL << 8,
    PTE_AF = 1ULL << 10,
    PTE_PXN = 1ULL << 53,
    PTE_UXN = 1ULL << 54,
    PTE_ADDR_MASK = 0x0000FFFFFFFFC000ULL,
};

typedef struct {
    void *lib;
    HvVmCreateFn vm_create;
    HvVmDestroyFn vm_destroy;
    HvVmMapFn vm_map;
    HvVmUnmapFn vm_unmap;
    HvVcpuCreateFn vcpu_create;
    HvVcpuDestroyFn vcpu_destroy;
    HvVcpuRunFn vcpu_run;
    HvVcpusExitFn vcpus_exit;
    HvVcpuGetRegFn get_reg;
    HvVcpuSetRegFn set_reg;
    HvVcpuGetSysRegFn get_sys;
    HvVcpuSetSysRegFn set_sys;
    HvVcpuGetSimdFn get_simd;
    HvVcpuSetSimdFn set_simd;
} HvApi;

typedef struct HvThread {
    DarwinGuestThread thread;
    hv_vcpu_t vcpu;
    hv_vcpu_exit_t *exit;
    int vcpu_created;
    uint64_t tls;
    uint64_t set_tid;
    uint64_t clear_tid;
    int exec_pending;
    GuestAddress pending_sp;
    GuestAddress pending_entry;
    GuestContext init_regs;
    unsigned char init_v[32][16];
} HvThread;

static struct {
    HvApi api;
    DarwinGuestSpace *space;
    GuestCpuModel cpu;
    GuestIsaPolicy isa;
    int diagnostic_fd;
    int trace;
    int vm_ready;
    pthread_mutex_t pt_lock;
    uint8_t *el1_page;
    uint8_t *pt_pool;
    size_t pt_used;
    uint64_t *l1_table;
    uint64_t l1_ipa;
    uint64_t next_ipa;
    uint64_t *free_ipas;
    size_t free_ipa_count;
    size_t free_ipa_cap;
    pthread_mutex_t threads_lock;
    HvThread *threads[HV_MAX_THREADS];
    size_t thread_count;
} hv;

const DebugOptionInfo hv_aarch64_debug_options[] = {
    {"engine", "shadow|hv", "AArch64 execution backend on macOS: shadow (default) or hv (Apple Hypervisor.framework)"},
    {NULL, NULL, NULL},
};

int hv_aarch64_selected(void) {
    const char *v = debug_option("engine");
    return v && strcmp(v, "hv") == 0;
}

static int hv_load_api(void) {
    if (hv.api.lib) return 0;
    void *lib = dlopen("/System/Library/Frameworks/Hypervisor.framework/Hypervisor", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) return -1;
    hv.api.lib = lib;
#define SYM(f, n) do { void *_p = dlsym(lib, n); memcpy(&hv.api.f, &_p, sizeof(_p)); } while (0)
    SYM(vm_create, "hv_vm_create"); SYM(vm_destroy, "hv_vm_destroy");
    SYM(vm_map, "hv_vm_map"); SYM(vm_unmap, "hv_vm_unmap");
    SYM(vcpu_create, "hv_vcpu_create"); SYM(vcpu_destroy, "hv_vcpu_destroy");
    SYM(vcpu_run, "hv_vcpu_run"); SYM(vcpus_exit, "hv_vcpus_exit");
    SYM(get_reg, "hv_vcpu_get_reg"); SYM(set_reg, "hv_vcpu_set_reg");
    SYM(get_sys, "hv_vcpu_get_sys_reg"); SYM(set_sys, "hv_vcpu_set_sys_reg");
    SYM(get_simd, "hv_vcpu_get_simd_fp_reg"); SYM(set_simd, "hv_vcpu_set_simd_fp_reg");
#undef SYM
    if (!hv.api.vm_create || !hv.api.vm_map || !hv.api.vcpu_create || !hv.api.vcpu_run ||
        !hv.api.get_reg || !hv.api.set_reg || !hv.api.get_sys || !hv.api.set_sys)
        return -1;
    return 0;
}

// ---- Thread registry (for multi-vCPU kick on signal / snapshot freeze) --------------------------

static void hv_register_thread(HvThread *t) {
    pthread_mutex_lock(&hv.threads_lock);
    if (hv.thread_count < HV_MAX_THREADS) hv.threads[hv.thread_count++] = t;
    pthread_mutex_unlock(&hv.threads_lock);
}

static void hv_unregister_thread(HvThread *t) {
    pthread_mutex_lock(&hv.threads_lock);
    for (size_t i = 0; i < hv.thread_count; ++i) {
        if (hv.threads[i] == t) {
            hv.threads[i] = hv.threads[--hv.thread_count];
            break;
        }
    }
    pthread_mutex_unlock(&hv.threads_lock);
}

static void hv_interrupt_guest(void *context) {
    (void)context;
    if (!hv.api.vcpus_exit) return;
    hv_vcpu_t ids[HV_MAX_THREADS];
    uint32_t count = 0;
    pthread_mutex_lock(&hv.threads_lock);
    for (size_t i = 0; i < hv.thread_count; ++i)
        if (hv.threads[i]->vcpu_created) ids[count++] = hv.threads[i]->vcpu;
    pthread_mutex_unlock(&hv.threads_lock);
    if (count) hv.api.vcpus_exit(ids, count);
}

// ---- Stage-1 16 KiB Page Table Management -------------------------------------------------------

static uint64_t *pt_alloc_locked(uint64_t *out_ipa) {
    if (hv.pt_used >= HV_PT_POOL_PAGES) return NULL;
    size_t idx = hv.pt_used++;
    uint64_t *tbl = (uint64_t *)(hv.pt_pool + idx * HV_PAGE_SIZE);
    memset(tbl, 0, HV_PAGE_SIZE);
    *out_ipa = HV_PT_POOL_IPA + (uint64_t)idx * HV_PAGE_SIZE;
    return tbl;
}

static uint64_t *pt_host_of_ipa(uint64_t ipa) {
    size_t idx = (size_t)((ipa - HV_PT_POOL_IPA) / HV_PAGE_SIZE);
    return (uint64_t *)(hv.pt_pool + idx * HV_PAGE_SIZE);
}

static uint64_t ipa_alloc_locked(void) {
    if (hv.free_ipa_count > 0) return hv.free_ipas[--hv.free_ipa_count];
    uint64_t ipa = hv.next_ipa;
    hv.next_ipa += HV_PAGE_SIZE;
    return ipa;
}

static void ipa_free_locked(uint64_t ipa) {
    if (ipa < HV_GUEST_IPA_BASE) return;
    if (hv.free_ipa_count == hv.free_ipa_cap) {
        size_t cap = hv.free_ipa_cap ? hv.free_ipa_cap * 2 : 256;
        uint64_t *grown = realloc(hv.free_ipas, cap * sizeof(*grown));
        if (!grown) return;
        hv.free_ipas = grown;
        hv.free_ipa_cap = cap;
    }
    hv.free_ipas[hv.free_ipa_count++] = ipa;
}

static uint64_t pt_lookup_ipa_locked(uint64_t va) {
    uint64_t l1_idx = (va >> 36) & 0x7FFULL;
    if (!(hv.l1_table[l1_idx] & PTE_VALID)) return 0;
    uint64_t *l2 = pt_host_of_ipa(hv.l1_table[l1_idx] & PTE_ADDR_MASK);
    uint64_t l2_idx = (va >> 25) & 0x7FFULL;
    if (!(l2[l2_idx] & PTE_VALID)) return 0;
    uint64_t *l3 = pt_host_of_ipa(l2[l2_idx] & PTE_ADDR_MASK);
    uint64_t l3_idx = (va >> 14) & 0x7FFULL;
    return (l3[l3_idx] & PTE_VALID) ? (l3[l3_idx] & PTE_ADDR_MASK) : 0;
}

static int pt_map_page_locked(uint64_t va, uint64_t ipa, uint64_t flags) {
    uint64_t l1_idx = (va >> 36) & 0x7FFULL;
    uint64_t l2_idx = (va >> 25) & 0x7FFULL;
    uint64_t l3_idx = (va >> 14) & 0x7FFULL;

    uint64_t *l2 = NULL;
    if (!(hv.l1_table[l1_idx] & PTE_VALID)) {
        uint64_t l2_ipa = 0;
        l2 = pt_alloc_locked(&l2_ipa);
        if (!l2) return -1;
        hv.l1_table[l1_idx] = l2_ipa | PTE_VALID | PTE_TABLE;
    } else {
        l2 = pt_host_of_ipa(hv.l1_table[l1_idx] & ~0x3FFFULL);
    }

    uint64_t *l3 = NULL;
    if (!(l2[l2_idx] & PTE_VALID)) {
        uint64_t l3_ipa = 0;
        l3 = pt_alloc_locked(&l3_ipa);
        if (!l3) return -1;
        l2[l2_idx] = l3_ipa | PTE_VALID | PTE_TABLE;
    } else {
        l3 = pt_host_of_ipa(l2[l2_idx] & ~0x3FFFULL);
    }

    l3[l3_idx] = (ipa & PTE_ADDR_MASK) | PTE_VALID | PTE_PAGE | PTE_ATTR_NORMAL | PTE_SH_INNER | PTE_AF | flags;
    return 0;
}

static void pt_unmap_range(uint64_t va, uint64_t len, int unmap_ipa) {
    if (!hv.vm_ready || !len) return;
    uint64_t start = va & ~(uint64_t)(HV_PAGE_SIZE - 1);
    uint64_t end = (va + len + HV_PAGE_SIZE - 1) & ~(uint64_t)(HV_PAGE_SIZE - 1);
    pthread_mutex_lock(&hv.pt_lock);
    for (uint64_t cur = start; cur < end; cur += HV_PAGE_SIZE) {
        uint64_t l1_idx = (cur >> 36) & 0x7FFULL;
        if (!(hv.l1_table[l1_idx] & PTE_VALID)) continue;
        uint64_t *l2 = pt_host_of_ipa(hv.l1_table[l1_idx] & PTE_ADDR_MASK);
        uint64_t l2_idx = (cur >> 25) & 0x7FFULL;
        if (!(l2[l2_idx] & PTE_VALID)) continue;
        uint64_t *l3 = pt_host_of_ipa(l2[l2_idx] & PTE_ADDR_MASK);
        uint64_t l3_idx = (cur >> 14) & 0x7FFULL;
        if (l3[l3_idx] & PTE_VALID) {
            uint64_t ipa = l3[l3_idx] & PTE_ADDR_MASK;
            l3[l3_idx] = 0;
            if (unmap_ipa && hv.api.vm_unmap) {
                hv.api.vm_unmap(ipa, HV_PAGE_SIZE);
                ipa_free_locked(ipa);
            }
        }
    }
    pthread_mutex_unlock(&hv.pt_lock);
}

static void pt_reset_all(void) {
    if (!hv.vm_ready) return;
    pthread_mutex_lock(&hv.pt_lock);
    if (hv.api.vm_unmap && hv.next_ipa > HV_GUEST_IPA_BASE)
        hv.api.vm_unmap(HV_GUEST_IPA_BASE, (size_t)(hv.next_ipa - HV_GUEST_IPA_BASE));
    hv.next_ipa = HV_GUEST_IPA_BASE;
    hv.free_ipa_count = 0;
    hv.pt_used = 0;
    hv.l1_table = pt_alloc_locked(&hv.l1_ipa);
    if (hv.l1_table) pt_map_page_locked(HV_EL1_BASE, HV_EL1_BASE, PTE_AP_EL1_RW | PTE_UXN);
    pthread_mutex_unlock(&hv.pt_lock);
}

static int hv_init_vm(DarwinGuestSpace *space) {
    if (hv.vm_ready) return 0;
    if (hv_load_api()) {
        dprintf(hv.diagnostic_fd, "vmia: Hypervisor.framework unavailable\n");
        return -1;
    }
    hv_return_t r = hv.api.vm_create(NULL);
    if (r != HV_OK) {
        dprintf(hv.diagnostic_fd, "vmia: hv_vm_create failed (%d); needs com.apple.security.hypervisor entitlement\n",
                (int)r);
        return -1;
    }
    pthread_mutex_init(&hv.pt_lock, NULL);
    pthread_mutex_init(&hv.threads_lock, NULL);

    hv.el1_page = mmap(NULL, HV_PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    hv.pt_pool = mmap(NULL, HV_PT_POOL_PAGES * HV_PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (hv.el1_page == MAP_FAILED || hv.pt_pool == MAP_FAILED) return -1;
    memset(hv.el1_page, 0, HV_PAGE_SIZE);

    // EL1 vector table at VBAR_EL1 = HV_EL1_BASE:
    // +0x400 (Lower EL AArch64 Sync): hvc #0; eret; tlbi vmalle1; dsb ish; isb; eret
    uint32_t *sync_vec = (uint32_t *)(hv.el1_page + 0x400);
    sync_vec[0] = 0xD4000002u; // hvc #0
    sync_vec[1] = 0xD69F03E0u; // eret
    sync_vec[2] = 0xD508871Fu; // tlbi vmalle1
    sync_vec[3] = 0xD5033B9Fu; // dsb ish
    sync_vec[4] = 0xD5033FDFu; // isb
    sync_vec[5] = 0xD69F03E0u; // eret
    *(uint32_t *)(hv.el1_page + 0x480) = 0xD4000002u;
    *(uint32_t *)(hv.el1_page + 0x580) = 0xD4000002u;

    if (hv.api.vm_map(hv.el1_page, HV_EL1_BASE, HV_PAGE_SIZE, HV_MEM_READ | HV_MEM_EXEC) != HV_OK) return -1;
    if (hv.api.vm_map(hv.pt_pool, HV_PT_POOL_IPA, HV_PT_POOL_PAGES * HV_PAGE_SIZE, HV_MEM_READ | HV_MEM_WRITE) != HV_OK)
        return -1;

    hv.pt_used = 0;
    hv.next_ipa = HV_GUEST_IPA_BASE;
    hv.free_ipa_count = 0;
    hv.l1_table = pt_alloc_locked(&hv.l1_ipa);
    if (!hv.l1_table) return -1;
    if (pt_map_page_locked(HV_EL1_BASE, HV_EL1_BASE, PTE_AP_EL1_RW | PTE_UXN)) return -1;

    hv.space = space;
    hv.vm_ready = 1;
    return 0;
}

static int hv_demand_map_page(uint64_t va) {
    uint64_t page_va = va & ~(uint64_t)(HV_PAGE_SIZE - 1);
    DarwinGuestSpace *space = hv.space;
    if (!space) return -1;
    if (space->high > space->low && (page_va < space->low || page_va >= space->high)) return -1;

    unsigned perms = 0;
    GuestMemory *mem = &space->memory;
    for (size_t i = 0; i < mem->region_count; ++i) {
        const GuestRegion *r = &mem->regions[i];
        if (page_va >= r->start.value && page_va < r->start.value + r->size) {
            perms = r->permissions;
            break;
        }
    }
    if (!perms && page_va >= mem->stack.start.value && page_va < mem->stack.start.value + mem->stack.size)
        perms = mem->stack.permissions;
    if (!(perms & (GUEST_READ | GUEST_WRITE | GUEST_EXEC))) return -1;

    void *host_ptr = darwin_space_at(space, page_va);
    if (!host_ptr) return -1;

    uint64_t pte_flags = (perms & GUEST_WRITE) ? PTE_AP_EL0_RW : PTE_AP_EL0_RO;
    if (!(perms & GUEST_EXEC)) pte_flags |= PTE_UXN;
    pte_flags |= PTE_PXN;

    pthread_mutex_lock(&hv.pt_lock);
    uint64_t ipa = pt_lookup_ipa_locked(page_va);
    if (!ipa) {
        ipa = ipa_alloc_locked();
        if (hv.api.vm_map(host_ptr, ipa, HV_PAGE_SIZE, HV_MEM_READ | HV_MEM_WRITE | HV_MEM_EXEC) != HV_OK) {
            ipa_free_locked(ipa);
            pthread_mutex_unlock(&hv.pt_lock);
            return -1;
        }
    }
    int err = pt_map_page_locked(page_va, ipa, pte_flags);
    pthread_mutex_unlock(&hv.pt_lock);
    return err;
}

// ---- vCPU Register Sync -------------------------------------------------------------------------

static void hv_save_context(HvThread *t, GuestContext *ctx, int from_el1) {
    for (int i = 0; i < 31; ++i) hv.api.get_reg(t->vcpu, (uint32_t)(HV_REG_X0 + i), &ctx->x[i]);
    hv.api.get_sys(t->vcpu, HV_SYS_SP_EL0, &ctx->sp);
    if (from_el1) {
        hv.api.get_sys(t->vcpu, HV_SYS_ELR_EL1, &ctx->pc);
        hv.api.get_sys(t->vcpu, HV_SYS_SPSR_EL1, &ctx->pstate);
    } else {
        hv.api.get_reg(t->vcpu, HV_REG_PC, &ctx->pc);
        hv.api.get_reg(t->vcpu, HV_REG_CPSR, &ctx->pstate);
    }
    ctx->pstate &= 0xF0000000ULL;
    uint64_t fpsr = 0, fpcr = 0;
    hv.api.get_reg(t->vcpu, HV_REG_FPSR, &fpsr);
    hv.api.get_reg(t->vcpu, HV_REG_FPCR, &fpcr);
    ctx->fpsr = (uint32_t)fpsr;
    ctx->fpcr = (uint32_t)fpcr;
    if (ctx->v && hv.api.get_simd) {
        for (int i = 0; i < 32; ++i) {
            hv_simd_q_t q = {0};
            hv.api.get_simd(t->vcpu, (uint32_t)i, &q);
            memcpy(ctx->v[i], &q, 16);
        }
    }
    hv.api.get_sys(t->vcpu, HV_SYS_TPIDR_EL0, &t->tls);
}

static void hv_load_context(HvThread *t, const GuestContext *ctx, int to_el1) {
    for (int i = 0; i < 31; ++i) hv.api.set_reg(t->vcpu, (uint32_t)(HV_REG_X0 + i), ctx->x[i]);
    hv.api.set_sys(t->vcpu, HV_SYS_SP_EL0, ctx->sp);
    uint64_t pstate = ctx->pstate & 0xF0000000ULL;
    if (to_el1) {
        hv.api.set_sys(t->vcpu, HV_SYS_ELR_EL1, ctx->pc);
        hv.api.set_sys(t->vcpu, HV_SYS_SPSR_EL1, pstate);
    } else {
        hv.api.set_reg(t->vcpu, HV_REG_PC, ctx->pc);
        hv.api.set_reg(t->vcpu, HV_REG_CPSR, pstate);
    }
    hv.api.set_reg(t->vcpu, HV_REG_FPSR, ctx->fpsr);
    hv.api.set_reg(t->vcpu, HV_REG_FPCR, ctx->fpcr);
    if (ctx->v && hv.api.set_simd) {
        for (int i = 0; i < 32; ++i) {
            hv_simd_q_t q;
            memcpy(&q, ctx->v[i], 16);
            hv.api.set_simd(t->vcpu, (uint32_t)i, q);
        }
    }
    hv.api.set_sys(t->vcpu, HV_SYS_TPIDR_EL0, t->tls);
}

static int hv_init_vcpu(HvThread *t, const GuestContext *init_ctx) {
    if (hv.api.vcpu_create(&t->vcpu, &t->exit, NULL) != HV_OK) return -1;
    t->vcpu_created = 1;

    hv.api.set_sys(t->vcpu, HV_SYS_CPACR_EL1, 3ULL << 20);
    hv.api.set_sys(t->vcpu, HV_SYS_MAIR_EL1, 0xFFULL);
    // T0SZ = 17 -> 47-bit VA (128 TiB) with 16 KiB granule (3-level L1->L2->L3), covers [MM_ARENA, MM_ARENA_END).
    uint64_t tcr = 17ULL | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | (2ULL << 14) |
                   (1ULL << 23) | (2ULL << 32);
    hv.api.set_sys(t->vcpu, HV_SYS_TCR_EL1, tcr);
    hv.api.set_sys(t->vcpu, HV_SYS_TTBR0_EL1, hv.l1_ipa);
    hv.api.set_sys(t->vcpu, HV_SYS_TTBR1_EL1, 0);
    hv.api.set_sys(t->vcpu, HV_SYS_VBAR_EL1, HV_EL1_BASE);
    hv.api.set_sys(t->vcpu, HV_SYS_CNTKCTL_EL1, 0x3ULL); // EL0PCTEN | EL0VCTEN
    uint64_t sctlr = (1ULL << 0) | (1ULL << 2) | (1ULL << 12) | (1ULL << 14) | (1ULL << 15) | (1ULL << 26);
    hv.api.set_sys(t->vcpu, HV_SYS_SCTLR_EL1, sctlr);
    hv.api.set_sys(t->vcpu, HV_SYS_SP_EL1, HV_EL1_BASE + HV_PAGE_SIZE);

    hv_load_context(t, init_ctx, 0);
    hv_register_thread(t);
    return 0;
}

// ---- DarwinGuestEngine hooks (execve + fork) ----------------------------------------------------

static const char *hv_check_program(const KernelProgram *program) {
    if (program->image.interpreter && (program->interpreter.fixed || program->interpreter.interpreter))
        return "dynamic ELF requires an ET_DYN interpreter without PT_INTERP";
    return NULL;
}

static int hv_replace_program(KernelProgram *program) {
    DarwinGuestSpace *space = hv.space;
    if (!space) return -LINUX_ENOMEM;
    pt_reset_all();
    // Unmap old regions in darwin_space before installing the new program.
    MmSpace mm = darwin_space_mm(space);
    GuestMemory *mem = &space->memory;
    while (mem->region_count > 0) {
        GuestRegion r = mem->regions[mem->region_count - 1];
        mm_unmap(&mm, r.start.value, r.size);
    }
    if (mem->stack.size) {
        mm_unmap(&mm, mem->stack.start.value, mem->stack.size);
        mem->stack = (GuestRegion){0};
    }
    space->next = space->top;

    GuestAddress sp = {0}, entry = {0};
    KernelImageFile program_file = kernel_program_image(program);
    KernelImageFile interpreter_file = kernel_program_interpreter_image(program);
    const char *error = fixed_native_install(space, &program->image, &program_file, &program->interpreter,
                                             program->interpreter_contents.data ? &interpreter_file : NULL,
                                             program->exec.path, program->exec.argc, program->exec.argv,
                                             program->exec.envc, program->exec.envp, &sp, &entry);
    if (error) {
        dprintf(hv.diagnostic_fd, "vmia hv execve: %s\n", error);
        return -LINUX_ENOMEM;
    }
    HvThread *t = (HvThread *)kernel_current;
    t->pending_sp = sp;
    t->pending_entry = entry;
    t->exec_pending = 1;
    return 0;
}

static void hv_fork_child_hook(void) {
    darwin_snapshot_gate_forked();
    gdb_rsp_fork_child();
}

static void hv_gdb_invalidate(void *engine, uint64_t start, size_t size) {
    (void)engine;
    (void)start;
    (void)size;
}

static void hv_arm_step(HvThread *t, KernelTask *task) {
    if (gdb_rsp_active() && gdb_rsp_stepping(task)) {
        hv.api.set_sys(t->vcpu, HV_SYS_MDSCR_EL1, 1ULL /* SS */);
        uint64_t spsr = 0;
        hv.api.get_sys(t->vcpu, HV_SYS_SPSR_EL1, &spsr);
        hv.api.set_sys(t->vcpu, HV_SYS_SPSR_EL1, spsr | (1ULL << 21) /* PSTATE.SS */);
    } else {
        hv.api.set_sys(t->vcpu, HV_SYS_MDSCR_EL1, 0ULL);
    }
}

const DarwinGuestEngine hv_aarch64_guest_engine = {
    .machine = GUEST_AARCH64,
    .abi = &guest_abi_aarch64,
    .check = hv_check_program,
    .replace = hv_replace_program,
    .forked = hv_fork_child_hook,
};

// ---- Snapshot Gate Integration (hv <-> shadow bidirectional migration) --------------------------

static void hv_checkpoint_thread_state(void *opaque, KernelTask *task, KernelSnapshotThread *out) {
    (void)opaque;
    HvThread *t = (HvThread *)task;
    out->tls = t->tls;
    out->clear_child_tid = t->clear_tid;
}

static const char *hv_prepare_snapshot(KernelSnapshotSave *save, MmSpace *memory) {
    if (!darwin_space_managed(hv.space))
        return "Hypervisor backend requires managed guest memory for snapshots";
    *memory = darwin_space_mm(hv.space);
    save->cpu = &hv.cpu;
    save->isa = &hv.isa;
    save->thread_state = hv_checkpoint_thread_state;
    save->read_file_page = darwin_guest_read_page;
    return NULL;
}

static DarwinSnapshotEngine hv_snapshot_engine = {.prepare = hv_prepare_snapshot};

// ---- Multi-threading (clone CLONE_THREAD -> pthread + hv_vcpu_create) ---------------------------

static int hv_vcpu_loop(HvThread *t, int is_main);

static void *hv_child_thread_entry(void *arg) {
    HvThread *t = arg;
    darwin_guest_thread_enter(&t->thread);
    kernel_current = &t->thread.task;
    if (t->set_tid) {
        uint32_t visible = (uint32_t)kernel_gettid(&t->thread.task);
        guest_copy_out(&hv.space->memory, t->set_tid, &visible, sizeof(visible));
    }
    if (hv_init_vcpu(t, &t->init_regs) == 0) {
        hv_vcpu_loop(t, 0);
        hv_unregister_thread(t);
        hv.api.vcpu_destroy(t->vcpu);
        t->vcpu_created = 0;
    }
    if (t->clear_tid) {
        uint32_t zero = 0;
        guest_copy_out(&hv.space->memory, t->clear_tid, &zero, sizeof(zero));
        uint64_t fargs[6] = {t->clear_tid, 1 /* FUTEX_WAKE */, 1, 0, 0, 0};
        GuestSyscall fc = {.number = 98 /* futex */};
        memcpy(fc.args, fargs, sizeof(fargs));
        linux_aarch64_syscall(&t->thread.task, &fc);
        kernel_lock_release(&t->thread.task);
    }
    kernel_task_release(&t->thread.task);
    darwin_guest_thread_detach(&t->thread);
    return NULL;
}

static int64_t hv_clone_thread(HvThread *parent, const GuestContext *regs, const KernelCloneArgs *req) {
    uint64_t flags = req->flags;
    const GuestMemory *memory = &hv.space->memory;
    if (req->stack < 16 || (req->stack & 15)) return -LINUX_EFAULT;
    HvThread *child = calloc(1, sizeof(*child));
    if (!child) return -LINUX_ENOMEM;
    child->init_regs.v = child->init_v;
    guest_context_copy(&child->init_regs, regs);
    child->init_regs.x[0] = 0;
    child->init_regs.sp = req->stack;
    child->tls = (flags & KERNEL_CLONE_SETTLS) ? req->tls : parent->tls;
    child->set_tid = (flags & KERNEL_CLONE_CHILD_SETTID) ? req->child_tid : 0;
    child->clear_tid = (flags & KERNEL_CLONE_CHILD_CLEARTID) ? req->child_tid : 0;

    kernel_task_clone(&child->thread.task, &parent->thread.task);
    int32_t tid = darwin_guest_thread_id(&child->thread.task);
    if (tid < 0) {
        kernel_task_release(&child->thread.task);
        free(child);
        return tid;
    }
    child->thread.tid = tid;

    pthread_t pt;
    int err = darwin_guest_create_host_thread(&pt, hv_child_thread_entry, child);
    if (err) {
        kernel_task_release(&child->thread.task);
        free(child);
        return -darwin_linux_errno(err);
    }
    darwin_guest_thread_attach(&child->thread, pt);
    pthread_detach(pt);
    int64_t visible = kernel_gettid(&child->thread.task);
    if (flags & KERNEL_CLONE_PARENT_SETTID) {
        uint32_t v = (uint32_t)visible;
        guest_copy_out(memory, req->parent_tid, &v, sizeof(v));
    }
    return visible;
}

// ---- Main vCPU Execution Loop -------------------------------------------------------------------

static int hv_vcpu_loop(HvThread *t, int is_main) {
    unsigned char vbuf[32][16];
    GuestContext regs = {.v = vbuf};
    KernelTask *task = &t->thread.task;
    kernel_current = task;

    if (is_main && gdb_rsp_active()) {
        hv_save_context(t, &regs, 0);
        hv_demand_map_page(regs.pc);
        gdb_rsp_stop_context(&regs, &regs.pc, 5 /* SIGTRAP */, 0, task);
        hv_load_context(t, &regs, 0);
        if (gdb_rsp_stepping(task)) {
            hv.api.set_sys(t->vcpu, HV_SYS_MDSCR_EL1, 1ULL /* SS */);
            hv.api.set_reg(t->vcpu, HV_REG_CPSR, (regs.pstate & 0xF0000000ULL) | (1ULL << 21) /* PSTATE.SS */);
        } else {
            hv.api.set_sys(t->vcpu, HV_SYS_MDSCR_EL1, 0ULL);
        }
    }

    for (;;) {
        hv_return_t r = hv.api.vcpu_run(t->vcpu);
        if (r != HV_OK) {
            dprintf(hv.diagnostic_fd, "vmia: hv_vcpu_run failed (%d)\n", (int)r);
            return 125;
        }
        uint32_t reason = t->exit->reason;
        if (reason == HV_EXIT_CANCELED || reason == HV_EXIT_VTIMER) {
            uint64_t cpsr = 0;
            hv.api.get_reg(t->vcpu, HV_REG_CPSR, &cpsr);
            int in_el1 = (cpsr & 0xFU) != 0;
            hv_save_context(t, &regs, in_el1);
            task->regs = &regs;
            kernel_signal_park(task, &regs);
            kernel_signal_deliver(task);
            task->regs = NULL;
            hv_load_context(t, &regs, in_el1);
            if (in_el1) {
                hv_arm_step(t, task);
                hv.api.set_reg(t->vcpu, HV_REG_PC, HV_EL1_BASE + 0x404);
            } else if (gdb_rsp_active() && gdb_rsp_stepping(task)) {
                hv.api.set_sys(t->vcpu, HV_SYS_MDSCR_EL1, 1ULL /* SS */);
                hv.api.set_reg(t->vcpu, HV_REG_CPSR, (regs.pstate & 0xF0000000ULL) | (1ULL << 21) /* PSTATE.SS */);
            }
            continue;
        }
        if (reason != HV_EXIT_EXCEPTION) continue;

        uint64_t esr = 0, far = 0;
        hv.api.get_sys(t->vcpu, HV_SYS_ESR_EL1, &esr);
        hv.api.get_sys(t->vcpu, HV_SYS_FAR_EL1, &far);
        uint32_t ec = (uint32_t)((esr >> 26) & 0x3FULL);

        if (ec == 0x20 || ec == 0x24) {
            if (hv_demand_map_page(far) == 0) {
                hv_arm_step(t, task);
                hv.api.set_reg(t->vcpu, HV_REG_PC, HV_EL1_BASE + 0x408);
                continue;
            }
            hv_save_context(t, &regs, 1);
            task->regs = &regs;
            if (hv.trace) {
                dprintf(hv.diagnostic_fd, "vmia hv fault ec=%#x esr=%#llx far=%#llx pc=%#llx\n",
                        ec, (unsigned long long)esr, (unsigned long long)far, (unsigned long long)regs.pc);
            }
            kernel_signal_fault(task, 11 /* SIGSEGV */, 1, far);
            task->regs = NULL;
            hv_load_context(t, &regs, 1);
            hv.api.set_reg(t->vcpu, HV_REG_PC, HV_EL1_BASE + 0x404);
            continue;
        }

        if (ec == 0x15) {
            hv_save_context(t, &regs, 1);
            GuestSyscall call = {.number = regs.x[8], .regs = &regs};
            for (int i = 0; i < 6; ++i) call.args[i] = regs.x[i];
            regs.orig_x0 = regs.x[0];
            task->regs = &regs;

            GuestSyscallResult result = {0};
            int forked_in_child = 0;
            if (call.number == 96 /* set_tid_address */) {
                t->clear_tid = call.args[0];
                result.value = kernel_gettid(task);
            } else if (call.number == 220 /* clone */ || call.number == 435 /* clone3 */) {
                kernel_lock_acquire(task, KSYS_LOCK_ALL);
                KernelCloneArgs req;
                int kind = call.number == 220
                               ? kernel_clone_decode(GUEST_AARCH64, call.args, &req)
                               : kernel_clone3_decode(&hv.space->memory, task->process->abi->task_size,
                                                      call.args[0], call.args[1], &req);
                if (kind < 0) {
                    result.value = kind;
                } else if (kind == KERNEL_TASK_THREAD) {
                    result.value = hv_clone_thread(t, &regs, &req);
                } else {
                    result.value = kernel_clone_guest(task, req, kind);
                    if (result.value == 0) {
                        forked_in_child = 1;
                        t->clear_tid = (req.flags & KERNEL_CLONE_CHILD_CLEARTID) ? req.child_tid : 0;
                        if (req.stack) regs.sp = req.stack;
                    }
                }
                kernel_lock_release(task);
            } else {
                result = linux_aarch64_syscall(task, &call);
                kernel_lock_release(task);
            }

            if (hv.trace) {
                dprintf(hv.diagnostic_fd, "vmia hv syscall %llu(%#llx,%#llx,%#llx) = %lld [tid=%d]\n",
                        (unsigned long long)call.number, (unsigned long long)call.args[0],
                        (unsigned long long)call.args[1], (unsigned long long)call.args[2],
                        (long long)result.value, t->thread.tid);
            }

            if (result.exited) {
                task->regs = NULL;
                if (!is_main && result.exited == GUEST_EXIT_THREAD) return 0;
                if (gdb_rsp_active()) gdb_rsp_on_exit(task->process, ((int)result.value & 0xff) << 8);
                _exit((int)result.value);
            }

            if (t->exec_pending) {
                t->exec_pending = 0;
                memset(regs.x, 0, sizeof(regs.x));
                memset(regs.v, 0, GUEST_AARCH64_VECTOR_BYTES);
                regs.pstate = 0;
                regs.fpsr = 0;
                regs.fpcr = 0;
                regs.sp = t->pending_sp.value;
                regs.pc = t->pending_entry.value;
                t->tls = 0;
                t->clear_tid = 0;
                hv_load_context(t, &regs, 1);
                hv.api.set_reg(t->vcpu, HV_REG_PC, HV_EL1_BASE + 0x408);
                task->regs = NULL;
                continue;
            }

            if (call.number != 139 /* rt_sigreturn */) regs.x[0] = (uint64_t)result.value;

            if (forked_in_child) {
                task->regs = NULL;
                // Apple Hypervisor.framework forbids hv_vm_create() in a raw fork() child without
                // exec (returning HV_BUSY). Seamlessly hand off the child in-process to the shadow
                // JIT engine, which shares the exact same DarwinGuestSpace and GuestContext.
                darwin_guest_set_engine(&aarch64_guest_engine);
                _exit(fixed_native_run_from_context(hv.space, &regs, t->tls, t->clear_tid,
                                                    hv.diagnostic_fd, hv.trace));
            }

            // Invalidate Stage-1 PTEs on munmap (215) or mprotect (226) so permissions stay coherent.
            int need_tlbi = 0;
            if (call.number == 215 && result.value == 0) {
                pt_unmap_range(call.args[0], call.args[1], 1);
                need_tlbi = 1;
            } else if (call.number == 226 && result.value == 0) {
                pt_unmap_range(call.args[0], call.args[1], 0);
                need_tlbi = 1;
            } else if (call.number == 214 || call.number == 222) {
                need_tlbi = 1;
            }

            kernel_signal_park(task, &regs);
            kernel_signal_deliver(task);
            task->regs = NULL;

            hv_load_context(t, &regs, 1);
            hv_arm_step(t, task);
            hv.api.set_reg(t->vcpu, HV_REG_PC, need_tlbi ? (HV_EL1_BASE + 0x408) : (HV_EL1_BASE + 0x404));
            continue;
        }

        if (ec == 0x32 /* Software Step from EL0 */ || ec == 0x3C /* BRK from EL0 */) {
            hv.api.set_sys(t->vcpu, HV_SYS_MDSCR_EL1, 0ULL);
            hv_save_context(t, &regs, 1);
            if (hv.trace) {
                dprintf(hv.diagnostic_fd, "vmia hv debug ec=%#x esr=%#llx pc=%#llx\n",
                        ec, (unsigned long long)esr, (unsigned long long)regs.pc);
            }
            task->regs = &regs;
            if (gdb_rsp_active()) {
                gdb_rsp_stop_context(&regs, &regs.pc, 5 /* SIGTRAP */, ec == 0x3C, task);
                task->regs = NULL;
                hv_load_context(t, &regs, 1);
                hv_arm_step(t, task);
                hv.api.set_reg(t->vcpu, HV_REG_PC, HV_EL1_BASE + 0x404);
                continue;
            }
            kernel_signal_fault(task, 5 /* SIGTRAP */, 1, regs.pc);
            task->regs = NULL;
            hv_load_context(t, &regs, 1);
            hv.api.set_reg(t->vcpu, HV_REG_PC, HV_EL1_BASE + 0x404);
            continue;
        }

        hv_save_context(t, &regs, 1);
        dprintf(hv.diagnostic_fd, "vmia hv unexpected exception ec=%#x esr=%#llx pc=%#llx far=%#llx\n",
                ec, (unsigned long long)esr, (unsigned long long)regs.pc, (unsigned long long)far);
        return 128 + 4;
    }
}

static int hv_setup_cpu(const char *cpu_name) {
    int baseline = cpu_name ? guest_cpu_baseline_parse(GUEST_AARCH64, cpu_name)
                            : (int)guest_cpu_default_baseline(GUEST_AARCH64);
    if (baseline < 0) {
        dprintf(hv.diagnostic_fd, "vmia: --cpu names no AArch64 CPU baseline\n");
        return -1;
    }
    const char *err = guest_isa_choose(&aarch64_isa_translator, (GuestCpuBaseline)baseline, &hv.cpu, &hv.isa, NULL);
    if (err) {
        dprintf(hv.diagnostic_fd, "vmia: --cpu: %s\n", err);
        return -1;
    }
    return 0;
}

int hv_aarch64_run(DarwinGuestSpace *space, GuestAddress sp, GuestAddress entry,
                   const char *cpu_name, int diagnostic_fd, int trace, int snapshots) {
    hv.diagnostic_fd = diagnostic_fd;
    hv.trace = trace;
    if (hv_setup_cpu(cpu_name)) return 125;
    if (hv_init_vm(space)) return 125;

    HvThread *t = calloc(1, sizeof(*t));
    if (!t) return 125;
    t->thread = (DarwinGuestThread){.task = {.process = darwin_guest_process()}, .tid = (int32_t)getpid()};

    DarwinGuestThread *bootstrap = darwin_guest_thread_current();
    if (bootstrap) darwin_guest_thread_detach(bootstrap);
    darwin_guest_thread_attach(&t->thread, pthread_self());
    darwin_guest_thread_enter(&t->thread);

    static const DarwinSignalEngine sig_eng = {.interrupt = hv_interrupt_guest};
    darwin_guest_set_signal_engine(&sig_eng);

    if (snapshots) {
        hv_snapshot_engine.diagnostic_fd = diagnostic_fd;
        if (darwin_snapshot_gate_start(&hv_snapshot_engine)) return 125;
    }
    int gdb_port = gdb_rsp_port();
    if (gdb_port < 0) {
        dprintf(diagnostic_fd, "vmia: --debug gdb requires a port (1..65535)\n");
        return 125;
    }
    if (gdb_port > 0) {
        static const GdbRspEngineOps gdb_ops = {.invalidate_locked = hv_gdb_invalidate};
        if (gdb_rsp_init(gdb_port, &space->memory, aarch64_gdb_arch_ops(), &gdb_ops, NULL, HV_PAGE_SIZE,
                         diagnostic_fd) != 0) {
            dprintf(diagnostic_fd, "vmia: cannot start gdb-rsp on port %d\n", gdb_port);
            return 125;
        }
    }

    unsigned char zero_v[32][16] = {0};
    GuestContext init_ctx = {.sp = sp.value, .pc = entry.value, .v = zero_v};
    if (hv_init_vcpu(t, &init_ctx)) {
        dprintf(diagnostic_fd, "vmia: hv_vcpu_create failed\n");
        return 125;
    }
    int status = hv_vcpu_loop(t, 1);
    hv_unregister_thread(t);
    hv.api.vcpu_destroy(t->vcpu);
    return status;
}

static int hv_restore_thread(KernelSnapshotRestore *restore, const KernelSnapshotThreadRecord *record,
                             KernelTask **task) {
    if (!record->tid || record->tid > INT32_MAX) return -LINUX_EINVAL;
    HvThread *t = calloc(1, sizeof(*t));
    if (!t) return -LINUX_ENOMEM;
    t->thread = (DarwinGuestThread){.task = {.process = darwin_guest_process()}, .tid = (int32_t)record->tid};
    t->init_regs.v = t->init_v;
    int err = guest_abi_aarch64.context_decode(&t->init_regs, record->regs, record->regs_size);
    if (err) { free(t); return err; }
    t->tls = record->tls;
    t->clear_tid = record->clear_child_tid;
    err = kernel_snapshot_threads_add(restore->host, t, record);
    if (err) { free(t); return err; }
    *task = &t->thread.task;
    return 0;
}

int hv_aarch64_restore(DarwinGuestSpace *space, int diagnostic_fd, int trace, int image, int snapshots,
                       void (*resumed)(const void *context), const void *context) {
    hv.diagnostic_fd = diagnostic_fd;
    hv.trace = trace;
    struct stat status;
    if (fstat(image, &status) || !S_ISREG(status.st_mode) || status.st_size <= 0) return 125;
    size_t size = (size_t)status.st_size;
    void *data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, image, 0);
    if (data == MAP_FAILED) return 125;
    close(image);

    if (hv_init_vm(space)) { munmap(data, size); return 125; }

    GuestCpuModel host;
    if (guest_cpu_host(GUEST_AARCH64, &host)) { munmap(data, size); return 125; }
    MmSpace mm = darwin_space_mm(space);
    KernelSnapshotRestoredThreads threads = {0};
    KernelSnapshotRestore restore = {
        .memory = &mm, .host_cpu = &host, .translator = &aarch64_isa_translator,
        .thread = hv_restore_thread, .host = &threads,
    };
    darwin_guest_checkpoint_restore(&restore);
    int error = kernel_snapshot_restore(&restore, data, size);
    munmap(data, size);
    if (error || !threads.count) {
        dprintf(diagnostic_fd, "vmia: cannot restore checkpoint on hv: %s\n",
                error ? restore.message : "no guest thread");
        return 125;
    }
    kernel_snapshot_restore_release(&restore);
    hv.cpu = restore.cpu;
    hv.isa = restore.isa;
    darwin_guest_image(restore.brk_start, 0, restore.brk);

    HvThread *main_t = threads.threads[0].thread;
    DarwinGuestThread *bootstrap = darwin_guest_thread_current();
    if (bootstrap) darwin_guest_thread_detach(bootstrap);
    darwin_guest_thread_attach(&main_t->thread, pthread_self());
    darwin_guest_thread_enter(&main_t->thread);

    static const DarwinSignalEngine sig_eng = {.interrupt = hv_interrupt_guest};
    darwin_guest_set_signal_engine(&sig_eng);

    if (snapshots) {
        hv_snapshot_engine.diagnostic_fd = diagnostic_fd;
        if (darwin_snapshot_gate_start(&hv_snapshot_engine)) return 125;
    }
    int gdb_port = gdb_rsp_port();
    if (gdb_port < 0) {
        dprintf(diagnostic_fd, "vmia: --debug gdb requires a port (1..65535)\n");
        return 125;
    }
    if (gdb_port > 0) {
        static const GdbRspEngineOps gdb_ops = {.invalidate_locked = hv_gdb_invalidate};
        if (gdb_rsp_init(gdb_port, &space->memory, aarch64_gdb_arch_ops(), &gdb_ops, NULL, HV_PAGE_SIZE,
                         diagnostic_fd) != 0) {
            dprintf(diagnostic_fd, "vmia: cannot start gdb-rsp on port %d\n", gdb_port);
            return 125;
        }
    }

    if (hv_init_vcpu(main_t, &main_t->init_regs)) {
        dprintf(diagnostic_fd, "vmia: hv_vcpu_create failed on restore\n");
        return 125;
    }
    // Spawn any restored secondary threads onto their own hardware vCPUs.
    for (size_t i = 1; i < threads.count; ++i) {
        HvThread *ct = threads.threads[i].thread;
        pthread_t pt;
        if (darwin_guest_create_host_thread(&pt, hv_child_thread_entry, ct)) return 125;
        darwin_guest_thread_attach(&ct->thread, pt);
        pthread_detach(pt);
    }

    if (resumed) resumed(context);
    int exit_status = hv_vcpu_loop(main_t, 1);
    hv_unregister_thread(main_t);
    hv.api.vcpu_destroy(main_t->vcpu);
    return exit_status;
}
