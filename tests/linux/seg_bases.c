// arch_prctl(ARCH_SET_FS / ARCH_SET_GS) in hot code, checked against the native kernel as the oracle:
// tests/linux/run.sh and tests/wasm/run.sh expect 0 and "seg_bases ok" natively and under the worker.
//
// A program that switches between two register worlds (Wine, between its Unix side's FS and the
// Windows TEB, some thousand times a second) sets a base and reads through it in the next
// instruction. An engine that keeps guest registers in machine registers or in locals over a system
// call it answers in place has to take the new base, the call's result and nothing else. The loops
// run long enough to be translated by every tier.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>

enum { SET_GS = 0x1001, SET_FS = 0x1002, GET_FS = 0x1003, ROUNDS = 200000 };

static uint64_t cells[2][8];

static inline long prctl_raw(long code, uint64_t arg) {
    long r = SYS_arch_prctl;
    __asm__ volatile("syscall" : "+a"(r) : "D"(code), "S"(arg) : "rcx", "r11", "memory");
    return r;
}

// GS: nothing of the C library's. The base, the sum and both pointers live in registers all along.
static int gs_loop(void) {
    uint64_t sum = 0, want = 0;
    for (uint64_t i = 0; i < ROUNDS; ++i) {
        unsigned k = (unsigned)(i ^ i >> 3) & 1;
        uint64_t got;
        if (prctl_raw(SET_GS, (uint64_t)cells[k])) return 1;
        __asm__ volatile("mov %%gs:8, %0\n\taddq $1, %%gs:16" : "=r"(got) : : "memory", "cc");
        sum += got ^ i;
        want += cells[k][1] ^ i;
    }
    if (sum != want) return 2;
    return cells[0][2] + cells[1][2] == ROUNDS ? 0 : 3;
}

// FS: the C library's thread pointer, away for the length of one asm block.
static int fs_loop(void) {
    uint64_t own, sum = 0, want = 0;
    if (prctl_raw(GET_FS, (uint64_t)&own)) return 4;
    for (uint64_t i = 0; i < ROUNDS; ++i) {
        const uint64_t *cell = cells[(i ^ i >> 2) & 1];
        uint64_t got;
        long r = SYS_arch_prctl;
        __asm__ volatile("syscall\n\tmov %%fs:8, %[got]\n\tmov %[own], %%rsi\n\tmov %[nr], %%eax\n\tsyscall"
                         : "+a"(r), "+S"(cell), [got] "=&r"(got)
                         : "D"((long)SET_FS), [own] "r"(own), [nr] "i"(SYS_arch_prctl)
                         : "rcx", "r11", "memory");
        if (r) return 5;
        sum += got ^ i;
        want += cells[(i ^ i >> 2) & 1][1] ^ i;
    }
    return sum == want ? 0 : 6;
}

int main(void) {
    cells[0][1] = 0x1122334455667788u, cells[1][1] = 0x99aabbccddeeff00u;
    int bad = gs_loop();
    if (!bad) bad = fs_loop();
    if (!bad && prctl_raw(0x1fff, 0) != -22) bad = 7; // EINVAL
    if (!bad && prctl_raw(SET_GS, 0)) bad = 8;
    if (bad) {
        printf("seg_bases failed: %d\n", bad);
        return 1;
    }
    puts("seg_bases ok");
    return 0;
}
