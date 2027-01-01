// What a call of the SSE helper says it touches (IrHelper.touch, arch/x86_64/sse.c) against what
// it does: every operation, with each kind of descriptor (plain, REX.W, MMX, VEX and VEX's upper
// half), random registers and immediates, run twice as tests/arch/helper_touch.h runs it. A call
// that reads or writes a register its descriptor is not said to name fails here.
//
// Not covered here: the x87 and AVX helpers' answers (their calls are checked where a program
// makes them, tests/recompiler/run.sh).

#include "../helper_touch.h"
#include "arch/x86_64/cpu_state.h"
#include "arch/x86_64/sse.h"
#include "check.h"

#include <stdint.h>
#include <stdio.h>

static uint64_t seed = 0x9e3779b97f4a7c15u;
static uint64_t next(void) {
    seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17;
    return seed;
}

int main(void) {
    static X86CpuState state;
    static unsigned char room[2 * sizeof state];
    static const uint64_t registers[] = {IR_STATE_SPAN(0, offsetof(X86CpuState, exit_kind)), 0};
    static const uint32_t kinds[] = {0, X86_SSE_W, X86_SSE_MMX, X86_SSE_VEX, X86_SSE_VEX | X86_SSE_HIGH, X86_SSE_MEMORY};
    unsigned wrong = 0, calls = 0;
    for (unsigned op = 0; op < X86_SSE_OP_COUNT; ++op)
        for (unsigned kind = 0; kind < sizeof kinds / sizeof *kinds; ++kind)
            for (unsigned trial = 0; trial < 48 && wrong < 8; ++trial) {
                memset(&state, 0, sizeof state);
                for (size_t i = 0; i < offsetof(X86CpuState, exit_kind); ++i) ((unsigned char *)&state)[i] = (unsigned char)next();
                // Lengths and counts that matter are small: half of the trials have small registers.
                if (trial & 1) state.gpr[X86_RAX] = next() % 20, state.gpr[X86_RDX] = next() % 20;
                uint32_t mxcsr = 0x1f80u | (uint32_t)(next() & 0x603fu); // masked; any rounding and flags
                memcpy(state.fx + X86_FX_MXCSR, &mxcsr, 4);
                int mmx = (kinds[kind] & X86_SSE_MMX) != 0;
                unsigned dst = (unsigned)next() % (mmx ? 8u : 16u), from = (unsigned)next() % 18u;
                uint64_t src = mmx ? (from < 8 ? X86_SLOT_MM(from) : X86_SLOT_XTMP) : from < 16 ? X86_SLOT_XMM(from) : X86_SLOT_XTMP;
                uint64_t desc = op | (uint64_t)dst << X86_SSE_DST_SHIFT | kinds[kind], imm = next() & 0xff, value;
                size_t at = 0;
                const char *said = helper_touch_check(&x86_sse_helper, desc, src, imm, (unsigned char *)&state, sizeof state, registers, room, &value, &at);
                ++calls;
                if (!said) continue;
                ++wrong;
                fprintf(stderr, "%s (descriptor %#llx, source at %llu, imm %#llx): %s (byte %zu of the state)\n", x86_sse_op_name((X86SseOp)op),
                        (unsigned long long)desc, (unsigned long long)src, (unsigned long long)imm, said, at);
            }
    CHECK_EQ(wrong, 0u);
    CHECK(calls > 10000);
    // The packed form answers as the plain one does.
    IrHelperTouch plain = {0}, packed = {0};
    uint64_t desc = X86_SSE_ADDSD | 3u << X86_SSE_DST_SHIFT;
    CHECK(x86_sse_helper.touch(desc, X86_SLOT_XMM(5), 0, &plain) == 1);
    CHECK(x86_sse_exact_helper.touch(desc | UINT64_C(7) << 32, X86_SLOT_XMM(5), 0, &packed) == 1);
    for (unsigned i = 0; i <= IR_HELPER_TOUCH_SPANS; ++i) {
        CHECK_EQ(plain.reads[i], packed.reads[i]);
        if (!plain.reads[i]) break;
    }
    CHECK(ir_helper_spans_touch(plain.reads, X86_SLOT_XMM(3), 16) && ir_helper_spans_touch(plain.reads, X86_SLOT_XMM(5), 16));
    CHECK(!ir_helper_spans_touch(plain.reads, X86_SLOT_XMM(0), 16) && !ir_helper_spans_touch(plain.writes, X86_SLOT_XMM(5), 16));
    CHECK(ir_helper_spans_touch(plain.writes, X86_SLOT_XMM(3), 16));
    // ADDSD needs and makes the low halves; CVTSI2SD needs nothing of its destination, and leaves its
    // upper half. A packed operation says no more than its reads and writes.
    CHECK(plain.exact && packed.exact && plain.makes == IR_STATE_SPAN(X86_SLOT_XMM(3), 8) && packed.makes == plain.makes);
    CHECK(ir_helper_spans_touch(plain.needs, X86_SLOT_XMM(3), 8) && !ir_helper_spans_touch(plain.needs, X86_SLOT_XMM(3) + 8, 8));
    CHECK(x86_sse_helper.touch(X86_SSE_CVTSI2SD | 3u << X86_SSE_DST_SHIFT, X86_SLOT_XTMP, 0, &plain) == 1 && plain.exact);
    CHECK(!ir_helper_spans_touch(plain.needs, X86_SLOT_XMM(3), 16) && ir_helper_spans_touch(plain.reads, X86_SLOT_XMM(3), 16));
    CHECK(x86_sse_helper.touch(X86_SSE_ADDPD | 3u << X86_SSE_DST_SHIFT, X86_SLOT_XMM(5), 0, &plain) == 1 && !plain.exact);
    return check_result();
}
