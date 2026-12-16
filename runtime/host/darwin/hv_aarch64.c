// Apple Hypervisor.framework AArch64 M:N backend (host/darwin/hv_aarch64.h).
//
// Runs unmodified AArch64 Linux ELFs natively in EL0 on Apple Silicon via Hypervisor.framework
// (loaded dynamically via dlopen so builds never require linking -framework Hypervisor).
//
// Architecture (unified M:N scheduler + single-VM multi-process):
//   - One hv_vm_t hosts all guest processes and threads of the instance.
//   - Each guest process (HvProcess) owns an independent 8 GiB DarwinGuestSpace and IPA slice.
//     Stage-1 has a 16-bit ASID and uses either three levels for 16 KiB guest pages or four for
//     4 KiB guest pages. Stage-2 maps at Hypervisor.framework's 16 KiB alignment.
//     fork() and vfork()+execve() run 100% natively in hv via core/task/inprocess.h.
//   - Host pthreads each own one persistent hv_vcpu_t and pull guest threads from core/sched.
//     At most 16 run guest code. The pool has a hard limit of 32 including synchronous waits.
//   - Preemption uses ARM64 hardware vTimer (4 ms CNTV_CVAL_EL0 -> HV_EXIT_VTIMER, armed only when
//     other runnable threads exist) plus hv_vcpus_exit() for immediate cross-worker kick/freeze.
//   - Bidirectional live migration with `shadow` (fixed_native.c) works via DarwinSnapshotEngine.

#include "host/darwin/hv_aarch64.h"
#include "host/darwin/hv_aarch64_vm.h"

#include "abi/aarch64/context.h"
#include "abi/cpu_model.h"
#include "abi/guest_abi.h"
#include "abi/isa_policy.h"
#include "arch/aarch64/insn_isa.h"
#include "core/event/epoll.h"
#include "core/event/kernel_lock.h"
#include "core/event/park.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/task/exec_hooks.h"
#include "core/sched/sched.h"
#include "core/snapshot/snapshot.h"
#include "core/task/clock.h"
#include "core/task/inprocess.h"
#include "core/task/program.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"
#include "engine/shadow/aarch64.h"
#include "engine/shadow/gdb_rsp.h"
#include "host/darwin/darwin_guest.h"
#include "host/posix/host_events.h"
#include "host/posix/pty_bridge.h"
#include "host/darwin/fixed_native.h"
#include "host/darwin/snapshot_gate.h"
#include "host/posix/errno_map.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <os/object.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// ---- Debug Options ------------------------------------------------------------------------------

const DebugOptionInfo hv_aarch64_debug_options[] = {
    {"engine", "VALUE", "alias for --engine (auto, shadow, or hv)"},
    {"boot-clock", NULL, "start guest monotonic and boot clocks when the instance begins"},
    {"psi-5.10", NULL, "use Linux 5.10 memory PSI trigger windows"},
    {"aarch64-4k", NULL, "use 4 KiB AArch64 guest pages with --engine hv"},
    {"hv-vcpus", "N", "maximum concurrent guest vCPUs in the hv M:N pool (default: min(host CPUs, 16))"},
    {NULL, NULL, NULL},
};

// ---- Stage-1 Page Table & IPA Layout (47-bit VA, 40-bit IPA) ----------------------------
//
// Global 40-bit IPA map (1 TiB):
//   [0x200000000, 0x200004000)                 : shared EL1 vector & eret/tlbi trampoline (16 KiB)
//   [0x200004000, 0x200004000 + 120 * 4 MiB)   : per-process Stage-1 page-table pools
//   [0x400000000 + slot * 8 GiB, +8 GiB)       : per-process guest RAM (up to 120 concurrent procs)
//
// Each guest process has its own TTBR0_EL1 and ASID. The 4 KiB mode also
// supports sparse mappings across this VA range and relocates its mmap arena at exec.

enum {
    HV_PT_MAX_BYTES = 4 << 20,
    HV_PT_LARGE_BYTES = 1 << 20,
    HV_MAX_PROCS = 120,
    HV_MAX_VCPUS = 16,
    // Extra host stacks for outstanding synchronous calls. Only the
    // configured number of slices may execute guest code concurrently.
    HV_MAX_WORKERS = 2 * HV_MAX_VCPUS,
    HV_SLICE_MS = 4,
};

static const uint64_t HV_GUEST_VA_SIZE = UINT64_C(8) << 30;
static const uint64_t HV_EL1_VA = DARWIN_HV_EL0_END;
static const uint64_t HV_EL1_IPA = HV_EL1_BASE;
static const uint64_t HV_PT_IPA_BASE = UINT64_C(0x200004000);
static const uint64_t HV_PROC_IPA_BASE = UINT64_C(0x400000000);
static const uint64_t HV_PROC_IPA_STRIDE = UINT64_C(8) << 30;

static const uint64_t PTE_NG = 1ULL << 11;

// ---- Forward Declarations & State ---------------------------------------------------------------

typedef struct HvProcess HvProcess;
typedef struct HvThread HvThread;

struct HvThread {
    KernelSchedThread sched; // MUST be first field for (HvThread *)st
    DarwinGuestThread dthread;
    HvProcess *proc;
    GuestContext regs;
    GuestSyscall call;
    unsigned char vbuf[32][16];
    uint64_t tls;
    uint64_t set_tid;
    uint64_t clear_tid;
    int gdb_initial_stop_done;
    int parked_syscall;
    int need_tlbi;
    int exit_code;
    int exec_pending;
    GuestAddress pending_sp;
    GuestAddress pending_entry;
    int heap_allocated;
};

struct HvProcess {
    DarwinGuestSpace own_space;
    DarwinGuestSpace *space;
    KernelProcess *process;
    GuestFdTable *files;
    KernelFiles *kernel_files;
    int slot;
    uint64_t ipa_base;
    uint64_t next_ipa;
    uint64_t *free_ipas;
    size_t free_ipa_count;
    size_t free_ipa_cap;
    uint64_t pt_ipa_base;
    unsigned char *pt_pool;
    size_t pt_used;
    uint64_t *l1_table;
    uint64_t l1_ipa;
    pthread_mutex_t pt_lock;
    uint64_t resident; // bytes covered by valid EL0 PTEs under pt_lock
    _Atomic uint64_t tlb_gen;
    _Atomic size_t live_threads;
    int exit_code;
    HvThread *first;
};

typedef struct {
    uint32_t worker_id;
    hv_vcpu_t vcpu;
    hv_vcpu_exit_t *exit;
    _Atomic int vcpu_created;
    uint64_t last_ttbr0;
    uint64_t last_tlb_gen;
    uint64_t slice_ticks;
    int timer_armed;
    pthread_t host_thread;
} HvWorker;

static struct {
    HvApi api;
    int vm_ready;
    unsigned proc_limit;
    unsigned char *el1_page;

    HvProcess root;
    HvProcess *procs[HV_MAX_PROCS];
    pthread_mutex_t procs_lock;

    KernelInprocess *inprocess;
    KernelSched sched;
    KernelSchedHost sched_host;
    int wake_pipe[2];
    int kick_pipe[2];

    HvWorker workers[HV_MAX_WORKERS];
    _Atomic uint64_t tlb_generation;
    uint32_t max_workers;
    uint32_t workers_spawned;
    pthread_mutex_t workers_lock;

    GuestCpuModel cpu;
    GuestIsaPolicy isa;
    const char *engine;
    int diagnostic_fd;
    int trace;
} hv;

void hv_aarch64_set_engine(const char *engine) { hv.engine = engine; }

int hv_aarch64_selected(void) {
    if (hv.engine) {
        if (strcmp(hv.engine, "hv") == 0) return 1;
        if (strcmp(hv.engine, "shadow") == 0) return 0;
    }
    const char *e = debug_option("engine");
    return e && strcmp(e, "hv") == 0;
}

static __thread HvWorker *current_worker;

// ---- Per-Process Stage-1 Page Table & IPA Management --------------------------------------------

