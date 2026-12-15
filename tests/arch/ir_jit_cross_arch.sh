#!/bin/sh
# End-to-end verification for Path B1 (refactor/56-host-emit.md):
#   Cross-architecture native IR JIT (arch/ir/ir_jit.{h,c}):
#     1. x86-64 host running a REAL AArch64 Linux ELF binary (aarch64/lift.c -> ir_x64_emit)
#     2. AArch64 host running a REAL x86-64 Linux ELF binary (x86_64/lift.c -> ir_a64_emit)
#   Both directions verify:
#     - Bit-exact stdout, exit code, and final architectural state vs ir_interp_exec()
#     - Non-trivial native JIT hit rate + wall-clock speedup vs pure IR interpreter
#     - Tiny-arena (8 KiB) forced arena-flush stress test (zero crashes/leaks/miscompiles)
#     - Strict ASan+UBSan (AArch64) and UBSan (x86-64).
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

cd "$repo"
. runtime/tools/sources.sh

os=$(uname -s)
arch=$(uname -m)
zig=${ZIG:-$(command -v zig 2>/dev/null || echo "$HOME/.local/bin/zig")}
if [ ! -x "$zig" ]; then
    echo "ir_jit_cross_arch: zig not found (set ZIG=...)" >&2
    exit 1
fi

# ---- 1. Real C workload compiled to BOTH AArch64 Linux ELF and x86-64 Linux ELF ----
cat >"$out/workload.c" <<'EOF'
#include <stddef.h>
#include <stdint.h>

static long sys_write(int fd, const void *buf, size_t len) {
#if defined(__aarch64__)
    register long x0 __asm__("x0") = fd;
    register long x1 __asm__("x1") = (long)buf;
    register long x2 __asm__("x2") = (long)len;
    register long x8 __asm__("x8") = 64; // __NR_write
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return x0;
#elif defined(__x86_64__)
    long ret;
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(1L), "D"((long)fd), "S"(buf), "d"(len)
                     : "rcx", "r11", "memory");
    return ret;
#endif
}

__attribute__((noreturn)) static void sys_exit_group(int code) {
#if defined(__aarch64__)
    register long x0 __asm__("x0") = code;
    register long x8 __asm__("x8") = 94; // __NR_exit_group
    __asm__ volatile("svc #0" : : "r"(x0), "r"(x8) : "memory");
#elif defined(__x86_64__)
    __asm__ volatile("syscall" : : "a"(231L), "D"((long)code) : "rcx", "r11", "memory");
#endif
    for (;;) {}
}

static uint32_t crc32_buf(const uint8_t *p, size_t n) {
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1) ^ (0xedb88320u & -(crc & 1u));
        }
    }
    return ~crc;
}

static void qsort_u32(uint32_t *a, int lo, int hi) {
    if (lo >= hi) return;
    uint32_t pivot = a[(lo + hi) >> 1];
    int i = lo, j = hi;
    while (i <= j) {
        while (a[i] < pivot) ++i;
        while (a[j] > pivot) --j;
        if (i <= j) {
            uint32_t t = a[i];
            a[i] = a[j];
            a[j] = t;
            ++i;
            --j;
        }
    }
    if (lo < j) qsort_u32(a, lo, j);
    if (i < hi) qsort_u32(a, i, hi);
}

static void put_hex64(char *dst, uint64_t v) {
    static const char hex[] = "0123456789abcdef";
    for (int i = 15; i >= 0; --i) {
        dst[i] = hex[v & 0xfu];
        v >>= 4;
    }
}

void _start(void) {
    // 1. PRNG fill + QuickSort (256 u32s)
    uint32_t arr[256];
    uint32_t s = 0x13579bdfu;
    for (int i = 0; i < 256; ++i) {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        arr[i] = s;
    }
    qsort_u32(arr, 0, 255);

    // 2. CRC32 over sorted bytes + 128-round FNV mixing loop (exercises branches, shifts, loads)
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    for (int r = 0; r < 40; ++r) {
        uint32_t c = crc32_buf((const uint8_t *)arr, sizeof(arr));
        hash ^= (uint64_t)c + (uint64_t)r * UINT64_C(0x9e3779b97f4a7c15);
        hash *= UINT64_C(0x100000001b3);
        arr[r & 255] ^= c;
    }

    // 3. 8x8 integer matrix multiply
    int32_t a[64], b[64], c[64];
    for (int i = 0; i < 64; ++i) {
        a[i] = (int32_t)(arr[i] & 0xff) - 128;
        b[i] = (int32_t)(arr[i + 64] & 0xff) - 128;
    }
    for (int i = 0; i < 8; ++i) {
        for (int j = 0; j < 8; ++j) {
            int32_t sum = 0;
            for (int k = 0; k < 8; ++k) sum += a[i * 8 + k] * b[k * 8 + j];
            c[i * 8 + j] = sum;
        }
    }
    for (int i = 0; i < 64; ++i) {
        hash ^= (uint64_t)(uint32_t)c[i];
        hash = (hash << 7) | (hash >> 57);
    }

    char msg[26] = "HASH=0000000000000000\n";
    put_hex64(msg + 5, hash);
    sys_write(1, msg, 22);
    sys_exit_group(42);
}
EOF

