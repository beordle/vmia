#include "guest_code.h"
#include "guest_jit.h"
#include "../core/mm.h"
#include "code_dispatch.h"
#include "fixed_native.h"
#include "jit_dispatch.h"
#include "jit_publish.h"
#include "syscall_entry.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

enum {
    SLOT_WORDS = 8, NOP = 0xd503201f, TABLE_SIZE = 1 << CODE_TABLE_BITS,
    SHARED_VENEER_BYTES = JIT_VENEER_COUNT * JIT_VENEER_SIZE,
    VENEER_BYTES = SHARED_VENEER_BYTES + JIT_VENEER_SIZE,
    BR = 0xd61f0000, BLR = 0xd63f0000, RET = 0xd65f0000, INDIRECT_MASK = 0xfffffc1f,
    TLS_READ = 0xd53bd040, TLS_WRITE = 0xd51bd040,
    TLS_READ_TRAP = 0xd420e800, TLS_WRITE_TRAP = 0xd420ec00,
};

typedef struct {
    uintptr_t guest_page;
    uintptr_t gates;
    uint32_t *snapshot;
    uintptr_t shadow;
    int gates_ready; // Accessed only under the worker process lock.
} CodePage;

_Static_assert(ATOMIC_POINTER_LOCK_FREE == 2 && offsetof(CodePage, gates) == CODE_DESCRIPTOR_GATE &&
               JIT_VENEER_COUNT == 30 && CODE_GATE_WORDS == 4,
               "generated code dispatch descriptor layout");
_Atomic(CodePage *) guest_code_entries[TABLE_SIZE];
extern const unsigned char guest_jit_veneers[], guest_jit_veneers_end[];
extern const unsigned char guest_code_lr_veneer[JIT_VENEER_SIZE];
extern const uint32_t guest_code_gate_restore[2];
extern void guest_code_dispatch(void);

typedef struct CodeBank {
    struct CodeBank *next;
    unsigned char *base;
    CodePage *pages;
    size_t capacity;
    _Atomic(size_t) count;
} CodeBank;

typedef struct {
    uintptr_t page;
    int protected;
} WriteWatch;

// Only host access to guest memory excludes arming. Blocking I/O uses host
// buffers and suspends its access scope while the process lock is released.
static size_t host_writers;
static _Thread_local size_t host_scopes, blocked_scopes;

static struct {
    unsigned char *arena;
    unsigned char *veneers, *near_veneers;
    _Atomic(CodeBank *) banks;
    size_t page_size, reserved_bytes, used_bytes;
    size_t admissions, links, entries;
    WriteWatch *watches;
    size_t watch_count, watch_capacity, write_faults;
    int watch_enabled;
    _Atomic(size_t) published;
} code;

static size_t version_stride(size_t page_size) {
    return page_size * (SLOT_WORDS + CODE_GATE_WORDS);
}

static CodeBank *new_bank(void) {
    size_t stride = version_stride(code.page_size);
    size_t bytes = code.page_size + 64 * stride;
    if (bytes > code.reserved_bytes - code.used_bytes) return NULL;
    CodeBank *bank = calloc(1, sizeof(*bank));
    if (!bank) return NULL;
    bank->pages = calloc(64, sizeof(*bank->pages));
    if (!bank->pages) { free(bank); return NULL; }
    bank->capacity = 64;
    bank->base = code.arena + code.used_bytes;
    if (code.veneers) jit_publish(bank->base, code.veneers, VENEER_BYTES);
    code.used_bytes += bytes;
    bank->next = atomic_load_explicit(&code.banks, memory_order_relaxed);
    atomic_store_explicit(&code.banks, bank, memory_order_release);
    return bank;
}

