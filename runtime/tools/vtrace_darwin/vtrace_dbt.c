// Lightweight standalone ARM64e Shadow DBT runtime + GDB/LLDB RSP integration for vtrace_darwin.
#include "vtrace.h"
#include "abi/aarch64/context.h"
#include "arch/aarch64/shadow_abi.h"
#include "core/task/sys_signal.h"
#include "engine/shadow/gdb_rsp.h"

#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum {
    VTRACE_BANK_BYTES = 64 * 1024 * 1024,
    VTRACE_DISPATCH_STACK_SIZE = 2 * 1024 * 1024,
};

static struct {
    unsigned char *bank;
    size_t bank_used;
    _Atomic(AArch64ShadowPage *) table[FN_TABLE_SLOTS];
    AArch64ShadowPage *all_pages;
    uint64_t next_gen;
    uint64_t invalidation_generation;
    GuestMemory memory;
    GuestRegion full_user_region;
    AArch64ThreadState main_state;
    pthread_mutex_t lock;
} g_dbt = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
};

// Standalone stubs for gdb_rsp.c (vtrace_darwin does not link core/task).
int kernel_debug_stop_others(KernelTask *task, GuestContext *regs) {
    (void)task;
    (void)regs;
    return -1;
}

void kernel_debug_threads(KernelTask *task, void (*each)(void *context, KernelTask *thread, GuestContext *regs),
                          void *context) {
    (void)task;
    (void)each;
    (void)context;
}

void kernel_debug_resume_others(KernelTask *task) { (void)task; }

static size_t table_index(uint64_t guest_pc) {
    uint64_t u = guest_pc >> FN_CODE_SHIFT;
    return (size_t)((u ^ (u >> FN_TABLE_BITS)) & (FN_TABLE_SIZE - 1));
}

static uintptr_t translation_of(const AArch64ShadowPage *page, uint64_t guest_pc) {
    uint32_t word = (uint32_t)((guest_pc - page->guest_page) / 4);
    return page->shadow_base + aarch64_offset_bytes(&page->offsets, word);
}

static void save_context(GuestContext *regs, AArch64ThreadState *state, uint64_t pc) {
    state->context_pc = pc;
    for (int i = 0; i < 31; ++i) regs->x[i] = state->saved_x[i];
    regs->x[18] = state->virt_x[0];
    regs->x[26] = state->virt_x[1];
    regs->x[27] = state->virt_x[2];
    regs->x[28] = state->virt_x[3];
    regs->sp = state->saved_sp;
    regs->pc = pc;
    regs->pstate = state->saved_nzcv & UINT64_C(0xf0000000);
    regs->fpsr = (uint32_t)state->saved_fpsr;
    regs->fpcr = (uint32_t)state->saved_fpcr;
    regs->v = state->saved_v;
}

static uint64_t load_context(AArch64ThreadState *state, const GuestContext *regs) {
    if (regs->pc != state->context_pc || regs->sp != state->saved_sp) aarch64_return_stack_clear(state);
    state->context_pc = regs->pc;
    for (int i = 0; i < 31; ++i) state->saved_x[i] = regs->x[i];
    state->virt_x[0] = regs->x[18];
    state->virt_x[1] = regs->x[26];
    state->virt_x[2] = regs->x[27];
    state->virt_x[3] = regs->x[28];
    state->saved_sp = regs->sp;
    state->saved_nzcv = regs->pstate & UINT64_C(0xf0000000);
    state->saved_fpsr = regs->fpsr;
    state->saved_fpcr = regs->fpcr;
    return regs->pc;
}

// ---- GDB/LLDB RSP arch ops (Darwin ARM64) ----

