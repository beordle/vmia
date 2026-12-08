// Execute a guest store and the ARM64 instruction-cache maintenance sequence
// between visits to an already translated control-flow edge. The native and
// Shadow runs see identical code addresses and the same series of rewrites.

#define ENGINE_TEST_NAME "engine_jit_control_flow_diff"
#include "engine_tier.h"
#include "engine_reference.h"
#include "engine/shadow/watch.h"

enum {
    PAGE_WORDS = FN_PAGE_SIZE / sizeof(uint32_t), CASE_PAGES = 3,
    ENTRY = 4, SITE = FN_CODE_WORDS + 16, TARGET = PAGE_WORDS + 16,
    OLD_PATH = 2 * PAGE_WORDS + 16, NEW_PATH = OLD_PATH + FN_CODE_WORDS,
    NOT_TAKEN = OLD_PATH + 16,
    REWRITES = SHADOW_WATCH_TRUST + 2, COLD_AND_WARM = 4, STAGES = COLD_AND_WARM + REWRITES * 2,
};

typedef enum { BRANCH, CONDITIONAL, CALL, INDIRECT_JUMP, INDIRECT_CALL } Transfer;
typedef enum { SOURCE, DESTINATION, RETURN_ADDRESS, RETURN_INSN, LIVE_RETURN_INSN } Rewrite;

typedef struct {
    const char *name;
    Transfer transfer;
    Rewrite rewrite;
    unsigned taken;
} Scenario;

static const Scenario cases[] = {
    {"rewrite direct B", BRANCH, SOURCE, 1},
    {"rewrite taken B.CS", CONDITIONAL, SOURCE, 1},
    {"rewrite untaken B.CS", CONDITIONAL, SOURCE, 0},
    {"rewrite direct BL", CALL, SOURCE, 1},
    {"rewrite direct jump destination", BRANCH, DESTINATION, 1},
    {"rewrite direct callee", CALL, DESTINATION, 1},
    {"rewrite BR destination", INDIRECT_JUMP, DESTINATION, 1},
    {"rewrite BLR callee", INDIRECT_CALL, DESTINATION, 1},
    {"rewrite live BL continuation", CALL, RETURN_ADDRESS, 1},
    {"rewrite live BLR continuation", INDIRECT_CALL, RETURN_ADDRESS, 1},
    {"rewrite RET register", CALL, RETURN_INSN, 1},
    {"rewrite RET while in callee", INDIRECT_CALL, LIVE_RETURN_INSN, 1},
};

typedef struct {
    uint32_t *code, *alias;
    const Scenario *scenario;
    unsigned patch_at, stop[2];
    uint32_t instruction[2];
    Writes writes;
} Program;

static GuestThread thread;
static Registers oracle[STAGES];

static uint32_t branch(uint32_t opcode, unsigned from, unsigned to) {
    return opcode | ((to - from) & 0x3ffffffu);
}

static uint32_t edge(Transfer type, unsigned from, unsigned to) {
    switch (type) {
    case BRANCH: return branch(0x14000000u, from, to);
    case CONDITIONAL: return 0x54000002u | (((to - from) & 0x7ffffu) << 5); // b.cs
    case CALL: return branch(0x94000000u, from, to);
    case INDIRECT_JUMP: return 0xd61f0380u; // br x28
    case INDIRECT_CALL: return 0xd63f0220u; // blr x17
    }
    unexpected("transfer");
}

static int calls(Transfer type) {
    return type == CALL || type == INDIRECT_CALL;
}

static int replaces_ret(Rewrite rewrite) {
    return rewrite == RETURN_INSN || rewrite == LIVE_RETURN_INSN;
}

enum { PATCH_WORDS = 7 };

static void emit_patch(Program *p, unsigned at) {
    const uint32_t patch[PATCH_WORDS] = {
        0xb4000014u | (PATCH_WORDS << 5), // cbz x20, past the patcher
        0xb9000352u, // str w18, [x26]
        0xd50b7b3au, // dc cvau, x26
        0xd5033b9fu, // dsb ish
        0xd50b753au, // ic ivau, x26
        0xd5033b9fu, // dsb ish
        0xd5033fdfu, // isb
    };
    memcpy(p->alias + at, patch, sizeof(patch));
}