int guest_code_init(void *arena, size_t bytes, size_t page_size) {
    if (page_size < VENEER_BYTES || bytes < page_size + 64 * version_stride(page_size)) return -1;
    const char *watch = getenv("ELFRUN_CODE_WRITE_WATCH");
    code.watch_enabled = !watch || strcmp(watch, "0");
    code.arena = arena;
    code.reserved_bytes = bytes;
    code.page_size = page_size;
    CodeBank *bank = new_bank();
    if (!bank) { code.arena = NULL; return -1; }
    if (page_size == (1 << CODE_PAGE_SHIFT)) {
        unsigned char veneers[VENEER_BYTES];
        if ((uintptr_t)guest_jit_veneers_end - (uintptr_t)guest_jit_veneers != SHARED_VENEER_BYTES) abort();
        memcpy(veneers, guest_jit_veneers, SHARED_VENEER_BYTES);
        memcpy(veneers + SHARED_VENEER_BYTES, guest_code_lr_veneer, JIT_VENEER_SIZE);
        uintptr_t dispatch = (uintptr_t)guest_code_dispatch;
        for (size_t i = 0; i <= JIT_VENEER_COUNT; ++i)
            memcpy(veneers + i * JIT_VENEER_SIZE + JIT_VENEER_DISPATCH, &dispatch, sizeof(dispatch));
        jit_publish(arena, veneers, sizeof(veneers));
        code.veneers = arena;
    }
    return 0;
}

void guest_code_set_near_veneers(void *arena) {
    if (!code.veneers) return;
    jit_publish(arena, code.veneers, VENEER_BYTES);
    code.near_veneers = arena;
}

void guest_code_reset(void) {
    for (size_t i = 0; i < code.watch_count; ++i)
        if (code.watches[i].protected)
            mprotect((void *)code.watches[i].page, code.page_size, PROT_READ | PROT_WRITE);
    free(code.watches);
    code.watches = NULL;
    code.watch_count = code.watch_capacity = code.write_faults = 0;
    for (size_t i = 0; i < TABLE_SIZE; ++i)
        atomic_store_explicit(&guest_code_entries[i], NULL, memory_order_relaxed);
    atomic_store_explicit(&code.published, 0, memory_order_relaxed);
    CodeBank *bank = atomic_exchange_explicit(&code.banks, NULL, memory_order_relaxed);
    while (bank) {
        CodeBank *next = bank->next;
        size_t count = atomic_load_explicit(&bank->count, memory_order_relaxed);
        for (size_t i = 0; i < count; ++i) free(bank->pages[i].snapshot);
        free(bank->pages);
        free(bank);
        bank = next;
    }
    code.arena = NULL;
    code.used_bytes = code.reserved_bytes = 0;
    code.veneers = NULL;
    code.near_veneers = NULL;
    code.admissions = code.links = code.entries = 0;
}

int guest_code_available(void) {
    return code.arena != NULL;
}

int guest_code_active(void) {
    return atomic_load_explicit(&code.published, memory_order_relaxed) != 0;
}

static size_t entry_index(uintptr_t page) {
    return (page >> CODE_PAGE_SHIFT) & (TABLE_SIZE - 1);
}

static void unpublish(size_t index) {
    atomic_store_explicit(&guest_code_entries[index], NULL, memory_order_release);
    --code.entries;
}

void guest_code_invalidate(uint64_t start, size_t size) {
    if (!size || !code.entries) return;
    uint64_t mask = code.page_size - 1;
    uint64_t first = start & ~mask;
    uint64_t last = (size - 1 > UINT64_MAX - start ? UINT64_MAX : start + size - 1) & ~mask;
    // The common JIT permission transition touches only a small run of pages.
    // Check the full key before eviction because the table can contain a collision.
    if ((last - first) / code.page_size < TABLE_SIZE) {
        for (uint64_t page = first;; page += code.page_size) {
            size_t i = entry_index(page);
            CodePage *version = atomic_load_explicit(&guest_code_entries[i], memory_order_relaxed);
            if (version && version->guest_page == page) unpublish(i);
            if (page == last) break;
        }
        return;
    }
    for (size_t i = 0; i < TABLE_SIZE; ++i) {
        CodePage *version = atomic_load_explicit(&guest_code_entries[i], memory_order_relaxed);
        if (!version) continue;
        uintptr_t page = version->guest_page;
        if (page >= first && page <= last) unpublish(i);
    }
}