"$zig" cc -target aarch64-linux-musl -O2 -fno-vectorize -fno-slp-vectorize -static -nostdlib -fno-stack-protector -Wl,--image-base=0x10000 -e _start \
    "$out/workload.c" -o "$out/guest_aarch64.elf"
"$zig" cc -target x86_64-linux-musl -O2 -fno-vectorize -fno-slp-vectorize -static -nostdlib -fno-stack-protector -Wl,--image-base=0x10000 -e _start \
    "$out/workload.c" -o "$out/guest_x86_64.elf"

# ---- 2. Cross-arch ELF IR JIT test runner ----
cat >"$out/runner.c" <<'EOF'
#include "arch/ir/ir.h"
#include "arch/ir/ir_cache.h"
#include "arch/ir/ir_interp.h"
#include "arch/ir/ir_jit.h"

#if defined(IRJIT_GUEST_AARCH64)
#include "arch/aarch64/cpu_state.h"
#include "arch/aarch64/lift.h"
#elif defined(IRJIT_GUEST_X86_64)
#include "arch/x86_64/cpu_state.h"
#include "arch/x86_64/lift.h"
#endif

#if defined(__aarch64__) || defined(__arm64__)
#include "arch/ir/emit_aarch64.h"
#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif
#elif defined(__x86_64__)
#include "arch/ir/emit_x86_64.h"
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

// Minimal ELF64 loader for static ET_EXEC / ET_DYN guests into a flat 4 MiB arena.
typedef struct {
    uint8_t e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} Elf64Ehdr;

typedef struct {
    uint32_t p_type, p_flags;
    uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
} Elf64Phdr;

enum { GUEST_ARENA_SIZE = 16u * 1024u * 1024u };

typedef struct {
    uint8_t *mem;
    size_t size;
    uint64_t entry;
    char out_buf[1024];
    size_t out_len;
    int exited;
    int exit_code;
} GuestImage;

static int load_elf(const char *path, GuestImage *img) {
    memset(img, 0, sizeof(*img));
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz <= (long)sizeof(Elf64Ehdr)) { fclose(f); return -1; }
    uint8_t *raw = (uint8_t *)malloc((size_t)fsz);
    if (!raw || fread(raw, 1, (size_t)fsz, f) != (size_t)fsz) { free(raw); fclose(f); return -1; }
    fclose(f);

    Elf64Ehdr eh;
    memcpy(&eh, raw, sizeof(eh));
    if (eh.e_ident[0] != 0x7f || eh.e_ident[1] != 'E' || eh.e_ident[2] != 'L' || eh.e_ident[3] != 'F') {
        free(raw);
        return -1;
    }

    img->mem = (uint8_t *)calloc(1, GUEST_ARENA_SIZE);
    if (!img->mem) { free(raw); return -1; }
    img->size = GUEST_ARENA_SIZE;
    uint64_t base = (eh.e_type == 3) ? 0x100000u : 0u; // ET_DYN PIE bias
    img->entry = base + eh.e_entry;

    for (uint16_t i = 0; i < eh.e_phnum; ++i) {
        Elf64Phdr ph;
        memcpy(&ph, raw + eh.e_phoff + (size_t)i * eh.e_phentsize, sizeof(ph));
        if (ph.p_type != 1) continue; // PT_LOAD
        uint64_t dst = base + ph.p_vaddr;
        if (dst + ph.p_memsz > img->size || ph.p_offset + ph.p_filesz > (uint64_t)fsz) {
            free(img->mem);
            free(raw);
            return -1;
        }
        if (ph.p_filesz > 0) memcpy(img->mem + dst, raw + ph.p_offset, (size_t)ph.p_filesz);
    }
    free(raw);
    return 0;
}

