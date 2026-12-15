/* The counter of tests/matrix/counter.c ("tick N" a quarter of a second apart, then DONE) whose
 * state is in vector registers while it sleeps, which is when a snapshot takes it
 * (tests/migrate/across.py, check V): with AVX2, FMA and AES-NI (x86-64-v3-crypto, the native
 * workers' default) in YMM registers, their upper halves included; with SSE alone (x86-64-v2,
 * vmia.wasm's default) in XMM registers. Each tick, one asm statement loads the state, adds to it,
 * sleeps (a raw nanosleep) and stores the registers back; the program then checks every lane
 * against what it should be by then, so a restore that lost or garbled a register ends with BAD
 * instead of DONE. Between the asm statements the compiler may use the registers as it likes. */
#include <stdint.h>
#include <string.h>

static long syscall3(long number, long a, long b, long c) {
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(number), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return result;
}

static void say(const char *text) {
    long n = 0;
    while (text[n]) ++n;
    syscall3(1, 1, (long)text, n);
}

static void say_tick(const char *word, int n) {
    char line[32];
    int at = 0;
    while (*word) line[at++] = *word++;
    line[at++] = ' ';
    if (n >= 10) line[at++] = (char)('0' + n / 10);
    line[at++] = (char)('0' + n % 10);
    line[at++] = '\n';
    line[at] = 0;
    say(line);
}

// ---- AES's round, for the check (FIPS-197) ------------------------------------------------------

static uint8_t sbox[256];

static uint8_t xtime(uint8_t x) { return (uint8_t)(x << 1 ^ (x & 0x80 ? 0x1b : 0)); }

static void make_sbox(void) {
    uint8_t p = 1, q = 1;
    do { // p runs over the field's units, q over their inverses
        p = (uint8_t)(p ^ p << 1 ^ (p & 0x80 ? 0x1b : 0));
        q ^= (uint8_t)(q << 1);
        q ^= (uint8_t)(q << 2);
        q ^= (uint8_t)(q << 4);
        if (q & 0x80) q ^= 0x09;
        uint8_t r = (uint8_t)(q ^ (q << 1 | q >> 7) ^ (q << 2 | q >> 6) ^ (q << 3 | q >> 5) ^ (q << 4 | q >> 4));
        sbox[p] = r ^ 0x63;
    } while (p != 1);
    sbox[0] = 0x63;
}

// AESENC: ShiftRows, SubBytes, MixColumns, then the round key.
static void aesenc(uint8_t state[16], const uint8_t key[16]) {
    uint8_t t[16];
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) t[4 * c + r] = sbox[state[4 * ((c + r) & 3) + r]];
    for (int c = 0; c < 4; ++c) {
        uint8_t *col = t + 4 * c, a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
        state[4 * c + 0] = (uint8_t)(xtime(a0) ^ xtime(a1) ^ a1 ^ a2 ^ a3 ^ key[4 * c + 0]);
        state[4 * c + 1] = (uint8_t)(a0 ^ xtime(a1) ^ xtime(a2) ^ a2 ^ a3 ^ key[4 * c + 1]);
        state[4 * c + 2] = (uint8_t)(a0 ^ a1 ^ xtime(a2) ^ xtime(a3) ^ a3 ^ key[4 * c + 2]);
        state[4 * c + 3] = (uint8_t)(xtime(a0) ^ a0 ^ a1 ^ a2 ^ xtime(a3) ^ key[4 * c + 3]);
    }
}

// ---- The registers ------------------------------------------------------------------------------

static uint32_t ints_start[8] = {11, 22, 33, 44, 55, 66, 77, 88}, ints_step[8] = {1, 2, 3, 4, 5, 6, 7, 8};
static uint8_t aes_start[32], aes_key[16];

static int has_v3(void) {
    uint32_t a, b, c, d;
    __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
    if (a < 7) return 0;
    __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    uint32_t want = 1u << 12 | 1u << 25 | 1u << 27 | 1u << 28; // FMA, AES, OSXSAVE, AVX
    if ((c & want) != want) return 0;
    uint32_t lo, hi;
    __asm__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    if ((lo & 6) != 6) return 0;
    __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
    return b >> 5 & 1; // AVX2
}