static int release_watch(WriteWatch *watch) {
    if (!watch->protected) return 0;
    // Remove the fast entry before making any source byte writable.
    guest_code_invalidate(watch->page, code.page_size);
    if (mprotect((void *)watch->page, code.page_size, PROT_READ | PROT_WRITE)) return -1;
    watch->protected = 0;
    return 0;
}

void guest_code_host_enter(void) {
    ++host_scopes;
    ++host_writers;
    for (size_t i = 0; i < code.watch_count; ++i)
        if (release_watch(&code.watches[i])) abort();
}

void guest_code_host_leave(void) {
    if (!host_writers || !host_scopes) abort();
    --host_scopes;
    --host_writers;
}

void guest_code_host_block(void) {
    if (fixed_native_active()) { fixed_native_host_block(); return; }
    if (blocked_scopes) abort();
    blocked_scopes = host_scopes;
    host_writers -= host_scopes;
    host_scopes = 0;
}

void guest_code_host_unblock(void) {
    if (fixed_native_active()) { fixed_native_host_unblock(); return; }
    host_scopes = blocked_scopes;
    host_writers += blocked_scopes;
    blocked_scopes = 0;
    if (!host_scopes) return;
    for (size_t i = 0; i < code.watch_count; ++i)
        if (release_watch(&code.watches[i])) abort();
}

int guest_code_write_fault(const GuestMemory *memory, uintptr_t address) {
    if (!code.arena) return 0;
    uintptr_t page = address & ~(uintptr_t)(code.page_size - 1);
    for (size_t i = 0; i < code.watch_count; ++i) {
        WriteWatch *watch = &code.watches[i];
        if (watch->page != page) continue;
        if (guest_memory_prefix(memory, (GuestAddress){address}, 1, GUEST_WRITE) != 1) return 0;
        // A sibling can already have opened the page while this fault waited
        // for the process lock. Retrying the original instruction is sufficient.
        if (!watch->protected) return 1;
        if (release_watch(watch)) return 0;
        ++code.write_faults;
        return 1;
    }
    return 0;
}

static int watch_source(const GuestMemory *memory, uintptr_t page) {
    if (!code.watch_enabled || host_writers) return 0;
    unsigned required = GUEST_READ | GUEST_WRITE | GUEST_EXEC;
    if (mm_mapping_prefix(memory, (GuestAddress){page}, code.page_size, required, GUEST_MAP_ANONYMOUS) != code.page_size) return 0;
    size_t i;
    for (i = 0; i < code.watch_count; ++i)
        if (code.watches[i].page == page) break;
    if (i == code.watch_count) {
        if (code.watch_count == code.watch_capacity) {
            size_t capacity = code.watch_capacity ? code.watch_capacity * 2 : 16;
            if (capacity > SIZE_MAX / sizeof(*code.watches)) return 0;
            WriteWatch *watches = realloc(code.watches, capacity * sizeof(*watches));
            if (!watches) return 0;
            code.watches = watches;
            code.watch_capacity = capacity;
        }
        code.watches[code.watch_count++] = (WriteWatch){.page = page};
    }
    WriteWatch *watch = &code.watches[i];
    if (!watch->protected) {
        if (mprotect((void *)page, code.page_size, PROT_READ)) return 0;
        watch->protected = 1;
    }
    return 1;
}

