// The snapshot-freeze scenario (snapshot_freeze.h) on x86-64, the reference: a thread stops at a
// system call's end (kernel_signal_park under the SIGNAL class's locks, as the x86-64 workers'
// handle_syscall and safe points do), and its THREAD record holds its registers and its legacy
// XSAVE area.

#include "abi/x86_64/context.h"
#include "abi/guest_abi.h"
#include "core/event/kernel_lock.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <stdint.h>
#include <string.h>

#define ARCH_ABI guest_abi_x86_64

enum { XSAVE_BYTES = 1024 };

static GuestContext regs[3];
static _Alignas(64) unsigned char xsaves[3][XSAVE_BYTES];

static uint64_t value(int i, int n) { return UINT64_C(0x1000000) * (uint64_t)(i + 1) + (uint64_t)n; }

static void arch_thread_init(int i) {
    regs[i] = (GuestContext){.xsave = xsaves[i], .xsave_size = XSAVE_BYTES, .xsave_features = 3};
    // r8 .. rflags, 18 registers in a row (abi/x86_64/context.h): written as the bytes they are.
    unsigned char *general = (unsigned char *)&regs[i] + offsetof(GuestContext, r8);
    for (int n = 0; n < 18; ++n) {
        uint64_t word = value(i, n);
        memcpy(general + 8 * n, &word, 8);
    }
    regs[i].rflags = 0x202;
    memset(xsaves[i], 0, XSAVE_BYTES);
    for (int b = 160; b < 416; ++b) xsaves[i][b] = (unsigned char)(b + i); // XMM0..15
}

// Mirror: tests/core/test_snapshot_freeze_aarch64.c:arch_stop
static void arch_stop(KernelTask *task, int i) {
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    kernel_signal_park(task, &regs[i]);
    kernel_lock_release(task);
}

static int arch_check(const unsigned char *record, size_t size, int i) {
    static _Alignas(64) unsigned char xsave[XSAVE_BYTES];
    GuestContext decoded = {.xsave = xsave, .xsave_size = XSAVE_BYTES, .xsave_features = 3};
    if (guest_abi_x86_64.context_decode(&decoded, record, size)) return 0;
    const unsigned char *general = (const unsigned char *)&decoded + offsetof(GuestContext, r8);
    for (int n = 0; n < 17; ++n) {
        uint64_t word;
        memcpy(&word, general + 8 * n, 8);
        if (word != value(i, n)) return 0;
    }
    for (int b = 160; b < 416; ++b)
        if (xsave[b] != (unsigned char)(b + i)) return 0;
    return decoded.rflags == 0x202;
}

#include "snapshot_freeze.h"

int main(void) { return run_scenario(); }