static void emit_path(Program *p, unsigned at, uint32_t increment, uint32_t finish) {
    p->alias[at] = 0x9100037bu | increment << 10; // add x27, x27, #increment
    p->alias[at + 1] = 0x9a1f00a5u; // adc x5, x5, xzr (the incoming carry)
    p->alias[at + 2] = finish;
}

static void build(Program *p, size_t index, GuestRegion *regions) {
    size_t base = index * CASE_PAGES * FN_PAGE_SIZE;
    *p = (Program){.code = (uint32_t *)(code + base), .alias = (uint32_t *)(alias + base),
                   .scenario = &cases[index], .writes = {.vector = NO_VECTOR}};
    const Scenario *test = p->scenario;
    int patch_in_callee = test->rewrite == RETURN_ADDRESS || test->rewrite == LIVE_RETURN_INSN;
    unsigned patcher = patch_in_callee ? TARGET : SITE - PATCH_WORDS;
    p->alias[ENTRY] = branch(0x14000000u, ENTRY, patch_in_callee ? SITE : patcher);
    emit_patch(p, patcher);
    p->alias[SITE] = edge(test->transfer, SITE, TARGET);

    const unsigned paths[] = {OLD_PATH, NEW_PATH};
    switch (test->rewrite) {
    case SOURCE: p->patch_at = SITE; break;
    case DESTINATION:
    case RETURN_INSN: p->patch_at = TARGET; break;
    case RETURN_ADDRESS: p->patch_at = SITE + 1; break;
    case LIVE_RETURN_INSN: p->patch_at = TARGET + PATCH_WORDS; break;
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (replaces_ret(test->rewrite)) {
            // RET x30 and RET x28 select different guest continuations. The
            // Shadow's cached return must not take the old link.
            p->instruction[i] = i ? 0xd65f0380u : RET;
        } else {
            Transfer type = test->rewrite == SOURCE ? test->transfer : BRANCH;
            p->instruction[i] = edge(type, p->patch_at, paths[i]);
        }
    }
    p->alias[p->patch_at] = p->instruction[0];
    p->writes.gpr = (UINT32_C(1) << 27) | (UINT32_C(1) << 5);
    if (calls(test->transfer)) p->writes.gpr |= UINT32_C(1) << 30;

    if (test->rewrite == RETURN_ADDRESS) p->alias[TARGET + PATCH_WORDS] = RET;
    if (replaces_ret(test->rewrite)) {
        p->alias[SITE + 1] = branch(0x14000000u, SITE + 1, OLD_PATH);
    } else if (calls(test->transfer) && !patch_in_callee) {
        p->alias[SITE + 1] = BRK;
    }
    if (test->transfer == CONDITIONAL) {
        p->alias[SITE + 1] = branch(0x14000000u, SITE + 1, NOT_TAKEN);
        emit_path(p, NOT_TAKEN, 3, BRK);
    }

    for (unsigned i = 0; i < 2; ++i) {
        int returns_to_site = calls(test->transfer) && !patch_in_callee && !replaces_ret(test->rewrite);
        emit_path(p, paths[i], i + 1, returns_to_site ? RET : BRK);
        p->stop[i] = returns_to_site ? SITE + 1 : paths[i] + 2;
        if (!test->taken) p->stop[i] = NOT_TAKEN + 2;
    }

    // Leave the final targets immutable so a rewritten branch can have an
    // already linked direct edge. In destination cases, the caller page is
    // immutable too, just as steady-state code invoking a JIT function would be.
    for (unsigned page = 0; page < CASE_PAGES; ++page) {
        unsigned perms = GUEST_READ | GUEST_EXEC;
        if (page == p->patch_at / PAGE_WORDS) perms |= GUEST_WRITE;
        regions[page] = (GuestRegion){.start = {(uintptr_t)p->code + page * FN_PAGE_SIZE},
                                      .size = FN_PAGE_SIZE, .permissions = perms};
    }
}