static uint32_t veneer_branch(uintptr_t pc, unsigned reg, uint32_t opcode) {
    if (!code.veneers) return 0;
    unsigned char *local = NULL;
    for (CodeBank *bank = atomic_load_explicit(&code.banks, memory_order_acquire); bank; bank = bank->next) {
        if (pc - (uintptr_t)bank->base < code.page_size + bank->capacity * version_stride(code.page_size)) {
            local = bank->base;
            break;
        }
    }
    unsigned char *banks[] = {local, code.veneers, code.near_veneers};
    for (size_t i = 0; i < sizeof(banks) / sizeof(*banks); ++i) {
        if (!banks[i]) continue;
        uintptr_t target = (uintptr_t)(banks[i] + reg * JIT_VENEER_SIZE);
        int64_t delta = (int64_t)target - (int64_t)pc;
        if ((delta & 3) || delta < -(1 << 27) || delta >= (1 << 27)) continue;
        return opcode | ((uint32_t)(delta / 4) & 0x03ffffffu);
    }
    return 0;
}

void guest_code_link_call(uintptr_t pc, uintptr_t logical_target, int trace) {
    uintptr_t page = logical_target & ~(code.page_size - 1);
    CodePage *version = atomic_load_explicit(&guest_code_entries[entry_index(page)], memory_order_relaxed);
    if (!version || version->guest_page != page) return;
    uint32_t *site = (uint32_t *)pc;
    uint32_t original = __atomic_load_n(site, __ATOMIC_RELAXED);
    unsigned reg = (original >> 5) & 31;
    if ((original & INDIRECT_MASK) != BLR || reg == 18 || reg >= JIT_VENEER_COUNT) return;
    uint32_t replacement = veneer_branch(pc, reg, 0x94000000u);
    if (!replacement) return;
    pthread_jit_write_protect_np(0);
    __atomic_store_n(site, replacement, __ATOMIC_RELEASE);
    sys_icache_invalidate(site, sizeof(*site));
    pthread_jit_write_protect_np(1);
    ++code.links;
    if (trace) dprintf(2, "elfrun code link call=%p\n", (void *)pc);
}

int guest_code_retry_veneer_spill(uintptr_t pc, uintptr_t fault, uintptr_t *sp, unsigned *reg) {
    uintptr_t offset = pc - (uintptr_t)code.veneers;
    if (!code.veneers) return 0;
    if (offset >= VENEER_BYTES) {
        offset = code.near_veneers ? pc - (uintptr_t)code.near_veneers : VENEER_BYTES;
        for (CodeBank *bank = atomic_load_explicit(&code.banks, memory_order_acquire);
             offset >= VENEER_BYTES && bank; bank = bank->next)
            offset = pc - (uintptr_t)bank->base;
        if (offset >= VENEER_BYTES) return 0;
    }
    size_t instruction = offset % JIT_VENEER_SIZE;
    // Neither spill modifies a general register. Only the first store changes SP,
    // and writeback happens after the store has completed.
    uintptr_t destination;
    switch (instruction) {
    case 0: destination = *sp - 32; break;
    case 4: destination = *sp + 16; break;
    default: return 0;
    }
    if (fault - destination >= 16) return 0;
    if (instruction == 4) *sp += 32;
    *reg = (unsigned)(offset / JIT_VENEER_SIZE);
    return 1;
}

void guest_code_report(int fd) {
    dprintf(fd, "elfrun code stats admissions=%zu linked_calls=%zu generations=%zu\n", code.admissions,
            code.links, atomic_load_explicit(&code.published, memory_order_relaxed));
    dprintf(fd, "elfrun code watch pages=%zu write_faults=%zu\n", code.watch_count, code.write_faults);
    size_t banks = 0;
    for (CodeBank *bank = atomic_load_explicit(&code.banks, memory_order_relaxed); bank; bank = bank->next)
        ++banks;
    dprintf(fd, "elfrun code storage banks=%zu used=%zu reserved=%zu\n", banks,
            code.used_bytes, code.reserved_bytes);
}

static int64_t signed_field(uint32_t value, unsigned bits) {
    uint32_t sign = UINT32_C(1) << (bits - 1);
    return (int64_t)(value ^ sign) - sign;
}