static const char DARWIN_ARM64_TARGET_XML[] =
    "<?xml version=\"1.0\"?>"
    "<!DOCTYPE target SYSTEM \"gdb-target.dtd\">"
    "<target version=\"1.0\">"
    "<architecture>aarch64</architecture>"
    "<feature name=\"org.gnu.gdb.aarch64.core\">"
    "<reg name=\"x0\" bitsize=\"64\" regnum=\"0\"/>"
    "<reg name=\"x1\" bitsize=\"64\" regnum=\"1\"/>"
    "<reg name=\"x2\" bitsize=\"64\" regnum=\"2\"/>"
    "<reg name=\"x3\" bitsize=\"64\" regnum=\"3\"/>"
    "<reg name=\"x4\" bitsize=\"64\" regnum=\"4\"/>"
    "<reg name=\"x5\" bitsize=\"64\" regnum=\"5\"/>"
    "<reg name=\"x6\" bitsize=\"64\" regnum=\"6\"/>"
    "<reg name=\"x7\" bitsize=\"64\" regnum=\"7\"/>"
    "<reg name=\"x8\" bitsize=\"64\" regnum=\"8\"/>"
    "<reg name=\"x9\" bitsize=\"64\" regnum=\"9\"/>"
    "<reg name=\"x10\" bitsize=\"64\" regnum=\"10\"/>"
    "<reg name=\"x11\" bitsize=\"64\" regnum=\"11\"/>"
    "<reg name=\"x12\" bitsize=\"64\" regnum=\"12\"/>"
    "<reg name=\"x13\" bitsize=\"64\" regnum=\"13\"/>"
    "<reg name=\"x14\" bitsize=\"64\" regnum=\"14\"/>"
    "<reg name=\"x15\" bitsize=\"64\" regnum=\"15\"/>"
    "<reg name=\"x16\" bitsize=\"64\" regnum=\"16\"/>"
    "<reg name=\"x17\" bitsize=\"64\" regnum=\"17\"/>"
    "<reg name=\"x18\" bitsize=\"64\" regnum=\"18\"/>"
    "<reg name=\"x19\" bitsize=\"64\" regnum=\"19\"/>"
    "<reg name=\"x20\" bitsize=\"64\" regnum=\"20\"/>"
    "<reg name=\"x21\" bitsize=\"64\" regnum=\"21\"/>"
    "<reg name=\"x22\" bitsize=\"64\" regnum=\"22\"/>"
    "<reg name=\"x23\" bitsize=\"64\" regnum=\"23\"/>"
    "<reg name=\"x24\" bitsize=\"64\" regnum=\"24\"/>"
    "<reg name=\"x25\" bitsize=\"64\" regnum=\"25\"/>"
    "<reg name=\"x26\" bitsize=\"64\" regnum=\"26\"/>"
    "<reg name=\"x27\" bitsize=\"64\" regnum=\"27\"/>"
    "<reg name=\"x28\" bitsize=\"64\" regnum=\"28\"/>"
    "<reg name=\"x29\" bitsize=\"64\" regnum=\"29\" generic=\"fp\"/>"
    "<reg name=\"x30\" bitsize=\"64\" regnum=\"30\" generic=\"ra\"/>"
    "<reg name=\"sp\" bitsize=\"64\" regnum=\"31\" type=\"data_ptr\" generic=\"sp\"/>"
    "<reg name=\"pc\" bitsize=\"64\" regnum=\"32\" type=\"code_ptr\" generic=\"pc\"/>"
    "<reg name=\"cpsr\" bitsize=\"32\" regnum=\"33\" generic=\"flags\"/>"
    "</feature>"
    "</target>";

static void vtrace_gdb_process_info(char *out, size_t cap, int32_t tid) {
    snprintf(out, cap, "pid:%x;cputype:100000c;cpusubtype:0;ostype:macosx;vendor:apple;endian:little;ptrsize:8;",
             (unsigned)tid);
}

static void vtrace_gdb_reg_info(unsigned regno, char *out, size_t cap) {
    if (regno <= 30) {
        const char *extra = regno == 29 ? "alt-name:fp;generic:fp;" : regno == 30 ? "alt-name:lr;generic:ra;" : "";
        snprintf(out, cap,
                 "name:x%u;%sbitsize:64;offset:%u;encoding:uint;format:hex;set:General Purpose Registers;gcc:%u;dwarf:%u;",
                 regno, extra, regno * 8u, regno, regno);
    } else if (regno == 31) {
        snprintf(out, cap,
                 "name:sp;bitsize:64;offset:248;encoding:uint;format:hex;set:General Purpose Registers;gcc:31;dwarf:31;generic:sp;");
    } else if (regno == 32) {
        snprintf(out, cap,
                 "name:pc;bitsize:64;offset:256;encoding:uint;format:hex;set:General Purpose Registers;gcc:32;dwarf:32;generic:pc;");
    } else if (regno == 33) {
        snprintf(out, cap,
                 "name:cpsr;bitsize:32;offset:264;encoding:uint;format:hex;set:General Purpose Registers;gcc:33;dwarf:33;generic:flags;");
    } else {
        snprintf(out, cap, "E45");
    }
}

