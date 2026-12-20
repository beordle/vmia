// The address-size override (0x67) with an FS or GS segment override in 64-bit mode, checked
// against the native kernel as the oracle: tests/linux/run.sh runs it natively and under the worker
// and expects 0 and "seg_addr32 ok" from each.
//
// In 64-bit mode 0x67 makes the effective address (base + index*scale + disp; RIP-relative becomes
// EIP-relative) 32 bits wide, truncated and zero-extended; the segment base is then added as a full
// 64-bit value, so the linear address is not truncated (Intel SDM vol. 1, 3.3.7). The mingw CRT reads
// the Windows TEB with `65 67 48 8b 00` (mov %gs:(%eax),%rax), and Wine 12 puts the TEB above 4 GiB
// (0x6d1f6ba000 here), where a translation that truncates segment base + offset faults.
//
// MOV with moffs, the string instructions and XLAT take an FS or GS override too (the engine's,
// X86_SYSTEM_SEGMENT_STRING), with and without 0x67; and 0x67 alone, whose 32-bit sum must wrap
// and drop a base register's high half in a window that adds a delta as well.
//
// Every instruction is written out as bytes so the encoding (and the prefix order) is exactly the
// one under test. Each case runs under a SIGSEGV/SIGBUS/SIGILL handler, so a fault fails that case
// alone (but gs64-load-abs-fault, whose fault is the expected result).
// musl keeps its thread pointer in FS: the FS cases set it, run one instruction and put it back in
// one asm block with raw system calls, and the handler puts it back first of all.
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define NR_arch_prctl 158

#define SEG_HINT 0x6d1f6b0000ull   // where Wine 12 put a TEB, above 4 GiB
#define CODE_HINT 0x5a5a5a0000ull  // a code page above 4 GiB, for the EIP-relative case
#define LOW_HINT 0x20000000ull     // a page below 4 GiB, for ES:EDI of movs
#define PAGE 4096

static volatile uint64_t *seg;     // the segment's page (FS or GS base points at it)
static volatile uint8_t *low;      // a page below 4 GiB
static uint64_t saved_fs;
static sigjmp_buf jump;
static volatile int faulted_signal;
static int failures;

static uint64_t val(uint64_t off) { return 0xa5a5c3c300000000ull | off; }

static void reset(void) {
    for (unsigned i = 0; i < PAGE / 8; i++) seg[i] = val(i * 8);
}

static long raw_arch_prctl(long code, uint64_t addr) {
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "0"((long)NR_arch_prctl), "D"(code), "S"(addr)
                     : "rcx", "r11", "memory");
    return ret;
}

// Runs with whatever FS the faulting instruction had: no stack protector, and FS back first.
__attribute__((no_stack_protector)) static void on_fault(int sig) {
    long ret;
    __asm__ volatile("syscall" : "=a"(ret)
                     : "0"((long)NR_arch_prctl), "D"((long)ARCH_SET_FS), "S"(saved_fs)
                     : "rcx", "r11", "memory");
    (void)ret;
    faulted_signal = sig;
    siglongjmp(jump, 1);
}

static void report(const char *name, int ok, const char *fmt, uint64_t got, uint64_t want) {
    if (ok) {
        printf("%s: ok\n", name);
    } else {
        failures++;
        printf("%s: FAIL ", name);
        printf(fmt, (unsigned long long)got, (unsigned long long)want);
        printf("\n");
    }
    fflush(stdout);
}

#define CASE(name, ...)                                                          \
    do {                                                                         \
        reset();                                                                 \
        faulted_signal = 0;                                                      \
        if (sigsetjmp(jump, 1) == 0) {                                           \
            __VA_ARGS__                                                          \
        } else {                                                                 \
            failures++;                                                          \
            printf("%s: FAIL signal %d\n", name, faulted_signal);                \
            fflush(stdout);                                                      \
        }                                                                        \
    } while (0)

#define CHECK(name, got, want) \
    report(name, (got) == (want), "got %#llx want %#llx", (got), (want))