uintptr_t guest_code_address(uint32_t instruction, uintptr_t pc) {
    if ((instruction & 0x3b000000) == 0x18000000)
        return pc + 4 * signed_field((instruction >> 5) & 0x7ffff, 19);
    unsigned bits = (((instruction >> 5) & 0x7ffff) << 2) | ((instruction >> 29) & 3);
    int64_t offset = signed_field(bits, 21);
    return instruction & 0x80000000u ? (pc & ~(uintptr_t)4095) + offset * 4096 : pc + offset;
}

static int condition_width(uint32_t instruction) {
    if ((instruction & 0x7e000000) == 0x36000000) return 14; // TBZ or TBNZ
    if ((instruction & 0x7e000000) == 0x34000000 || // CBZ or CBNZ
        (instruction & 0xff000000) == 0x54000000) return 19; // B.cond
    return 0;
}

uintptr_t guest_code_branch(uint32_t instruction, uintptr_t pc) {
    if ((instruction & 0x7c000000) == 0x14000000)
        return pc + 4 * signed_field(instruction & 0x3ffffff, 26);
    unsigned width = condition_width(instruction);
    return width ? pc + 4 * signed_field((instruction >> 5) & ((1u << width) - 1), width) : pc;
}

static uint32_t jump(size_t current, size_t target) {
    ptrdiff_t words = (ptrdiff_t)target - (ptrdiff_t)current;
    return 0x14000000 | ((uint32_t)words & 0x3ffffff);
}

static size_t literal(uint32_t *output, unsigned reg, uintptr_t value) {
    size_t used = 1;
    output[0] = 0xd2800000 | ((uint32_t)(value & 0xffff) << 5) | reg;
    for (unsigned part = 1; part < 4; ++part) {
        uint32_t word = (value >> (part * 16)) & 0xffff;
        if (word) output[used++] = 0xf2800000 | (part << 21) | (word << 5) | reg;
    }
    return used;
}

static uint32_t target_jump(uintptr_t page, uintptr_t target, size_t position, uint32_t slow) {
    return target - page < code.page_size ? jump(position, (target - page) / 4 * SLOT_WORDS) : slow;
}

static size_t literal_load(uint32_t *output, uint32_t insn, uintptr_t pc) {
    static const uint32_t load[2][4] = {
        {0xb9400000, 0xf9400000, 0xb9800000, 0},
        {0xbd400000, 0xfd400000, 0x3dc00000, 0},
    };
    unsigned vector = (insn >> 26) & 1, reg = insn & 31;
    uint32_t instruction = load[vector][insn >> 30];
    if (!instruction) {
        output[0] = vector ? insn : NOP; // PRFM literal is advisory.
        return 1;
    }
    uintptr_t address = guest_code_address(insn, pc);
    int spill = vector || reg == 31;
    unsigned base = spill ? 16 : reg;
    size_t used = 0;
    if (spill) output[used++] = 0xa9bf7ff0; // stp x16, xzr, [sp, #-16]!
    used += literal(output + used, base, address);
    output[used++] = instruction | (base << 5) | reg;
    if (spill) output[used++] = 0xa8c17ff0; // ldp x16, xzr, [sp], #16
    return used;
}

uint32_t guest_code_cache_instruction(uint32_t insn) {
    switch (insn & ~31u) {
    case 0xd53b0020: return GUEST_CODE_CTR_TRAP | ((insn & 31) << 5); // CTR_EL0
    case 0xd50b7520: // IC IVAU
    case 0xd50b7b20: // DC CVAU
    case 0xd50b7e20: // DC CIVAC
        // Generated instructions live in the shadow. Admission checks the
        // writable bytes, and jit_publish synchronizes the executable address.
        return NOP;
    default:
        return insn;
    }
}

