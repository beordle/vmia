// The AArch64 engine's part in several guest processes of one host process
// (engine/shadow/aarch64.h, aarch64_shadow_thread_fork, aarch64_shadow_close, aarch64_shadow_rebind;
// refactor/22-single-process.md, section 15), the same as engine/shadow/x86_64.h's: a fork child's
// first thread has the parent's registers, x0 0, and its stack pointer at the same guest address in
// the child's window (the host's address there); a closed engine becomes another memory's, whose
// window the threads it attaches then run in. The windows are linear ones of the test's (no guest
// code runs: the states are what is checked).

#define ENGINE_TEST_NAME "engine_fork"
#include "engine_tier.h"
#include "engine_host.h"

#include <stdio.h>

static const uint64_t WINDOW_BYTES = UINT64_C(64) << 30;

int main(void) {
    engine_tier_start();
    // What engine_host.h has for the tests that run guest code.
    (void)run;
    (void)engine_host_start;
    (void)engine_host_map;
    (void)engine_stat;
    (void)stop_on_breakpoint;

    GuestWindow window_a = {.base = UINT64_C(1) << 40, .size = WINDOW_BYTES};
    GuestWindow window_b = {.base = UINT64_C(2) << 40, .size = WINDOW_BYTES};
    GuestWindow window_c = {.base = UINT64_C(3) << 40, .size = WINDOW_BYTES};
    GuestMemory memory_a = memory, memory_b = memory, memory_c = memory;
    memory_a.window = &window_a;
    memory_b.window = &window_b;
    memory_c.window = &window_c;
    AArch64ShadowHost host_a = host, host_b = host, host_c = host;
    host_a.memory = &memory_a;
    host_a.window = &window_a;
    host_b.memory = &memory_b;
    host_b.window = &window_b;
    host_c.memory = &memory_c;
    host_c.window = &window_c;
    AArch64ShadowSpace *engine_a = aarch64_shadow_init(&host_a), *engine_b = aarch64_shadow_init(&host_b);
    CHECK(engine_a && engine_b);

    static AArch64ThreadState parent, child, moved, later;
    lock();
    aarch64_shadow_thread_attach(engine_a, &parent);
    aarch64_set_guest_sp(&parent, 0x7000);
    for (int i = 0; i < 31; ++i) parent.saved_x[i] = 100 + (uint64_t)i;
    for (int i = 0; i < 4; ++i) parent.virt_x[i] = 200 + (uint64_t)i;
    parent.saved_v[3][5] = 7;
    parent.saved_nzcv = 0x60000000;
    parent.saved_fpcr = 0x400000;
    parent.saved_fpsr = 0x10;
    parent.tls = 0x1234;
    CHECK_EQ(parent.saved_sp, window_a.base + 0x7000);
    CHECK_EQ(parent.fixed_bias, window_a.base);

    // fork: the child's registers are the parent's, x0 0, in the child's window.
    aarch64_shadow_thread_fork(&child, &parent, engine_b, 0);
    CHECK(child.engine == engine_b);
    CHECK(child.window == &window_b);
    CHECK_EQ(child.fixed_bias, window_b.base);
    CHECK_EQ(child.saved_sp, window_b.base + 0x7000);
    CHECK_EQ(aarch64_guest_sp(&child), 0x7000);
    CHECK_EQ(child.saved_x[0], 0);
    CHECK_EQ(child.saved_x[30], 130);
    CHECK_EQ(child.virt_x[2], 202);
    CHECK_EQ(child.saved_v[3][5], 7);
    CHECK_EQ(child.saved_nzcv, 0x60000000);
    CHECK_EQ(child.saved_fpcr, 0x400000);
    CHECK_EQ(child.saved_fpsr, 0x10);
    CHECK_EQ(child.tls, 0x1234);
    CHECK_EQ(parent.saved_x[0], 100); // the parent's own stay
    CHECK_EQ(parent.saved_sp, window_a.base + 0x7000);

    // A stack of the child's own (clone's stack argument).
    aarch64_shadow_thread_fork(&moved, &parent, engine_b, 0x9000);
    CHECK_EQ(aarch64_guest_sp(&moved), 0x9000);
    CHECK_EQ(moved.saved_sp, window_b.base + 0x9000);

    // The parent's process ends; its engine serves another's memory, in another window.
    aarch64_shadow_close(engine_a);
    aarch64_shadow_rebind(engine_a, &host_c);
    aarch64_shadow_thread_attach(engine_a, &later);
    aarch64_set_guest_sp(&later, 0x5000);
    CHECK(later.window == &window_c);
    CHECK_EQ(later.fixed_bias, window_c.base);
    CHECK_EQ(later.saved_sp, window_c.base + 0x5000);
    unlock();

    if (check_failures) return 1;
    printf("engine_fork: fork into another window, close and rebind\n");
    return 0;
}