// Whether the CPU and the system run AVX2 (CPUID.7.0:EBX[5], OSXSAVE and YMM state in XCR0).
static int have_avx2(void) {
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(c & (1u << 27)) || !(c & (1u << 28))) return 0;
    uint32_t lo, hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    if ((lo & 6) != 6) return 0;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
    return (b >> 5) & 1;
}

// 65 67 c4 e2 69 90 04 88  vpgatherdd %xmm2,%gs:(%eax,%xmm1,4),%xmm0: each element's offset is cut
// to 32 bits, then GS's base is added. Run alone (argument "gather"): the shadow engine refuses a
// gather with 0x67 and a segment (refactor/90-known-defects.md), the IR does it.
static int gather_case(void) {
    if (!have_avx2()) {
        printf("gs-gather: skipped, no AVX2\nseg_addr32 gather ok\n");
        return 0;
    }
    CASE("gs-gather", {
        uint32_t idx[4] = {0, 1, 2, 3}, mask[4] = {~0u, ~0u, ~0u, ~0u}, out[4];
        __asm__ volatile("vmovdqu (%1), %%xmm1\n\tvmovdqu (%2), %%xmm2\n\tvpxor %%xmm0, %%xmm0, %%xmm0\n\t"
                         ".byte 0x65,0x67,0xc4,0xe2,0x69,0x90,0x04,0x88\n\tvmovdqu %%xmm0, (%3)"
                         : : "a"((uint64_t)0xdeadbeef00000020ull), "r"(idx), "r"(mask), "r"(out)
                         : "xmm0", "xmm1", "xmm2", "memory");
        int ok = out[0] == 0x20 && out[1] == 0xa5a5c3c3u && out[2] == 0x28 && out[3] == 0xa5a5c3c3u;
        report("gs-gather", ok, "got %#llx want %#llx", (uint64_t)out[0] | (uint64_t)out[1] << 32,
               (uint64_t)0xa5a5c3c300000020ull);
    });
    if (failures) {
        printf("seg_addr32 gather: %d failed\n", failures);
        return 1;
    }
    printf("seg_addr32 gather ok\n");
    return 0;
}