static void translate(uint32_t *output, uint32_t insn, uintptr_t page, uintptr_t pc, uintptr_t host_pc, int sealed) {
    size_t position = (pc - page) / 4 * SLOT_WORDS;
    unsigned reg = insn & 31;
    size_t used = 0;
    int width = condition_width(insn);
    if (width) {
        uint32_t mask = ((1u << width) - 1) << 5;
        output[0] = (insn & ~mask) | (2u << 5);
        output[1] = target_jump(page, pc + 4, position + 1, GUEST_CODE_NEXT_TRAP);
        output[2] = target_jump(page, guest_code_branch(insn, pc), position + 2, GUEST_CODE_BRANCH_TRAP);
        return;
    }
    if ((insn & 0x7c000000) == 0x14000000) {
        // A call admits a new invocation, including calls to the same page.
        output[0] = insn & 0x80000000u ? GUEST_CODE_BRANCH_TRAP
            : target_jump(page, guest_code_branch(insn, pc), position, GUEST_CODE_BRANCH_TRAP);
        return;
    }
    uint32_t indirect = insn & INDIRECT_MASK;
    if (indirect == BLR || indirect == BR || indirect == RET) {
        unsigned target = (insn >> 5) & 31;
        if (target == 18 || (indirect == BLR && target == 30)) {
            output[0] = GUEST_CODE_BRANCH_TRAP;
            return;
        }
        if (indirect == BLR) {
            used = literal(output, 30, pc + 4);
        }
        uint32_t direct = sealed && target < 31 ? veneer_branch(host_pc + used * 4, target, 0x14000000u) : 0;
        if (!direct) direct = indirect == BLR ? BR | (target << 5) : insn;
        output[used] = direct;
        return;
    }
    if ((insn & 0x1f000000) == 0x10000000) {
        if (reg == 18) {
            output[0] = GUEST_CODE_ADDRESS_TRAP;
            return;
        }
        if (reg != 31) used = literal(output, reg, guest_code_address(insn, pc));
    } else if ((insn & 0x3b000000) == 0x18000000) {
        if (reg == 18 && !(insn & (1u << 26)) && (insn >> 30) != 3) {
            output[0] = GUEST_CODE_ADDRESS_TRAP;
            return;
        }
        used = literal_load(output, insn, pc);
    } else {
        if ((insn & 0xffe0001f) == LINUX_SVC) insn = SYSCALL_TRAP;
        if ((insn & ~31u) == TLS_READ) insn = TLS_READ_TRAP | (reg << 5);
        if ((insn & ~31u) == TLS_WRITE) insn = TLS_WRITE_TRAP | (reg << 5);
        output[used++] = guest_code_cache_instruction(insn);
    }
    output[used] = target_jump(page, pc + 4, position + used, GUEST_CODE_NEXT_TRAP);
}

static int sealed_source(const GuestMemory *memory, uintptr_t page) {
    const unsigned required = GUEST_READ | GUEST_EXEC;
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion region = memory->regions[i];
        uint64_t offset = page - region.start.value;
        if (offset < region.size && code.page_size <= region.size - offset)
            return (region.flags & GUEST_MAP_ANONYMOUS) &&
                   (region.permissions & (required | GUEST_WRITE)) == required;
    }
    return 0;
}

static void cache_entry(CodePage *version, int sealed) {
    if (!code.veneers || !sealed) return;
    if (!version->gates_ready) {
        size_t bytes = code.page_size * CODE_GATE_WORDS;
        uint32_t *gates = calloc(1, bytes);
        if (!gates) return;
        size_t gate_start = code.page_size / sizeof(uint32_t) * SLOT_WORDS;
        for (size_t word = 0; word < code.page_size / sizeof(uint32_t); ++word) {
            size_t gate = word * CODE_GATE_WORDS;
            gates[gate] = guest_code_gate_restore[0];
            gates[gate + 1] = guest_code_gate_restore[1];
            gates[gate + 2] = jump(gate_start + gate + 2, word * SLOT_WORDS);
        }
        jit_publish((void *)version->gates, gates, bytes);
        free(gates);
        version->gates_ready = 1;
    }
    _Atomic(CodePage *) *entry = &guest_code_entries[entry_index(version->guest_page)];
    CodePage *previous = atomic_exchange_explicit(entry, version, memory_order_release);
    if (!previous) ++code.entries;
}