static size_t vtrace_gdb_read_all(void *ctx, char *out, size_t cap) {
    GuestContext *r = ctx;
    if (cap < 33 * 16 + 9) return 0;
    char *p = out;
    for (int i = 0; i < 31; ++i) { gdb_rsp_encode_le64(p, r->x[i]); p += 16; }
    gdb_rsp_encode_le64(p, r->sp); p += 16;
    gdb_rsp_encode_le64(p, r->pc); p += 16;
    gdb_rsp_encode_le32(p, (uint32_t)r->pstate); p += 8;
    *p = '\0';
    return (size_t)(p - out);
}

static int vtrace_gdb_write_all(void *ctx, const char *hex) {
    GuestContext *r = ctx;
    if (strlen(hex) < 33 * 16 + 8) return -1;
    const char *p = hex;
    for (int i = 0; i < 31; ++i) { if (gdb_rsp_decode_le64(p, &r->x[i])) return -1; p += 16; }
    if (gdb_rsp_decode_le64(p, &r->sp)) return -1;
    p += 16;
    if (gdb_rsp_decode_le64(p, &r->pc)) return -1;
    p += 16;
    uint32_t cpsr = 0;
    if (gdb_rsp_decode_le32(p, &cpsr)) return -1;
    r->pstate = cpsr;
    return 0;
}

static int vtrace_gdb_read_reg(void *ctx, unsigned regno, char *out, size_t cap) {
    GuestContext *r = ctx;
    if (cap < 17) return -1;
    if (regno <= 30) { gdb_rsp_encode_le64(out, r->x[regno]); return 0; }
    if (regno == 31) { gdb_rsp_encode_le64(out, r->sp); return 0; }
    if (regno == 32) { gdb_rsp_encode_le64(out, r->pc); return 0; }
    if (regno == 33) { gdb_rsp_encode_le32(out, (uint32_t)r->pstate); return 0; }
    return -1;
}

static int vtrace_gdb_write_reg(void *ctx, unsigned regno, const char *hex) {
    GuestContext *r = ctx;
    if (regno <= 30) return gdb_rsp_decode_le64(hex, &r->x[regno]);
    if (regno == 31) return gdb_rsp_decode_le64(hex, &r->sp);
    if (regno == 32) return gdb_rsp_decode_le64(hex, &r->pc);
    if (regno == 33) {
        uint32_t cpsr = 0;
        if (gdb_rsp_decode_le32(hex, &cpsr)) return -1;
        r->pstate = cpsr;
        return 0;
    }
    return -1;
}

static uint64_t vtrace_gdb_get_pc(void *ctx) { return ((GuestContext *)ctx)->pc; }

static const GdbRspArchOps vtrace_gdb_ops = {
    .target_xml = DARWIN_ARM64_TARGET_XML,
    .host_info = "cputype:16777228;cpusubtype:0;ostype:macosx;vendor:apple;endian:little;ptrsize:8;",
    .format_process_info = vtrace_gdb_process_info,
    .format_register_info = vtrace_gdb_reg_info,
    .read_all_regs = vtrace_gdb_read_all,
    .write_all_regs = vtrace_gdb_write_all,
    .read_reg = vtrace_gdb_read_reg,
    .write_reg = vtrace_gdb_write_reg,
    .get_pc = vtrace_gdb_get_pc,
};

// Satisfy gdb_rsp.c's guest_memory_prefix check directly against host user addresses.
size_t guest_memory_prefix(const GuestMemory *memory, GuestAddress start, size_t size, unsigned required) {
    (void)memory;
    (void)required;
    if (start.value < 0x10000 || start.value >= UINT64_C(0x0000800000000000)) return 0;
    return size;
}