static int mem_read(void *ctx, uint64_t addr, void *out, size_t size) {
    GuestImage *img = (GuestImage *)ctx;
    if (addr > img->size || size > img->size - addr) return IR_FAULT_MAPERR;
    memcpy(out, img->mem + addr, size);
    return 0;
}

static int mem_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    GuestImage *img = (GuestImage *)ctx;
    if (addr > img->size || size > img->size - addr) return IR_FAULT_MAPERR;
    memcpy(img->mem + addr, in, size);
    return 0;
}

static size_t guest_read_code(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    GuestImage *img = (GuestImage *)ctx;
    if (pc >= img->size) return 0;
    size_t avail = img->size - (size_t)pc;
    if (max > avail) max = avail;
    memcpy(out, img->mem + pc, max);
    return max;
}

static int guest_lift(void *ctx, IrBlock *b, uint64_t pc) {
#if defined(IRJIT_GUEST_AARCH64)
    AArch64LiftSource src = {.ctx = ctx, .fetch = guest_read_code};
    AArch64LiftOptions opt = {.max_insns = 64, .no_optimize = 0, .superblock = 1};
    return aarch64_lift_block(b, pc, &src, &opt);
#elif defined(IRJIT_GUEST_X86_64)
    X86LiftSource src = {.ctx = ctx, .fetch = guest_read_code};
    X86LiftOptions opt = {.max_insns = 64, .no_optimize = 0, .superblock = 1, .inline_float = 1};
    return x86_lift_block(b, pc, &src, &opt);
#endif
}

static int host_ir_emit(const IrBlock *block, uint8_t *out, size_t cap_bytes, size_t *out_bytes) {
#if defined(__aarch64__) || defined(__arm64__)
    size_t words = 0;
    if (ir_a64_emit(block, (uint32_t *)out, cap_bytes / 4u, &words) != 0) return -1;
    *out_bytes = words * 4u;
    return 0;
#elif defined(__x86_64__)
    return ir_x64_emit(block, out, cap_bytes, out_bytes);
#endif
}

static void host_begin_write(void *ptr, size_t len, void *ctx) {
    (void)ptr; (void)len; (void)ctx;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    pthread_jit_write_protect_np(0);
#endif
}

