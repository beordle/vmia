// x86-64 made ahead of time into WebAssembly (ir_wasm.h).

#include "ir_wasm.h"

#include "../../abi/cpu_model.h"
#include "../../arch/ir/wasm.h"
#include "../../arch/x86_64/cpu_state.h"
#include "../../arch/x86_64/insn_isa.h"
#include "../../arch/x86_64/lift.h"
#include "../../core/util/sha256.h"

#include <stdlib.h>
#include <string.h>

enum { IR_WASM_AOT_VERSION = 1 }; // the fingerprint's: what the translator's digest does not say

void x86_64_wasm_fingerprint(const GuestIsaPolicy *isa, ShadowShareFingerprint *fingerprint) {
    memset(fingerprint, 0, sizeof(*fingerprint));
    fingerprint->format = SHADOW_SHARE_FORMAT;
    fingerprint->translator_id = X86_64_WASM_AOT_ID;
    fingerprint->version = IR_WASM_AOT_VERSION;
    fingerprint->window = 1; // linear: the block adds the window's base (IrWasmContext.base)
    fingerprint->position_independent = 0;
    fingerprint->ahead_of_time = 1;
    if (isa) memcpy(&fingerprint->isa, isa, sizeof(fingerprint->isa));
}

// ---- The translator's digest ------------------------------------------------------------------------

// Code of every kind the front end lifts (memory, flags, branches, calls and returns, division, SSE
// through its helper, the x87, string instructions, CPUID, system calls, locked instructions,
// indirect jumps, INT n, prefixes the CPU ignores or refuses, an instruction longer than 15 bytes
// and one cut short by the end of what can be fetched), its blocks lifted from every byte. What the
// front end decides of an encoding, the digest has only if an encoding of its kind is here: a
// change to how the decoder or the front end takes one adds it.
static const unsigned char probe_code[] = {
    0x55,                         // push rbp
    0x48, 0x89, 0xe5,             // mov rbp, rsp
    0x48, 0x83, 0xec, 0x20,       // sub rsp, 0x20
    0x48, 0x8b, 0x47, 0x08,       // mov rax, [rdi + 8]
    0x48, 0x01, 0xf0,             // add rax, rsi
    0x48, 0x39, 0xd0,             // cmp rax, rdx
    0x74, 0x05,                   // je +5
    0xe8, 0x00, 0x00, 0x00, 0x00, // call +0
    0x48, 0xf7, 0xf1,             // div rcx
    0x48, 0x0f, 0xaf, 0xc2,       // imul rax, rdx
    0x66, 0x0f, 0xef, 0xc0,       // pxor xmm0, xmm0
    0x66, 0x0f, 0x6f, 0x0e,       // movdqa xmm1, [rsi]
    0x66, 0x0f, 0x74, 0xc1,       // pcmpeqb xmm0, xmm1
    0x66, 0x0f, 0xd7, 0xc0,       // pmovmskb eax, xmm0
    0xf2, 0x0f, 0x58, 0xc1,       // addsd xmm0, xmm1
    0xf3, 0xa4,                   // rep movsb
    0xd9, 0x07,                   // fld dword [rdi]
    0xde, 0xc1,                   // faddp
    0xdd, 0x1e,                   // fstp qword [rsi]
    0x0f, 0xa2,                   // cpuid
    0x0f, 0x31,                   // rdtsc
    0xd1, 0xd0,                   // rcl eax, 1
    0x0f, 0x05,                   // syscall
    0xf0, 0x48, 0x0f, 0xb1, 0x0e, // lock cmpxchg [rsi], rcx
    0xf0, 0x48, 0x0f, 0xc1, 0x06, // lock xadd [rsi], rax
    0x48, 0x0f, 0xbc, 0xc1,       // bsf rax, rcx
    0xc3,                         // ret
    0xff, 0xe0,                   // jmp rax
    0xcc,                         // int3
    0xcd, 0x2e,                   // int 0x2e
    0xf0, 0xcd, 0x80,             // lock int 0x80: #UD
    0xce,                         // into: #UD in 64-bit mode
    0x41, 0x48, 0xb8, 0x05, 0, 0, 0, 0, 0, 0, 0, // rex.b (ignored) mov rax, 5
    0x64, 0x48, 0x26, 0xb8, 0x01, 0, 0, 0,        // fs rex.w (ignored) es mov eax, 1
    0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
    0xd4, 0x0a,                   // 14 x 66, aam 10: 16 bytes, #GP(0) before #UD
    0x2e, 0x2e, 0x2e, 0x2e, 0x2e, 0x2e, 0x2e, 0x2e, 0x2e, 0x2e, 0x2e, 0x2e, 0x2e,
    0xc4, 0xe0,                   // 13 x cs, VEX map 0: 15 bytes, #UD
    0x2e, 0x2e, 0x2e, 0x2e, 0x2e, 0x2e, 0x2e,
    0x66, 0x48, 0x9a, 0, 0, 0, 0, 0, 0, // 7 x cs, call ptr16:32 (REX.W over 66): 16 bytes, #GP(0)
    0x48, 0xb8, 0x00,             // mov rax, imm64 cut short: a page fault after it
    0x8f, 0xe8,                   // 8F with an XOP map, at the end: POP r/m /5, #UD (the IR has no XOP)
};
// The same of 32-bit code: what it takes differently, and what only it has.
static const unsigned char probe_code_32[] = {
    0x55,                               // push ebp
    0x89, 0xe5,                         // mov ebp, esp
    0x8b, 0x45, 0x08,                   // mov eax, [ebp + 8]
    0x03, 0x05, 0x00, 0x00, 0x50, 0x00, // add eax, [0x500000]: absolute, not from EIP
    0x40, 0x4b,                         // inc eax; dec ebx: REX in 64-bit code
    0x65, 0x8b, 0x0d, 0x18, 0, 0, 0,    // mov ecx, gs:[0x18]
    0x1e, 0x07,                         // push ds; pop es
    0x8e, 0xe0,                         // mov fs, eax
    0x60, 0x61,                         // pusha; popa
    0x27,                               // daa
    0xc5, 0xf8, 0x77,                   // vzeroupper
    0xc5, 0xfc, 0x10, 0x06,             // vmovups ymm0, [esi]
    0x0f, 0xae, 0x06,                   // fxsave [esi]
    0xe8, 0x00, 0x00, 0x00, 0x00,       // call +0
    0xff, 0xd0,                         // call eax
    0x9a, 0x00, 0x00, 0x40, 0x00, 0x33, 0x00, // call 0x33:0x400000
    0xea, 0x00, 0x00, 0x40, 0x00, 0x33, 0x00, // jmp 0x33:0x400000: into 64-bit code
    0xcb, 0xcf,                         // retf; iret
    0xcd, 0x80,                         // int 0x80
    0xc9, 0xc2, 0x04, 0x00,             // leave; ret 4
    0xd9, 0x06, 0xdc, 0x4e, 0x08,       // fld dword [esi]; fmul qword [esi + 8]
    0xde, 0xc1, 0xd9, 0xfa,             // faddp; fsqrt
    0xdf, 0xf1, 0xdb, 0x5e, 0x04,       // fcomip st1; fistp dword [esi + 4]
    0xd9, 0x2e, 0xdd, 0x1e,             // fldcw [esi]; fstp qword [esi]
};
#define PROBE_PC UINT64_C(0x400000)