int main(int argc, char **argv) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_fault;
    sa.sa_flags = SA_NODEFER;
    sigaction(SIGSEGV, &sa, 0);
    sigaction(SIGBUS, &sa, 0);
    sigaction(SIGILL, &sa, 0);

    void *p = mmap((void *)SEG_HINT, 2 * PAGE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED || (uint64_t)p >> 32 == 0) {
        printf("seg_addr32: no page above 4 GiB (%p)\n", p);
        return 1;
    }
    seg = p;
    void *l = mmap((void *)LOW_HINT, PAGE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (l == MAP_FAILED || (uint64_t)l >> 32 != 0) {
        printf("seg_addr32: no page below 4 GiB (%p)\n", l);
        return 1;
    }
    low = l;
    uint8_t *code = mmap((void *)CODE_HINT, PAGE, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (code == MAP_FAILED || (uint64_t)code >> 32 == 0) {
        printf("seg_addr32: no code page above 4 GiB (%p)\n", (void *)code);
        return 1;
    }
    if (raw_arch_prctl(ARCH_GET_FS, (uint64_t)&saved_fs) != 0 ||
        raw_arch_prctl(ARCH_SET_GS, (uint64_t)seg) != 0) {
        printf("seg_addr32: arch_prctl failed\n");
        return 1;
    }
    printf("segment page %p, low page %p, code page %p\n", (void *)seg, (void *)low, (void *)code);
    if (argc > 1 && strcmp(argv[1], "gather") == 0) return gather_case();

    // 64-bit control: 65 48 8b 00  mov %gs:(%rax),%rax
    CASE("gs64-load", {
        uint64_t r;
        __asm__ volatile(".byte 0x65,0x48,0x8b,0x00" : "=a"(r) : "0"((uint64_t)0x30) : "memory");
        CHECK("gs64-load", r, val(0x30));
    });

    // 65 67 48 8b 00  mov %gs:(%eax),%rax  -- the mingw TEB read
    CASE("gs-load", {
        uint64_t r;
        __asm__ volatile(".byte 0x65,0x67,0x48,0x8b,0x00" : "=a"(r) : "0"((uint64_t)0x30) : "memory");
        CHECK("gs-load", r, val(0x30));
    });

    // 65 67 48 8b 40 10  mov %gs:0x10(%eax),%rax
    CASE("gs-load-disp", {
        uint64_t r;
        __asm__ volatile(".byte 0x65,0x67,0x48,0x8b,0x40,0x10" : "=a"(r) : "0"((uint64_t)0x30) : "memory");
        CHECK("gs-load-disp", r, val(0x40));
    });

    // the base register's high half is not part of a 32-bit address
    CASE("gs-load-highbase", {
        uint64_t r;
        __asm__ volatile(".byte 0x65,0x67,0x48,0x8b,0x00" : "=a"(r)
                         : "0"((uint64_t)0xdeadbeef00000030ull) : "memory");
        CHECK("gs-load-highbase", r, val(0x30));
    });

    // 65 67 48 8b 40 20  mov %gs:0x20(%eax),%rax with eax 0xfffffff0: the offset wraps to 0x10
    CASE("gs-load-wrap", {
        uint64_t r;
        __asm__ volatile(".byte 0x65,0x67,0x48,0x8b,0x40,0x20" : "=a"(r)
                         : "0"((uint64_t)0xfffffff0ull) : "memory");
        CHECK("gs-load-wrap", r, val(0x10));
    });

    // 65 67 48 8b 14 c8  mov %gs:(%eax,%ecx,8),%rdx; the index's high half is dropped too
    CASE("gs-load-sib", {
        uint64_t r;
        __asm__ volatile(".byte 0x65,0x67,0x48,0x8b,0x14,0xc8" : "=d"(r)
                         : "a"((uint64_t)0x1111111100000010ull), "c"((uint64_t)0x2222222200000002ull)
                         : "memory");
        CHECK("gs-load-sib", r, val(0x20));
    });

    // 65 67 48 8b 04 25 30 00 00 00  mov %gs:0x30,%rax (absolute disp32, no base, no index)
    CASE("gs-load-abs", {
        uint64_t r;
        __asm__ volatile(".byte 0x65,0x67,0x48,0x8b,0x04,0x25,0x30,0x00,0x00,0x00" : "=a"(r) : : "memory");
        CHECK("gs-load-abs", r, val(0x30));
    });

    // 65 67 48 a1 38 00 00 00  movabs %gs:0x38,%rax (moffs, 4 bytes under 0x67)
    CASE("gs-load-moffs", {
        uint64_t r;
        __asm__ volatile(".byte 0x65,0x67,0x48,0xa1,0x38,0x00,0x00,0x00" : "=a"(r) : : "memory");
        CHECK("gs-load-moffs", r, val(0x38));
    });

    // 65 67 48 8b 04 25 30 00 00 80  mov %gs:0x80000030,%rax: a 32-bit address's disp32 is
    // zero-extended, not sign-extended; GS base 2 GiB below the page for this case alone
    CASE("gs-load-abs-high", {
        uint64_t r;
        raw_arch_prctl(ARCH_SET_GS, (uint64_t)seg - 0x80000000ull);
        __asm__ volatile(".byte 0x65,0x67,0x48,0x8b,0x04,0x25,0x30,0x00,0x00,0x80" : "=a"(r) : : "memory");
        raw_arch_prctl(ARCH_SET_GS, (uint64_t)seg);
        CHECK("gs-load-abs-high", r, val(0x30));
    });
    raw_arch_prctl(ARCH_SET_GS, (uint64_t)seg);

    // the same without 0x67: the disp32 is sign-extended, 4 GiB below the page, where nothing is
    // mapped. The fault is the guest's SIGSEGV at the instruction.
    faulted_signal = 0;
    if (sigsetjmp(jump, 1) == 0) {
        raw_arch_prctl(ARCH_SET_GS, (uint64_t)seg - 0x80000000ull);
        __asm__ volatile(".byte 0x65,0x48,0x8b,0x04,0x25,0x30,0x00,0x00,0x80" : : : "rax", "memory");
    }
    raw_arch_prctl(ARCH_SET_GS, (uint64_t)seg);
    report("gs64-load-abs-fault", faulted_signal == SIGSEGV, "signal %llu want %llu",
           (uint64_t)faulted_signal, (uint64_t)SIGSEGV);

    // 65 48 a1 imm64  movabs %gs:0x40,%rax (moffs, 8 bytes)
    CASE("gs64-load-moffs", {
        uint64_t r;
        __asm__ volatile(".byte 0x65,0x48,0xa1,0x40,0,0,0,0,0,0,0" : "=a"(r) : : "memory");
        CHECK("gs64-load-moffs", r, val(0x40));
    });

    // 65 48 a3 imm64  movabs %rax,%gs:0xb0
    CASE("gs64-store-moffs", {
        __asm__ volatile(".byte 0x65,0x48,0xa3,0xb0,0,0,0,0,0,0,0" : : "a"(0x1122334455667788ull) : "memory");
        CHECK("gs64-store-moffs", (uint64_t)seg[0xb0 / 8], (uint64_t)0x1122334455667788ull);
    });

    // 65 67 a2 b8 00 00 00  mov %al,%gs:0xb8 (moffs, 4 bytes under 0x67): one byte
    CASE("gs-store-moffs8", {
        __asm__ volatile(".byte 0x65,0x67,0xa2,0xb8,0,0,0" : : "a"(0x99ull) : "memory");
        CHECK("gs-store-moffs8", (uint64_t)seg[0xb8 / 8], (val(0xb8) & ~0xffull) | 0x99);
    });

    // 65 67 48 8b 05 disp32  mov %gs:disp(%eip),%rax from a code page above 4 GiB: EIP + disp is
    // truncated to 32 bits, chosen so that it is 0x48
    CASE("gs-load-eiprel", {
        uint32_t next = (uint32_t)((uint64_t)code + 9);
        uint32_t disp = 0x48u - next;
        uint8_t stub[] = {0x65, 0x67, 0x48, 0x8b, 0x05, (uint8_t)disp, (uint8_t)(disp >> 8),
                          (uint8_t)(disp >> 16), (uint8_t)(disp >> 24), 0xc3};
        memcpy(code, stub, sizeof stub);
        uint64_t r;
        __asm__ volatile("sub $128, %%rsp\n\tcall *%1\n\tadd $128, %%rsp"
                         : "=a"(r) : "r"(code)
                         : "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "memory", "cc");
        CHECK("gs-load-eiprel", r, val(0x48));
    });

    // 65 67 48 89 10  mov %rdx,%gs:(%eax)
    CASE("gs-store", {
        __asm__ volatile(".byte 0x65,0x67,0x48,0x89,0x10"
                         : : "a"((uint64_t)0xdeadbeef00000050ull), "d"((uint64_t)0x0123456789abcdefull)
                         : "memory");
        CHECK("gs-store", (uint64_t)seg[0x50 / 8], (uint64_t)0x0123456789abcdefull);
    });

    // 65 67 01 10  add %edx,%gs:(%eax)
    CASE("gs-add", {
        __asm__ volatile(".byte 0x65,0x67,0x01,0x10"
                         : : "a"((uint64_t)0xdeadbeef00000058ull), "d"((uint64_t)0x100)
                         : "memory", "cc");
        CHECK("gs-add", (uint64_t)seg[0x58 / 8], val(0x58) + 0x100);
    });

    // f0 65 67 48 0f c1 10  lock xadd %rdx,%gs:(%eax)
    CASE("gs-lock-xadd", {
        uint64_t r = 5;
        __asm__ volatile(".byte 0xf0,0x65,0x67,0x48,0x0f,0xc1,0x10"
                         : "+d"(r) : "a"((uint64_t)0xdeadbeef00000060ull) : "memory", "cc");
        int ok = r == val(0x60) && seg[0x60 / 8] == val(0x60) + 5;
        report("gs-lock-xadd", ok, "old %#llx want %#llx", r, val(0x60));
    });

    // 65 67 f3 0f 6f 00  movdqu %gs:(%eax),%xmm0
    CASE("gs-movdqu", {
        uint64_t out[2];
        __asm__ volatile(".byte 0x65,0x67,0xf3,0x0f,0x6f,0x00\n\tmovdqu %%xmm0, (%1)"
                         : : "a"((uint64_t)0xdeadbeef00000070ull), "r"(out) : "xmm0", "memory");
        int ok = out[0] == val(0x70) && out[1] == val(0x78);
        report("gs-movdqu", ok, "got %#llx want %#llx", out[0], val(0x70));
    });

    // 65 67 48 ad  lods %gs:(%esi),%rax
    CASE("gs-lodsq", {
        uint64_t r, si = 0xdeadbeef00000080ull;
        __asm__ volatile("cld\n\t.byte 0x65,0x67,0x48,0xad" : "=a"(r), "+S"(si) : : "memory");
        int ok = r == val(0x80) && (uint32_t)si == 0x88;
        report("gs-lodsq", ok, "got %#llx want %#llx", r, val(0x80));
    });

    // f3 65 67 a4  rep movsb %gs:(%esi),%es:(%edi), count in ecx
    CASE("gs-rep-movsb", {
        uint64_t si = 0xdeadbeef00000090ull, di = 0xdeadbeef00000000ull | (uint64_t)low,
                 cx = 0x100000010ull;
        memset((void *)low, 0, 32);
        __asm__ volatile("cld\n\t.byte 0xf3,0x65,0x67,0xa4" : "+S"(si), "+D"(di), "+c"(cx) : : "memory");
        uint64_t a, b;
        memcpy(&a, (const void *)low, 8);
        memcpy(&b, (const void *)(low + 8), 8);
        int ok = a == val(0x90) && b == val(0x98) && low[16] == 0 && (uint32_t)cx == 0;
        report("gs-rep-movsb", ok, "got %#llx want %#llx", a, val(0x90));
    });

    // std; 65 ac  lods %gs:(%rsi),%al backwards
    CASE("gs64-lodsb-df", {
        uint64_t r = 0x1111111111111111ull, si = 0x8;
        __asm__ volatile("std\n\t.byte 0x65,0xac\n\tcld" : "+a"(r), "+S"(si) : : "memory", "cc");
        int ok = r == 0x1111111111111108ull && si == 0x7;
        report("gs64-lodsb-df", ok, "got %#llx want %#llx", r, 0x1111111111111108ull);
    });

    // f3 65 48 a5  rep movsq %gs:(%rsi),%es:(%rdi), 64-bit addresses
    CASE("gs64-rep-movsq", {
        uint64_t si = 0x10, di = (uint64_t)low, cx = 2;
        memset((void *)low, 0, 32);
        __asm__ volatile("cld\n\t.byte 0xf3,0x65,0x48,0xa5" : "+S"(si), "+D"(di), "+c"(cx) : : "memory");
        uint64_t a, b, c;
        memcpy(&a, (const void *)low, 8);
        memcpy(&b, (const void *)(low + 8), 8);
        memcpy(&c, (const void *)(low + 16), 8);
        int ok = a == val(0x10) && b == val(0x18) && c == 0 && si == 0x20 && di == (uint64_t)low + 16 && cx == 0;
        report("gs64-rep-movsq", ok, "got %#llx want %#llx", a, val(0x10));
    });

    // f3 65 67 a6  repe cmpsb %es:(%edi),%gs:(%esi): stops at the first byte that differs
    CASE("gs-repe-cmpsb", {
        uint64_t si = 0xdeadbeef000000c0ull, di = 0xdeadbeef00000000ull | (uint64_t)low, cx = 16;
        unsigned char zf;
        memcpy((void *)low, (const void *)&seg[0xc0 / 8], 16);
        low[5] ^= 1;
        __asm__ volatile("cld\n\t.byte 0xf3,0x65,0x67,0xa6\n\tsetz %3"
                         : "+S"(si), "+D"(di), "+c"(cx), "=r"(zf) : : "memory", "cc");
        int ok = (uint32_t)si == 0xc6 && (uint32_t)di == (uint32_t)(uint64_t)low + 6 && (uint32_t)cx == 10 && !zf;
        report("gs-repe-cmpsb", ok, "count %#llx want %#llx", (uint32_t)cx, 10);
    });

    // 65 67 d7  xlat %gs:(%ebx): AL = gs:[EBX + AL], the rest of RAX kept
    CASE("gs-xlat", {
        uint64_t r = 0x1111111111111101ull;
        __asm__ volatile(".byte 0x65,0x67,0xd7" : "+a"(r) : "b"(0xdeadbeef00000200ull) : "memory");
        CHECK("gs-xlat", r, 0x1111111111111102ull);
    });

    // 65 48 ab, 65 48 af  stos and scas: ES:RDI, which no prefix overrides
    CASE("gs64-stos-scas", {
        uint64_t di = (uint64_t)low;
        unsigned char zf;
        __asm__ volatile("cld\n\t.byte 0x65,0x48,0xab" : "+D"(di) : "a"(0x0badc0de0badc0deull) : "memory");
        uint64_t stored;
        memcpy(&stored, (const void *)low, 8);
        di = (uint64_t)low;
        __asm__ volatile("cld\n\t.byte 0x65,0x48,0xaf\n\tsetz %1" : "+D"(di), "=r"(zf)
                         : "a"(0x0badc0de0badc0deull) : "memory", "cc");
        int ok = stored == 0x0badc0de0badc0deull && di == (uint64_t)low + 8 && zf;
        report("gs64-stos-scas", ok, "got %#llx want %#llx", stored, 0x0badc0de0badc0deull);
    });

    // 65 67 48 0f a3 08  bt %rcx,%gs:(%eax): a register's bit offset moves the operand, inside the
    // 32-bit offset (bit 67 of gs:0x10 is bit 3 of gs:0x18, which val(0x18) has).
    CASE("gs-bt-reg", {
        uint8_t cf;
        __asm__ volatile(".byte 0x65,0x67,0x48,0x0f,0xa3,0x08\n\tsetc %0"
                         : "=r"(cf) : "a"((uint64_t)0xdeadbeef00000010ull), "c"((uint64_t)67) : "cc");
        CHECK("gs-bt-reg", (uint64_t)cf, (uint64_t)1);
    });

    // The same with a negative bit offset: bit -61 of gs:0x20 is bit 3 of gs:0x18.
    CASE("gs-bt-reg-neg", {
        uint8_t cf;
        __asm__ volatile(".byte 0x65,0x67,0x48,0x0f,0xa3,0x08\n\tsetc %0"
                         : "=r"(cf) : "a"((uint64_t)0xdeadbeef00000020ull), "c"((uint64_t)-61) : "cc");
        CHECK("gs-bt-reg-neg", (uint64_t)cf, (uint64_t)1);
    });

    // 65 67 48 0f ab 08  bts %rcx,%gs:(%eax): sets bit 5 of gs:0x18 (bit 69 of gs:0x10).
    CASE("gs-bts-reg", {
        uint8_t cf;
        __asm__ volatile(".byte 0x65,0x67,0x48,0x0f,0xab,0x08\n\tsetc %0"
                         : "=r"(cf) : "a"((uint64_t)0xdeadbeef00000010ull), "c"((uint64_t)69)
                         : "cc", "memory");
        int ok = cf == 0 && seg[0x18 / 8] == (val(0x18) | 0x20);
        report("gs-bts-reg", ok, "got %#llx want %#llx", (uint64_t)seg[0x18 / 8], val(0x18) | 0x20);
    });

    // 67 48 8b 00  mov (%eax),%rax with no segment: control for 0x67 alone
    CASE("noseg-load", {
        uint64_t r;
        *(volatile uint64_t *)low = 0x5555aaaa5555aaaaull;
        __asm__ volatile(".byte 0x67,0x48,0x8b,0x00" : "=a"(r)
                         : "0"(0xdeadbeef00000000ull | (uint64_t)low) : "memory");
        CHECK("noseg-load", r, (uint64_t)0x5555aaaa5555aaaaull);
    });

    // 67 48 8b 80 00 10 00 20  mov 0x20001000(%eax),%rax with eax 0xfffff000: the 32-bit sum
    // wraps to the low page
    CASE("noseg-load-wrap", {
        uint64_t r;
        *(volatile uint64_t *)low = 0x6666777766667777ull;
        __asm__ volatile(".byte 0x67,0x48,0x8b,0x80,0x00,0x10,0x00,0x20" : "=a"(r)
                         : "0"(0xdeadbeeffffff000ull) : "memory");
        CHECK("noseg-load-wrap", r, (uint64_t)0x6666777766667777ull);
    });

    // 67 48 8b 05 disp32  mov disp(%eip),%rax with no segment, from the code page above 4 GiB:
    // EIP + disp is the low page
    CASE("noseg-load-eiprel", {
        uint32_t next = (uint32_t)((uint64_t)code + 8);
        uint32_t disp = (uint32_t)(uint64_t)low + 8 - next;
        uint8_t stub[] = {0x67, 0x48, 0x8b, 0x05, (uint8_t)disp, (uint8_t)(disp >> 8),
                          (uint8_t)(disp >> 16), (uint8_t)(disp >> 24), 0xc3};
        memcpy(code, stub, sizeof stub);
        *(volatile uint64_t *)(low + 8) = 0x7777888877778888ull;
        uint64_t r;
        __asm__ volatile("sub $128, %%rsp\n\tcall *%1\n\tadd $128, %%rsp"
                         : "=a"(r) : "r"(code)
                         : "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "memory", "cc");
        CHECK("noseg-load-eiprel", r, (uint64_t)0x7777888877778888ull);
    });

    // FS: set FS to the page, 64 67 48 8b 00 (mov %fs:(%eax),%rax), put FS back; no libc between
    CASE("fs-load", {
        uint64_t r;
        __asm__ volatile("mov $158, %%eax\n\tmov $0x1002, %%edi\n\tmov %1, %%rsi\n\tsyscall\n\t"
                         "mov $0x30, %%eax\n\t"
                         ".byte 0x64,0x67,0x48,0x8b,0x00\n\t"
                         "mov %%rax, %%r8\n\t"
                         "mov $158, %%eax\n\tmov $0x1002, %%edi\n\tmov %2, %%rsi\n\tsyscall\n\t"
                         "mov %%r8, %0"
                         : "=m"(r) : "r"((uint64_t)seg), "r"(saved_fs)
                         : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r11", "memory");
        CHECK("fs-load", r, val(0x30));
    });

    // 64 67 48 8b 40 20  mov %fs:0x20(%eax),%rax with eax 0xfffffff0: offset 0x10
    CASE("fs-load-wrap", {
        uint64_t r;
        __asm__ volatile("mov $158, %%eax\n\tmov $0x1002, %%edi\n\tmov %1, %%rsi\n\tsyscall\n\t"
                         "mov $0xfffffff0, %%eax\n\t"
                         ".byte 0x64,0x67,0x48,0x8b,0x40,0x20\n\t"
                         "mov %%rax, %%r8\n\t"
                         "mov $158, %%eax\n\tmov $0x1002, %%edi\n\tmov %2, %%rsi\n\tsyscall\n\t"
                         "mov %%r8, %0"
                         : "=m"(r) : "r"((uint64_t)seg), "r"(saved_fs)
                         : "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r11", "memory");
        CHECK("fs-load-wrap", r, val(0x10));
    });

    // 64 67 48 89 10  mov %rdx,%fs:(%eax)
    CASE("fs-store", {
        __asm__ volatile("mov $158, %%eax\n\tmov $0x1002, %%edi\n\tmov %0, %%rsi\n\tsyscall\n\t"
                         "mov $0xa8, %%eax\n\tmov $0x77, %%edx\n\t"
                         ".byte 0x64,0x67,0x48,0x89,0x10\n\t"
                         "mov $158, %%eax\n\tmov $0x1002, %%edi\n\tmov %1, %%rsi\n\tsyscall"
                         : : "r"((uint64_t)seg), "r"(saved_fs)
                         : "rax", "rcx", "rdx", "rsi", "rdi", "r11", "memory");
        CHECK("fs-store", (uint64_t)seg[0xa8 / 8], (uint64_t)0x77);
    });

    if (failures) {
        printf("seg_addr32: %d failed\n", failures);
        return 1;
    }
    printf("seg_addr32 ok\n");
    return 0;
}