int main(void) {
    make_sbox();
    // 1.5, 2.5, 3.5, 4.5 times 2.0 each tick: 3, 5, 7, 9, exact in binary64
    static const uint64_t halves[4] = {0x3ff8000000000000u, 0x4004000000000000u, 0x400c000000000000u,
                                       0x4012000000000000u};
    // The state: YMM15 (eight dwords), YMM10 (four doubles), YMM8 (AES's state, and an upper half
    // that legacy AESENC keeps). The constants: YMM14 (the dwords' steps), YMM11, YMM12, XMM9 (AES's key).
    _Alignas(32) uint8_t state[96] = {0}, constants[128] = {0};
    for (int i = 0; i < 8; ++i) memcpy(state + 4 * i, &ints_start[i], 4), memcpy(constants + 4 * i, &ints_step[i], 4);
    for (int i = 0; i < 4; ++i) {
        uint64_t two = 0x4000000000000000u;
        memcpy(constants + 32 + 8 * i, &halves[i], 8);
        memcpy(constants + 64 + 8 * i, &two, 8);
    }
    for (int i = 0; i < 32; ++i) aes_start[i] = (uint8_t)(i * 37 + 5);
    for (int i = 0; i < 16; ++i) aes_key[i] = (uint8_t)(i * 11 + 3);
    memcpy(state + 64, aes_start, 32);
    memcpy(constants + 96, aes_key, 16);
    int v3 = has_v3();
    say(v3 ? "vector: avx2 fma aes\n" : "vector: sse\n");
    uint8_t aes_want[16];
    memcpy(aes_want, aes_start, 16);
    struct {
        long sec, nsec;
    } quarter = {0, 250000000};
    for (int tick = 1; tick <= 12; ++tick) {
        if (v3) {
            __asm__ volatile("vmovdqu (%[s]), %%ymm15\n\t"
                             "vmovdqu 32(%[s]), %%ymm10\n\t"
                             "vmovdqu 64(%[s]), %%ymm8\n\t"
                             "vmovdqu (%[c]), %%ymm14\n\t"
                             "vmovdqu 32(%[c]), %%ymm11\n\t"
                             "vmovdqu 64(%[c]), %%ymm12\n\t"
                             "vmovdqu 96(%[c]), %%xmm9\n\t"
                             "vpaddd %%ymm14, %%ymm15, %%ymm15\n\t"
                             "vfmadd231pd %%ymm12, %%ymm11, %%ymm10\n\t"
                             "aesenc %%xmm9, %%xmm8\n\t"
                             "mov $35, %%eax\n\t"
                             "syscall\n\t"
                             "vmovdqu %%ymm15, (%[s])\n\t"
                             "vmovdqu %%ymm10, 32(%[s])\n\t"
                             "vmovdqu %%ymm8, 64(%[s])\n\t"
                             "vzeroupper"
                             :
                             : [s] "r"(state), [c] "r"(constants), "D"(&quarter), "S"(0L)
                             : "rax", "rcx", "r11", "memory", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm14",
                               "xmm15");
        } else {
            __asm__ volatile("movdqu (%[s]), %%xmm15\n\t"
                             "movdqu (%[c]), %%xmm14\n\t"
                             "paddd %%xmm14, %%xmm15\n\t"
                             "mov $35, %%eax\n\t"
                             "syscall\n\t"
                             "movdqu %%xmm15, (%[s])"
                             :
                             : [s] "r"(state), [c] "r"(constants), "D"(&quarter), "S"(0L)
                             : "rax", "rcx", "r11", "memory", "xmm14", "xmm15");
        }
        int ok = 1;
        for (int i = 0; i < (v3 ? 8 : 4); ++i) {
            uint32_t got;
            memcpy(&got, state + 4 * i, 4);
            ok &= got == ints_start[i] + (uint32_t)tick * ints_step[i];
        }
        if (v3) {
            for (int i = 0; i < 4; ++i) {
                uint64_t bits;
                memcpy(&bits, state + 32 + 8 * i, 8);
                // the double's integer value from its fields: exact, as the steps are integers
                uint64_t want = (uint64_t)tick * (uint64_t)(3 + 2 * i);
                int exponent = (int)(bits >> 52 & 0x7ff) - 1075;
                uint64_t mantissa = (bits & ((UINT64_C(1) << 52) - 1)) | UINT64_C(1) << 52;
                ok &= !(bits >> 63) && exponent < 0 && exponent > -53 &&
                      !(mantissa & ((UINT64_C(1) << -exponent) - 1)) && mantissa >> -exponent == want;
            }
            aesenc(aes_want, aes_key);
            ok &= !memcmp(state + 64, aes_want, 16) && !memcmp(state + 80, aes_start + 16, 16);
        }
        say_tick(ok ? "tick" : "BAD tick", tick);
        if (!ok) return 1;
    }
    say("DONE\n");
    return 0;
}