typedef struct {
    const unsigned char *code;
    size_t size;
} Probe;

static size_t probe_fetch(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    const Probe *probe = ctx;
    if (pc < PROBE_PC || pc >= PROBE_PC + probe->size) return 0;
    size_t n = (size_t)(PROBE_PC + probe->size - pc);
    if (n > max) n = max;
    memcpy(out, probe->code + (pc - PROBE_PC), n);
    return n;
}

static void hash_block(Sha256 *hash, const IrBlock *b) {
    for (uint32_t o = 0; o < b->nops; ++o) {
        const IrOp *op = &b->ops[o];
        uint64_t imm = op->imm;
        if (op->op == IR_CALL || op->op == IR_CALL_IF) { // the helper's address: its id instead
            const IrHelper *helper = (const IrHelper *)(uintptr_t)op->imm;
            imm = helper ? helper->id : UINT64_MAX;
        }
        uint64_t record[9] = {op->op, op->ty, op->sty, op->aux, op->flags, op->a, op->b, op->c, imm};
        sha256_update(hash, record, sizeof(record));
    }
    const IrTerm *t = &b->term;
    uint64_t term[9] = {t->kind, t->hint, t->trap, t->no_chain, t->cond, t->target, t->pc, t->pc_false, t->info};
    sha256_update(hash, term, sizeof(term));
    if (b->full) hash_block(hash, b->full);
}

// The probe's blocks, from each of its bytes, what the front end made of each and their module.
static void hash_probe(Sha256 *hash, const Probe *probe, const X86LiftOptions *options) {
    X86LiftSource source = {(void *)(uintptr_t)probe, probe_fetch};
    IrBlock *blocks = calloc(probe->size, sizeof(*blocks));
    const IrBlock **list = calloc(probe->size, sizeof(*list));
    size_t count = 0;
    for (size_t at = 0; blocks && list && at < probe->size; ++at) {
        ir_block_init(&blocks[count], &x86_ir_guest);
        int failed = x86_lift_block(&blocks[count], PROBE_PC + at, &source, options);
        IrBlock *full = blocks[count].full;
        if (!failed && (ir_canonical_order(&blocks[count]) || blocks[count].oom)) failed = -2;
        if (!failed && full && (ir_canonical_order(full) || full->oom)) failed = -2;
        sha256_update(hash, &failed, sizeof(failed));
        if (failed) {
            ir_block_destroy(&blocks[count]);
            continue;
        }
        ir_optimize(&blocks[count]);
        if (full) ir_optimize(full);
        list[count] = &blocks[count];
        ++count;
    }
    for (size_t i = 0; i < count; ++i) hash_block(hash, &blocks[i]);
    unsigned char *module = NULL;
    size_t size = 0;
    const char *why = NULL;
    int made = ir_wasm_module(list, count, &module, &size, &why);
    uint64_t record[2] = {(uint64_t)made, made ? 0 : (uint64_t)size};
    sha256_update(hash, record, sizeof(record));
    if (!made) sha256_update(hash, module, size);
    free(module);
    for (size_t i = 0; i < count; ++i) ir_block_destroy(&blocks[i]);
    free(blocks);
    free(list);
}