static void run_phase(const Program *p, unsigned stage, int native) {
    unsigned elapsed = stage < COLD_AND_WARM ? 0 : stage - COLD_AND_WARM + 1;
    unsigned rewrite = elapsed & 1u;
    unsigned variant = ((elapsed + 1) / 2) & 1u;
    init_registers(stage, (uintptr_t)(thread.guest_stack + sizeof(thread.guest_stack)));
    unsigned flags = stage & 15u;
    if (p->scenario->transfer == CONDITIONAL) flags = (flags & ~2u) | (p->scenario->taken << 1);
    initial.nzcv = (uint64_t)flags << 28;
    initial.x[17] = (uintptr_t)(p->code + TARGET);
    initial.x[18] = (initial.x[18] & UINT64_C(0xffffffff00000000)) | p->instruction[variant];
    initial.x[20] = rewrite;
    initial.x[26] = (uintptr_t)(p->code + p->patch_at);
    initial.x[28] = (uintptr_t)(p->code + (replaces_ret(p->scenario->rewrite) ? NEW_PATH : TARGET));
    const uint32_t *entry = p->code + ENTRY, *stop = p->code + p->stop[variant];
    const char *phase = rewrite ? "just rewritten" : stage ? "warm" : "cold";
    describe_case(p->scenario->name, phase, p->instruction[variant]);
    if (native) {
        run_native(p->instruction[variant], entry, stop);
        oracle[stage] = native_after;
    } else {
        native_after = oracle[stage];
        Registers shadow = run_in_shadow(&thread, entry, stop);
        compare_registers(p->scenario->name, p->instruction[variant], stage, p->writes, &shadow);
    }
    CHECK_EQ(p->code[p->patch_at], p->instruction[variant]);
}

static uint64_t stat(const char *field) {
    char line[1024];
    lock();
    aarch64_shadow_format_stats(engine, line, sizeof(line));
    unlock();
    return engine_stat(line, field);
}

int main(void) {
    engine_tier_start();
    enum { CASES = sizeof(cases) / sizeof(cases[0]) };
    Program programs[CASES];
    GuestRegion regions[CASES * CASE_PAGES];
    engine_host_map(CASES * CASE_PAGES * FN_PAGE_SIZE);
    for (unsigned i = 0; i < CASES; ++i) build(&programs[i], i, regions + i * CASE_PAGES);
    engine_host_start(regions, CASES * CASE_PAGES);
    init_engine_reference();

    for (unsigned i = 0; i < CASES; ++i) {
        Program *p = &programs[i];
        for (unsigned stage = 0; stage < STAGES; ++stage) run_phase(p, stage, 1);
        // Reset the native run's last write before Shadow translates any code
        // of this scenario. Shadow executes every rewrite itself.
        p->alias[p->patch_at] = p->instruction[0];
        uint32_t *word = p->code + p->patch_at;
        __builtin___clear_cache((char *)word, (char *)(word + 1));

        uint64_t faults = stat(" rwx_write_faults=");
        uint64_t trusts = stat(" watch_trusts=");
        uint64_t syncs = stat(" watch_syncs=");
        for (unsigned stage = 0; stage < STAGES; ++stage) run_phase(p, stage, 0);
        CHECK_EQ(stat(" rwx_write_faults=") - faults, SHADOW_WATCH_TRUST);
        CHECK_EQ(stat(" watch_trusts=") - trusts, 1);
        CHECK_EQ(stat(" watch_syncs=") - syncs, REWRITES);
    }
    if (!ENGINE_THREADED) CHECK(stat(" direct_patches=") > 0); // the translator's links
    printf("JIT control-flow differential: %u programs, %u checkpoints, %u rewrites passed\n",
           (unsigned)CASES, (unsigned)(CASES * STAGES), (unsigned)(CASES * REWRITES));
    return check_result();
}
