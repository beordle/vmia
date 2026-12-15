#!/bin/sh
# End-to-end verification for Path B2 (refactor/56-host-emit.md):
#   Running a REAL full-musl statically linked AArch64 Linux ELF (printf + malloc + uname + getpid)
#   on an x86-64 host via VMIA's cross-arch IR JIT (aarch64/lift.c -> ir_jit.c -> emit_x86_64.c).
#
#   - When invoked with `/path/to/vmia` on Linux x86-64: runs `vmia run --root ... /musl_a64.elf`
#     directly through `worker/linux_x86_64.c` + `worker/cross_aarch64_elf.c` + `core/`.
#   - On any x86-64 / macOS Rosetta host (without args): runs the full-musl AArch64 ELF directly
#     through `ir_jit_run` (`aarch64/lift.c` -> `ir_x64_emit`) with real ELF auxv & musl syscalls.
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
vmia_bin=${1:-}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

cd "$repo"
. runtime/tools/sources.sh

os=$(uname -s)
arch=$(uname -m)
zig=${ZIG:-$(command -v zig 2>/dev/null || echo "$HOME/.local/bin/zig")}
if [ ! -x "$zig" ]; then
    echo "cross_aarch64_elf_smoke: zig not found (set ZIG=...)" >&2
    exit 1
fi