static unsigned char translator_digest[32];
static int translator_known; // the build tool and the worker each run one thread here

void x86_64_wasm_translator(unsigned char digest[32]) {
    if (translator_known) {
        memcpy(digest, translator_digest, 32);
        return;
    }
    Sha256 hash;
    sha256_init(&hash);
    static const char what[] = "vmia x86-64 IR wasm32";
    sha256_update(&hash, what, sizeof(what));
    uint32_t layout[8] = {IR_WASM_ABI, IR_WASM_MODULE_BLOCKS, x86_ir_guest.state_size, x86_ir_guest.pc_offset,
                          x86_ir_guest.scratch_offset, x86_ir_guest.helper_count,
                          X86_SLOT_SELECTOR(0), X86_SLOT_COMPAT};
    sha256_update(&hash, layout, sizeof(layout));
    for (uint32_t h = 0; h < x86_ir_guest.helper_count; ++h) {
        const IrHelper *helper = x86_ir_guest.helpers[h];
        uint32_t record[3] = {h, helper ? helper->id : 0, helper ? helper->version : 0};
        sha256_update(&hash, record, sizeof(record));
        if (helper) sha256_update(&hash, helper->name, strlen(helper->name) + 1);
    }
    // The probes' blocks, for the default baseline's guest: what the front end made of each, in the
    // order ir_canonical_order gives it, then optimized, and their module. Not in the order the front
    // end made them in: that is its C compiler's (an operation's operands made in a call's arguments,
    // in the order the compiler evaluates them), and the optimizer's results (its value numbering is
    // a table that forgets) and so the module follow it; then vmia-aot-build built by GCC and vmia.wasm
    // built by clang would name one translator with two digests, and the worker would refuse every
    // image the tool made (refactor/39-aot.md, section 6, the translator's digest).
    GuestCpuModel cpu;
    GuestIsaPolicy isa;
    guest_cpu_model_init(&cpu, GUEST_X86_64, GUEST_CPU_X86_64_V2, NULL, NULL);
    guest_isa_policy_init(&isa, &cpu, &cpu, &x86_isa_translator);
    X86LiftOptions options = {.policy = &isa, .inline_float = 1, .may_retry = 1, .versions = 1, .superblock = 1, .stop_at_call = 1, .no_optimize = 1};
    hash_probe(&hash, &(Probe){probe_code, sizeof(probe_code)}, &options);
    guest_cpu_model_init(&cpu, GUEST_X86_64, GUEST_CPU_X86_64_V3_CRYPTO, NULL, NULL);
    guest_isa_policy_init(&isa, &cpu, &cpu, &x86_isa_translator);
    options.compat = 1;
    hash_probe(&hash, &(Probe){probe_code_32, sizeof(probe_code_32)}, &options);
    sha256_final(&hash, translator_digest);
    translator_known = 1;
    memcpy(digest, translator_digest, 32);
}

int x86_64_wasm_accepts(const ShadowAotImage *image) {
    unsigned char digest[32];
    x86_64_wasm_translator(digest);
    return image->header && image->header->translator_id == X86_64_WASM_AOT_ID && image->modules &&
           !memcmp(image->header->translator, digest, sizeof(digest));
}

// ---- The build ----------------------------------------------------------------------------------------

typedef struct {
    size_t region; // in the regions given
    uint64_t offset;
    uint64_t ic_target;
    uint32_t order;
    uint32_t freq;
    uint8_t compat;
    uint8_t native_fn;
} Wanted;

static int wanted_order(const void *x, const void *y) {
    const Wanted *a = x, *b = y;
    if (a->region != b->region) return a->region < b->region ? -1 : 1;
    return a->offset < b->offset ? -1 : a->offset > b->offset;
}

static int wanted_hot_order(const void *x, const void *y) {
    const Wanted *a = x, *b = y;
    if (a->compat != b->compat) return a->compat < b->compat ? -1 : 1;
    if (a->freq != b->freq) return a->freq > b->freq ? -1 : 1;
    if (a->order != b->order) return a->order < b->order ? -1 : 1;
    if (a->region != b->region) return a->region < b->region ? -1 : 1;
    return a->offset < b->offset ? -1 : a->offset > b->offset;
}

static size_t region_fetch(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    const AotRegion *region = ctx;
    if (pc < region->key.start || pc >= region->key.end) return 0;
    size_t n = (size_t)(region->key.end - pc);
    if (n > max) n = max;
    memcpy(out, region->bytes + (pc - region->key.start), n);
    return n;
}

