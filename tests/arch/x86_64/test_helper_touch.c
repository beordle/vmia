// What a call of the SSE helper says it touches (IrHelper.touch, arch/x86_64/sse.c) against what
// it does: every operation, with each kind of descriptor (plain, REX.W, MMX, VEX and VEX's upper
// half), random registers and immediates, run twice as tests/arch/helper_touch.h runs it. A call
// that reads or writes a register its descriptor is not said to name fails here; and so does an
// operation that is said to read its destination when no call of it ever did.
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

// Whether the call writes other bytes, or gives another value, when its destination (`bytes` at `at`) held others:
// with the source as it is, the same as the destination (a comparison), and small numbers (a shift's count).
static int reads_destination(const X86CpuState *was, uint64_t desc, uint64_t src, uint64_t imm, size_t at, size_t bytes) {
    static X86CpuState one, other;
    for (int source = 0; source < 3; ++source) {
        one = *was;
        if (source == 1) memcpy((unsigned char *)&one + src, (unsigned char *)&one + at, bytes);
        if (source == 2) memset((unsigned char *)&one + src, 0, bytes), ((unsigned char *)&one)[src] = imm & 7;
        for (size_t i = 0; source == 2 && i < bytes; ++i) // and the destination's, which no conversion saturates
            if (i % 4) ((unsigned char *)&one)[at + i] = 0;
        other = one;
        for (size_t i = 0; i < bytes; ++i) ((unsigned char *)&other)[at + i] ^= 0x5a;
        uint64_t a = x86_sse_helper.fn(&one, desc, src, imm), b = x86_sse_helper.fn(&other, desc, src, imm);
        if (a != b || memcmp(&one, &other, offsetof(X86CpuState, exit_kind)) != 0) return 1;
    }
    return 0;
}

int main(void) {
    static X86CpuState state;
    static unsigned char room[2 * sizeof state];
    static const uint64_t registers[] = {IR_STATE_SPAN(0, offsetof(X86CpuState, exit_kind)), 0};
    static const uint32_t kinds[] = {0, X86_SSE_W, X86_SSE_MMX, X86_SSE_VEX, X86_SSE_VEX | X86_SSE_HIGH, X86_SSE_MEMORY};
    unsigned wrong = 0, calls = 0;
    for (unsigned op = 0; op < X86_SSE_OP_COUNT; ++op) {
        int said_to = 0, did = 0; // read its destination, which is not its source too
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
                IrHelperTouch t = {0};
                uint32_t d = mmx ? X86_SLOT_MM(dst) : X86_SLOT_XMM(dst);
                CHECK(x86_sse_helper.touch(desc, src, imm, &t) == 1);
                if (src != d && (mmx || dst) && ir_helper_spans_touch(t.reads, d, mmx ? 8 : 16)) // (XMM0 is an operand of its own of some)
                    said_to = 1, did |= reads_destination(&state, desc, src, imm, d, mmx ? 8 : 16);
                const char *said = helper_touch_check(&x86_sse_helper, desc, src, imm, (unsigned char *)&state, sizeof state, registers, room, &value, &at);
                ++calls;
                if (!said) continue;
                ++wrong;
                fprintf(stderr, "%s (descriptor %#llx, source at %llu, imm %#llx): %s (byte %zu of the state)\n", x86_sse_op_name((X86SseOp)op),
                        (unsigned long long)desc, (unsigned long long)src, (unsigned long long)imm, said, at);
            }
        if (said_to && !did) ++wrong, fprintf(stderr, "%s: is said to read its destination and never did\n", x86_sse_op_name((X86SseOp)op));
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
