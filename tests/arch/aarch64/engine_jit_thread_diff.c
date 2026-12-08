// The reader publishes that it has entered a hot block or a callee. A second
// guest thread rewrites one instruction, performs cache maintenance, and
// publishes completion. The reader observes it with LDAR and executes ISB
// before crossing the next edge. Neither thread exits the engine at the gate.

#define ENGINE_TEST_NAME "engine_jit_thread_diff"
#include "engine_tier.h"
#include "engine_reference.h"
#include "engine/shadow/watch.h"

#include <sched.h>
#include <stdatomic.h>

enum {
    PAGE_WORDS = FN_PAGE_SIZE / sizeof(uint32_t), PAGES = 4,
    ENTRY = 4, CALLER = FN_CODE_WORDS + 8, GATE = 2 * FN_CODE_WORDS + 8,
    MUTABLE = PAGE_WORDS + 8, OLD_PATH = 2 * PAGE_WORDS + 8, NEW_PATH = OLD_PATH + FN_CODE_WORDS,
    WRITER = 3 * PAGE_WORDS + 8, WARM_RUNS = 3, REWRITES = 32,
};

typedef enum { BRANCH_TARGET, INDIRECT_TARGET, LIVE_CONTINUATION, LIVE_BRANCH, LIVE_RET } Scenario;

typedef struct {
    const char *name;
    uint32_t *code;
    unsigned patch_at, indirect_target;
    uint32_t op[2];
    Writes writes;
} Program;

static const char *const names[] = {
    "rewrite hot B target", "rewrite hot BR target", "rewrite live BL continuation",
    "rewrite B in active block", "rewrite RET in active callee",
};

static GuestThread reader, writer;
static Registers oracle[WARM_RUNS + REWRITES];
static _Atomic uint32_t entered, published;

enum { GATE_WORDS = 5, WRITER_WORDS = 8 };
extern const uint32_t jit_reader_gate[GATE_WORDS], jit_writer_patch[WRITER_WORDS + 1];

// The minimal inter-thread sequence. The caller places the branch or RET
// being rewritten immediately after the reader's ISB in the active-block cases.
__asm__(
    ".pushsection .rodata\n"
    ".balign 4\n"
    "jit_reader_gate:\n"
    "    stlr w21, [x20]\n"  // entered
    "1:  ldar w24, [x22]\n"  // published
    "    eor w24, w24, w21\n"
    "    cbnz w24, 1b\n"
    "    isb\n"
    "jit_writer_patch:\n"
    "    str w1, [x2]\n"
    "    dc cvau, x2\n"
    "    dsb ish\n"
    "    ic ivau, x2\n"
    "    dsb ish\n"
    "    isb\n"
    "    stlr w5, [x3]\n"  // published
    "    ret\n"
    "    svc #0\n"          // test harness exit for Shadow
    ".popsection\n");

static uint32_t branch(uint32_t op, unsigned from, unsigned to) {
    return op | ((to - from) & 0x3ffffffu);
}

// Place the rendezvous in guest code so the reader holds its current
// translation and any outstanding return entry throughout the write.
static unsigned emit_gate(uint32_t *guest, unsigned gate) {
    memcpy(guest + gate, jit_reader_gate, sizeof(jit_reader_gate));
    return gate + GATE_WORDS;
}

static Program build(Scenario which, GuestRegion *regions) {
    size_t base = (size_t)which * PAGES * FN_PAGE_SIZE;
    uint32_t *guest = (uint32_t *)(alias + base);
    Program p = {.name = names[which], .code = (uint32_t *)(code + base), .indirect_target = MUTABLE,
                 .writes = {.gpr = (UINT32_C(1) << 5) | (UINT32_C(1) << 24) | (UINT32_C(1) << 27),
                            .vector = NO_VECTOR}};
    const unsigned paths[] = {OLD_PATH, NEW_PATH};
    switch (which) {
    case BRANCH_TARGET:
    case INDIRECT_TARGET: {
        guest[ENTRY] = branch(0x14000000u, ENTRY, GATE);
        unsigned edge = emit_gate(guest, GATE);
        guest[edge] = which == INDIRECT_TARGET ? 0xd61f0380u : branch(0x14000000u, edge, MUTABLE); // br x28
        p.patch_at = MUTABLE;
        break;
    }
    case LIVE_CONTINUATION:
        guest[ENTRY] = branch(0x14000000u, ENTRY, CALLER);
        guest[CALLER] = branch(0x94000000u, CALLER, GATE);
        guest[emit_gate(guest, GATE)] = RET;
        p.patch_at = CALLER + 1;
        p.writes.gpr |= UINT32_C(1) << 30;
        break;
    case LIVE_BRANCH:
        guest[ENTRY] = branch(0x14000000u, ENTRY, MUTABLE);
        p.patch_at = emit_gate(guest, MUTABLE);
        break;
    case LIVE_RET:
        guest[ENTRY] = branch(0x14000000u, ENTRY, CALLER);
        guest[CALLER] = branch(0x94000000u, CALLER, MUTABLE);
        guest[CALLER + 1] = branch(0x14000000u, CALLER + 1, OLD_PATH);
        p.patch_at = emit_gate(guest, MUTABLE);
        p.indirect_target = NEW_PATH;
        p.writes.gpr |= UINT32_C(1) << 30;
        break;
    }
    for (unsigned i = 0; i < 2; ++i) {
        p.op[i] = which == LIVE_RET ? (i ? 0xd65f0380u : RET) : branch(0x14000000u, p.patch_at, paths[i]);
        guest[paths[i]] = 0x9100037bu | ((i + 1) << 10); // add x27, x27, #1 or #2
        guest[paths[i] + 1] = 0x9a1f00a5u; // adc x5, x5, xzr
        guest[paths[i] + 2] = BRK;
    }
    guest[p.patch_at] = p.op[0];

    memcpy(guest + WRITER, jit_writer_patch, sizeof(jit_writer_patch));

    for (unsigned page = 0; page < PAGES; ++page) {
        unsigned perms = GUEST_READ | GUEST_EXEC;
        if (page == p.patch_at / PAGE_WORDS) perms |= GUEST_WRITE;
        regions[page] = (GuestRegion){.start = {(uintptr_t)p.code + page * FN_PAGE_SIZE},
                                      .size = FN_PAGE_SIZE, .permissions = perms};
    }
    return p;
}

