// Run this same EL0 contract on native and wasm32 hosts without a kernel image.
#include "worker/external_aarch64.h"
#include "core/guest.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    unsigned char *code, *first, *next;
    int second, pending;
} Test;
#define HIGH UINT64_C(0x400020000000)

static int resolve(void *ctx, uint64_t va, enum ExternalAccess op, uintptr_t *out, unsigned *permissions) {
    Test *t = ctx;
    assert(va < (UINT64_C(1) << 47));
    if (op == EXT_EXEC) {
        if (va != 0x1000) return 0;
        *out = (uintptr_t)t->code;
        return 1;
    }
    if (va == HIGH) *out = (uintptr_t)t->first;
    else if (va == HIGH + 4096 && t->second) *out = (uintptr_t)t->next;
    else return 0;
    *permissions = GUEST_READ | GUEST_WRITE;
    return 1;
}

static int pending(void *ctx) { return ((Test *)ctx)->pending; }

int main(void) {
    Test t = {.code = aligned_alloc(4096, 3 * 4096)};
    assert(t.code);
    t.first = t.code + 4096;
    t.next = t.first + 4096;
    memset(t.code, 0, 3 * 4096);
    // str x0,[x1] / ldr x2,[x1] / svc #0 / brk #0
    uint32_t code[] = {0xf9000020, 0xf9400022, 0xd4000001, 0xd4200000};
    memcpy(t.code, code, sizeof(code));
    AArch64CpuState s = {.pc = 0x1000, .x = {0x1122334455667788, HIGH + 4092}};
    ExternalMemory m = {&t, resolve, pending};
    ExternalExit e;
    assert(!external_aarch64_run(&s, &m, 0, &e) && e.reason == EXT_BUDGET && !e.retired);
    t.pending = 1;
    assert(!external_aarch64_run(&s, &m, 3, &e) && e.reason == EXT_INTERRUPT && !e.retired);
    t.pending = 0;
    assert(!external_aarch64_run(&s, &m, 3, &e) && e.reason == EXT_FAULT && e.access == EXT_WRITE);
    assert(s.pc == 0x1000 && e.address == HIGH + 4096 && e.retired == 0);
    assert(!memcmp(t.first + 4092, "\0\0\0\0", 4));
    t.second = 1;
    assert(!external_aarch64_run(&s, &m, 1, &e) && e.reason == EXT_BUDGET && e.retired == 1);
    assert(s.pc == 0x1004 && !memcmp(t.first + 4092, s.x, 8));
    assert(!external_aarch64_run(&s, &m, 2, &e) && e.reason == EXT_SVC && e.retired == 2);
    assert(s.pc == 0x100c && s.x[2] == s.x[0]);
    assert(!external_aarch64_run(&s, &m, 1, &e) && e.reason == EXT_BREAK && !e.retired);
    s.pc = UINT64_C(1) << 47;
    assert(!external_aarch64_run(&s, &m, 1, &e) && e.reason == EXT_FAULT && e.access == EXT_EXEC);
    assert(e.address == s.pc && e.retired == 0);
    s.pc = 0x2000;
    assert(!external_aarch64_run(&s, &m, 1, &e) && e.reason == EXT_FAULT && e.access == EXT_EXEC);
    assert(e.address == s.pc && !e.retired);
    s.pc = 0x1000;
    t.code++; // provider contract violation, not a recoverable guest fault
    assert(external_aarch64_run(&s, &m, 1, &e) == -1);
    free(t.code - 1);
    puts("external AArch64: budget, interrupt, 47-bit limit, split store retry, SVC and BRK passed");
    return 0;
}