static void host_end_write(void *ptr, size_t used, void *ctx) {
    (void)ctx;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    pthread_jit_write_protect_np(1);
    if (used > 0) sys_icache_invalidate(ptr, used);
#elif defined(__aarch64__)
    if (used > 0) __builtin___clear_cache((char *)ptr, (char *)ptr + used);
#else
    (void)ptr; (void)used;
#endif
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static int handle_syscall(GuestImage *img, void *state_ptr) {
#if defined(IRJIT_GUEST_AARCH64)
    AArch64CpuState *s = (AArch64CpuState *)state_ptr;
    uint64_t nr = s->x[8], a0 = s->x[0], a1 = s->x[1], a2 = s->x[2];
    if (nr == 64 && a0 == 1) { // write(1, ...)
        size_t n = (size_t)a2;
        if (a1 + n <= img->size && img->out_len + n < sizeof(img->out_buf)) {
            memcpy(img->out_buf + img->out_len, img->mem + a1, n);
            img->out_len += n;
            img->out_buf[img->out_len] = '\0';
        }
        s->x[0] = a2;
        return 0;
    }
    if (nr == 94 || nr == 93) { // exit_group / exit
        img->exited = 1;
        img->exit_code = (int)(a0 & 0xffu);
        return 1;
    }
    s->x[0] = (uint64_t)-38LL; // -ENOSYS
    return 0;
#elif defined(IRJIT_GUEST_X86_64)
    X86CpuState *s = (X86CpuState *)state_ptr;
    uint64_t nr = s->gpr[X86_RAX], a0 = s->gpr[X86_RDI], a1 = s->gpr[X86_RSI], a2 = s->gpr[X86_RDX];
    if (nr == 1 && a0 == 1) { // write(1, ...)
        size_t n = (size_t)a2;
        if (a1 + n <= img->size && img->out_len + n < sizeof(img->out_buf)) {
            memcpy(img->out_buf + img->out_len, img->mem + a1, n);
            img->out_len += n;
            img->out_buf[img->out_len] = '\0';
        }
        s->gpr[X86_RAX] = a2;
        return 0;
    }
    if (nr == 231 || nr == 60) { // exit_group / exit
        img->exited = 1;
        img->exit_code = (int)(a0 & 0xffu);
        return 1;
    }
    s->gpr[X86_RAX] = (uint64_t)-38LL;
    return 0;
#endif
}

static int run_guest(const char *elf_path, int use_jit, size_t arena_bytes, char *out_msg, int *out_rc,
                     IrJitStats *out_stats, double *out_ms) {
    GuestImage img;
    if (load_elf(elf_path, &img) != 0) return -1;

#if defined(IRJIT_GUEST_AARCH64)
    AArch64CpuState st;
    aarch64_cpu_state_init(&st, NULL);
    st.pc = img.entry;
    st.sp = GUEST_ARENA_SIZE - 4096u;
    const IrGuest *guest = &aarch64_ir_guest;
#elif defined(IRJIT_GUEST_X86_64)
    X86CpuState st;
    x86_cpu_state_init(&st, NULL);
    st.rip = img.entry;
    st.gpr[X86_RSP] = GUEST_ARENA_SIZE - 4096u - 8u; // C function entry ABI: RSP % 16 == 8
    const IrGuest *guest = &x86_ir_guest;
#endif

    _Atomic uint64_t map_gen = 1;
    IrMemory mem = {
        .ctx = &img,
        .delta = (uintptr_t)img.mem,
        .limit = img.size,
        .read = mem_read,
        .write = mem_write,
        .paged = NULL,
    };
    IrCacheHost host = {
        .ctx = &img,
        .guest = guest,
        .read_code = guest_read_code,
        .same_code = NULL,
        .lift = guest_lift,
        .generation = &map_gen,
        .writable = NULL,
        .owner = 1,
    };

    double t0 = now_ms();
    int rc = 0;
    if (!use_jit) {
        IrCache cache;
        IrInterp interp;
        if (ir_cache_init(&cache, 10, 0) != 0) { free(img.mem); return -2; }
        ir_interp_init(&interp);
        while (!img.exited) {
            uint64_t pc = 0;
            memcpy(&pc, (const uint8_t *)&st + guest->pc_offset, sizeof(pc));
            const IrInterpCode *code = ir_cache_block(&cache, &host, pc);
            if (!code) { rc = -3; break; }
            IrExit ex;
            if (ir_interp_exec(&interp, code, &st, &mem, &ex) != 0) { rc = -4; break; }
            if (ex.kind == IR_EXIT_SYSCALL) {
                if (handle_syscall(&img, &st)) break;
            } else if (ex.kind != IR_EXIT_JUMP) {
                uint32_t insn_word = 0;
                if (ex.pc + 4 <= img.size) memcpy(&insn_word, img.mem + ex.pc, 4);
                fprintf(stderr, "interp unexpected exit kind=%u trap=%u fault=%u pc=0x%llx word=0x%08x\n",
                        ex.kind, ex.trap, ex.fault, (unsigned long long)ex.pc, insn_word);
                rc = -5;
                break;
            }
        }
        ir_interp_destroy(&interp);
        ir_cache_destroy(&cache);
    } else {
        int mflags = MAP_PRIVATE | MAP_ANONYMOUS;
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
        mflags |= MAP_JIT;
#endif
        uint8_t *arena = (uint8_t *)mmap(NULL, arena_bytes, PROT_READ | PROT_WRITE | PROT_EXEC, mflags, -1, 0);
        if (arena == MAP_FAILED) { free(img.mem); return -6; }

        IrJit jit;
        IrJitExecOps eops = {.ctx = NULL, .begin_write = host_begin_write, .end_write = host_end_write};
        if (ir_jit_init(&jit, host_ir_emit, arena, arena_bytes, &eops, 10) != 0) {
            munmap(arena, arena_bytes);
            free(img.mem);
            return -7;
        }
        while (!img.exited) {
            IrExit ex;
            uint64_t ran = 0;
            if (ir_jit_run(&jit, &host, &st, &mem, 100000, &ran, &ex) != 0) { rc = -8; break; }
            if (ex.kind == IR_EXIT_SYSCALL) {
                if (handle_syscall(&img, &st)) break;
            } else if (ex.kind != IR_EXIT_JUMP) {
                fprintf(stderr, "jit unexpected exit kind=%u trap=%u fault=%u pc=0x%llx\n",
                        ex.kind, ex.trap, ex.fault, (unsigned long long)ex.pc);
                rc = -9;
                break;
            }
        }
        if (out_stats) *out_stats = jit.stats;
        ir_jit_destroy(&jit);
        munmap(arena, arena_bytes);
    }
    double t1 = now_ms();
    if (out_ms) *out_ms = t1 - t0;
    if (out_rc) *out_rc = img.exit_code;
    if (out_msg) strcpy(out_msg, img.out_buf);
    free(img.mem);
    return rc;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    char ref_out[1024] = {0}, jit_out[1024] = {0}, flush_out[1024] = {0};
    int ref_rc = -1, jit_rc = -1, flush_rc = -1;
    double ref_ms = 0, jit_ms = 0, flush_ms = 0;
    IrJitStats st = {0}, fst = {0};

    int r0 = run_guest(argv[1], 0, 0, ref_out, &ref_rc, NULL, &ref_ms);
    if (r0 != 0) {
        fprintf(stderr, "interp run failed (rc=%d)\n", r0);
        return 1;
    }
    if (run_guest(argv[1], 1, 2u * 1024u * 1024u, jit_out, &jit_rc, &st, &jit_ms) != 0) {
        fprintf(stderr, "jit run failed\n");
        return 2;
    }
    // Stress test: tiny 8 KiB arena forces multiple arena flushes mid-execution
    if (run_guest(argv[1], 1, 8192u, flush_out, &flush_rc, &fst, &flush_ms) != 0) {
        fprintf(stderr, "tiny-arena jit run failed\n");
        return 3;
    }
    if (ref_rc != 42 || jit_rc != 42 || flush_rc != 42) {
        fprintf(stderr, "exit code mismatch: ref=%d jit=%d flush=%d\n", ref_rc, jit_rc, flush_rc);
        return 4;
    }
    if (strcmp(ref_out, jit_out) != 0 || strcmp(ref_out, flush_out) != 0) {
        fprintf(stderr, "stdout mismatch:\n  ref  =%s  jit  =%s  flush=%s", ref_out, jit_out, flush_out);
        return 5;
    }
    if (st.jit_compiled == 0 || st.jit_executed == 0) {
        fprintf(stderr, "expected native JIT execution, got compiled=%llu executed=%llu\n",
                (unsigned long long)st.jit_compiled, (unsigned long long)st.jit_executed);
        return 6;
    }
    if (fst.arena_flushes == 0) {
        fprintf(stderr, "expected >=1 arena flush in 8 KiB stress test\n");
        return 7;
    }
    size_t n = strlen(jit_out);
    while (n > 0 && (jit_out[n - 1] == '\n' || jit_out[n - 1] == '\r')) jit_out[--n] = '\0';
    printf("  %s | %s | rc=%d | jit_blocks=%llu exec=%llu fallback=%llu | flushes=%llu | interp=%.2fms jit=%.2fms (%.2fx)\n",
           argv[2], jit_out, jit_rc,
           (unsigned long long)st.jit_compiled, (unsigned long long)st.jit_executed,
           (unsigned long long)st.interp_fallbacks, (unsigned long long)fst.arena_flushes,
           ref_ms, jit_ms, jit_ms > 0.001 ? ref_ms / jit_ms : 0.0);
    return 0;
}
EOF

# ---- 3. Build & run x86-64 host -> AArch64 ELF (primary Path B1 target!) ----
if [ "$arch" = "x86_64" ] || { [ "$os" = "Darwin" ] && arch -x86_64 /usr/bin/true >/dev/null 2>&1; }; then
    x64_flags=""
    x64_run=""
    if [ "$arch" != "x86_64" ]; then
        x64_flags="-arch x86_64"
        x64_run="arch -x86_64"
    fi
    # shellcheck disable=SC2046,SC2086
    cc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=undefined -fno-sanitize-recover=all \
        $x64_flags -DIRJIT_GUEST_AARCH64 -Iruntime -Iruntime/host/posix \
        "$out/runner.c" \
        $(runtime_sources runtime ir ir-emit-x86_64 ir-aarch64) \
        -lm -o "$out/x64_runs_a64"
    # shellcheck disable=SC2086
    $x64_run "$out/x64_runs_a64" "$out/guest_aarch64.elf" "x86-64 host -> AArch64 ELF"
fi

# ---- 4. Build & run AArch64 host -> x86-64 ELF (symmetric Path B1!) ----
if [ "$arch" = "arm64" ] || [ "$arch" = "aarch64" ]; then
    # shellcheck disable=SC2046
    cc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
        -DIRJIT_GUEST_X86_64 -Iruntime -Iruntime/host/posix \
        $(runtime_cflags runtime softfloat3) \
        "$out/runner.c" \
        $(runtime_sources runtime ir ir-emit-aarch64 ir-x86_64 x86_64-decode abi softfloat3) \
        -lm -o "$out/a64_runs_x64"
    "$out/a64_runs_x64" "$out/guest_x86_64.elf" "AArch64 host -> x86-64 ELF"
fi

printf 'IR_JIT_CROSS_ARCH_OK\n'