static int hv_proc_alloc_slot(HvProcess *proc) {
    pthread_mutex_lock(&hv.procs_lock);
    for (unsigned i = 0; i < hv.proc_limit; ++i) {
        if (!hv.procs[i]) {
            hv.procs[i] = proc;
            proc->slot = i;
            proc->ipa_base = HV_PROC_IPA_BASE + (uint64_t)i * HV_PROC_IPA_STRIDE;
            proc->pt_ipa_base = HV_PT_IPA_BASE + (uint64_t)i * HV_PT_MAX_BYTES;
            pthread_mutex_unlock(&hv.procs_lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&hv.procs_lock);
    return -LINUX_ENOMEM;
}

static void hv_proc_free_slot(HvProcess *proc) {
    pthread_mutex_lock(&hv.procs_lock);
    if (proc->slot >= 0 && proc->slot < HV_MAX_PROCS && hv.procs[proc->slot] == proc)
        hv.procs[proc->slot] = NULL;
    pthread_mutex_unlock(&hv.procs_lock);
}

static HvProcess *hv_process_of(const KernelProcess *p) {
    if (hv.root.process == p) return &hv.root;
    pthread_mutex_lock(&hv.procs_lock);
    for (int i = 0; i < HV_MAX_PROCS; ++i) {
        if (hv.procs[i] && hv.procs[i]->process == p) {
            HvProcess *found = hv.procs[i];
            pthread_mutex_unlock(&hv.procs_lock);
            return found;
        }
    }
    pthread_mutex_unlock(&hv.procs_lock);
    return &hv.root;
}

static unsigned pt_page_shift(const HvProcess *proc) {
    return proc->space->memory.page_size == 4096 ? 12 : 14;
}

static unsigned pt_top_shift(const HvProcess *proc) { return pt_page_shift(proc) == 12 ? 39 : 36; }

static size_t pt_pool_size(const HvProcess *proc) {
    return pt_page_shift(proc) == 12 ? HV_PT_MAX_BYTES : HV_PT_LARGE_BYTES;
}

static uint64_t pt_address_mask(const HvProcess *proc) {
    return UINT64_C(0x0000ffffffffffff) & ~(uint64_t)(proc->space->memory.page_size - 1);
}

static uint64_t *pt_alloc_page_locked(HvProcess *proc, uint64_t *ipa_out) {
    size_t page = proc->space->memory.page_size;
    if (proc->pt_used >= pt_pool_size(proc) / page) return NULL;
    size_t offset = proc->pt_used++ * page;
    uint64_t *p = (uint64_t *)(proc->pt_pool + offset);
    memset(p, 0, page);
    *ipa_out = proc->pt_ipa_base + offset;
    return p;
}

static uint64_t proc_ipa_alloc_locked(HvProcess *proc) {
    if (proc->free_ipa_count > 0) return proc->free_ipas[--proc->free_ipa_count];
    if (proc->next_ipa + HV_PAGE_SIZE > proc->ipa_base + HV_GUEST_VA_SIZE) return 0;
    uint64_t ipa = proc->next_ipa;
    proc->next_ipa += HV_PAGE_SIZE;
    return ipa;
}

static void proc_ipa_free_locked(HvProcess *proc, uint64_t ipa) {
    if (ipa < proc->ipa_base || ipa >= proc->ipa_base + HV_GUEST_VA_SIZE) return;
    if (proc->free_ipa_count == proc->free_ipa_cap) {
        size_t cap = proc->free_ipa_cap ? proc->free_ipa_cap * 2 : 256;
        uint64_t *grown = realloc(proc->free_ipas, cap * sizeof(*grown));
        if (!grown) return;
        proc->free_ipas = grown;
        proc->free_ipa_cap = cap;
    }
    proc->free_ipas[proc->free_ipa_count++] = ipa;
}

static uint64_t *pt_leaf_locked(HvProcess *proc, uint64_t va, int create) {
    unsigned page_shift = pt_page_shift(proc), index_bits = page_shift - 3;
    uint64_t index_mask = (UINT64_C(1) << index_bits) - 1, address_mask = pt_address_mask(proc);
    uint64_t *table = proc->l1_table;
    for (unsigned shift = pt_top_shift(proc); shift > page_shift; shift -= index_bits) {
        uint64_t *entry = &table[(va >> shift) & index_mask];
        uint64_t ipa;
        if (*entry & PTE_VALID) {
            ipa = *entry & address_mask;
            table = (uint64_t *)(proc->pt_pool + (ipa - proc->pt_ipa_base));
        } else {
            if (!create) return NULL;
            table = pt_alloc_page_locked(proc, &ipa);
            if (!table) return NULL;
            *entry = ipa | PTE_VALID | PTE_TABLE;
        }
    }
    return &table[(va >> page_shift) & index_mask];
}

static int pt_map_page_locked(HvProcess *proc, uint64_t va, uint64_t ipa, uint64_t flags) {
    uint64_t *entry = pt_leaf_locked(proc, va, 1);
    if (!entry) return -1;
    *entry = (ipa & pt_address_mask(proc)) | PTE_VALID | PTE_PAGE | PTE_AF | PTE_SH_INNER | flags;
    return 0;
}

// One host page can back adjacent leaves at a shifted guest address.
// Both mapping paths stay inside one leaf table. Look up to one host
// page in either direction before retiring this particular IPA.
static void pt_drop_leaf_locked(HvProcess *proc, uint64_t *table, size_t index, int recycle) {
    uint64_t mask = pt_address_mask(proc) & ~(uint64_t)(HV_PAGE_SIZE - 1);
    uint64_t ipa = table[index] & mask;
    table[index] = 0;
    if (ipa < proc->ipa_base || ipa >= proc->ipa_base + HV_GUEST_VA_SIZE) return;
    proc->resident -= proc->space->memory.page_size;
    size_t count = HV_PAGE_SIZE / proc->space->memory.page_size;
    size_t entries = proc->space->memory.page_size / sizeof(*table);
    size_t first = index >= count - 1 ? index - (count - 1) : 0;
    size_t limit = index + count < entries ? index + count : entries;
    for (size_t i = first; i < limit; ++i)
        if ((table[i] & PTE_VALID) && (table[i] & mask) == ipa) return;
    hv.api.vm_unmap(ipa, HV_PAGE_SIZE);
    if (recycle) proc_ipa_free_locked(proc, ipa);
}

// A generation names one version of a process's translations even after its ASID is reused.
static uint64_t next_tlb_generation(void) {
    return atomic_fetch_add_explicit(&hv.tlb_generation, 1, memory_order_relaxed) + 1;
}

// Walk only populated page-table branches, even for a munmap across a large unmapped hole.
static int pt_unmap_locked(HvProcess *proc, uint64_t *table, unsigned shift, uint64_t start, uint64_t end) {
    unsigned page_shift = pt_page_shift(proc), index_bits = page_shift - 3;
    uint64_t span = UINT64_C(1) << shift, index_mask = (UINT64_C(1) << index_bits) - 1;
    uint64_t address_mask = pt_address_mask(proc);
    int changed = 0;
    for (uint64_t at = start & ~(span - 1); at < end; at += span) {
        uint64_t *entry = &table[(at >> shift) & index_mask];
        if (!(*entry & PTE_VALID)) continue;
        uint64_t ipa = *entry & address_mask;
        if (shift == page_shift) {
            pt_drop_leaf_locked(proc, table, (size_t)(entry - table), 1);
            changed = 1;
        } else {
            uint64_t *next = (uint64_t *)(proc->pt_pool + (ipa - proc->pt_ipa_base));
            uint64_t first = at > start ? at : start, last = at + span < end ? at + span : end;
            changed |= pt_unmap_locked(proc, next, shift - index_bits, first, last);
        }
    }
    return changed;
}

static void publish_resident(HvProcess *proc) {
    KernelProcessTable *table = proc->process->instance->processes;
    _Atomic uint64_t *counter = table ? kernel_ptable_resident(table, proc->process->pid) : NULL;
    if (counter) atomic_store_explicit(counter, proc->resident, memory_order_relaxed);
}

static void pt_unmap_range(HvProcess *proc, uint64_t start, size_t size) {
    uint64_t end = size > UINT64_MAX - start ? UINT64_MAX : start + size;
    if (end > HV_EL1_VA) end = HV_EL1_VA;
    if (darwin_space_managed(proc->space)) {
        if (end > proc->space->high) end = proc->space->high;
        if (start < proc->space->low) start = proc->space->low;
    }
    if (start >= end) return;
    pthread_mutex_lock(&proc->pt_lock);
    if (pt_unmap_locked(proc, proc->l1_table, pt_top_shift(proc), start, end)) {
        publish_resident(proc);
        atomic_store_explicit(&proc->tlb_gen, next_tlb_generation(), memory_order_release);
    }
    pthread_mutex_unlock(&proc->pt_lock);
}

static void hv_invalidate(void *backend, uint64_t start, size_t size) {
    pt_unmap_range(backend, start, size);
}

static void hv_host_wait(void *backend) { (void)backend; }

static const ExecHooks hv_exec_hooks = {
    .invalidate = hv_invalidate, .host_block = hv_host_wait, .host_unblock = hv_host_wait,
};

static int pt_map_vectors(HvProcess *proc) {
    size_t page = proc->space->memory.page_size;
    for (size_t offset = 0; offset < HV_PAGE_SIZE; offset += page)
        if (pt_map_page_locked(proc, HV_EL1_VA + offset, HV_EL1_IPA + offset, 0)) return -LINUX_ENOMEM;
    return 0;
}

static int hv_proc_init_pt(HvProcess *proc) {
    pthread_mutex_init(&proc->pt_lock, NULL);
    atomic_init(&proc->tlb_gen, next_tlb_generation());
    size_t pt_bytes = pt_pool_size(proc);
    proc->pt_pool = mmap(NULL, pt_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (proc->pt_pool == MAP_FAILED) {
        proc->pt_pool = NULL;
        return -LINUX_ENOMEM;
    }
    if (hv.api.vm_map(proc->pt_pool, proc->pt_ipa_base, pt_bytes, HV_MEM_READ | HV_MEM_WRITE) != HV_OK) {
        munmap(proc->pt_pool, pt_bytes);
        proc->pt_pool = NULL;
        return -LINUX_ENOMEM;
    }
    proc->pt_used = 0;
    proc->l1_table = pt_alloc_page_locked(proc, &proc->l1_ipa);
    // Map shared EL1 vector & eret/tlbi trampoline into this process's Stage-1 page table (EL1-only).
    int error = pt_map_vectors(proc);
    if (!error) exec_hooks_set(&proc->space->memory, &hv_exec_hooks, proc);
    return error;
}

static void pt_clear_locked(HvProcess *proc, uint64_t *table, unsigned shift) {
    unsigned page_shift = pt_page_shift(proc), index_bits = page_shift - 3;
    for (size_t i = 0; i < (size_t)1 << index_bits; ++i) {
        if (!(table[i] & PTE_VALID)) continue;
        uint64_t ipa = table[i] & pt_address_mask(proc);
        if (shift == page_shift) {
            pt_drop_leaf_locked(proc, table, i, 0);
            continue;
        } else {
            uint64_t *next = (uint64_t *)(proc->pt_pool + (ipa - proc->pt_ipa_base));
            pt_clear_locked(proc, next, shift - index_bits);
        }
        table[i] = 0;
    }
}

static void hv_proc_unmap_all_locked(HvProcess *proc) {
    if (proc->l1_table) pt_clear_locked(proc, proc->l1_table, pt_top_shift(proc));
    proc->next_ipa = proc->ipa_base;
    proc->free_ipa_count = 0;
}

static void hv_proc_reset_pt(HvProcess *proc) {
    pthread_mutex_lock(&proc->pt_lock);
    hv_proc_unmap_all_locked(proc);
    proc->pt_used = 0;
    proc->l1_table = pt_alloc_page_locked(proc, &proc->l1_ipa);
    pt_map_vectors(proc);
    atomic_store_explicit(&proc->tlb_gen, next_tlb_generation(), memory_order_release);
    pthread_mutex_unlock(&proc->pt_lock);
}

static void hv_proc_destroy_pt(HvProcess *proc) {
    if (!proc->pt_pool) return;
    exec_hooks_set(&proc->space->memory, NULL, NULL);
    pthread_mutex_lock(&proc->pt_lock);
    hv_proc_unmap_all_locked(proc);
    pthread_mutex_unlock(&proc->pt_lock);
    hv.api.vm_unmap(proc->pt_ipa_base, pt_pool_size(proc));
    munmap(proc->pt_pool, pt_pool_size(proc));
    proc->pt_pool = NULL;
    pthread_mutex_destroy(&proc->pt_lock);
}

static int hv_init_vm(void) {
    if (hv.vm_ready) return 0;
    if (hv_aarch64_api_load(&hv.api)) {
        dprintf(hv.diagnostic_fd, "vmia: cannot load Hypervisor.framework\n");
        return -1;
    }
    // Hypervisor.framework defaults to a 36-bit IPA space even on CPUs that
    // allow 40 bits. Size the process table to addresses the VM can map.
    hv_vm_config_t (*create_config)(void) = dlsym(hv.api.lib, "hv_vm_config_create");
    hv_return_t (*get_max)(uint32_t *) = dlsym(hv.api.lib, "hv_vm_config_get_max_ipa_size");
    hv_return_t (*set_size)(hv_vm_config_t, uint32_t) = dlsym(hv.api.lib, "hv_vm_config_set_ipa_size");
    hv_vm_config_t config = NULL;
    uint32_t bits = 36, max_bits;
    if (create_config && get_max && set_size && get_max(&max_bits) == HV_OK) {
        uint32_t wanted = max_bits < 40 ? max_bits : 40;
        config = create_config();
        if (config && set_size(config, wanted) == HV_OK) bits = wanted;
    }
    hv_return_t r = hv.api.vm_create(config);
    if (config) os_release(config);
    if (r != HV_OK) {
        dprintf(hv.diagnostic_fd, "vmia: hv_vm_create failed (%d); needs com.apple.security.hypervisor entitlement\n",
                (int)r);
        return -1;
    }
    uint64_t slots = ((UINT64_C(1) << bits) - HV_PROC_IPA_BASE) / HV_PROC_IPA_STRIDE;
    hv.proc_limit = slots < HV_MAX_PROCS ? (unsigned)slots : HV_MAX_PROCS;
    hv.el1_page = mmap(NULL, HV_PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (hv.el1_page == MAP_FAILED) return -1;
    hv_aarch64_init_vectors((uint32_t *)hv.el1_page);

    if (hv.api.vm_map(hv.el1_page, HV_EL1_IPA, HV_PAGE_SIZE, HV_MEM_READ | HV_MEM_EXEC) != HV_OK) {
        dprintf(hv.diagnostic_fd, "vmia: hv_vm_map EL1 page failed\n");
        return -1;
    }
    pthread_mutex_init(&hv.procs_lock, NULL);
    pthread_mutex_init(&hv.workers_lock, NULL);
    if (pipe(hv.wake_pipe) != 0) return -1;
    fcntl(hv.wake_pipe[0], F_SETFL, O_NONBLOCK);
    fcntl(hv.wake_pipe[1], F_SETFL, O_NONBLOCK);
    fcntl(hv.wake_pipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(hv.wake_pipe[1], F_SETFD, FD_CLOEXEC);
    hv.vm_ready = 1;
    return 0;
}

// Measure only the host mapping call. Page-table work remains part of runtime CPU.
static hv_return_t map_backing(uintptr_t host, uint64_t ipa, size_t length, uint64_t access) {
    KernelTask *task = kernel_current;
    int recording = task && task->record.log;
    uint64_t start = recording ? host_clock_monotonic_ns() : 0;
    hv_return_t result = hv.api.vm_map((void *)host, ipa, length, access);
    if (recording)
        record_mapping(task, length, host_clock_monotonic_ns() - start, length > HV_PAGE_SIZE, result == HV_OK);
    return result;
}

// Try a sequential run of whole host pages. mm and pt_lock keep the
// backing, permissions, free stack and leaves stable until publication.
// No speculative access to file, device, lazy restore or paged COW data.
static int map_run_locked(HvProcess *proc, const GuestRegion *region, uint64_t va, uintptr_t bytes,
                          uint64_t *entry, uint64_t flags, uint64_t access) {
    const GuestMemory *mem = &proc->space->memory;
    if ((bytes & (HV_PAGE_SIZE - 1)) || mem->lazy || mem->paged || region->file ||
        (region->permissions & (GUEST_ANONYMOUS | GUEST_SHARED | GUEST_SYSV_SHARED)) != GUEST_ANONYMOUS)
        return 0;
    size_t page = mem->page_size;
    size_t entries = page / sizeof(*entry);
    size_t index = (va / page) & (entries - 1);
    if (!index || !(entry[-1] & PTE_VALID)) return 0;
    uint64_t limit = region->size - (va - region->start.value);
    if (limit > HV_EL1_VA - va) limit = HV_EL1_VA - va;
    if (darwin_space_managed(proc->space) && limit > proc->space->high - va) limit = proc->space->high - va;
    size_t length = 4 * HV_PAGE_SIZE;
    if (length > limit) length = (size_t)limit;
    if (length > (entries - index) * page) length = (entries - index) * page;
    if (length < 2 * HV_PAGE_SIZE) return 0;
    length = guest_memory_piece(mem, va, length);
    for (size_t i = 0; i < length / page; ++i) {
        if (entry[i] & PTE_VALID) {
            length = i * page;
            break;
        }
    }
    length &= ~(size_t)(HV_PAGE_SIZE - 1);
    if (length < 2 * HV_PAGE_SIZE) return 0;

    // Reuse a contiguous tail if possible. Fragmented space is consumed
    // by the single-page allocator instead of growing the IPA high water.
    size_t n = length / HV_PAGE_SIZE;
    uint64_t ipa = proc->next_ipa;
    int recycled = proc->free_ipa_count >= n;
    if (recycled) {
        const uint64_t *tail = proc->free_ipas + proc->free_ipa_count - n;
        ipa = tail[0];
        for (size_t i = 1; i < n; ++i)
            if (tail[i] != ipa + i * HV_PAGE_SIZE) return 0;
    } else if (ipa + length > proc->ipa_base + HV_GUEST_VA_SIZE) return 0;
    if (map_backing(bytes, ipa, length, access) != HV_OK) return 0;
    if (recycled) proc->free_ipa_count -= n;
    else proc->next_ipa += length;
    for (size_t off = 0; off < length; off += page)
        entry[off / page] = (ipa + off) | PTE_VALID | PTE_PAGE | PTE_AF | PTE_SH_INNER | flags;
    proc->resident += length;
    publish_resident(proc);
    return 1;
}

static int hv_proc_demand_map(HvProcess *proc, uint64_t va, unsigned access) {
    GuestMemory *mem = &proc->space->memory;
    uint64_t page_va = va & ~(uint64_t)(mem->page_size - 1);
    // A fixed ELF can use separate backing in DARWIN_SPACE_HOST, which
    // has no arena bounds. Its region table still governs every access.
    if (page_va >= HV_EL1_VA) return 1;
    if (darwin_space_managed(proc->space) && (page_va < proc->space->low || page_va >= proc->space->high))
        return 1;

    kernel_rwlock_read_lock(&proc->process->locks.mm);
    kernel_mm_external_held(1);
    const GuestRegion *region = &mem->stack;
    if (page_va - region->start.value >= region->size) {
        size_t index = 0;
        region = guest_memory_region_near(mem, page_va, &index) ? guest_region_at(mem, index) : NULL;
    }
    int fault = region ? 2 : 1;
    if (region && (region->permissions & access) == access) {
        uintptr_t bytes = (uintptr_t)guest_memory_data(mem, page_va);
        if (bytes) {
            // EL0 translations are scoped to the ASID in TTBR0. The shared EL1 vectors
            // have the same mapping in every page table and stay global.
            uint64_t flags = PTE_NG | PTE_PXN | (region->permissions & GUEST_WRITE ? PTE_AP_EL0_RW : PTE_AP_EL0_RO);
            if (!(region->permissions & GUEST_EXEC)) flags |= PTE_UXN;
            pthread_mutex_lock(&proc->pt_lock);
            uint64_t *entry = pt_leaf_locked(proc, page_va, 1);
            if (entry && (*entry & PTE_VALID)) {
                // Another vCPU can have answered the same translation fault.
                fault = 0;
            } else if (entry) {
                if (!proc->next_ipa) proc->next_ipa = proc->ipa_base;
                uintptr_t host = bytes & ~(uintptr_t)(HV_PAGE_SIZE - 1);
                // Stage 2 cannot wire an O_RDONLY shared file view for writing.
                // The backing can be wired with the same access as the guest PTE.
                uint64_t access_mask = HV_MEM_READ;
                if (region->permissions & GUEST_WRITE) access_mask |= HV_MEM_WRITE;
                if (region->permissions & GUEST_EXEC) access_mask |= HV_MEM_EXEC;
                int mapped = map_run_locked(proc, region, page_va, bytes, entry, flags, access_mask);
                uint64_t ipa = mapped ? 0 : proc_ipa_alloc_locked(proc);
                hv_return_t result = ipa ? map_backing(host, ipa, HV_PAGE_SIZE, access_mask) : -1;
                if (mapped) {
                    fault = 0;
                } else if (ipa && result == HV_OK) {
                    // Stage 2 already covers the whole host page. Install
                    // only leaves in this guest block that share both the
                    // same region (permissions) and the same host page.
                    uint64_t base = page_va & ~(uint64_t)(HV_PAGE_SIZE - 1);
                    // Under the mm read lock, a single backing extent gives all
                    // sibling addresses. Split blocks still need per-leaf translation.
                    int contiguous = mem->page_size < HV_PAGE_SIZE &&
                                     guest_memory_piece(mem, base, HV_PAGE_SIZE) == HV_PAGE_SIZE;
                    uint64_t *leaves = entry - (page_va - base) / mem->page_size;
                    for (size_t off = 0; off < HV_PAGE_SIZE; off += mem->page_size) {
                        if (base + off - region->start.value >= region->size) continue;
                        uint64_t *leaf = &leaves[off / mem->page_size];
                        if (*leaf & PTE_VALID) continue;
                        uintptr_t at = bytes;
                        if (contiguous) at = bytes - (page_va - base) + off;
                        else if (base + off != page_va) at = (uintptr_t)guest_memory_data(mem, base + off);
                        if (at - host >= HV_PAGE_SIZE) continue;
                        *leaf = (ipa + (at - host)) | PTE_VALID | PTE_PAGE | PTE_AF | PTE_SH_INNER | flags;
                        proc->resident += mem->page_size;
                    }
                    publish_resident(proc);
                    fault = 0;
                } else {
                    if (hv.trace)
                        dprintf(hv.diagnostic_fd, "vmia hv demand_map %#llx: host=%p hv_vm_map=%d\n",
                                (unsigned long long)page_va, (void *)host, (int)result);
                    if (ipa) proc_ipa_free_locked(proc, ipa);
                }
            }
            pthread_mutex_unlock(&proc->pt_lock);
        }
    }
    kernel_mm_external_held(-1);
    kernel_rwlock_read_unlock(&proc->process->locks.mm);
    return fault;
}

// ---- vCPU Register Sync & Hardware vTimer -------------------------------------------------------

static uint64_t read_cntvct(void) {
    uint64_t v = 0;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
}

static uint64_t read_cntfrq(void) {
    uint64_t f = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? f : 24000000ULL;
}

static void hv_save_context(hv_vcpu_t vcpu, HvThread *t, int from_el1) {
    GuestContext *ctx = &t->regs;
    for (int i = 0; i < 31; ++i) hv.api.get_reg(vcpu, (uint32_t)(HV_REG_X0 + i), &ctx->x[i]);
    hv.api.get_sys(vcpu, HV_SYS_SP_EL0, &ctx->sp);
    if (from_el1) {
        hv.api.get_sys(vcpu, HV_SYS_ELR_EL1, &ctx->pc);
        hv.api.get_sys(vcpu, HV_SYS_SPSR_EL1, &ctx->pstate);
    } else {
        hv.api.get_reg(vcpu, HV_REG_PC, &ctx->pc);
        hv.api.get_reg(vcpu, HV_REG_CPSR, &ctx->pstate);
    }
    ctx->pstate &= 0xF0000000ULL;
    uint64_t fpsr = 0, fpcr = 0;
    hv.api.get_reg(vcpu, HV_REG_FPSR, &fpsr);
    hv.api.get_reg(vcpu, HV_REG_FPCR, &fpcr);
    ctx->fpsr = (uint32_t)fpsr;
    ctx->fpcr = (uint32_t)fpcr;
    for (int i = 0; i < 32; ++i) {
        hv_simd_q_t q = {0};
        hv.api.get_simd(vcpu, (uint32_t)i, &q);
        memcpy(ctx->v[i], &q, 16);
    }
    hv.api.get_sys(vcpu, HV_SYS_TPIDR_EL0, &t->tls);
}

static void hv_load_context(hv_vcpu_t vcpu, const HvThread *t, int to_el1) {
    const GuestContext *ctx = &t->regs;
    for (int i = 0; i < 31; ++i) hv.api.set_reg(vcpu, (uint32_t)(HV_REG_X0 + i), ctx->x[i]);
    hv.api.set_sys(vcpu, HV_SYS_SP_EL0, ctx->sp);
    uint64_t pstate = ctx->pstate & 0xF0000000ULL;
    if (to_el1) {
        hv.api.set_sys(vcpu, HV_SYS_ELR_EL1, ctx->pc);
        hv.api.set_sys(vcpu, HV_SYS_SPSR_EL1, pstate);
    } else {
        hv.api.set_reg(vcpu, HV_REG_PC, ctx->pc);
        hv.api.set_reg(vcpu, HV_REG_CPSR, pstate);
    }
    hv.api.set_reg(vcpu, HV_REG_FPSR, ctx->fpsr);
    hv.api.set_reg(vcpu, HV_REG_FPCR, ctx->fpcr);
    for (int i = 0; i < 32; ++i) {
        hv_simd_q_t q;
        memcpy(&q, ctx->v[i], 16);
        hv.api.set_simd(vcpu, (uint32_t)i, q);
    }
    hv.api.set_sys(vcpu, HV_SYS_TPIDR_EL0, t->tls);
}

static int hv_worker_init_vcpu(HvWorker *w) {
    if (hv.api.vcpu_create(&w->vcpu, &w->exit, NULL) != HV_OK) return -1;
    w->slice_ticks = (read_cntfrq() * HV_SLICE_MS) / 1000ULL;
    // Align guest CNTVCT_EL0 (mach_absolute_time() - offset) with host CNTVCT_EL0 so the vDSO
    // clock_gettime fast path and 4 ms vTimer compare values use the exact same counter domain.
    hv.api.set_vtimer_offset(w->vcpu, mach_absolute_time() - read_cntvct());

    hv_aarch64_prepare_vcpu(&hv.api, w->vcpu, HV_EL1_VA, pt_page_shift(&hv.root), 0, 0);
    atomic_store_explicit(&w->vcpu_created, 1, memory_order_release);
    return 0;
}

static uintptr_t hv_cpu_worker(void) { return (uintptr_t)pthread_self(); }

static void hv_worker_arm_vtimer(HvWorker *w, int enable) {
    // Multiple syscalls in a single slice must share its original deadline.
    if (w->timer_armed == enable) return;
    w->timer_armed = enable;
    if (enable) {
        hv.api.set_sys(w->vcpu, HV_SYS_CNTV_CVAL_EL0, read_cntvct() + w->slice_ticks);
        hv.api.set_sys(w->vcpu, HV_SYS_CNTV_CTL_EL0, 1ULL);
        hv.api.set_vtimer_mask(w->vcpu, false);
    } else {
        hv.api.set_sys(w->vcpu, HV_SYS_CNTV_CTL_EL0, 0ULL);
    }
}

static void hv_worker_check_vtimer(HvWorker *w) {
    if (!w->timer_armed && kernel_sched_needs_service(&hv.sched)) hv_worker_arm_vtimer(w, 1);
}

// ---- M:N Worker Pool (Lazy Spawn + Single Poller + Kick) ----------------------------------------

static void *hv_worker_thread_main(void *arg) {
    HvWorker *w = arg;
    current_worker = w;
    if (hv_worker_init_vcpu(w) != 0) return NULL;
    kernel_sched_run_worker(&hv.sched, w->worker_id);
    atomic_store_explicit(&w->vcpu_created, 0, memory_order_release);
    hv.api.vcpu_destroy(w->vcpu);
    return NULL;
}

static void hv_ensure_workers(void *ctx, size_t target) {
    (void)ctx;
    pthread_mutex_lock(&hv.workers_lock);
    // Ordinary clone/fork grows the pool by at most one worker at a time.
    if (!target) target = hv.workers_spawned < hv.max_workers ? hv.workers_spawned + 1 : hv.max_workers;
    while (hv.workers_spawned < target && hv.workers_spawned < HV_MAX_WORKERS) {
        uint32_t id = hv.workers_spawned++;
        HvWorker *w = &hv.workers[id];
        memset(w, 0, sizeof(*w));
        w->worker_id = id;
        if (pthread_create(&w->host_thread, NULL, hv_worker_thread_main, w) == 0) {
            pthread_detach(w->host_thread);
        } else {
            --hv.workers_spawned;
            break;
        }
    }
    pthread_mutex_unlock(&hv.workers_lock);
}

static void hv_maybe_spawn_worker(void) {
    hv_ensure_workers(NULL, 0);
}

static void hv_sched_kick_worker(void *ctx, uint32_t worker_id) {
    (void)ctx;
    if (worker_id < HV_MAX_WORKERS &&
        atomic_load_explicit(&hv.workers[worker_id].vcpu_created, memory_order_acquire)) {
        hv_vcpu_t v = hv.workers[worker_id].vcpu;
        hv.api.vcpus_exit(&v, 1);
    }
}

static void hv_sched_wake_poller(void *ctx) {
    (void)ctx;
    char b = 1;
    ssize_t ignored = write(hv.wake_pipe[1], &b, 1);
    (void)ignored;
}

static void hv_sched_idle(void *ctx, const KernelSchedNative *natives, size_t count, int64_t deadline_ns) {
    (void)ctx;
    // Build pollfd set: wake_pipe[0] + any native host fds from parked syscalls.
    struct pollfd stack_fds[65];
    struct pollfd *fds = stack_fds;
    size_t total = 1;
    for (size_t i = 0; i < count; ++i) total += natives[i].count;
    if (total > 65) fds = malloc(total * sizeof(*fds));
    if (!fds) {
        fds = stack_fds;
        total = 1;
    }
    fds[0] = (struct pollfd){.fd = hv.wake_pipe[0], .events = POLLIN};
    size_t idx = 1;
    for (size_t i = 0; i < count && idx < total; ++i) {
        for (size_t j = 0; j < natives[i].count && idx < total; ++j) {
            fds[idx++] = host_events_wait_entry(&natives[i].waits[j]);
        }
    }

    int timeout_ms = 5; // Cap idle at 5ms so signal_events / relay updates are noticed promptly.
    if (deadline_ns == 0) {
        timeout_ms = 0;
    } else if (deadline_ns > 0) {
        int64_t diff = deadline_ns - kernel_clock_monotonic_ns();
        if (diff <= 0) timeout_ms = 0;
        else {
            int64_t ms = (diff + 999999LL) / 1000000LL;
            timeout_ms = ms > 5 ? 5 : (int)ms;
        }
    }

    int ready = poll(fds, (nfds_t)idx, timeout_ms);
    if (ready > 0) {
        if (fds[0].revents & POLLIN) {
            char drain[64];
            while (read(hv.wake_pipe[0], drain, sizeof(drain)) > 0) {}
        }
        size_t pos = 1;
        for (size_t i = 0; i < count && pos < idx; ++i) {
            int hit = 0;
            for (size_t j = 0; j < natives[i].count && pos < idx; ++j, ++pos) {
                if (fds[pos].revents) hit = 1;
            }
            if (hit && natives[i].blocker) kernel_blocker_signal(natives[i].blocker, 1);
        }
    }
    if (fds != stack_fds) free(fds);
}

// ---- Signal Engine & DarwinGuestEngine Hooks ----------------------------------------------------

static void hv_request_kick(DarwinGuestThread *thread) {
    (void)thread;
    int saved_errno = errno;
    char byte = 1;
    // A full pipe already has a wake pending. Only the relay takes scheduler locks.
    ssize_t count;
    do {
        count = write(hv.kick_pipe[1], &byte, sizeof(byte));
    } while (count < 0 && errno == EINTR);
    errno = saved_errno;
}

static void *hv_relay_kicks(void *context) {
    (void)context;
    char bytes[256];
    for (;;) {
        ssize_t count = read(hv.kick_pipe[0], bytes, sizeof(bytes));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return NULL;
        kernel_sched_kick(&hv.sched, NULL);
        kernel_sched_notify(&hv.sched);
    }
}

static int hv_start_kick_relay(void) {
    if (pipe(hv.kick_pipe)) return -1;
    pthread_t relay;
    if (fcntl(hv.kick_pipe[1], F_SETFL, O_NONBLOCK) < 0 ||
        fcntl(hv.kick_pipe[0], F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(hv.kick_pipe[1], F_SETFD, FD_CLOEXEC) < 0 ||
        darwin_guest_create_host_thread(&relay, hv_relay_kicks, NULL)) {
        close(hv.kick_pipe[0]);
        close(hv.kick_pipe[1]);
        return -1;
    }
    pthread_detach(relay);
    return 0;
}

static const DarwinSignalEngine hv_signal_engine = {
    .kick = hv_request_kick,
};

static const char *hv_check_program(const KernelProgram *program) {
    if (program->image.interpreter && (program->interpreter.fixed || program->interpreter.interpreter))
        return "dynamic ELF requires an ET_DYN interpreter without PT_INTERP";
    return NULL;
}

static int hv_replace_program(KernelProgram *program) {
    HvProcess *proc = hv_process_of(kernel_current->process);
    DarwinGuestSpace *space = proc->space;
    if (!space) return -LINUX_ENOMEM;
    hv_proc_reset_pt(proc);

    MmSpace mm = darwin_space_mm(space);
    GuestMemory *mem = &space->memory;
    while (mem->region_count > 0) {
        GuestRegion r = *guest_region_at(mem, mem->region_count - 1);
        mm_unmap(&mm, r.start.value, r.size);
    }
    if (mem->stack.size) {
        mm_unmap(&mm, mem->stack.start.value, mem->stack.size);
        mem->stack = (GuestRegion){0};
    }
    space->next = space->top;
    darwin_space_randomize(space, proc->process->instance);

    GuestAddress sp = {0}, entry = {0};
    KernelImageFile program_file = kernel_program_image(program);
    KernelImageFile interpreter_file = kernel_program_interpreter_image(program);
    const char *error = fixed_native_install(space, proc->process, &program->image, &program_file,
                                             &program->interpreter,
                                             program->interpreter_contents.data ? &interpreter_file : NULL,
                                             program->exec.path, program->exec.argc, program->exec.argv,
                                             program->exec.envc, program->exec.envp, &sp, &entry);
    if (error) {
        dprintf(hv.diagnostic_fd, "vmia hv execve: %s\n", error);
        return -LINUX_ENOMEM;
    }
    HvThread *t = (HvThread *)((char *)kernel_current - offsetof(HvThread, dthread.task));
    t->pending_sp = sp;
    t->pending_entry = entry;
    t->exec_pending = 1;
    t->need_tlbi = 1;
    return 0;
}

const DarwinGuestEngine hv_aarch64_guest_engine = {
    .machine = GUEST_AARCH64,
    .abi = &guest_abi_aarch64,
    .check = hv_check_program,
    .replace = hv_replace_program,
};

// ---- KernelInprocessOps (100% Native hv fork / vfork+execve via per-process TTBR0_EL1) ----------

static int hv_inprocess_process_new(void *ctx, KernelTask *creator, KernelInprocessChild *out) {
    (void)ctx;
    HvProcess *parent = hv_process_of(creator->process);
    HvProcess *self = calloc(1, sizeof(*self));
    if (!self) return -LINUX_ENOMEM;
    self->slot = -1;
    self->space = &self->own_space;

    int err = darwin_space_init_like(self->space, parent->space);
    if (err) {
        free(self);
        return err;
    }
    if (hv_proc_alloc_slot(self) != 0) {
        darwin_space_destroy(self->space);
        free(self);
        return -LINUX_ENOMEM;
    }
    if (hv_proc_init_pt(self) != 0) {
        hv_proc_free_slot(self);
        darwin_space_destroy(self->space);
        free(self);
        return -LINUX_ENOMEM;
    }
    err = darwin_guest_process_new(creator->process, &self->space->memory, self->space, &self->process,
                                   &self->files, &self->kernel_files);
    if (err) {
        hv_proc_destroy_pt(self);
        hv_proc_free_slot(self);
        darwin_space_destroy(self->space);
        free(self);
        return err;
    }
    HvThread *first = calloc(1, sizeof(*first));
    if (!first) {
        darwin_guest_process_free(self->process);
        hv_proc_destroy_pt(self);
        hv_proc_free_slot(self);
        darwin_space_destroy(self->space);
        free(self);
        return -LINUX_ENOMEM;
    }
    first->proc = self;
    first->regs.v = first->vbuf;
    first->heap_allocated = 1;
    first->dthread.task.process = self->process;
    self->first = first;
    atomic_init(&self->live_threads, 1);

    *out = (KernelInprocessChild){
        .process = self->process,
        .task = &first->dthread.task,
        .files = self->files,
        .kernel_files = self->kernel_files,
        .host = self,
    };
    return 0;
}

static MmSpace hv_inprocess_space(void *ctx, KernelProcess *process) {
    (void)ctx;
    return darwin_space_mm(hv_process_of(process)->space);
}

static void hv_inprocess_space_forked(void *ctx, KernelInprocessChild *child, KernelProcess *parent) {
    (void)ctx;
    HvProcess *self = child->host;
    darwin_space_forked(self->space, hv_process_of(parent)->space);
    darwin_guest_process_forked(child->process, parent);
}

static int hv_inprocess_thread_fork(void *ctx, KernelTask *parent_task, KernelInprocessChild *child,
                                    const KernelCloneArgs *request) {
    (void)ctx;
    HvThread *from = (HvThread *)((char *)parent_task - offsetof(HvThread, dthread.task));
    HvProcess *self = child->host;
    HvThread *first = self->first;
    guest_context_copy(&first->regs, &from->regs);
    first->regs.x[0] = 0; // fork returns 0 in child
    if (request->stack) first->regs.sp = request->stack;
    first->tls = (request->flags & KERNEL_CLONE_SETTLS) ? request->tls : from->tls;
    first->clear_tid = (request->flags & KERNEL_CLONE_CHILD_CLEARTID) ? request->child_tid : 0;
    first->need_tlbi = 1;
    return 0;
}

static int hv_inprocess_load(void *ctx, KernelInprocessChild *child, void *program_ptr) {
    (void)ctx;
    HvProcess *self = child->host;
    darwin_space_randomize(self->space, self->process->instance);
    KernelProgram *program = program_ptr;
    GuestAddress sp = {0}, entry = {0};
    KernelImageFile program_file = kernel_program_image(program);
    KernelImageFile interpreter_file = kernel_program_interpreter_image(program);
    const char *error = fixed_native_install(self->space, self->process, &program->image, &program_file,
                                             &program->interpreter,
                                             program->interpreter_contents.data ? &interpreter_file : NULL,
                                             program->exec.path, program->exec.argc, program->exec.argv,
                                             program->exec.envc, program->exec.envp, &sp, &entry);
    kernel_program_release(program);
    *program = (KernelProgram){0};
    if (error) {
        if (hv.trace) dprintf(hv.diagnostic_fd, "vmia hv inprocess exec: %s\n", error);
        return -LINUX_ENOMEM;
    }
    self->first->pending_sp = sp;
    self->first->pending_entry = entry;
    self->first->exec_pending = 1;
    return 0;
}

static int64_t hv_inprocess_thread_start(void *ctx, KernelInprocessChild *child, int at_program) {
    (void)ctx;
    HvProcess *self = child->host;
    HvThread *first = self->first;
    if (at_program && first->exec_pending) {
        first->exec_pending = 0;
        memset(first->regs.x, 0, sizeof(first->regs.x));
        memset(first->regs.v, 0, GUEST_AARCH64_VECTOR_BYTES);
        first->regs.pstate = 0;
        first->regs.sp = first->pending_sp.value;
        first->regs.pc = first->pending_entry.value;
        first->tls = 0;
        first->clear_tid = 0;
    } else {
        first->exec_pending = 0;
    }
    first->dthread.tid = child->task->tid;
    darwin_guest_thread_attach(&first->dthread, pthread_self());
    kernel_sched_add(&hv.sched, &first->sched, &first->dthread.task);
    hv_maybe_spawn_worker();
    return child->task->tid;
}

static void hv_inprocess_process_release(void *ctx, KernelInprocessChild *child) {
    (void)ctx;
    HvProcess *self = child->host;
    if (!self) return;
    hv_proc_destroy_pt(self);
    hv_proc_free_slot(self);
    darwin_guest_process_free(self->process);
    darwin_space_destroy(self->space);
    free(self);
}

static const KernelInprocessOps hv_inprocess_ops = {
    .process_new = hv_inprocess_process_new,
    .space = hv_inprocess_space,
    .space_forked = hv_inprocess_space_forked,
    .thread_fork = hv_inprocess_thread_fork,
    .load = hv_inprocess_load,
    .thread_start = hv_inprocess_thread_start,
    .process_release = hv_inprocess_process_release,
};

void hv_aarch64_start_inprocess(KernelInprocess *inprocess) {
    hv.inprocess = inprocess;
    kernel_inprocess_init(inprocess, darwin_guest_process(), &hv_inprocess_ops, NULL, getpid());
    darwin_guest_set_inprocess(inprocess);
}

// ---- Snapshot Gate Integration (hv <-> shadow bidirectional migration) --------------------------

static void hv_checkpoint_thread_state(void *opaque, KernelTask *task, KernelSnapshotThread *out) {
    (void)opaque;
    HvThread *t = (HvThread *)((char *)task - offsetof(HvThread, dthread.task));
    out->tls = t->tls;
    out->clear_child_tid = t->clear_tid;
}

static const char *hv_prepare_snapshot(KernelSnapshotSave *save, MmSpace *memory) {
    if (!darwin_space_managed(hv.root.space))
        return "Hypervisor backend requires managed guest memory for snapshots";
    *memory = darwin_space_mm(hv.root.space);
    save->cpu = &hv.cpu;
    save->isa = &hv.isa;
    save->thread_state = hv_checkpoint_thread_state;
    save->read_file_page = darwin_guest_read_page;
    return NULL;
}

static DarwinSnapshotEngine hv_snapshot_engine = {.prepare = hv_prepare_snapshot};

// ---- Multi-threading (clone CLONE_THREAD -> M:N kernel_sched_add, no per-thread pthread) --------

static int64_t hv_clone_thread(HvThread *parent, const KernelCloneArgs *req) {
    uint64_t flags = req->flags;
    HvProcess *proc = parent->proc;
    const GuestMemory *memory = &proc->space->memory;
    if (req->stack < 16 || (req->stack & 15)) return -LINUX_EFAULT;

    HvThread *child = calloc(1, sizeof(*child));
    if (!child) return -LINUX_ENOMEM;
    child->proc = proc;
    child->regs.v = child->vbuf;
    child->heap_allocated = 1;
    guest_context_copy(&child->regs, &parent->regs);
    child->regs.x[0] = 0;
    child->regs.sp = req->stack;
    child->tls = (flags & KERNEL_CLONE_SETTLS) ? req->tls : parent->tls;
    child->set_tid = (flags & KERNEL_CLONE_CHILD_SETTID) ? req->child_tid : 0;
    child->clear_tid = (flags & KERNEL_CLONE_CHILD_CLEARTID) ? req->child_tid : 0;

    kernel_task_clone(&child->dthread.task, &parent->dthread.task, 1);
    int files_error = kernel_task_clone_files(&child->dthread.task, &parent->dthread.task, flags);
    if (files_error) {
        kernel_task_release(&child->dthread.task);
        free(child);
        return files_error;
    }
    int32_t tid = darwin_guest_thread_id(&child->dthread.task);
    if (tid < 0) {
        kernel_task_release(&child->dthread.task);
        free(child);
        return tid;
    }
    child->dthread.tid = tid;
    darwin_guest_thread_attach(&child->dthread, pthread_self());
    atomic_fetch_add_explicit(&proc->live_threads, 1, memory_order_acq_rel);

    int64_t visible = kernel_gettid(&child->dthread.task);
    if (flags & KERNEL_CLONE_PARENT_SETTID) {
        uint32_t v = (uint32_t)visible;
        guest_copy_out(memory, req->parent_tid, &v, sizeof(v));
    }
    if (flags & KERNEL_CLONE_CHILD_SETTID) {
        uint32_t v = (uint32_t)visible;
        guest_copy_out(memory, req->child_tid, &v, sizeof(v));
        child->set_tid = 0;
    }

    kernel_sched_add(&hv.sched, &child->sched, &child->dthread.task);
    hv_maybe_spawn_worker();
    return visible;
}

// ---- Thread Completion & Process Teardown -------------------------------------------------------

static void hv_thread_finish(HvThread *t) {
    HvProcess *proc = t->proc;
    KernelTask *task = &t->dthread.task;
    if (t->clear_tid) {
        GuestAddress address = {.value = t->clear_tid};
        kernel_rwlock_read_lock(&proc->process->locks.mm);
    kernel_mm_external_held(1);
        if (!(t->clear_tid & 3) &&
            guest_memory_piece_prefix(&proc->space->memory, address, sizeof(uint32_t), GUEST_WRITE) == sizeof(uint32_t)) {
            _Atomic uint32_t *word = (_Atomic uint32_t *)guest_memory_data(&proc->space->memory, t->clear_tid);
            if (word) atomic_store_explicit(word, 0, memory_order_release);
        } else {
            uint32_t zero = 0;
            guest_copy_out(&proc->space->memory, t->clear_tid, &zero, sizeof(zero));
        }
        kernel_mm_external_held(-1);
    kernel_rwlock_read_unlock(&proc->process->locks.mm);
        GuestSyscall fc = {.number = 98 /* futex */};
        fc.args[0] = t->clear_tid;
        fc.args[1] = 1 /* FUTEX_WAKE */;
        fc.args[2] = 1;
        linux_aarch64_syscall(task, &fc);
        kernel_lock_release(task);
        kernel_sched_notify(&hv.sched);
    }
    // The signal relay walks process->tasks while marking the whole group
    // exiting. Detaching a marked thread must not cut that walk short by
    // clearing next_task. Detach also releases the task's parked syscall.
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    darwin_guest_thread_detach(&t->dthread);
    size_t remaining = atomic_fetch_sub_explicit(&proc->live_threads, 1, memory_order_acq_rel) - 1;
    kernel_lock_release(task);
    if (remaining == 0) {
        int32_t status = kernel_process_ending(proc->process);
        int signal = status & 0x7f;
        proc->exit_code = status < 0 ? t->exit_code : signal ? 128 + signal : (status >> 8) & 0xff;
        if (hv.inprocess && kernel_inprocess_ends_alone(hv.inprocess, proc->process)) {
            KernelInprocessChild child = {
                .process = proc->process,
                .task = task,
                .files = proc->files,
                .kernel_files = proc->kernel_files,
                .host = proc,
            };
            kernel_inprocess_end(hv.inprocess, &child, proc->exit_code);
            kernel_sched_notify(&hv.sched);
        } else {
            if (proc->process == darwin_guest_process()) darwin_guest_on_exit(proc->exit_code);
            _exit(proc->exit_code);
        }
    }
}

// ---- Syscall Dispatch (Supports KERNEL_PARK for M:N) --------------------------------------------

// Returns: 0 = continue running, 1 = parked (KERNEL_SLICE_PARKED), 2 = exited (KERNEL_SLICE_GONE),
// 3 = yield (sched_yield or return of a lent slot).
static int hv_dispatch_syscall(HvThread *t) {
    HvProcess *proc = t->proc;
    KernelTask *task = &t->dthread.task;
    GuestSyscall *call = &t->call;
    if (!t->parked_syscall) {
        *call = (GuestSyscall){.number = t->regs.x[8], .regs = &t->regs};
        for (int i = 0; i < 6; ++i) call->args[i] = t->regs.x[i];
        t->regs.orig_x0 = t->regs.x[0];
    }
    task->regs = &t->regs;

    GuestSyscallResult result = {0};
    int direct = call->number == 96 || call->number == 220 || call->number == 435;
    if (task->record.log) {
        task->record.current.pc = t->regs.pc;
        if (direct) record_enter(task, REC_LINUX_ARM, (int)call->number, t->regs.pc);
    }
    if (call->number == 96 /* set_tid_address */) {
        t->clear_tid = call->args[0];
        result.value = kernel_gettid(task);
    } else if (call->number == 220 /* clone */ || call->number == 435 /* clone3 */) {
        kernel_lock_acquire(task, KSYS_LOCK_ALL);
        KernelCloneArgs req;
        int kind = call->number == 220
                       ? kernel_clone_decode(GUEST_AARCH64, call->args, &req)
                       : kernel_clone3_decode(&proc->space->memory, task->process->abi->task_size,
                                              call->args[0], call->args[1], &req);
        if (kind < 0) {
            result.value = kind;
        } else if (kind == KERNEL_TASK_THREAD) {
            result.value = hv_clone_thread(t, &req);
        } else {
            // In-process fork (100% native hv via hv_inprocess_ops, no host fork).
            result.value = kernel_clone_guest(task, req, kind);
        }
    } else {
        result = linux_aarch64_syscall(task, call);
    }

    if (direct && task->record.log) record_return(task, result.value, result.exited);
    if (hv.trace && result.value != KERNEL_PARK) {
        dprintf(hv.diagnostic_fd, "vmia hv syscall %llu(%#llx,%#llx,%#llx) = %lld [pid=%d tid=%d]\n",
                (unsigned long long)call->number, (unsigned long long)call->args[0],
                (unsigned long long)call->args[1], (unsigned long long)call->args[2],
                (long long)result.value, proc->process->pid, t->dthread.tid);
    }

    if (result.value == KERNEL_PARK && !result.exited) {
        t->parked_syscall = 1;
        task->regs = NULL;
        return 1;
    }
    t->parked_syscall = 0;

    if (result.exited) {
        t->exit_code = (int)result.value;
        if (result.exited == GUEST_EXIT_PROCESS) {
            kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
            kernel_process_end_request(task->process, (t->exit_code & 0xff) << 8);
            kernel_process_end_apply(task->process);
        }
        kernel_lock_release(task);
        task->regs = NULL;
        return 2;
    }

    if (t->exec_pending) {
        t->exec_pending = 0;
        memset(t->regs.x, 0, sizeof(t->regs.x));
        memset(t->regs.v, 0, GUEST_AARCH64_VECTOR_BYTES);
        t->regs.pstate = 0;
        t->regs.fpsr = 0;
        t->regs.fpcr = 0;
        t->regs.sp = t->pending_sp.value;
        t->regs.pc = t->pending_entry.value;
        t->tls = 0;
        t->clear_tid = 0;
        t->need_tlbi = 1;
        kernel_lock_release(task);
        task->regs = NULL;
        return t->sched.lent ? 3 : 0;
    }

    task->regs = &t->regs;
    kernel_syscall_exit(task, call->number, result.value);
    kernel_lock_release(task);
    task->regs = NULL;
    return t->sched.lent || call->number == 124 /* sched_yield */ ? 3 : 0;
}

// ---- M:N Slice Execution (KernelSchedRun) -------------------------------------------------------

static void hv_gdb_invalidate(void *engine, uint64_t start, size_t size) {
    (void)engine;
    (void)start;
    (void)size;
}

static void hv_arm_step(HvWorker *w, KernelTask *task) {
    if (gdb_rsp_active() && gdb_rsp_stepping(task)) {
        hv.api.set_sys(w->vcpu, HV_SYS_MDSCR_EL1, 1ULL /* SS */);
        uint64_t spsr = 0;
        hv.api.get_sys(w->vcpu, HV_SYS_SPSR_EL1, &spsr);
        hv.api.set_sys(w->vcpu, HV_SYS_SPSR_EL1, spsr | (1ULL << 21) /* PSTATE.SS */);
    } else {
        hv.api.set_sys(w->vcpu, HV_SYS_MDSCR_EL1, 0ULL);
    }
}

static KernelSliceEnd hv_run_slice(void *ctx, KernelSchedThread *st) {
    (void)ctx;
    HvThread *t = (HvThread *)st;
    HvWorker *w = current_worker;
    HvProcess *proc = t->proc;
    KernelTask *task = &t->dthread.task;

    darwin_guest_thread_enter(&t->dthread);
    kernel_current = task;

    if (t->set_tid) {
        uint32_t visible = (uint32_t)kernel_gettid(task);
        guest_copy_out(&proc->space->memory, t->set_tid, &visible, sizeof(visible));
        t->set_tid = 0;
    }

    if (task->exiting) {
        hv_thread_finish(t);
        return KERNEL_SLICE_GONE;
    }

    // Resume a syscall that parked in the previous slice.
    if (t->parked_syscall) {
        int sr = hv_dispatch_syscall(t);
        if (sr == 1) return KERNEL_SLICE_PARKED;
        if (sr == 2) {
            hv_thread_finish(t);
            return KERNEL_SLICE_GONE;
        }
        if (sr == 3) return KERNEL_SLICE_YIELD;
    }

    // A blocked syscall must complete its return before the safe-point stop.
    task->regs = &t->regs;
    int held = kernel_signal_hold(task, &t->regs, &t->sched.hold);
    if (!held) {
        // A kick may have arrived while this thread was on the run queue.
        task->regs = &t->regs;
        kernel_signal_deliver(task);
        held = kernel_signal_hold(task, &t->regs, &t->sched.hold);
    }
    kernel_lock_release(task);
    if (held) return KERNEL_SLICE_HELD;
    task->regs = NULL;
    if (task->exiting) {
        hv_thread_finish(t);
        return KERNEL_SLICE_GONE;
    }

    // Switch Stage-1 page table (TTBR0_EL1 with 16-bit ASID) if process changed.
    uint64_t proc_gen = atomic_load_explicit(&proc->tlb_gen, memory_order_acquire);
    uint64_t ttbr0 = ((uint64_t)(proc->slot + 1) << 48) | proc->l1_ipa;
    if (w->last_ttbr0 != ttbr0) {
        hv.api.set_sys(w->vcpu, HV_SYS_TTBR0_EL1, ttbr0);
        w->last_ttbr0 = ttbr0;
        t->need_tlbi = 1;
    }
    if (w->last_tlb_gen != proc_gen) {
        w->last_tlb_gen = proc_gen;
        t->need_tlbi = 1;
    }

    if (gdb_rsp_active() && !t->gdb_initial_stop_done && proc == &hv.root) {
        t->gdb_initial_stop_done = 1;
        hv_proc_demand_map(proc, t->regs.pc, GUEST_EXEC);
        task->regs = &t->regs;
        gdb_rsp_stop_context(&t->regs, &t->regs.pc, 5 /* SIGTRAP */, 0, task);
        task->regs = NULL;
    }

    hv_load_context(w->vcpu, t, 1);
    hv_arm_step(w, task);
    hv.api.set_reg(w->vcpu, HV_REG_PC, t->need_tlbi ? (HV_EL1_VA + 0x408) : (HV_EL1_VA + 0x404));
    hv.api.set_reg(w->vcpu, HV_REG_CPSR, 0x3C5ULL);
    t->need_tlbi = 0;

    // Parked threads and timer events also need a chance to wake when this vCPU is busy.
    hv_worker_check_vtimer(w);

    for (;;) {
        int recording = task->record.log && task->record.log->full;
        if (recording) record_step(task, REC_HV, w->worker_id);
        hv_return_t r = hv.api.vcpu_run(w->vcpu);
        if (recording) record_step(task, REC_HV_EXIT, r == HV_OK ? (int)w->exit->reason : -1);
        if (r != HV_OK) {
            dprintf(hv.diagnostic_fd, "vmia: hv_vcpu_run failed (%d)\n", (int)r);
            t->exit_code = 125;
            hv_thread_finish(t);
            return KERNEL_SLICE_GONE;
        }

        uint32_t reason = w->exit->reason;
        if (reason == HV_EXIT_VTIMER || reason == HV_EXIT_CANCELED) {
            if (reason == HV_EXIT_VTIMER) {
                uint64_t budget = HV_SLICE_MS * UINT64_C(1000000);
                uint64_t used = kernel_cpu_slice_used(task);
                uint64_t left = kernel_sched_remaining(st, budget, used);
                uint64_t ticks = left * read_cntfrq() / UINT64_C(1000000000);
                if (ticks) {
                    hv.api.set_sys(w->vcpu, HV_SYS_CNTV_CVAL_EL0, read_cntvct() + ticks);
                    hv.api.set_vtimer_mask(w->vcpu, false);
                    continue;
                }
                st->slice_reason = used >= budget ? REC_SLICE_QUANTUM : REC_SLICE_SERVICE;
            } else {
                st->slice_reason = REC_SLICE_KICK;
            }
            hv_worker_arm_vtimer(w, 0);
            uint64_t cpsr = 0;
            hv.api.get_reg(w->vcpu, HV_REG_CPSR, &cpsr);
            int in_el1 = (cpsr & 0xFU) != 0;
            if (in_el1) {
                uint64_t pc = 0;
                hv.api.get_reg(w->vcpu, HV_REG_PC, &pc);
                // Interrupted after the EL0 exception but before its HVC. Saving ELR_EL1
                // as the next user PC would skip the pending syscall or fault entirely.
                if (pc == HV_EL1_VA + 0x400) continue;
                // An interrupted TLB flush must run again before eret.
                t->need_tlbi = 1;
            }
            hv_save_context(w->vcpu, t, in_el1);
            // Sample the interrupted guest even when no syscall is active.
            if (task->record.log && !task->record.current.call) task->record.current.pc = t->regs.pc;
            task->regs = &t->regs;
            held = kernel_signal_hold(task, &t->regs, &t->sched.hold);
            if (held) {
                kernel_lock_release(task);
                return KERNEL_SLICE_HELD;
            }
            kernel_signal_deliver(task);
            kernel_lock_release(task);
            task->regs = NULL;
            return KERNEL_SLICE_YIELD;
        }
        if (reason != HV_EXIT_EXCEPTION) continue;

        // ESR_EL1 describes a guest exception only after the vector HVC.
        // A host-side fault in the trampoline must never replay the last SVC.
        uint64_t syndrome = w->exit->exception.syndrome;
        if (((syndrome >> 26) & 0x3f) != 0x16 || (syndrome & 0xffff) != HV_EXCEPTION_HVC_IMMEDIATE) {
            dprintf(hv.diagnostic_fd, "vmia: unexpected HV exception %#llx [pid=%d]\n",
                    (unsigned long long)syndrome, proc->process->pid);
            hv_worker_arm_vtimer(w, 0);
            t->exit_code = 125;
            hv_thread_finish(t);
            return KERNEL_SLICE_GONE;
        }

        uint64_t esr = 0, far = 0;
        hv.api.get_sys(w->vcpu, HV_SYS_ESR_EL1, &esr);
        hv.api.get_sys(w->vcpu, HV_SYS_FAR_EL1, &far);
        uint32_t ec = (uint32_t)((esr >> 26) & 0x3F);

        if (ec == 0x20 || ec == 0x24) {
            // DC cache maintenance sets WnR even when operating on a read-only code view.
            bool write = (esr & (1ULL << 6)) && !(esr & (1ULL << 8));
            unsigned access = ec == 0x20 ? GUEST_EXEC : write ? GUEST_WRITE : GUEST_READ;
            int fault = hv_proc_demand_map(proc, far, access);
            if (!fault) {
                hv.api.set_reg(w->vcpu, HV_REG_PC, HV_EL1_VA + 0x408);
                continue;
            }
            hv_save_context(w->vcpu, t, 1);
            task->regs = &t->regs;
            if (hv.trace) {
                dprintf(hv.diagnostic_fd, "vmia hv fault ec=%#x esr=%#llx far=%#llx pc=%#llx [pid=%d]\n",
                        ec, (unsigned long long)esr, (unsigned long long)far,
                        (unsigned long long)t->regs.pc, proc->process->pid);
            }
            kernel_signal_fault(task, 11 /* SIGSEGV */, fault, far);
            kernel_lock_release(task);
            task->regs = NULL;
            hv_load_context(w->vcpu, t, 1);
            hv.api.set_reg(w->vcpu, HV_REG_PC, HV_EL1_VA + 0x404);
            hv_worker_check_vtimer(w);
            continue;
        }

        if (ec == 0x15) {
            hv_save_context(w->vcpu, t, 1);
            int sr = hv_dispatch_syscall(t);
            if (sr == 1) {
                hv_worker_arm_vtimer(w, 0);
                return KERNEL_SLICE_PARKED;
            }
            if (sr == 2) {
                hv_worker_arm_vtimer(w, 0);
                hv_thread_finish(t);
                return KERNEL_SLICE_GONE;
            }
            if (sr == 3) {
                hv_worker_arm_vtimer(w, 0);
                return KERNEL_SLICE_YIELD;
            }
            task->regs = &t->regs;
            held = kernel_signal_hold(task, &t->regs, &t->sched.hold);
            kernel_lock_release(task);
            if (held) {
                hv_worker_arm_vtimer(w, 0);
                return KERNEL_SLICE_HELD;
            }
            task->regs = NULL;
            if (task->exiting) {
                hv_worker_arm_vtimer(w, 0);
                hv_thread_finish(t);
                return KERNEL_SLICE_GONE;
            }
            hv_load_context(w->vcpu, t, 1);
            hv_arm_step(w, task);
            uint64_t generation = atomic_load_explicit(&proc->tlb_gen, memory_order_acquire);
            if (w->last_tlb_gen != generation) {
                t->need_tlbi = 1;
                w->last_tlb_gen = generation;
            }
            hv.api.set_reg(w->vcpu, HV_REG_PC, t->need_tlbi ? (HV_EL1_VA + 0x408) : (HV_EL1_VA + 0x404));
            t->need_tlbi = 0;
            hv_worker_check_vtimer(w);
            continue;
        }

        if (ec == 0x32 /* Software Step from EL0 */ || ec == 0x3C /* BRK from EL0 */) {
            hv.api.set_sys(w->vcpu, HV_SYS_MDSCR_EL1, 0ULL);
            hv_worker_arm_vtimer(w, 0);
            hv_save_context(w->vcpu, t, 1);
            task->regs = &t->regs;
            if (gdb_rsp_active()) {
                gdb_rsp_stop_context(&t->regs, &t->regs.pc, 5 /* SIGTRAP */, ec == 0x3C, task);
                task->regs = NULL;
                hv_load_context(w->vcpu, t, 1);
                hv_arm_step(w, task);
                hv.api.set_reg(w->vcpu, HV_REG_PC, HV_EL1_VA + 0x404);
                hv_worker_check_vtimer(w);
                continue;
            }
            kernel_signal_fault(task, 5 /* SIGTRAP */, 1, t->regs.pc);
            kernel_lock_release(task);
            task->regs = NULL;
            hv_load_context(w->vcpu, t, 1);
            hv_arm_step(w, task);
            hv.api.set_reg(w->vcpu, HV_REG_PC, HV_EL1_VA + 0x404);
            hv_worker_check_vtimer(w);
            continue;
        }

        hv_worker_arm_vtimer(w, 0);
        hv_save_context(w->vcpu, t, 1);
        dprintf(hv.diagnostic_fd, "vmia hv unexpected exception ec=%#x esr=%#llx pc=%#llx far=%#llx\n",
                ec, (unsigned long long)esr, (unsigned long long)t->regs.pc, (unsigned long long)far);
        t->exit_code = 128 + 4;
        hv_thread_finish(t);
        return KERNEL_SLICE_GONE;
    }
}

// ---- CPU Baseline & Entry Points ----------------------------------------------------------------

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

static int hv_setup_common(DarwinGuestSpace *space, int diagnostic_fd, int trace) {
    hv.diagnostic_fd = diagnostic_fd;
    hv.trace = trace;
    if (hv_init_vm()) return -1;

    int ncpu = host_online_cpus();
    if (ncpu < 1) ncpu = 4;
    if (ncpu > HV_MAX_VCPUS) ncpu = HV_MAX_VCPUS;
    const char *vcpus_opt = debug_option("hv-vcpus");
    if (vcpus_opt) {
        int v = atoi(vcpus_opt);
        if (v >= 1 && v <= HV_MAX_VCPUS) ncpu = v;
    }
    hv.max_workers = (uint32_t)ncpu;
    hv.workers_spawned = 1; // Worker 0 runs on the main thread.

    memset(&hv.root, 0, sizeof(hv.root));
    hv.root.slot = -1;
    hv.root.space = space;
    hv.root.process = darwin_guest_process();
    hv.root.process->instance->psi_legacy = debug_option("psi-5.10") != NULL;
    if (hv_proc_alloc_slot(&hv.root) != 0) return -1;
    if (hv_proc_init_pt(&hv.root) != 0) return -1;

    hv.sched_host = (KernelSchedHost){
        .caps = {.can_block = 1, .shared_memory = 1},
        .idle = hv_sched_idle,
        .cpu_worker = hv_cpu_worker,
        .parallelism = hv.max_workers,
        .ensure_workers = hv_ensure_workers,
        .kick_worker = hv_sched_kick_worker,
        .wake_poller = hv_sched_wake_poller,
        .context = NULL,
    };
    kernel_sched_init(&hv.sched, &hv.sched_host, hv_run_slice, NULL);
    hv.root.process->mn_sched = &hv.sched;
    kernel_wake_notify_scheduler(darwin_guest_process()->instance->wake, &hv.sched);
    if (hv_start_kick_relay()) {
        dprintf(diagnostic_fd, "vmia: cannot start the HV signal relay\n");
        return -1;
    }
    darwin_guest_set_signal_engine(&hv_signal_engine);
    return 0;
}

int hv_aarch64_run(DarwinGuestSpace *space, GuestAddress sp, GuestAddress entry,
                   const char *cpu_name, int diagnostic_fd, int trace, int snapshots) {
    if (hv_setup_cpu(cpu_name)) return 125;
    if (hv_setup_common(space, diagnostic_fd, trace)) return 125;

    static HvThread main_t;
    memset(&main_t, 0, sizeof(main_t));
    main_t.proc = &hv.root;
    main_t.regs.v = main_t.vbuf;
    main_t.regs.sp = sp.value;
    main_t.regs.pc = entry.value;
    main_t.dthread.tid = darwin_guest_process()->pid;

    DarwinGuestThread *prev = darwin_guest_thread_current();
    if (prev) {
        main_t.dthread.task = prev->task;
        darwin_guest_thread_detach(prev);
    } else {
        main_t.dthread.task.process = darwin_guest_process();
    }
    darwin_guest_thread_attach(&main_t.dthread, pthread_self());
    atomic_init(&hv.root.live_threads, 1);

    if (snapshots && darwin_snapshot_gate_start(&hv_snapshot_engine)) {
        dprintf(diagnostic_fd, "vmia: cannot start hv snapshot gate\n");
        return 125;
    }
    int gdb_port = gdb_rsp_port();
    if (gdb_port < 0) {
        dprintf(diagnostic_fd, "vmia: --debug gdb requires a port (1..65535)\n");
        return 125;
    }
    if (gdb_port > 0) {
        static const GdbRspEngineOps gdb_ops = {.invalidate_locked = hv_gdb_invalidate};
        if (gdb_rsp_init(gdb_port, &space->memory, aarch64_gdb_arch_ops(), &gdb_ops, NULL, space->memory.page_size,
                         diagnostic_fd) != 0) {
            dprintf(diagnostic_fd, "vmia: cannot start gdb-rsp on port %d\n", gdb_port);
            return 125;
        }
    }

    kernel_sched_add(&hv.sched, &main_t.sched, &main_t.dthread.task);

    HvWorker *w0 = &hv.workers[0];
    memset(w0, 0, sizeof(*w0));
    w0->worker_id = 0;
    current_worker = w0;
    if (hv_worker_init_vcpu(w0) != 0) {
        dprintf(diagnostic_fd, "vmia: hv_vcpu_create failed\n");
        return 125;
    }
    kernel_sched_run_worker(&hv.sched, 0);
    darwin_guest_on_exit(hv.root.exit_code);
    if (gdb_rsp_active()) gdb_rsp_on_exit(darwin_guest_process(), (hv.root.exit_code & 0xff) << 8);
    return hv.root.exit_code;
}

// ---- Snapshot Restore (from `hv` or `shadow`, single or multi-threaded) -------------------------

typedef struct {
    HvThread *items[64];
    size_t count;
} HvRestoredThreads;

static int hv_restore_thread_cb(KernelSnapshotRestore *restore, const KernelSnapshotThreadRecord *record,
                                KernelTask **task_out) {
    HvRestoredThreads *list = restore->host;
    if (!record->tid || record->tid > INT32_MAX || list->count >= 64) return -LINUX_EINVAL;
    HvThread *t = calloc(1, sizeof(*t));
    if (!t) return -LINUX_ENOMEM;
    t->proc = &hv.root;
    t->regs.v = t->vbuf;
    t->heap_allocated = 1;
    int err = guest_abi_aarch64.context_decode(&t->regs, record->regs, record->regs_size);
    if (err) {
        free(t);
        return err;
    }
    t->tls = record->tls;
    t->clear_tid = record->clear_child_tid;
    t->dthread.tid = (int32_t)record->tid;
    t->dthread.task.process = darwin_guest_process();
    list->items[list->count++] = t;
    *task_out = &t->dthread.task;
    return 0;
}

int hv_aarch64_restore(DarwinGuestSpace *memory_space, int diagnostic_fd, int trace, int image, int snapshots,
                       void (*resumed)(const void *context), const void *context) {
    struct stat st;
    if (fstat(image, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0) return 125;
    size_t size = (size_t)st.st_size;
    void *data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, image, 0);
    if (data == MAP_FAILED) return 125;
    close(image);

    if (hv_setup_common(memory_space, diagnostic_fd, trace)) return 125;

    GuestCpuModel host_cpu;
    if (guest_cpu_host(GUEST_AARCH64, &host_cpu)) return 125;
    MmSpace mm = darwin_space_mm(memory_space);
    HvRestoredThreads restored = {0};
    KernelSnapshotRestore restore = {
        .memory = &mm,
        .host_cpu = &host_cpu,
        .translator = &aarch64_isa_translator,
        .thread = hv_restore_thread_cb,
        .host = &restored,
    };
    darwin_guest_checkpoint_restore(&restore);

    int err = kernel_snapshot_restore(&restore, data, size);
    munmap(data, size);
    if (err || !restored.count) {
        dprintf(diagnostic_fd, "vmia: hv restore failed: %s\n", err ? restore.message : "no guest thread");
        return 125;
    }
    kernel_snapshot_restore_release(&restore);
    hv.cpu = restore.cpu;
    hv.isa = restore.isa;
    darwin_guest_image(restore.brk_start, 0, restore.brk);

    DarwinGuestThread *prev = darwin_guest_thread_current();
    if (prev) darwin_guest_thread_detach(prev);

    atomic_init(&hv.root.live_threads, restored.count);
    for (size_t i = 0; i < restored.count; ++i) {
        darwin_guest_thread_attach(&restored.items[i]->dthread, pthread_self());
        kernel_sched_add(&hv.sched, &restored.items[i]->sched, &restored.items[i]->dthread.task);
        if (i > 0) hv_maybe_spawn_worker();
    }

    if (darwin_guest_checkpoint_restored()) return 125;
    if (snapshots && darwin_snapshot_gate_start(&hv_snapshot_engine)) {
        dprintf(diagnostic_fd, "vmia: cannot start hv snapshot gate\n");
        return 125;
    }
    int gdb_port = gdb_rsp_port();
    if (gdb_port < 0) {
        dprintf(diagnostic_fd, "vmia: --debug gdb requires a port (1..65535)\n");
        return 125;
    }
    if (gdb_port > 0) {
        static const GdbRspEngineOps gdb_ops = {.invalidate_locked = hv_gdb_invalidate};
        if (gdb_rsp_init(gdb_port, &memory_space->memory, aarch64_gdb_arch_ops(), &gdb_ops, NULL, memory_space->memory.page_size,
                         diagnostic_fd) != 0) {
            dprintf(diagnostic_fd, "vmia: cannot start gdb-rsp on port %d\n", gdb_port);
            return 125;
        }
    }
    if (resumed) resumed(context);

    HvWorker *w0 = &hv.workers[0];
    memset(w0, 0, sizeof(*w0));
    w0->worker_id = 0;
    current_worker = w0;
    if (hv_worker_init_vcpu(w0) != 0) return 125;
    kernel_sched_run_worker(&hv.sched, 0);
    darwin_guest_on_exit(hv.root.exit_code);
    if (gdb_rsp_active()) gdb_rsp_on_exit(darwin_guest_process(), (hv.root.exit_code & 0xff) << 8);
    return hv.root.exit_code;
}