static void invalidate_locked(uint64_t start, size_t size) {
    if (!size) return;
    uint64_t mask = FN_CODE_SIZE - 1;
    uint64_t first = start & ~mask;
    uint64_t last = (start + size - 1) & ~mask;
    for (uint64_t unit = first; unit <= last; unit += FN_CODE_SIZE) {
        size_t base = table_index(unit) * FN_TABLE_WAYS;
        for (size_t w = 0; w < FN_TABLE_WAYS; ++w)
            if (g_dbt.table[base + w] && g_dbt.table[base + w]->guest_page == unit) g_dbt.table[base + w] = NULL;
    }
    ++g_dbt.invalidation_generation;
}

// The RSP server's callback (engine/shadow/gdb_rsp.h): one translator, no engine object.
static void invalidate_engine(void *engine, uint64_t start, size_t size) {
    (void)engine;
    invalidate_locked(start, size);
}

void vtrace_dbt_invalidate(uint64_t start, size_t size) {
    pthread_mutex_lock(&g_dbt.lock);
    invalidate_locked(start, size);
    pthread_mutex_unlock(&g_dbt.lock);
}

static AArch64ShadowPage *find_or_translate_locked(uint64_t guest_pc) {
    uint64_t unit = guest_pc & ~(uint64_t)(FN_CODE_SIZE - 1);
    size_t base = table_index(unit) * FN_TABLE_WAYS;
    for (size_t w = 0; w < FN_TABLE_WAYS; ++w)
        if (g_dbt.table[base + w] && g_dbt.table[base + w]->guest_page == unit) return g_dbt.table[base + w];

    if (g_dbt.bank_used + FN_MAX_TRANSLATION_WORDS * 4 > VTRACE_BANK_BYTES) {
        // A different pthread may still execute any published translation.
        fprintf(stderr, "vtrace_darwin: translation bank exhausted\n");
        return NULL;
    }
    uintptr_t shadow_base = (uintptr_t)(g_dbt.bank + g_dbt.bank_used);
    AArch64TranslateRequest req = {
        .source = (const uint32_t *)(uintptr_t)unit,
        .guest_page = unit,
        .bank_base = (uintptr_t)g_dbt.bank,
        .shadow_base = shadow_base,
        .darwin_syscalls = 1,
        .immutable = 0,
        .max_code_bytes = VTRACE_BANK_BYTES - g_dbt.bank_used,
    };
    gdb_rsp_translate_params(unit, &req.breakpoints, &req.breakpoint_count,
                             &req.single_step, &req.single_step_pc);
    AArch64TranslateResult res = {0};
    if (aarch64_translate_page(&req, &res) != 0) return NULL;

    size_t shadow_bytes = (res.code_bytes + 15u) & ~(size_t)15u;
    pthread_jit_write_protect_np(0);
    memcpy((void *)shadow_base, res.code, res.code_bytes);
    sys_icache_invalidate((void *)shadow_base, res.code_bytes);
    pthread_jit_write_protect_np(1);
    free(res.code);

    g_dbt.bank_used += shadow_bytes;
    AArch64ShadowPage *page = calloc(1, sizeof(*page));
    if (!page) return NULL;
    page->guest_page = unit;
    page->shadow_base = shadow_base;
    page->shadow_bytes = shadow_bytes;
    page->main_code_bytes = res.main_code_bytes;
    page->stub_pcs = res.stub_pcs;
    page->stub_pc_count = res.stub_pc_count;
    aarch64_page_take_offsets(page, res.offsets, ++g_dbt.next_gen);
    page->next_in_bank = g_dbt.all_pages;
    g_dbt.all_pages = page;
    size_t pbase = table_index(unit) * FN_TABLE_WAYS;
    if (g_dbt.table[pbase] && g_dbt.table[pbase]->guest_page != unit)
        g_dbt.table[pbase + 1] = g_dbt.table[pbase];
    g_dbt.table[pbase] = page;
    return page;
}