# ---- 1. Compile REAL full-musl static AArch64 Linux ELF ----
cat >"$out/musl_app.c" <<'EOF'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static int cmp_int(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

int main(void) {
    struct utsname u;
    memset(&u, 0, sizeof(u));
    if (uname(&u) != 0) return 10;

    // Exercise musl qsort (function pointer callbacks), malloc/realloc/free, sscanf, snprintf, clock_gettime
    int *nums = (int *)malloc(16 * sizeof(int));
    if (!nums) return 11;
    nums = (int *)realloc(nums, 64 * sizeof(int));
    if (!nums) return 12;
    for (int i = 0; i < 64; ++i) nums[i] = (i * 37 + 13) % 64;
    qsort(nums, 64, sizeof(int), cmp_int);
    for (int i = 0; i < 64; ++i) if (nums[i] != i) return 13;
    free(nums);

    int parsed_a = 0, parsed_b = 0;
    if (sscanf("k=1234,v=-5678", "k=%d,v=%d", &parsed_a, &parsed_b) != 2) return 14;
    if (parsed_a != 1234 || parsed_b != -5678) return 15;

    struct timespec ts = {0, 0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 16;

    char *buf = (char *)malloc(256);
    if (!buf) return 17;
    snprintf(buf, 256, "MUSL_AARCH64_OK machine=%s pid=%d sum=%d ts=%lld\n",
             u.machine, (int)getpid(), parsed_a + parsed_b, (long long)ts.tv_sec);
    fputs(buf, stdout);
    fflush(stdout);
    free(buf);
    return 42;
}
EOF

mkdir -p "$out/root"
"$zig" cc -target aarch64-linux-musl -O2 -fno-sanitize=undefined -static \
    "$out/musl_app.c" -o "$out/root/musl_a64.elf"

# ---- 2. If given a Linux x86-64 vmia binary, run it directly through `vmia run` ----
if [ -n "$vmia_bin" ] && [ "$os" = "Linux" ] && [ "$arch" = "x86_64" ]; then
    set +e
    got=$("$vmia_bin" run --root "$out/root" /musl_a64.elf)
    rc=$?
    set -e
    printf '  vmia run (Linux x86-64 -> AArch64 musl ELF): rc=%d out=%s\n' "$rc" "$got"
    test "$rc" = 42
    printf '%s\n' "$got" | grep -q 'MUSL_AARCH64_OK machine=aarch64 '
    printf 'CROSS_AARCH64_ELF_SMOKE_OK\n'
    exit 0
fi

# ---- 3. Standalone x86-64 host execution of the full-musl AArch64 ELF via ir_jit_run ----
if [ "$arch" = "x86_64" ] || { [ "$os" = "Darwin" ] && arch -x86_64 /usr/bin/true >/dev/null 2>&1; }; then
    x64_flags=""
    x64_run=""
    if [ "$arch" != "x86_64" ]; then
        x64_flags="-arch x86_64"
        x64_run="arch -x86_64"
    fi
    cat >"$out/musl_harness.c" <<'EOF'
#include "arch/aarch64/cpu_state.h"
#include "arch/aarch64/lift.h"
#include "arch/ir/emit_x86_64.h"
#include "arch/ir/ir_jit.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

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

enum { ARENA_SZ = 32u * 1024u * 1024u };

typedef struct {
    uint8_t *mem;
    size_t size;
    uint64_t entry, phdr_va, phent, phnum, brk_cur, mmap_cur;
    char out_buf[1024];
    size_t out_len;
    int exited, exit_code;
} Img;

static int rd(void *ctx, uint64_t a, void *o, size_t n) {
    Img *m = (Img *)ctx;
    if (a > m->size || n > m->size - a) return IR_FAULT_MAPERR;
    memcpy(o, m->mem + a, n);
    return 0;
}
static int wr(void *ctx, uint64_t a, const void *i, size_t n) {
    Img *m = (Img *)ctx;
    if (a > m->size || n > m->size - a) return IR_FAULT_ACCERR;
    memcpy(m->mem + a, i, n);
    return 0;
}
static size_t rcode(void *ctx, uint64_t pc, unsigned char *o, size_t n) {
    Img *m = (Img *)ctx;
    if (pc >= m->size) return 0;
    size_t av = m->size - (size_t)pc;
    if (n > av) n = av;
    memcpy(o, m->mem + pc, n);
    return n;
}
static int lift_a64(void *ctx, IrBlock *b, uint64_t pc) {
    AArch64LiftSource src = {.ctx = ctx, .fetch = rcode};
    AArch64LiftOptions opt = {.max_insns = 64, .superblock = 1};
    return aarch64_lift_block(b, pc, &src, &opt);
}
static void push64(Img *m, uint64_t *sp, uint64_t v) {
    *sp -= 8;
    memcpy(m->mem + *sp, &v, 8);
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 3;
    fseek(f, 0, SEEK_END); long fsz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *raw = (uint8_t *)malloc((size_t)fsz);
    if (!raw || fread(raw, 1, (size_t)fsz, f) != (size_t)fsz) return 4;
    fclose(f);

    Elf64Ehdr eh; memcpy(&eh, raw, sizeof(eh));
    Img img = {0};
    img.mem = (uint8_t *)calloc(1, ARENA_SZ);
    img.size = ARENA_SZ;
    uint64_t base = (eh.e_type == 3) ? 0x400000u : 0u;
    img.entry = base + eh.e_entry;
    img.phent = eh.e_phentsize; img.phnum = eh.e_phnum;
    uint64_t max_end = 0;
    for (uint16_t i = 0; i < eh.e_phnum; ++i) {
        Elf64Phdr ph; memcpy(&ph, raw + eh.e_phoff + (size_t)i * eh.e_phentsize, sizeof(ph));
        if (ph.p_type == 6) img.phdr_va = base + ph.p_vaddr; // PT_PHDR
        if (ph.p_type != 1) continue;
        uint64_t dst = base + ph.p_vaddr;
        if (dst + ph.p_memsz > img.size) return 5;
        if (ph.p_filesz) memcpy(img.mem + dst, raw + ph.p_offset, (size_t)ph.p_filesz);
        if (ph.p_offset <= eh.e_phoff && eh.e_phoff < ph.p_offset + ph.p_filesz && !img.phdr_va)
            img.phdr_va = dst + (eh.e_phoff - ph.p_offset);
        if (dst + ph.p_memsz > max_end) max_end = dst + ph.p_memsz;
    }
    free(raw);
    img.brk_cur = (max_end + 4095u) & ~UINT64_C(4095);
    img.mmap_cur = 0x1000000u;

    // Build initial Linux AArch64 stack: argc=1, argv[0]="/musl_a64.elf", envp=NULL, auxv
    uint64_t sp = ARENA_SZ - 4096u;
    uint64_t rand_va = sp - 32;
    for (int i = 0; i < 16; ++i) img.mem[rand_va + i] = (uint8_t)(0xa5 + i);
    uint64_t argv0_va = sp - 64;
    strcpy((char *)(img.mem + argv0_va), "/musl_a64.elf");
    sp = (sp - 128) & ~UINT64_C(15);
    // auxv pairs (terminated by AT_NULL=0)
    push64(&img, &sp, 0); push64(&img, &sp, 0);
    push64(&img, &sp, rand_va); push64(&img, &sp, 25); // AT_RANDOM
    push64(&img, &sp, 4096); push64(&img, &sp, 6);     // AT_PAGESZ
    push64(&img, &sp, img.phnum); push64(&img, &sp, 5);// AT_PHNUM
    push64(&img, &sp, img.phent); push64(&img, &sp, 4);// AT_PHENT
    push64(&img, &sp, img.phdr_va); push64(&img, &sp, 3); // AT_PHDR
    push64(&img, &sp, 0); // envp NULL
    push64(&img, &sp, 0); // argv NULL
    push64(&img, &sp, argv0_va); // argv[0]
    push64(&img, &sp, 1); // argc=1

    AArch64CpuState st; aarch64_cpu_state_init(&st, NULL);
    st.pc = img.entry; st.sp = sp;

    uint8_t *jbuf = (uint8_t *)mmap(NULL, 4u * 1024u * 1024u, PROT_READ | PROT_WRITE | PROT_EXEC,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    IrJit jit;
    if (ir_jit_init(&jit, ir_x64_emit, jbuf, 4u * 1024u * 1024u, NULL, 12) != 0) return 6;
    _Atomic uint64_t gen = 1;
    IrMemory mem = {.ctx = &img, .delta = (uintptr_t)img.mem, .limit = img.size, .read = rd, .write = wr};
    IrCacheHost host = {.ctx = &img, .guest = &aarch64_ir_guest, .read_code = rcode, .lift = lift_a64, .generation = &gen, .owner = 1};

    while (!img.exited) {
        IrExit ex; uint64_t ran = 0;
        if (ir_jit_run(&jit, &host, &st, &mem, 100000, &ran, &ex) != 0) return 7;
        if (ex.kind == IR_EXIT_JUMP) continue;
        if (ex.kind != IR_EXIT_SYSCALL) {
            fprintf(stderr, "musl AArch64 trap/fault: kind=%u trap=%u fault=%u pc=0x%llx addr=0x%llx\n",
                    ex.kind, ex.trap, ex.fault, (unsigned long long)ex.pc, (unsigned long long)ex.info);
            return 8;
        }
        uint64_t nr = st.x[8], a0 = st.x[0], a1 = st.x[1], a2 = st.x[2];
        if (nr == 96) { st.x[0] = 1000; } // set_tid_address
        else if (nr == 172) { st.x[0] = 1000; } // getpid
        else if (nr == 214) { // brk
            if (a0 >= img.brk_cur && a0 < img.mmap_cur) img.brk_cur = a0;
            st.x[0] = img.brk_cur;
        } else if (nr == 222) { // mmap
            uint64_t len = (a1 + 4095u) & ~UINT64_C(4095);
            uint64_t res = img.mmap_cur;
            img.mmap_cur += len;
            st.x[0] = res;
        } else if (nr == 113) { // clock_gettime
            uint64_t ts[2] = {12345, 67890};
            if (a1 + 16 <= img.size) memcpy(img.mem + a1, ts, 16);
            st.x[0] = 0;
        } else if (nr == 29) { st.x[0] = (uint64_t)-25LL; } // ioctl -> -ENOTTY
        else if (nr == 160) { // uname
            memset(img.mem + a0, 0, 390);
            strcpy((char *)(img.mem + a0 + 0), "Linux");
            strcpy((char *)(img.mem + a0 + 65), "vmia");
            strcpy((char *)(img.mem + a0 + 130), "6.6.0");
            strcpy((char *)(img.mem + a0 + 195), "#1 SMP");
            strcpy((char *)(img.mem + a0 + 260), "aarch64");
            st.x[0] = 0;
        } else if (nr == 64 && a0 == 1) { // write
            if (a1 + a2 <= img.size && img.out_len + a2 < sizeof(img.out_buf)) {
                memcpy(img.out_buf + img.out_len, img.mem + a1, (size_t)a2);
                img.out_len += (size_t)a2; img.out_buf[img.out_len] = '\0';
            }
            st.x[0] = a2;
        } else if (nr == 66 && a0 == 1) { // writev
            uint64_t total = 0;
            for (uint64_t i = 0; i < a2; ++i) {
                uint64_t iov[2]; memcpy(iov, img.mem + a1 + i * 16, 16);
                if (iov[0] + iov[1] <= img.size && img.out_len + iov[1] < sizeof(img.out_buf)) {
                    memcpy(img.out_buf + img.out_len, img.mem + iov[0], (size_t)iov[1]);
                    img.out_len += (size_t)iov[1]; img.out_buf[img.out_len] = '\0';
                }
                total += iov[1];
            }
            st.x[0] = total;
        } else if (nr == 94 || nr == 93) { // exit_group / exit
            img.exited = 1; img.exit_code = (int)(a0 & 0xffu);
        } else {
            st.x[0] = (uint64_t)-38LL; // -ENOSYS
        }
    }
    size_t n = strlen(img.out_buf);
    while (n > 0 && (img.out_buf[n - 1] == '\n' || img.out_buf[n - 1] == '\r')) img.out_buf[--n] = '\0';
    printf("  x86-64 IR JIT -> full musl AArch64 ELF: rc=%d out=\"%s\" (jit_blocks=%llu exec=%llu fallback=%llu)\n",
           img.exit_code, img.out_buf, (unsigned long long)jit.stats.jit_compiled,
           (unsigned long long)jit.stats.jit_executed, (unsigned long long)jit.stats.interp_fallbacks);
    int ok = (img.exit_code == 42 && strstr(img.out_buf, "MUSL_AARCH64_OK machine=aarch64 pid=1000 sum=-4444 ts=12345") != NULL);
    ir_jit_destroy(&jit);
    munmap(jbuf, 4u * 1024u * 1024u);
    free(img.mem);
    return ok ? 0 : 9;
}
EOF
    # shellcheck disable=SC2046,SC2086
    cc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=undefined -fno-sanitize-recover=all \
        $x64_flags -Iruntime -Iruntime/host/posix \
        "$out/musl_harness.c" \
        $(runtime_sources runtime ir ir-emit-x86_64 ir-aarch64) \
        -lm -o "$out/musl_harness"
    # shellcheck disable=SC2086
    $x64_run "$out/musl_harness" "$out/root/musl_a64.elf"
fi

printf 'CROSS_AARCH64_ELF_SMOKE_OK\n'