// Folds IR_LOADs from constant addresses inside any immutable AotRegion (including .text and
// adjacent read-only data/RELRO .got/PE .rdata regions when provided) directly into IR_CONST.
// Followed by ir_optimize(), folded GOT/IAT indirect calls automatically devirtualize into direct
// IR_TERM_JUMP edges so Cross-Region BFS Closure can walk straight across library boundaries.
static void fold_ro_loads(IrBlock *block, const AotRegion *regions, size_t region_count, uint8_t compat,
                          uint8_t *ro_used) {
    int folded = 0;
    for (uint32_t i = 0; i < block->nops; ++i) {
        IrOp *o = &block->ops[i];
        if (o->op != IR_LOAD || o->a == IR_NONE || o->a >= i) continue;
        IrType ty = (IrType)o->ty;
        if (ty < IR_I8 || ty > IR_I64) continue;
        const IrOp *addr_op = &block->ops[o->a];
        if (addr_op->op != IR_CONST) continue;
        uint32_t bytes = ir_type_bytes(ty);
        uint64_t addr = addr_op->imm;
        if ((o->aux & IR_MEM_ALIGNED) && (addr & (bytes - 1))) continue;
        for (size_t r = 0; r < region_count; ++r) {
            const AotRegion *reg = &regions[r];
            if (!reg->read_only || !reg->bytes || reg->key.end <= reg->key.start) continue;
            if ((reg->key.identity[5] != 0 ? 1 : 0) != compat) continue;
            uint64_t start = reg->key.start;
            uint64_t limit = reg->key.end - start;
            if (addr < start || addr - start > limit || bytes > limit - (addr - start)) continue;
            const unsigned char *p = reg->bytes + (addr - start);
            uint64_t val = 0;
            for (uint32_t b = 0; b < bytes; ++b) val |= (uint64_t)p[b] << (8u * b);
            o->op = IR_CONST;
            o->a = o->b = o->c = IR_NONE;
            o->aux = 0;
            o->imm = val;
            if (ro_used) ro_used[r] = 1;
            folded = 1;
            break;
        }
    }
    if (folded) ir_optimize(block);
    if (block->full) fold_ro_loads(block->full, regions, region_count, compat, ro_used);
}

typedef struct {
    uint64_t pc;
    uint32_t idx;
    uint8_t compat;
} WantedPc;

static int wanted_pc_order(const void *x, const void *y) {
    const WantedPc *a = x, *b = y;
    if (a->compat != b->compat) return a->compat < b->compat ? -1 : 1;
    if (a->pc != b->pc) return a->pc < b->pc ? -1 : 1;
    return a->idx < b->idx ? -1 : a->idx > b->idx;
}

static int64_t find_wanted_pc(const WantedPc *by_pc, size_t n, uint8_t compat, uint64_t pc) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (by_pc[mid].compat < compat || (by_pc[mid].compat == compat && by_pc[mid].pc < pc)) lo = mid + 1;
        else hi = mid;
    }
    if (lo < n && by_pc[lo].compat == compat && by_pc[lo].pc == pc) return (int64_t)by_pc[lo].idx;
    return -1;
}

static int region_fits_module(const AotRegion *regions, const uint8_t *standalone,
                              const size_t *mod_regions, size_t mod_region_count, size_t cand_region) {
    const AotRegion *cand = &regions[cand_region];
    for (size_t m = 0; m < mod_region_count; ++m) {
        if (mod_regions[m] == cand_region) return 1;
        if (standalone[cand_region] || standalone[mod_regions[m]]) return 0;
        const AotRegion *prev = &regions[mod_regions[m]];
        if (!(cand->key.end <= prev->key.start || prev->key.end <= cand->key.start)) return 0;
    }
    return 1;
}

// Whether the block can be made ahead of time: all of it in its region, its every byte read.
static int whole(const IrBlock *block, const AotRegion *region) {
    if (block->pc < region->key.start || block->pc + block->len > region->key.end) return 0;
    for (uint32_t r = 0; r < block->nranges; ++r) {
        if (block->ranges[r].pc < region->key.start || block->ranges[r].pc + block->ranges[r].len > region->key.end)
            return 0;
    }
    if (block->term.kind == IR_TERM_TRAP && block->term.trap == IR_TRAP_FETCH) return 0;
    for (uint32_t i = 0; i < block->nops; ++i)
        if (block->ops[i].op == IR_EXIT_IF && block->ops[i].aux == IR_TRAP_FETCH) return 0;
    return !block->full || whole(block->full, region);
}

// Recursively filters `blocks[l..r)` into `kept` (and `kept_regions`), refusing only blocks the backend rejects.
static void filter_supported(const IrBlock *const *blocks, const uint32_t *block_regions, size_t l, size_t r,
                             uint32_t wasm_flags, const IrBlock **kept, uint32_t *kept_regions, size_t *nkept,
                             AotStats *stats) {
    if (l >= r) return;
    unsigned char *bytes = NULL;
    size_t size = 0;
    const char *refused = NULL;
    if (!ir_wasm_module_flags(blocks + l, r - l, wasm_flags, &bytes, &size, &refused)) {
        free(bytes);
        for (size_t i = l; i < r; ++i) {
            kept[*nkept] = blocks[i];
            kept_regions[*nkept] = block_regions[i];
            ++*nkept;
        }
        return;
    }
    if (r - l == 1) {
        ++stats->refused;
        return;
    }
    size_t mid = l + (r - l) / 2;
    filter_supported(blocks, block_regions, l, mid, wasm_flags, kept, kept_regions, nkept, stats);
    filter_supported(blocks, block_regions, mid, r, wasm_flags, kept, kept_regions, nkept, stats);
}