typedef struct {
    const Program *program;
    int native;
} WriterArgs;

static void *write_code_rounds(void *opaque) {
    const WriterArgs *args = opaque;
    const Program *p = args->program;
    typedef void (*NativeWriter)(uint64_t, uint32_t, uint32_t *, _Atomic uint32_t *, uint64_t, uint32_t);
    NativeWriter write_native_code = (NativeWriter)(p->code + WRITER);
    for (unsigned round = 1; round <= REWRITES; ++round) {
        while (atomic_load_explicit(&entered, memory_order_acquire) != round) sched_yield();
        uint32_t *site = p->code + p->patch_at, opcode = p->op[round & 1u];
        if (args->native) write_native_code(0, opcode, site, &published, 0, round);
        else {
            writer.state.saved_x[30] = (uintptr_t)(p->code + WRITER + WRITER_WORDS);
            run(&writer, (uintptr_t)(p->code + WRITER), opcode, (uintptr_t)site, (uintptr_t)&published, round);
        }
    }
    if (!args->native) {
        lock();
        aarch64_shadow_thread_exit(&writer.state);
        unlock();
    }
    return NULL;
}

static void run_reader(const Program *p, unsigned stage, unsigned round, int native) {
    unsigned variant = round & 1u;
    init_registers(stage, (uintptr_t)(reader.guest_stack + sizeof(reader.guest_stack)));
    initial.nzcv = (uint64_t)(stage & 15u) << 28;
    initial.x[20] = (uintptr_t)&entered;
    initial.x[21] = round;
    initial.x[22] = (uintptr_t)&published;
    initial.x[28] = (uintptr_t)(p->code + p->indirect_target);
    const uint32_t *entry = p->code + ENTRY, *stop = p->code + (variant ? NEW_PATH : OLD_PATH) + 2;
    describe_case(p->name, round ? "after other thread synchronized" : "warm-up", p->op[variant]);
    if (native) {
        run_native(p->op[variant], entry, stop);
        oracle[stage] = native_after;
    } else {
        native_after = oracle[stage];
        Registers result = run_in_shadow(&reader, entry, stop);
        compare_registers(p->name, p->op[variant], stage, p->writes, &result);
    }
}

static void run_program(const Program *p, int native) {
    atomic_store_explicit(&entered, 0, memory_order_relaxed);
    atomic_store_explicit(&published, 0, memory_order_relaxed);
    for (unsigned stage = 0; stage < WARM_RUNS; ++stage) run_reader(p, stage, 0, native);

    pthread_t patcher;
    WriterArgs args = {.program = p, .native = native};
    if (pthread_create(&patcher, NULL, write_code_rounds, &args)) unexpected("patcher thread creation");
    for (unsigned round = 1; round <= REWRITES; ++round)
        run_reader(p, WARM_RUNS + round - 1, round, native);
    if (pthread_join(patcher, NULL)) unexpected("patcher thread join");
}

typedef struct {
    uint64_t faults, trusts, syncs;
} WatchCounts;

static WatchCounts watch_counts(void) {
    char stats[1024];
    lock();
    aarch64_shadow_format_stats(engine, stats, sizeof(stats));
    unlock();
    return (WatchCounts){engine_stat(stats, " rwx_write_faults="), engine_stat(stats, " watch_trusts="),
                         engine_stat(stats, " watch_syncs=")};
}

int main(void) {
    engine_tier_start();
    enum { CASES = sizeof(names) / sizeof(names[0]) };
    Program programs[CASES];
    GuestRegion regions[CASES * PAGES];
    engine_host_map(CASES * PAGES * FN_PAGE_SIZE);
    for (unsigned i = 0; i < CASES; ++i) programs[i] = build((Scenario)i, regions + i * PAGES);
    engine_host_start(regions, CASES * PAGES);
    init_engine_reference();

    alarm(30);
    for (unsigned i = 0; i < CASES; ++i) {
        Program *p = &programs[i];
        run_program(p, 1);
        // The last native patch installs the initial instruction again. Shadow
        // translates only after the native writer has left this scenario.
        CHECK_EQ(p->code[p->patch_at], p->op[0]);
        WatchCounts before = watch_counts();
        run_program(p, 0);
        WatchCounts after = watch_counts();
        CHECK_EQ(after.faults - before.faults, SHADOW_WATCH_TRUST);
        CHECK_EQ(after.trusts - before.trusts, 1);
        CHECK_EQ(after.syncs - before.syncs, REWRITES);
    }
    alarm(0);
    printf("Threaded JIT differential: %u programs, %u checkpoints, %u synchronized rewrites passed\n",
           (unsigned)CASES, (unsigned)(CASES * (WARM_RUNS + REWRITES)), (unsigned)(CASES * REWRITES));
    return check_result();
}