uintptr_t guest_code_enter(const GuestMemory *memory, uintptr_t pc, int trace) {
    if (!code.arena || (pc & 3)) return 0;
    uintptr_t page = pc & ~(uintptr_t)(code.page_size - 1);
    size_t index;
    if (guest_jit_overlaps(page, code.page_size) || !mm_find_region(memory, page, &index) ||
        !guest_code_mapping(memory->regions[index]) ||
        guest_memory_prefix(memory, (GuestAddress){page}, code.page_size, GUEST_READ | GUEST_EXEC) != code.page_size)
        return 0;
    ++code.admissions;
    const uint32_t *source = (const void *)page;
    CodePage *cached = atomic_load_explicit(&guest_code_entries[entry_index(page)], memory_order_relaxed);
    if (cached && cached->guest_page == page) return cached->shadow + (pc - page) * SLOT_WORDS;
    int sealed = sealed_source(memory, page) || watch_source(memory, page);
    CodeBank *bank = atomic_load_explicit(&code.banks, memory_order_relaxed);
    for (CodeBank *previous = bank; previous; previous = previous->next) {
        size_t count = atomic_load_explicit(&previous->count, memory_order_relaxed);
        for (size_t index = count; index != 0; --index) {
            CodePage *version = &previous->pages[index - 1];
            if (version->guest_page != page) continue;
            if (!memcmp(source, version->snapshot, code.page_size)) {
                cache_entry(version, sealed);
                return version->shadow + (pc - page) * SLOT_WORDS;
            }
            goto changed;
        }
    }
changed:;
    size_t count = atomic_load_explicit(&bank->count, memory_order_relaxed);
    if (count == bank->capacity) {
        bank = new_bank();
        if (!bank) return 0;
        count = 0;
    }
    uint32_t *snapshot = malloc(code.page_size);
    size_t text_bytes = code.page_size * SLOT_WORDS;
    uint32_t *output = calloc(1, text_bytes);
    if (!snapshot || !output) {
        free(snapshot);
        free(output);
        return 0;
    }
    memcpy(snapshot, source, code.page_size);
    uintptr_t destination = (uintptr_t)bank->base + code.page_size + count * version_stride(code.page_size);
    for (size_t word = 0; word < code.page_size / sizeof(uint32_t); ++word)
        translate(output + word * SLOT_WORDS, snapshot[word], page, page + word * sizeof(uint32_t),
                  destination + word * SLOT_WORDS * sizeof(uint32_t), sealed);
    jit_publish((void *)destination, output, text_bytes);
    free(output);
    bank->pages[count] = (CodePage){.guest_page = page, .gates = destination + text_bytes,
                                    .snapshot = snapshot, .shadow = destination};
    atomic_store_explicit(&bank->count, count + 1, memory_order_release);
    size_t generation = atomic_fetch_add_explicit(&code.published, 1, memory_order_relaxed) + 1;
    cache_entry(&bank->pages[count], sealed);
    if (trace) dprintf(2, "elfrun code publish guest=%p shadow=%p generation=%zu\n",
                       (void *)page, (void *)destination, generation);
    return destination + (pc - page) * SLOT_WORDS;
}

int guest_code_location(uintptr_t pc, GuestCodeLocation *location) {
    if (!code.arena || (pc & 3)) return 0;
    size_t stride = version_stride(code.page_size);
    for (CodeBank *bank = atomic_load_explicit(&code.banks, memory_order_acquire); bank; bank = bank->next) {
        uintptr_t offset = pc - (uintptr_t)bank->base - code.page_size;
        size_t count = atomic_load_explicit(&bank->count, memory_order_acquire);
        if (offset / stride >= count || offset % stride >= code.page_size * SLOT_WORDS) continue;
        const CodePage *version = &bank->pages[offset / stride];
        size_t word = (offset % stride) / sizeof(uint32_t) / SLOT_WORDS;
        *location = (GuestCodeLocation){version->guest_page + word * sizeof(uint32_t), version->snapshot[word]};
        return 1;
    }
    return 0;
}