// The module of `count` blocks (with per-block region numbers `block_regions`), into the writer and *out.
static int add_module(ShadowAotWriter *writer, uint32_t fingerprint, uint32_t wasm_flags,
                      const AotOptions *options, const uint32_t *block_regions,
                      const IrBlock *const *blocks, size_t count, AotOutput *out, AotStats *stats, const char **why) {
    unsigned char *bytes = NULL;
    size_t size = 0;
    const IrBlock **emit_blocks = (const IrBlock **)blocks;
    const uint32_t *emit_regions = block_regions;
    const IrBlock *filtered[IR_WASM_MODULE_BLOCKS];
    uint32_t filtered_regions[IR_WASM_MODULE_BLOCKS];
    if (ir_wasm_module_flags(blocks, count, wasm_flags, &bytes, &size, why)) {
        size_t nkept = 0;
        filter_supported(blocks, block_regions, 0, count, wasm_flags, filtered, filtered_regions, &nkept, stats);
        if (!nkept) return 0;
        emit_blocks = filtered;
        emit_regions = filtered_regions;
        count = nkept;
        if (ir_wasm_module_flags(emit_blocks, count, wasm_flags, &bytes, &size, why)) return -1;
    }
    if (options && options->optimize_module) {
        if (options->optimize_module(&bytes, &size, options->optimize_ctx)) {
            free(bytes);
            *why = "module post-optimizer failed";
            return -1;
        }
    }
    AotModule *grown = realloc(out->modules, (out->module_count + 1) * sizeof(*grown));
    if (!grown) {
        free(bytes);
        *why = "out of memory";
        return -1;
    }
    out->modules = grown;
    AotModule *module = &grown[out->module_count++];
    module->bytes = bytes;
    module->size = size;
    sha256(bytes, size, module->sha256);
    int64_t number = shadow_aot_writer_module(writer, module->sha256, size);
    for (size_t i = 0; number >= 0 && i < count; ++i)
        if (shadow_aot_writer_add_function(writer, fingerprint, emit_regions[i], emit_blocks[i]->pc,
                                           emit_blocks[i]->len, (uint32_t)number))
            number = -1;
    if (number < 0) {
        *why = "out of memory, or more entries than an image holds";
        return -1;
    }
    stats->code_bytes += size;
    stats->translated += count;
    // Report intra-module direct branch/call links (emitted as OP_RETURN_CALL / fused traces).
    for (size_t i = 0; i < count; ++i) {
        const IrTerm *tm = &emit_blocks[i]->term;
        uint64_t targets[2];
        size_t nt = 0;
        if (tm->kind == IR_TERM_JUMP) targets[nt++] = tm->pc;
        else if (tm->kind == IR_TERM_BRANCH) { targets[nt++] = tm->pc; targets[nt++] = tm->pc_false; }
        for (size_t t = 0; t < nt; ++t) {
            ++stats->exits;
            for (size_t k = 0; k < count; ++k) {
                if (emit_blocks[k]->pc == targets[t]) { ++stats->linked; break; }
            }
        }
    }
    return 0;
}