static uintptr_t enter_locked(AArch64ThreadState *state, uint64_t guest_pc) {
    if (state->ret_gen != g_dbt.invalidation_generation) {
        aarch64_return_stack_clear(state);
        state->ret_gen = g_dbt.invalidation_generation;
    }
    if (gdb_rsp_active()) {
        GuestContext regs = {.v = state->saved_v};
        save_context(&regs, state, guest_pc);
        if (gdb_rsp_before_enter_context(&regs, &guest_pc, NULL)) {
            guest_pc = load_context(state, &regs);
        }
    }
    AArch64ShadowPage *page = find_or_translate_locked(guest_pc);
    if (!page) {
        fprintf(stderr, "vtrace_darwin: failed to translate %#llx\n", (unsigned long long)guest_pc);
        _exit(139);
    }
    if (gdb_rsp_active()) gdb_rsp_after_enter_locked(NULL);
    state->seen_gen = g_dbt.next_gen;
    return translation_of(page, guest_pc);
}

static void enter_pthread(AArch64ThreadState *state, uint64_t pc) {
    state->table_base = (uintptr_t)g_dbt.table;
    aarch64_return_stack_clear(state);
    pthread_mutex_lock(&g_dbt.lock);
    uintptr_t shadow = enter_locked(state, pc);
    pthread_mutex_unlock(&g_dbt.lock);
    aarch64_shadow_enter_asm(state, shadow);
}

static void release_pthread_stack(uint64_t address, size_t size) {
    vtrace_dbt_invalidate(address, size);
    munmap((void *)(uintptr_t)address, size);
}

static const VtraceThreadEngine pthread_engine = {
    .dispatch_stack_size = VTRACE_DISPATCH_STACK_SIZE,
    .run = enter_pthread,
    .release_stack = release_pthread_stack,
};

int vtrace_dbt_start_thread(const uint64_t args[8]) {
    if (gdb_rsp_active()) return ENOTSUP; // The RSP backend exposes only the main thread.
    return vtrace_pthread_start(args, &pthread_engine);
}

int vtrace_dbt_launch_workqueue(AArch64ThreadState *initial) {
    return vtrace_pthread_launch(initial, g_vtrace.guest_wqthread_start, 0, &pthread_engine);
}

// ---- Callbacks from runtime/arch/aarch64/shadow_entry.S ----

uintptr_t aarch64_shadow_resolve_indirect(AArch64ThreadState *state, uint64_t guest_pc) {
    pthread_mutex_lock(&g_dbt.lock);
    uintptr_t s = enter_locked(state, guest_pc);
    pthread_mutex_unlock(&g_dbt.lock);
    return s;
}

uintptr_t aarch64_shadow_resolve_direct(AArch64ThreadState *state, uintptr_t patch_site, uint64_t guest_pc) {
    (void)patch_site;
    return aarch64_shadow_resolve_indirect(state, guest_pc);
}

uintptr_t aarch64_shadow_resolve_learn(AArch64ThreadState *state, uintptr_t site, uint64_t guest_pc) {
    (void)site;
    return aarch64_shadow_resolve_indirect(state, guest_pc);
}

uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *state, uint64_t next_pc) {
    vtrace_handle_darwin_svc(state, next_pc - 4);
    pthread_mutex_lock(&g_dbt.lock);
    uintptr_t s = enter_locked(state, next_pc);
    pthread_mutex_unlock(&g_dbt.lock);
    return s;
}

uintptr_t aarch64_shadow_handle_trap(AArch64ThreadState *state, uint64_t guest_pc, uint64_t kind) {
    pthread_mutex_lock(&g_dbt.lock);
    if (kind == FN_TRAP_SYNC) {
        uintptr_t s = enter_locked(state, guest_pc + 4);
        pthread_mutex_unlock(&g_dbt.lock);
        return s;
    }
    if (gdb_rsp_active()) {
        int sig = (kind == FN_TRAP_DEBUG_BREAK || kind == FN_TRAP_DEBUG_STEP || kind == FN_TRAP_BRK) ? 5 : 4;
        GuestContext regs = {.v = state->saved_v};
        save_context(&regs, state, guest_pc);
        gdb_rsp_stop_context(&regs, &guest_pc, sig, kind == FN_TRAP_DEBUG_BREAK, NULL);
        guest_pc = load_context(state, &regs);
        uintptr_t s = enter_locked(state, guest_pc);
        pthread_mutex_unlock(&g_dbt.lock);
        return s;
    }
    pthread_mutex_unlock(&g_dbt.lock);
    fprintf(stderr, "vtrace_darwin: guest trap kind=%llu at pc=%#llx (insn=%#010x)\n",
            (unsigned long long)kind, (unsigned long long)guest_pc, *(uint32_t *)(uintptr_t)guest_pc);
    _exit(128 + (kind == FN_TRAP_BRK ? SIGTRAP : SIGILL));
}

