// The snapshot-freeze scenario (snapshot_freeze.h) on aarch64, where both workers stop a thread in
// the engine's state at its safe point (AArch64ShadowHost.safe_point, engine/shadow/aarch64.h); and a
// thread's register record through the engine's state and back (aarch64_shadow_thread_restore),
// which a restore on either aarch64 worker starts the thread from.

#include "abi/aarch64/context.h"
#include "core/event/kernel_lock.h"
#include "core/task/sys_signal.h"
#include "engine/shadow/aarch64.h"
#include "linux_errno.h"

#include <stdint.h>

#define ARCH_ABI guest_abi_aarch64

static AArch64ThreadState states[3];
static uint64_t pcs[3];

static uint64_t value(int i, int n) { return UINT64_C(0x1000000) * (uint64_t)(i + 1) + (uint64_t)n; }

static void fill(AArch64ThreadState *state, int i) {
    memset(state, 0, sizeof(*state));
    for (int n = 0; n < 31; ++n) state->saved_x[n] = value(i, n);
    state->virt_x[0] = value(i, 18);
    state->virt_x[1] = value(i, 26);
    state->virt_x[2] = value(i, 27);
    state->virt_x[3] = value(i, 28);
    state->saved_sp = value(i, 31) & ~UINT64_C(15);
    state->saved_nzcv = 0x60000000;
    state->saved_fpcr = 0x400000;
    state->saved_fpsr = 0x10;
    for (int v = 0; v < 32; ++v) memset(state->saved_v[v], (int)(v + 32 * i), 16);
}

static void arch_thread_init(int i) {
    fill(&states[i], i);
    pcs[i] = 0x400000 + 4 * (uint64_t)i;
}

// As a safe point does on both workers (aarch64_shadow_handle_async_signal, then
// kernel_thread_safe_point): the registers out of the engine's state, the thread parked under the
// SIGNAL class's locks, and back.
// Mirror: tests/core/test_snapshot_freeze_x86_64.c:arch_stop
static void arch_stop(KernelTask *task, int i) {
    GuestContext regs;
    aarch64_shadow_save_context(&regs, &states[i], pcs[i]);
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    kernel_signal_park(task, &regs);
    kernel_lock_release(task);
    pcs[i] = aarch64_shadow_load_context(&states[i], &regs);
}

// The record holds thread i's registers, and goes through a fresh engine state unchanged.
static int arch_check(const unsigned char *record, size_t size, int i) {
    AArch64ThreadState state;
    memset(&state, 0xa5, sizeof(state));
    state.window = NULL; // the worker's, set before (aarch64_shadow_thread_attach): none
    uint64_t pc = 0;
    if (aarch64_shadow_thread_restore(&state, record, size, 0x7000 + (uint64_t)i, &pc)) return 0;
    AArch64ThreadState expected;
    fill(&expected, i);
    int same = pc == 0x400000 + 4 * (uint64_t)i && state.tls == 0x7000 + (uint64_t)i &&
               !memcmp(state.saved_x, expected.saved_x, sizeof(state.saved_x)) &&
               !memcmp(state.virt_x, expected.virt_x, sizeof(state.virt_x)) && state.saved_sp == expected.saved_sp &&
               state.saved_nzcv == expected.saved_nzcv && state.saved_fpcr == expected.saved_fpcr &&
               state.saved_fpsr == expected.saved_fpsr && !memcmp(state.saved_v, expected.saved_v, sizeof(state.saved_v));
    GuestContext regs;
    aarch64_shadow_save_context(&regs, &state, pc);
    unsigned char again[GUEST_CONTEXT_RECORD_MAX];
    size_t again_size = guest_abi_aarch64.context_encode(&regs, again, sizeof(again));
    return same && again_size == size && !memcmp(again, record, size);
}

#include "snapshot_freeze.h"

// A record that is not one: refused, the state left alone.
static void test_damaged_record(void) {
    AArch64ThreadState state;
    fill(&state, 0);
    GuestContext regs;
    aarch64_shadow_save_context(&regs, &state, 0x1234);
    regs.pstate |= 0x3c5; // PSTATE's other bits are not the guest's: never recorded
    unsigned char record[GUEST_CONTEXT_RECORD_MAX];
    size_t size = guest_abi_aarch64.context_encode(&regs, record, sizeof(record));
    uint64_t pc = 0;
    AArch64ThreadState restored = {0};
    CHECK_EQ(aarch64_shadow_thread_restore(&restored, record, size - 1, 0, &pc), -LINUX_EINVAL);
    record[0] ^= 0xff;
    CHECK_EQ(aarch64_shadow_thread_restore(&restored, record, size, 0, &pc), -LINUX_EINVAL);
    record[0] ^= 0xff;
    CHECK_EQ(aarch64_shadow_thread_restore(&restored, record, size, 0, &pc), 0);
    CHECK_EQ(pc, 0x1234);
    CHECK_EQ(restored.saved_nzcv, UINT64_C(0x60000000));
}

int main(void) {
    test_damaged_record();
    return run_scenario();
}