static int build(const AotOptions *options, const AotRegion *regions, size_t region_count,
                 const ShadowAotProfileUnit *units, size_t unit_count, AotOutput *out, AotStats *stats,
                 const char **why) {
    memset(out, 0, sizeof(*out));
    *why = NULL;
    if (options->window && strcmp(options->window, "linear")) {
        *why = "--window: WebAssembly's window is linear";
        return AOT_BAD_OPTION;
    }
    GuestCpuBaseline baseline = GUEST_CPU_X86_64_V2;
    if (options->cpu) {
        int parsed = guest_cpu_baseline_parse(GUEST_X86_64, options->cpu);
        if (parsed < 0 || parsed == GUEST_CPU_HOST) {
            *why = "--cpu: not a named x86-64 baseline";
            return AOT_BAD_OPTION;
        }
        baseline = (GuestCpuBaseline)parsed;
    }
    // The guest's CPU as the WebAssembly worker holds it to the baseline (worker/wasm_x86_64.c).
    GuestCpuModel cpu;
    GuestIsaPolicy isa;
    if (guest_cpu_model_init(&cpu, GUEST_X86_64, baseline, NULL, NULL)) {
        *why = "--cpu: not a baseline of this build";
        return AOT_BAD_OPTION;
    }
    guest_isa_policy_init(&isa, &cpu, &cpu, &x86_isa_translator);

    // The profile's units in the regions given, each once, by region and offset.
    Wanted *wanted = malloc((unit_count ? unit_count : 1) * sizeof(*wanted));
    if (!wanted) {
        *why = "out of memory";
        return AOT_FAILED;
    }
    size_t count = 0;
    for (size_t u = 0; u < unit_count; ++u) {
        size_t r = 0;
        while (r < region_count && memcmp(&regions[r].key, &units[u].key, sizeof(units[u].key))) ++r;
        if (r == region_count || units[u].offset >= regions[r].key.end - regions[r].key.start) {
            ++stats->missing;
            continue;
        }
        wanted[count++] = (Wanted){r, units[u].offset, units[u].ic_target, (uint32_t)u, 1,
                                   regions[r].key.identity[5] != 0 ? 1 : 0, units[u].native_fn};
    }
    qsort(wanted, count, sizeof(*wanted), wanted_order);
    size_t distinct = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!distinct || wanted_order(&wanted[distinct - 1], &wanted[i])) {
            wanted[distinct++] = wanted[i];
        } else {
            wanted[distinct - 1].freq += wanted[i].freq;
            if (wanted[i].order < wanted[distinct - 1].order) wanted[distinct - 1].order = wanted[i].order;
            if (!wanted[distinct - 1].ic_target && wanted[i].ic_target)
                wanted[distinct - 1].ic_target = wanted[i].ic_target;
            if (!wanted[distinct - 1].native_fn && wanted[i].native_fn)
                wanted[distinct - 1].native_fn = wanted[i].native_fn;
        }
    }
    qsort(wanted, distinct, sizeof(*wanted), wanted_hot_order);
    stats->units = distinct;

    unsigned char translator[32];
    x86_64_wasm_translator(translator);
    ShadowAotWriter writer;
    shadow_aot_writer_init(&writer, X86_64_WASM_AOT_ID, translator);
    ShadowShareFingerprint fingerprint;
    x86_64_wasm_fingerprint(&isa, &fingerprint);
    uint32_t wasm_flags = IR_WASM_F_PIC | (options->aggressive ? IR_WASM_F_AGGRESSIVE : 0u);
    uint32_t fingerprint_number = shadow_aot_writer_fingerprint(&writer, &fingerprint);
    X86LiftOptions lift = {.policy = &isa, .inline_float = 1, .may_retry = 1, .versions = 1, .superblock = 1, .stop_at_call = 1}; // superblock + inline SSE float
    IrBlock *blocks = malloc(IR_WASM_MODULE_BLOCKS * sizeof(*blocks));
    const IrBlock **list = malloc(IR_WASM_MODULE_BLOCKS * sizeof(*list));
    uint32_t *block_regions = malloc(IR_WASM_MODULE_BLOCKS * sizeof(*block_regions));
    uint32_t *region_numbers = calloc(region_count ? region_count : 1, sizeof(*region_numbers));
    uint8_t *standalone = calloc(region_count ? region_count : 1, 1);
    uint8_t *ro_used = calloc(region_count ? region_count : 1, sizeof(*ro_used));
    size_t *mod_regions = malloc((region_count ? region_count : 1) * sizeof(*mod_regions));
    WantedPc *by_pc = malloc((distinct ? distinct : 1) * sizeof(*by_pc));
    uint8_t *queued = calloc(distinct ? distinct : 1, sizeof(*queued));
    uint32_t *bfs_q = malloc(IR_WASM_MODULE_BLOCKS * sizeof(*bfs_q));
    int failed = !blocks || !list || !block_regions || !region_numbers || !standalone || !ro_used || !mod_regions || !by_pc ||
                 !queued || !bfs_q || !fingerprint_number;
    if (failed) *why = "out of memory";
    for (size_t i = 0; blocks && i < IR_WASM_MODULE_BLOCKS; ++i) ir_block_init(&blocks[i], &x86_ir_guest);
    if (!failed) {
        // A module can run only if all its code regions are mapped together.
        // Keep shared libc independent of whichever executable supplied the
        // first profile, including when two executables use the same address.
        for (size_t r = 0; r < region_count; ++r) standalone[r] = 1; // 1 region per PIC module (1 pc_delta)
        for (size_t i = 0; i < distinct; ++i)
            by_pc[i] = (WantedPc){
                .pc = regions[wanted[i].region].key.start + wanted[i].offset,
                .idx = (uint32_t)i,
                .compat = wanted[i].compat,
            };
        if (distinct > 1) qsort(by_pc, distinct, sizeof(*by_pc), wanted_pc_order);
    }
    // Single-pass Cross-Region Call-Graph BFS Closure:
    // Start each 4096-block Super-Module from the hottest/earliest unqueued seed and expand along
    // direct jumps, call return continuations (pc_false), branches, and profiled IC targets across
    // all disjoint same-compat regions so callers, callees, and loop bodies stay in one module.
    // A multi-region build larger than one Super-Module packs at most 4 of them (16,384 blocks),
    // seeds taken in wanted_hot_order: the units more profiles ran first, so that a large desktop
    // app (70+ DLLs) keeps its hot working set clustered and what is left past the budget, its
    // cold init code, stays in Tier-1. The budget cuts, not the count: a unit only one profile ran
    // is not cold where each profile is another command (tools/aot_wasm_image.sh records one per
    // command), and a loop only `sha256sum` runs was left out of the page's image, which then ran
    // its first visit 81% ahead of time where it fits whole (refactor/39-aot.md, section 10).
    enum { MAX_HOT_SUPER_MODULES = 8 };
    size_t mod_limit = (options && options->shard_blocks > 0 && options->shard_blocks < IR_WASM_MODULE_BLOCKS)
                           ? options->shard_blocks : IR_WASM_MODULE_BLOCKS;
    int has_hot_seeds = (!(options && options->keep_all) && region_count > 1 && distinct > mod_limit && wanted[0].freq > 1);
    size_t seed_cursor = 0;
    // Cross-module deduplication set for statically discovered internal CFG blocks (options->discover_cfg),
    // ensuring no (region, pc) is ever emitted twice across modules (which shadow_aot_open rejects).
    size_t cfg_seen_cap = 0, cfg_seen_len = 0;
    uint64_t *cfg_seen = NULL;
    if (options && options->discover_cfg) {
        cfg_seen_cap = 1u << 16;
        while (cfg_seen_cap < distinct * 8 && cfg_seen_cap < (1u << 23)) cfg_seen_cap <<= 1;
        cfg_seen = calloc(cfg_seen_cap, sizeof(*cfg_seen));
    }
    while (!failed) {
        while (seed_cursor < distinct && queued[seed_cursor]) ++seed_cursor;
        if (seed_cursor >= distinct) break;
        if (has_hot_seeds && out->module_count > 0 &&
            out->module_count >= MAX_HOT_SUPER_MODULES) {
            for (size_t i = seed_cursor; i < distinct; ++i) stats->left_out += !queued[i];
            break;
        }
        size_t held = 0, mod_region_count = 0;
        uint8_t held_compat = wanted[seed_cursor].compat;
        size_t qhead = 0, qtail = 0, scan = seed_cursor;
        // Optional intra-function static CFG discovery queue (for --elf whole-function builds):
        // holds (region_idx, pc) pairs discovered from direct non-call branches not yet in `wanted`.
        uint64_t cfg_pcs[IR_WASM_MODULE_BLOCKS];
        size_t cfg_regs[IR_WASM_MODULE_BLOCKS];
        size_t cfg_head = 0, cfg_tail = 0;
        while (held < mod_limit && !failed) {
            size_t cur_region = 0;
            uint64_t cur_pc = 0;
            uint8_t cur_native_fn = 0;
            uint64_t cur_ic_target = 0;
            if (cfg_head < cfg_tail) {
                cur_region = cfg_regs[cfg_head];
                cur_pc = cfg_pcs[cfg_head++];
            } else {
                if (qhead == qtail) {
                    qhead = qtail = 0;
                    while (scan < distinct &&
                           (queued[scan] || wanted[scan].compat != held_compat ||
                            !region_fits_module(regions, standalone, mod_regions, mod_region_count, wanted[scan].region)))
                        ++scan;
                    if (scan >= distinct) break;
                    queued[scan] = 1;
                    bfs_q[qtail++] = (uint32_t)scan++;
                }
                uint32_t idx = bfs_q[qhead++];
                if (!region_fits_module(regions, standalone, mod_regions, mod_region_count, wanted[idx].region)) {
                    queued[idx] = 0;
                    continue;
                }
                cur_region = wanted[idx].region;
                cur_pc = regions[cur_region].key.start + wanted[idx].offset;
                cur_native_fn = wanted[idx].native_fn;
                cur_ic_target = wanted[idx].ic_target;
            }
            const AotRegion *region = &regions[cur_region];
            X86LiftSource source = {(void *)region, region_fetch};
            X86LiftOptions block_lift = lift;
            block_lift.compat = held_compat != 0;
            IrBlock *block = &blocks[held];
            char problem[160];
            if (x86_lift_block(block, cur_pc, &source, &block_lift) ||
                ir_check(block, problem, sizeof(problem)) || !whole(block, region)) {
                ++stats->refused;
                continue;
            }
            if (!(wasm_flags & IR_WASM_F_PIC)) fold_ro_loads(block, regions, region_count, held_compat, ro_used);
            block->native_fn = cur_native_fn;
            if (cur_ic_target && block->term.kind == IR_TERM_JUMP_IND && block->term.hint != IR_HINT_RETURN)
                block->term.ic_target = region->key.start + cur_ic_target;
            if (!region_numbers[cur_region]) {
                region_numbers[cur_region] = shadow_aot_writer_region(&writer, &region->key);
                if (!region_numbers[cur_region] ||
                    (region->bytes && shadow_aot_writer_region_chunks(&writer, region_numbers[cur_region],
                                                                      region->bytes,
                                                                      (size_t)(region->key.end - region->key.start)))) {
                    failed = 1;
                    *why = "out of memory";
                    break;
                }
            }
            int seen_region = 0;
            for (size_t m = 0; m < mod_region_count; ++m)
                if (mod_regions[m] == cur_region) {
                    seen_region = 1;
                    break;
                }
            if (!seen_region) mod_regions[mod_region_count++] = cur_region;
            block_regions[held++] = region_numbers[cur_region];

            // Enqueue outgoing call-graph neighbors (direct jumps/calls, call return continuation,
            // branches, and monomorphic IC targets) into the same Super-Module.
            uint64_t next_pcs[3];
            uint8_t next_is_intra[3];
            size_t nnext = 0;
            const IrTerm *tm = &block->term;
            if (tm->kind == IR_TERM_JUMP) {
                next_is_intra[nnext] = (tm->hint != IR_HINT_CALL);
                next_pcs[nnext++] = tm->pc;
                if (tm->hint == IR_HINT_CALL && tm->pc_false) {
                    next_is_intra[nnext] = 1;
                    next_pcs[nnext++] = tm->pc_false;
                }
            } else if (tm->kind == IR_TERM_BRANCH) {
                next_is_intra[nnext] = 1;
                next_pcs[nnext++] = tm->pc;
                next_is_intra[nnext] = 1;
                next_pcs[nnext++] = tm->pc_false;
            } else if (tm->kind == IR_TERM_JUMP_IND) {
                if (tm->ic_target) {
                    next_is_intra[nnext] = 0;
                    next_pcs[nnext++] = tm->ic_target;
                }
                if (tm->hint == IR_HINT_CALL && tm->pc_false) {
                    next_is_intra[nnext] = 1;
                    next_pcs[nnext++] = tm->pc_false;
                }
            }
            for (size_t e = 0; e < nnext; ++e) {
                int64_t to = find_wanted_pc(by_pc, distinct, held_compat, next_pcs[e]);
                if (to >= 0) {
                    if (queued[to] || qtail >= mod_limit) continue;
                    if (!region_fits_module(regions, standalone, mod_regions, mod_region_count, wanted[to].region)) continue;
                    queued[to] = 1;
                    bfs_q[qtail++] = (uint32_t)to;
                } else if (options && options->discover_cfg && next_is_intra[e] &&
                           cfg_tail < mod_limit && held + (cfg_tail - cfg_head) < mod_limit &&
                           next_pcs[e] >= region->key.start && next_pcs[e] < region->key.end && cfg_seen) {
                    uint64_t key = next_pcs[e] ^ ((uint64_t)(cur_region + 1) << 48);
                    if (!key) key = 1;
                    // Grow hash set if load > 50%
                    if (cfg_seen_len * 2 >= cfg_seen_cap && cfg_seen_cap < (1u << 24)) {
                        size_t ncap = cfg_seen_cap * 2;
                        uint64_t *ntab = calloc(ncap, sizeof(*ntab));
                        if (ntab) {
                            for (size_t s = 0; s < cfg_seen_cap; ++s) {
                                if (!cfg_seen[s]) continue;
                                size_t slot = (size_t)((cfg_seen[s] * UINT64_C(0x9e3779b97f4a7c15)) >> 32) & (ncap - 1);
                                while (ntab[slot]) slot = (slot + 1) & (ncap - 1);
                                ntab[slot] = cfg_seen[s];
                            }
                            free(cfg_seen);
                            cfg_seen = ntab;
                            cfg_seen_cap = ncap;
                        }
                    }
                    size_t mask = cfg_seen_cap - 1;
                    size_t slot = (size_t)((key * UINT64_C(0x9e3779b97f4a7c15)) >> 32) & mask;
                    int dup_pc = 0;
                    while (cfg_seen[slot]) {
                        if (cfg_seen[slot] == key) { dup_pc = 1; break; }
                        slot = (slot + 1) & mask;
                    }
                    if (!dup_pc) {
                        cfg_seen[slot] = key;
                        ++cfg_seen_len;
                        cfg_regs[cfg_tail] = cur_region;
                        cfg_pcs[cfg_tail++] = next_pcs[e];
                    }
                }
            }
        }
        if (held && !failed) {
            for (size_t k = 0; k < held; ++k) list[k] = &blocks[k];
            if (add_module(&writer, fingerprint_number, wasm_flags, options, block_regions, list, held, out, stats, why))
                failed = 1;
        }
    }
    // Persist any read-only data regions (.rodata / RELRO .got / PE .rdata) that were actually folded
    // so the runtime validates their mapping & SHA-256 before executing the image.
    for (size_t r = 0; !failed && r < region_count; ++r) {
        if (ro_used[r] && !region_numbers[r]) {
            uint32_t rn = shadow_aot_writer_region(&writer, &regions[r].key);
            if (!rn || (regions[r].bytes && shadow_aot_writer_region_chunks(&writer, rn, regions[r].bytes,
                                                                            (size_t)(regions[r].key.end - regions[r].key.start)))) {
                failed = 1;
                *why = "out of memory";
            }
        }
    }
    if (blocks)
        for (size_t i = 0; i < IR_WASM_MODULE_BLOCKS; ++i) ir_block_destroy(&blocks[i]);
    free(blocks);
    free(list);
    free(block_regions);
    free(region_numbers);
    free(standalone);
    free(ro_used);
    free(mod_regions);
    free(by_pc);
    free(queued);
    free(bfs_q);
    free(cfg_seen);
    free(wanted);
    if (!failed && shadow_aot_writer_finish(&writer, &out->image, &out->image_size)) {
        failed = 1;
        *why = "out of memory";
    }
    shadow_aot_writer_destroy(&writer);
    if (failed) {
        aot_output_destroy(out);
        return AOT_FAILED;
    }
    return AOT_BUILT;
}

const AotTranslator x86_64_wasm_aot = {.name = "x86_64-wasm32", .id = X86_64_WASM_AOT_ID, .build = build};