uintptr_t aarch64_shadow_handle_async_signal(AArch64ThreadState *state, uint64_t guest_pc) {
    pthread_mutex_lock(&g_dbt.lock);
    int fault_sig = gdb_rsp_take_fault();
    if (fault_sig > 0 && gdb_rsp_active()) {
        GuestContext regs = {.v = state->saved_v};
        save_context(&regs, state, guest_pc);
        gdb_rsp_stop_context(&regs, &guest_pc, fault_sig, 0, NULL);
        guest_pc = load_context(state, &regs);
    }
    uintptr_t s = enter_locked(state, guest_pc);
    pthread_mutex_unlock(&g_dbt.lock);
    return s;
}

int vtrace_dbt_init(int gdb_port) {
    g_dbt.bank = mmap(NULL, VTRACE_BANK_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (g_dbt.bank == MAP_FAILED) {
        perror("vtrace_darwin: mmap MAP_JIT");
        return -1;
    }
    pthread_jit_write_protect_np(0);
    if (aarch64_build_bank_header(g_dbt.bank, FN_BANK_HEADER_SIZE) != 0) return -1;
    sys_icache_invalidate(g_dbt.bank, FN_BANK_HEADER_SIZE);
    pthread_jit_write_protect_np(1);
    g_dbt.bank_used = FN_BANK_HEADER_SIZE;

    g_dbt.full_user_region = (GuestRegion){.start = {0x10000}, .size = UINT64_C(0x00007fff00000000),
                                           .permissions = GUEST_READ | GUEST_WRITE | GUEST_EXEC};
    g_dbt.memory = (GuestMemory){.page_size = 16384, .regions = &g_dbt.full_user_region, .region_count = 1};

    if (gdb_port > 0) {
        // One thread, without a KernelTask: the debugger sees thread 1 (gdb_rsp.h).
        static const GdbRspEngineOps engine_ops = {.invalidate_locked = invalidate_engine};
        if (gdb_rsp_init(gdb_port, &g_dbt.memory, &vtrace_gdb_ops, &engine_ops, NULL, FN_CODE_SIZE, 2) != 0) {
            fprintf(stderr, "vtrace_darwin: failed to bind --gdb 127.0.0.1:%d\n", gdb_port);
            return -1;
        }
    }
    return 0;
}

_Noreturn void vtrace_dbt_run(uint64_t entry_pc, uint64_t initial_sp) {
    unsigned char *dstack = mmap(NULL, VTRACE_DISPATCH_STACK_SIZE, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANON, -1, 0);
    if (dstack == MAP_FAILED) _exit(125);
    memset(&g_dbt.main_state, 0, sizeof(g_dbt.main_state));
    g_dbt.main_state.dispatch_sp = dstack + VTRACE_DISPATCH_STACK_SIZE;
    g_dbt.main_state.table_base = (uintptr_t)g_dbt.table;
    g_dbt.main_state.saved_sp = initial_sp;
    aarch64_return_stack_clear(&g_dbt.main_state);

    pthread_mutex_lock(&g_dbt.lock);
    if (gdb_rsp_active()) {
        GuestContext regs = {.v = g_dbt.main_state.saved_v};
        save_context(&regs, &g_dbt.main_state, entry_pc);
        gdb_rsp_stop_context(&regs, &entry_pc, 5, 0, NULL);
        entry_pc = load_context(&g_dbt.main_state, &regs);
    }
    uintptr_t shadow = enter_locked(&g_dbt.main_state, entry_pc);
    pthread_mutex_unlock(&g_dbt.lock);
    pthread_jit_write_protect_np(1);
    aarch64_shadow_enter_asm(&g_dbt.main_state, shadow);
}
