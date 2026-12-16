#!/usr/bin/env node
// Comprehensive basic test suite for VMIA native wasm32 dynamic linking:
//   1. Transitive startup NEEDED chain (main -> libmath_dyn.so -> libbase_dyn.so) + ctors + globals
//   2. Cross-module function pointers & bidirectional callbacks (GOT.func / shared indirect table)
//   3. dlopen/dlsym/dlclose/dlerror semantics (missing lib/sym, error clear, refcount dedup, RTLD_DEFAULT, VFS I/O)
//   4. Static-linked main executable loading a dynamic .so plugin via dlopen() at runtime
//   5. fork() + pipe() + waitpid() isolation across startup NEEDED and dlopen() shared libraries
//   6. Bytecode invariants: zero WASI imports, dylink.0 metadata present on PIC artifacts
//
// Usage: node tests/wasm/native_wasm_dylink.mjs <vmia.wasm> <sdk_dir> <tmp_dir>

import fs from 'node:fs';
import path from 'node:path';
import {execFileSync} from 'node:child_process';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';
import {parseDylinkSection} from '../../runtime/embed/js/wasm_dylink.mjs';

const [, , vmiaWasmPath, sdkDir, tmpDir] = process.argv;
if (!vmiaWasmPath || !sdkDir || !tmpDir) {
  console.error('usage: node tests/wasm/native_wasm_dylink.mjs <vmia.wasm> <sdk_dir> <tmp_dir>');
  process.exit(2);
}

fs.mkdirSync(tmpDir, {recursive: true});
const rootDir = path.join(tmpDir, 'root');
fs.mkdirSync(path.join(rootDir, 'bin'), {recursive: true});
fs.mkdirSync(path.join(rootDir, 'lib'), {recursive: true});
fs.mkdirSync(path.join(rootDir, 'etc'), {recursive: true});
fs.mkdirSync(path.join(rootDir, 'tmp'), {recursive: true});
fs.mkdirSync(path.join(rootDir, 'opt', 'custom_libs'), {recursive: true});
fs.writeFileSync(path.join(rootDir, 'etc', 'greeting.txt'), 'hello-from-vfs');
fs.writeFileSync(path.join(rootDir, 'etc', 'services'), 'http 80/tcp\nhttps 443/tcp\n');

const vmiaCc = path.join(sdkDir, 'bin', 'vmia-cc');
const vmiaCxx = path.join(sdkDir, 'bin', 'vmia-c++');
const srcDir = path.join(tmpDir, 'src');
fs.mkdirSync(srcDir, {recursive: true});

// 1. Base shared library libbase_dyn.so (transitive dependency of libmath_dyn.so)
fs.writeFileSync(path.join(srcDir, 'libbase_dyn.c'), `
int g_base_bias = 1;
__attribute__((constructor))
static void base_ctor(void) {
    g_base_bias = 5;
}
int base_add_bias(int x) {
    return x + g_base_bias;
}
`);

// 2. Mid shared library libmath_dyn.so (depends on libbase_dyn.so + callback function pointers)
fs.writeFileSync(path.join(srcDir, 'libmath_dyn.c'), `
extern int g_base_bias;
extern int base_add_bias(int x);

int g_math_scale = 1;
__attribute__((constructor))
static void math_ctor(void) {
    g_math_scale = 10;
}
int math_mul_add(int a, int b) {
    return base_add_bias(a * g_math_scale + b);
}
int math_apply_cb(int (*cb)(int), int v) {
    return cb(v) + g_base_bias;
}
static int internal_double(int x) {
    return x * 2;
}
int (*math_get_fn(void))(int) {
    return internal_double;
}
`);

// 3. Runtime plugin libplugin.so (loaded via dlopen, uses libc + VFS syscalls)
fs.writeFileSync(path.join(srcDir, 'libplugin.c'), `
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>

int g_plugin_counter = 7;
// Multi-page static buffer (> 3 * 64 KiB) to verify all grown pages are mapped into WasmSpace
char g_big_buf[200 * 1024];

int plugin_read_vfs(char *out, int cap) {
    int fd = open("/etc/greeting.txt", O_RDONLY, 0);
    if (fd < 0) return -1;
    // Read into a middle page of g_big_buf first to catch single-chunk mapping holes
    ssize_t n = read(fd, g_big_buf + 96 * 1024, (size_t)(cap - 1));
    close(fd);
    if (n < 0) return -2;
    g_big_buf[96 * 1024 + n] = '\\0';
    memcpy(out, g_big_buf + 96 * 1024, (size_t)(n + 1));
    g_plugin_counter += 1;
    return (int)n;
}

int plugin_sum_heap(int n) {
    int *arr = (int *)malloc((size_t)n * sizeof(int));
    if (!arr) return -1;
    int s = 0;
    for (int i = 0; i < n; ++i) arr[i] = i + 1;
    for (int i = 0; i < n; ++i) s += arr[i];
    free(arr);
    return s;
}
`);

// 4. Dynamically-linked PIE main executable
fs.writeFileSync(path.join(srcDir, 'main_dyn.c'), `
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <dlfcn.h>

extern int g_base_bias;
extern int g_math_scale;
extern int math_mul_add(int a, int b);
extern int math_apply_cb(int (*cb)(int), int v);
extern int (*math_get_fn(void))(int);

typedef int (*plugin_read_t)(char *out, int cap);
typedef int (*plugin_sum_t)(int n);

static int main_cb(int x) {
    return x + 100;
}

int main(void) {
    // 1. Transitive NEEDED chain + constructors + cross-.so global writes
    int r1 = math_mul_add(4, 2); // (4*10 + 2) + 5 = 47
    g_math_scale = 3;
    g_base_bias = 2;
    int r2 = math_mul_add(4, 2); // (4*3 + 2) + 2 = 16
    printf("TRANSITIVE:%d,%d\\n", r1, r2);

    // 2. Bidirectional function pointers across instances (main <-> libmath_dyn.so)
    int cb_res = math_apply_cb(main_cb, 7); // (7 + 100) + 2 = 109
    int (*fn_from_so)(int) = math_get_fn();
    int fn_res = fn_from_so(21); // 42
    printf("FNPTR:%d,%d\\n", cb_res, fn_res);

    // 3. dlopen/dlerror error reporting & POSIX clear-on-read
    void *bad = dlopen("/lib/does_not_exist.so", RTLD_NOW);
    const char *e1 = dlerror();
    const char *e2 = dlerror();
    printf("DLERR_LIB:%d,%d,%d\\n", bad == NULL ? 1 : 0, (e1 && e1[0]) ? 1 : 0, e2 == NULL ? 1 : 0);

    // 4. dlopen dedup across alias vs canonical path ("libplugin.so" vs "/lib/libplugin.so") + invalid non-wasm file
    void *bad_fmt = dlopen("/etc/greeting.txt", RTLD_NOW);
    const char *fe = dlerror();
    if (bad_fmt != NULL || !fe || !fe[0]) { fprintf(stderr, "invalid wasm dlopen did not report error\\n"); return 9; }

    void *h1 = dlopen("libplugin.so", RTLD_NOW | RTLD_GLOBAL);
    void *h2 = dlopen("/lib/libplugin.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h1 || h1 != h2) { fprintf(stderr, "dlopen canonical path dedup failed\\n"); return 10; }
    void *missing = dlsym(h1, "no_such_symbol_xyz");
    const char *se1 = dlerror();
    const char *se2 = dlerror();
    printf("DLERR_SYM:%d,%d,%d\\n", missing == NULL ? 1 : 0, (se1 && se1[0]) ? 1 : 0, se2 == NULL ? 1 : 0);

    plugin_read_t fn = (plugin_read_t)dlsym(h1, "plugin_read_vfs");
    plugin_sum_t sum_fn = (plugin_sum_t)dlsym(RTLD_DEFAULT, "plugin_sum_heap");
    int *cnt = (int *)dlsym(h1, "g_plugin_counter");
    if (!fn || !sum_fn || !cnt) { fprintf(stderr, "dlsym failed\\n"); return 11; }
    char buf[64] = {0};
    int n = fn(buf, (int)sizeof(buf));
    int s10 = sum_fn(10); // 55
    printf("DLOPEN:%d,%s,%d,%d\\n", n, buf, *cnt, s10);

    // First dlclose drops refcount 2 -> 1; library remains usable
    if (dlclose(h2) != 0) return 12;
    if (dlsym(h1, "plugin_read_vfs") == NULL) return 13;

    // 5. fork() + pipe() + waitpid() isolation across startup NEEDED & dlopen .so
    int pfd[2];
    if (pipe(pfd) != 0) return 14;
    pid_t pid = fork();
    if (pid < 0) return 15;
    if (pid == 0) {
        close(pfd[0]);
        *cnt = 99;
        g_math_scale = 5;
        g_base_bias = 1;
        char cmsg[64];
        int clen = snprintf(cmsg, sizeof(cmsg), "CHILD:%d,%d,%d",
                            math_mul_add(2, 1), *cnt, sum_fn(5));
        write(pfd[1], cmsg, (size_t)clen);
        close(pfd[1]);
        _exit(0);
    }
    close(pfd[1]);
    char pbuf[64] = {0};
    ssize_t pn = read(pfd[0], pbuf, sizeof(pbuf) - 1);
    close(pfd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    printf("%s|PARENT:%d,%d,%d\\n", pbuf, math_mul_add(2, 1), *cnt, (int)pn > 0 ? 1 : 0);

    // Final dlclose drops refcount 1 -> 0; subsequent dlclose must fail
    int c1 = dlclose(h1);
    int c2 = dlclose(h1);
    printf("DLCLOSE:%d,%d\\n", c1, c2 < 0 ? 1 : 0);
    return 0;
}
`);

// 5. Ordinary static-linked main executable loading a self-contained .so with RTLD_LOCAL + fork()
fs.writeFileSync(path.join(srcDir, 'main_static_dlopen.c'), `
#include <stdio.h>
#include <unistd.h>
#include <sys/wait.h>
#include <dlfcn.h>

typedef int (*base_fn_t)(int x);

int main(void) {
    void *h = dlopen("/lib/libbase_dyn.so", RTLD_NOW | RTLD_LOCAL);
    if (!h) { fprintf(stderr, "static dlopen failed: %s\\n", dlerror()); return 1; }
    base_fn_t fn = (base_fn_t)dlsym(h, "base_add_bias");
    int *bias = (int *)dlsym(h, "g_base_bias");
    if (!fn || !bias) { fprintf(stderr, "static dlsym failed: %s\\n", dlerror()); return 2; }
    int r0 = fn(37); // 42
    int pfd[2];
    if (pipe(pfd) != 0) return 3;
    pid_t pid = fork();
    if (pid < 0) return 4;
    if (pid == 0) {
        close(pfd[0]);
        *bias = 77;
        char cmsg[64];
        int n = snprintf(cmsg, sizeof(cmsg), "%d,%d", fn(100), *bias); // 177,77
        write(pfd[1], cmsg, (size_t)n);
        close(pfd[1]);
        _exit(0);
    }
    close(pfd[1]);
    char pbuf[64] = {0};
    read(pfd[0], pbuf, sizeof(pbuf) - 1);
    close(pfd[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    printf("STATIC_DLOPEN:%d,%d,%s\\n", r0, *bias, pbuf);
    if (dlopen("/lib", RTLD_NOW) != NULL || !dlerror()) return 3; // directory must fail cleanly
    dlclose(h);
    return 0;
}
`);

// 6. -rdynamic main executable (no startup NEEDED) loading a .so that calls back into host libc
fs.writeFileSync(path.join(srcDir, 'main_rdynamic_dlopen.c'), `
#include <stdio.h>
#include <dlfcn.h>

typedef int (*plugin_sum_t)(int n);

int host_exported_fn(int x) { return x + 1000; }

int main(void) {
    // Test dlopen(NULL, RTLD_NOW) -> main program handle
    void *self = dlopen(NULL, RTLD_NOW);
    if (!self) { fprintf(stderr, "dlopen(NULL) failed: %s\\n", dlerror()); return 1; }
    plugin_sum_t self_fn = (plugin_sum_t)dlsym(self, "host_exported_fn");
    if (!self_fn || self_fn(23) != 1023) { fprintf(stderr, "dlsym(self) failed\\n"); return 2; }
    if (dlclose(self) != 0) return 3;

    // Test RTLD_LOCAL -> RTLD_GLOBAL promotion & dlclose symbol cleanup
    void *hl = dlopen("/lib/libplugin.so", RTLD_NOW | RTLD_LOCAL);
    if (!hl) { fprintf(stderr, "RTLD_LOCAL dlopen failed: %s\\n", dlerror()); return 4; }
    int hidden_before = (dlsym(RTLD_DEFAULT, "plugin_sum_heap") == NULL) ? 1 : 0;
    void *hg = dlopen("/lib/libplugin.so", RTLD_NOW | RTLD_GLOBAL);
    if (!hg || hg != hl) { fprintf(stderr, "RTLD_GLOBAL promotion failed\\n"); return 5; }
    plugin_sum_t sum_fn = (plugin_sum_t)dlsym(RTLD_DEFAULT, "plugin_sum_heap");
    int *cnt = (int *)dlsym(hg, "g_plugin_counter");
    if (!sum_fn || !cnt) { fprintf(stderr, "dlsym after promotion failed\\n"); return 6; }
    int s20 = sum_fn(20);
    int cval = *cnt;
    dlclose(hg);
    dlclose(hl);
    int cleaned_after = (dlsym(RTLD_DEFAULT, "plugin_sum_heap") == NULL) ? 1 : 0;

    // Test LD_LIBRARY_PATH lookup for /opt/custom_libs/libcustom.so
    void *hc = dlopen("libcustom.so", RTLD_NOW);
    if (!hc) { fprintf(stderr, "LD_LIBRARY_PATH dlopen failed: %s\\n", dlerror()); return 7; }
    plugin_sum_t cfn = (plugin_sum_t)dlsym(hc, "custom_triple");
    if (!cfn) { fprintf(stderr, "custom_triple missing\\n"); return 8; }
    printf("RDYNAMIC_DLOPEN:%d,%d,%d,%d,%d\\n", s20, cval, hidden_before, cleaned_after, cfn(14));
    dlclose(hc);
    return 0;
}
`);

// 7. Custom library placed in /opt/custom_libs/libcustom.so (found via LD_LIBRARY_PATH)
fs.writeFileSync(path.join(srcDir, 'libcustom.c'), `
int custom_triple(int x) { return x * 3; }
`);

// 8. C++17 + Wasm EH shared library & dynamically-linked C++ executable
fs.writeFileSync(path.join(srcDir, 'libcpp_dyn.cpp'), `
#include <stdexcept>
#include <string>
#include <vector>

extern "C" int cpp_so_compute(int n) {
    std::vector<int> v;
    for (int i = 1; i <= n; ++i) v.push_back(i * i);
    int sum = 0;
    for (int x : v) sum += x;
    try {
        if (n < 0) throw std::runtime_error("neg");
        if (n == 5) throw std::runtime_error("boom5");
    } catch (const std::runtime_error& e) {
        if (std::string(e.what()) == "boom5") return sum + 1000;
    }
    return sum;
}
`);

fs.writeFileSync(path.join(srcDir, 'main_cpp_dyn.cpp'), `
#include <cstdio>
extern "C" int cpp_so_compute(int n);
int main() {
    std::printf("CPP_SO:%d,%d\\n", cpp_so_compute(4), cpp_so_compute(5));
    return 0;
}
`);

// 9. libc algorithmic & memory-safety stress test (O(1) malloc, aligned_alloc/free, calloc overflow, heapsort qsort, non-exponential fnmatch)
fs.writeFileSync(path.join(srcDir, 'main_libc_stress.c'), `
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <fnmatch.h>
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <mntent.h>
#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <pthread.h>
#include <termios.h>
#include <sys/wait.h>

static int cmp_int(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv) {
    // 0. Real argc / argv passing (including spaces and empty string argument)
    if (argc != 5 || !argv[0] || strcmp(argv[0], "/bin/main_libc_stress.wasm") != 0 ||
        strcmp(argv[1], "--flag") != 0 || strcmp(argv[2], "hello world") != 0 ||
        strcmp(argv[3], "") != 0 || strcmp(argv[4], "42") != 0 || argv[5] != NULL) {
        fprintf(stderr, "argv mismatch: argc=%d a0=%s a1=%s a2=%s a3=%s a4=%s\\n",
                argc, argc > 0 ? argv[0] : "", argc > 1 ? argv[1] : "",
                argc > 2 ? argv[2] : "", argc > 3 ? argv[3] : "", argc > 4 ? argv[4] : "");
        return 70;
    }

    // 1. 20,000 live allocations + frees (would be O(n^2) with linear scan)
    enum { N = 20000 };
    void **ptrs = (void **)malloc(N * sizeof(void *));
    if (!ptrs) return 1;
    for (int i = 0; i < N; ++i) {
        size_t sz = (size_t)(16 + (i % 7) * 24);
        ptrs[i] = malloc(sz);
        if (!ptrs[i]) return 2;
        ((unsigned char *)ptrs[i])[0] = (unsigned char)(i & 0xff);
    }
    for (int i = 0; i < N; i += 2) free(ptrs[i]);
    for (int i = 0; i < N; i += 2) {
        ptrs[i] = malloc(32);
        if (!ptrs[i]) return 3;
    }
    for (int i = 0; i < N; ++i) free(ptrs[i]);
    free(ptrs);

    // 2. posix_memalign(64) + realloc + free without heap corruption
    for (int i = 0; i < 500; ++i) {
        void *p = NULL;
        if (posix_memalign(&p, 64, 128) != 0 || !p) return 4;
        if (((uintptr_t)p & 63u) != 0) return 5;
        memset(p, 0x5a, 128);
        unsigned char *q = (unsigned char *)realloc(p, 512);
        if (!q) return 6;
        if (q[0] != 0x5a || q[127] != 0x5a) return 7;
        free(q);
    }

    // 3. calloc integer overflow protection
    errno = 0;
    void *(*volatile calloc_fn)(size_t, size_t) = calloc;
    void *ov = calloc_fn(0x10001u, 0x10000u);
    if (ov != NULL || errno != ENOMEM) return 8;

    // 4. Heapsort qsort correctness on 4096 descending elements
    enum { QN = 4096 };
    int *arr = (int *)malloc(QN * sizeof(int));
    if (!arr) return 9;
    for (int i = 0; i < QN; ++i) arr[i] = QN - i;
    qsort(arr, QN, sizeof(int), cmp_int);
    for (int i = 0; i < QN; ++i) {
        if (arr[i] != i + 1) return 10;
    }
    free(arr);

    // 5. Iterative fnmatch pathological multi-star pattern (O(n*m), no exponential blowup)
    int fm1 = fnmatch("*a*a*a*a*a*a*a*a*a*a*a*a*b", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 0);
    int fm2 = fnmatch("/lib/*.so", "/lib/libfoo.so", FNM_PATHNAME);
    int fm3 = fnmatch("/lib/*.so", "/lib/sub/libfoo.so", FNM_PATHNAME);
    if (fm1 != FNM_NOMATCH || fm2 != 0 || fm3 != FNM_NOMATCH) return 11;

    // 6. ungetc + fread / fseek / ftell consistency + >1024-byte fprintf without truncation
    FILE *fp = fopen("/tmp/io_check.txt", "w+");
    if (!fp) return 12;
    char long_str[1600];
    memset(long_str, 'Z', sizeof(long_str) - 1);
    long_str[sizeof(long_str) - 1] = '\\0';
    int wn = fprintf(fp, "%s", long_str);
    if (wn != 1599) return 13;
    if (fseek(fp, 0, SEEK_SET) != 0) return 14;
    if (ungetc('X', fp) != 'X') return 15;
    char rbuf[4] = {0};
    if (fread(rbuf, 1, 3, fp) != 3 || rbuf[0] != 'X' || rbuf[1] != 'Z' || rbuf[2] != 'Z') return 16;
    if (ungetc('Y', fp) != 'Y') return 17;
    if (fseek(fp, 0, SEEK_SET) != 0) return 18;
    if (fgetc(fp) != 'Z') return 19;
    fclose(fp);

    // 7. setenv overwrite & unsetenv (no leak / corruption across 500 overwrites)
    for (int i = 0; i < 500; ++i) {
        if (setenv("VMIA_STRESS_ENV", (i & 1) ? "alpha" : "beta", 1) != 0) return 20;
    }
    if (strcmp(getenv("VMIA_STRESS_ENV"), "alpha") != 0) return 21;
    if (unsetenv("VMIA_STRESS_ENV") != 0 || getenv("VMIA_STRESS_ENV") != NULL) return 22;

    // 8. vsnprintf("%.4s") on non-NUL-terminated buffer + NaN/Inf/1e30/%.*s/%-5s + opendir on file + KMP strstr/memmem
    char non_nul[4] = {'A', 'B', 'C', 'D'};
    char sbuf[64] = {0};
    if (snprintf(sbuf, sizeof(sbuf), "%.4s", non_nul) != 4 || strcmp(sbuf, "ABCD") != 0) return 23;
    if (snprintf(sbuf, sizeof(sbuf), "%.*s|%-4s|%f|%f|%g", 2, non_nul, "hi", 0.0 / 0.0, 1.0 / 0.0, 1e30) <= 0) return 24;
    if (strncmp(sbuf, "AB|hi  |nan|inf|1e+30", 21) != 0) {
        fprintf(stderr, "vsnprintf mismatch: %s\\n", sbuf);
        return 25;
    }
    errno = 0;
    DIR *not_dir = opendir("/etc/greeting.txt");
    if (not_dir != NULL || errno != ENOTDIR) return 26;

    enum { HLEN = 65536, NLEN = 4096 };
    char *hay = (char *)malloc(HLEN + 1);
    char *ndl = (char *)malloc(NLEN + 1);
    if (!hay || !ndl) return 27;
    memset(hay, 'a', HLEN); hay[HLEN - 1] = 'b'; hay[HLEN] = '\\0';
    memset(ndl, 'a', NLEN); ndl[NLEN - 1] = 'b'; ndl[NLEN] = '\\0';
    char *hit1 = strstr(hay, ndl);
    char *hit2 = (char *)memmem(hay, HLEN, ndl, NLEN);
    if (hit1 != hay + HLEN - NLEN || hit2 != hay + HLEN - NLEN) return 28;
    free(hay);
    free(ndl);

    // 9. Round 6 regressions: errno mapping (ESPIPE, ENOTSOCK), %#x/%#X/%#o/%8p, mkdtemp ENOENT, realpath symlink + ELOOP, socketpair + epoll
    int pfd[2];
    if (pipe(pfd) != 0) return 29;
    errno = 0;
    if (lseek(pfd[0], 0, SEEK_CUR) != -1 || errno != ESPIPE) {
        fprintf(stderr, "lseek pipe errno=%d expected=%d\\n", errno, ESPIPE);
        return 30;
    }
    int optv = 0; socklen_t optl = sizeof(optv);
    errno = 0;
    if (getsockopt(pfd[0], SOL_SOCKET, SO_ERROR, &optv, &optl) != -1 || errno != ENOTSOCK) {
        fprintf(stderr, "getsockopt pipe errno=%d expected=%d\\n", errno, ENOTSOCK);
        return 31;
    }
    close(pfd[0]); close(pfd[1]);

    if (snprintf(sbuf, sizeof(sbuf), "%#x|%#X|%#o|%#x|%8p", 0x2a, 0x2a, 10, 0, (void *)0x10) <= 0) return 32;
    if (strcmp(sbuf, "0x2a|0X2A|012|0|    0x10") != 0) {
        fprintf(stderr, "alt-form fmt mismatch: %s\\n", sbuf);
        return 33;
    }

    char bad_tmpl[] = "/no_such_parent_dir/vmia_XXXXXX";
    errno = 0;
    if (mkdtemp(bad_tmpl) != NULL || errno != ENOENT) return 34;

    if (symlink("/etc/greeting.txt", "/tmp/rl_target_link") != 0) return 35;
    char rp[256] = {0};
    if (!realpath("/tmp/rl_target_link", rp) || strcmp(rp, "/etc/greeting.txt") != 0) {
        fprintf(stderr, "realpath symlink mismatch: %s\\n", rp);
        return 36;
    }
    if (symlink("/tmp/rl_loop_b", "/tmp/rl_loop_a") != 0) return 37;
    if (symlink("/tmp/rl_loop_a", "/tmp/rl_loop_b") != 0) return 38;
    errno = 0;
    if (realpath("/tmp/rl_loop_a", rp) != NULL || errno != ELOOP) return 39;

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return 40;
    int ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0) return 41;
    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.u64 = 0x123456789abcdef0ULL;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, sv[1], &ev) != 0) return 42;
    if (sendto(sv[0], "ping", 4, 0, NULL, 0) != 4) return 43;
    struct epoll_event out_ev[2];
    int ne = epoll_wait(ep, out_ev, 2, 100);
    if (ne != 1 || !(out_ev[0].events & EPOLLIN) || out_ev[0].data.u64 != 0x123456789abcdef0ULL) return 44;
    char srx[8] = {0};
    if (recvfrom(sv[1], srx, sizeof(srx), 0, NULL, NULL) != 4 || strcmp(srx, "ping") != 0) return 45;

    // 10. Round 7 regressions: fseek(SEEK_CUR) after ungetc, select() unrequested fd_set, dup2(bad,bad), mmap(bad_fd), fopen(NULL)/freopen(bad_mode)
    FILE *fp2 = fopen("/etc/greeting.txt", "r");
    if (!fp2) return 46;
    int c0 = fgetc(fp2);
    if (c0 == EOF || ungetc(c0, fp2) != c0) return 47;
    if (fseek(fp2, 0, SEEK_CUR) != 0) return 48;
    if (fgetc(fp2) != c0) return 49; // must re-read c0, NOT skip a byte!
    errno = 0;
    if (freopen("/etc/greeting.txt", "badmode", fp2) != NULL || errno != EINVAL) return 50;
    errno = 0;
    if (fopen(NULL, "r") != NULL || (errno != EINVAL && errno != EFAULT)) return 52;

    errno = 0;
    if (dup2(999, 999) != -1 || errno != EBADF) return 53;
    if (fcntl(sv[0], F_GETFL) < 0) return 54;

    errno = 0;
    if (mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, 999, 0) != MAP_FAILED || errno != EBADF) return 55;

    fd_set rfds, wfds;
    FD_ZERO(&rfds); FD_ZERO(&wfds);
    FD_SET(sv[1], &rfds); // sv[1] has no data
    FD_SET(sv[0], &wfds); // sv[0] is writable ONLY (not in rfds)
    struct timeval tv = {0, 10000};
    int maxfd = (sv[0] > sv[1] ? sv[0] : sv[1]) + 1;
    if (select(maxfd, &rfds, &wfds, NULL, &tv) < 1) return 56;
    if (FD_ISSET(sv[0], &rfds) || !FD_ISSET(sv[0], &wfds)) return 57;

    close(ep); close(sv[0]); close(sv[1]);

    // 11. Round 11 regressions: hasmntopt exact option boundaries, getaddrinfo hints/AI_PASSIVE
    struct mntent me = {0};
    me.mnt_opts = "errors=remount-ro,noatime,rw";
    if (hasmntopt(&me, "nosuid") != NULL) return 58;
    if (!hasmntopt(&me, "errors") || !hasmntopt(&me, "noatime") || !hasmntopt(&me, "rw")) return 59;
    struct addrinfo hints = {0}, *ai = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_PASSIVE;
    if (getaddrinfo(NULL, "8080", &hints, &ai) != 0 || !ai) return 60;
    const struct sockaddr_in *sin = (const struct sockaddr_in *)ai->ai_addr;
    if (ai->ai_socktype != SOCK_DGRAM || ai->ai_protocol != IPPROTO_UDP ||
        sin->sin_addr.s_addr != htonl(INADDR_ANY) || ntohs(sin->sin_port) != 8080) return 61;
    freeaddrinfo(ai);

    // 12. Round 12 regression: pthread_key_create/delete slot reuse (>128 cycles)
    for (int i = 0; i < 200; ++i) {
        pthread_key_t k = 0;
        if (pthread_key_create(&k, NULL) != 0) return 62;
        if (pthread_setspecific(k, (void *)(uintptr_t)(i + 1)) != 0) return 63;
        if (pthread_getspecific(k) != (void *)(uintptr_t)(i + 1)) return 64;
        if (pthread_key_delete(k) != 0) return 65;
    }

    // 13. Round 15 regressions: vsnprintf float rounding, integer precision, and h/hh modifiers
    if (snprintf(sbuf, sizeof(sbuf), "%.2f|%.0f|%.4d|%.0d|%hhu|%hhd", 1.999, 2.9, 7, 0, -1, 255) <= 0) return 66;
    if (strcmp(sbuf, "2.00|3|0007||255|-1") != 0) {
        fprintf(stderr, "round15 fmt mismatch: %s\\n", sbuf);
        return 67;
    }

    // 14. /etc/hosts (VMIA builtin hostname "vmia") + named service getaddrinfo, termios, system(), popen()/pclose()
    struct addrinfo h2 = {0}, *ai2 = NULL;
    h2.ai_family = AF_INET;
    h2.ai_socktype = SOCK_STREAM;
    if (getaddrinfo("vmia", "https", &h2, &ai2) != 0 || !ai2) return 71;
    const struct sockaddr_in *sin2 = (const struct sockaddr_in *)ai2->ai_addr;
    if (sin2->sin_addr.s_addr == 0 || ntohs(sin2->sin_port) != 443) return 72;
    freeaddrinfo(ai2);
    if (getaddrinfo("localhost", "99999", &h2, &ai2) == 0 || getaddrinfo("localhost", "notaport", &h2, &ai2) == 0) return 81;

    struct termios tio;
    memset(&tio, 0xff, sizeof(tio));
    cfmakeraw(&tio);
    if ((tio.c_lflag & (ECHO | ICANON | ISIG)) != 0 || (tio.c_oflag & OPOST) != 0 ||
        (tio.c_cflag & CSIZE) != CS8 || tio.c_cc[VMIN] != 1) return 73;
    if (cfsetospeed(&tio, B115200) != 0 || cfgetospeed(&tio) != B115200) return 74;
    if (tcgetattr(0, &tio) == 0) return 75; // stdin is not a tty in non-interactive run

    if (system(NULL) != 1) return 76;
    int sret = system("exit0");
    if (!WIFEXITED(sret) || WEXITSTATUS(sret) != 0) return 77;
    FILE *pfp = popen("hello-popen", "r");
    if (!pfp) return 78;
    char pbuf[64] = {0};
    if (!fgets(pbuf, (int)sizeof(pbuf), pfp) || strcmp(pbuf, "SH:hello-popen\\n") != 0) return 79;
    int pret = pclose(pfp);
    if (!WIFEXITED(pret) || WEXITSTATUS(pret) != 0) return 80;

    printf("LIBC_STRESS_OK\\n");
    return 0;
}
`);

// 10. Mutually NEEDED cyclic shared libraries (libcyc_a.so <-> libcyc_b.so)
fs.writeFileSync(path.join(srcDir, 'libcyc_a.c'), `
extern int cyc_b_fn(int x);
static const char *g_cyc_a_tag = "CYCA"; // requires __wasm_apply_data_relocs in libcyc_a!
int cyc_a_leaf(int x) { return x + (int)g_cyc_a_tag[0] - 'A' + 8; } // x + 10
int cyc_a_entry(int x) { return cyc_b_fn(x) + 1; }
`);
fs.writeFileSync(path.join(srcDir, 'libcyc_b.c'), `
extern int cyc_a_leaf(int x);
static int g_cyc_b_ctor_val = 0;
__attribute__((constructor))
static void cyc_b_ctor(void) {
    // Calls into libcyc_a during cyclic construction (requires deferred batch ctors!)
    g_cyc_b_ctor_val = cyc_a_leaf(0); // 10
}
int cyc_b_fn(int x) { return cyc_a_leaf(x) * 2 + g_cyc_b_ctor_val; }
`);
fs.writeFileSync(path.join(srcDir, 'main_cyclic.c'), `
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
typedef int (*fn_t)(int);
int main(void) {
    // Trigger sbrk_wasm discontiguous growth: malloc -> dlopen (memory.grow) -> malloc(300KB)
    void *p1 = malloc(1024);
    if (!p1) return 10;
    void *h = dlopen("libcyc_a.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) { fprintf(stderr, "cyclic dlopen failed: %s\\n", dlerror()); return 1; }
    void *p2 = malloc(300000);
    if (!p2) return 11;
    memset(p2, 0x5a, 300000);
    if (((unsigned char *)p2)[299999] != 0x5a) return 12;
    free(p2); free(p1);
    fn_t f = (fn_t)dlsym(h, "cyc_a_entry");
    if (!f) return 2;
    printf("CYCLIC:%d\\n", f(5)); // ((5 + 10) * 2) + 1 = 31
    if (dlopen("/lib", RTLD_NOW) != NULL || !dlerror()) return 3; // directory must fail cleanly
    dlclose(h);
    return 0;
}
`);

// 11. Tiny native wasm32 /bin/sh (extensionless!) for testing system() / popen() / execve
fs.writeFileSync(path.join(srcDir, 'mini_sh.c'), `
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv) {
    if (argc >= 3 && strcmp(argv[1], "-c") == 0) {
        printf("SH:%s\\n", argv[2]);
        return 0;
    }
    return 1;
}
`);

const libBasePath = path.join(rootDir, 'lib', 'libbase_dyn.so');
const libMathPath = path.join(rootDir, 'lib', 'libmath_dyn.so');
const libPluginPath = path.join(rootDir, 'lib', 'libplugin.so');
const libCustomPath = path.join(rootDir, 'opt', 'custom_libs', 'libcustom.so');
const libCppPath = path.join(rootDir, 'lib', 'libcpp_dyn.so');
const libCycAPath = path.join(rootDir, 'lib', 'libcyc_a.so');
const libCycBPath = path.join(rootDir, 'lib', 'libcyc_b.so');
const mainDynPath = path.join(rootDir, 'bin', 'main_dyn.wasm');
const mainStaticPath = path.join(rootDir, 'bin', 'main_static_dlopen.wasm');
const mainRdynPath = path.join(rootDir, 'bin', 'main_rdynamic_dlopen.wasm');
const mainCppPath = path.join(rootDir, 'bin', 'main_cpp_dyn.wasm');
const mainStressPath = path.join(rootDir, 'bin', 'main_libc_stress.wasm');
const mainCyclicPath = path.join(rootDir, 'bin', 'main_cyclic.wasm');

execFileSync(vmiaCc, ['-O2', '-shared', '-Wl,-soname,libbase_dyn.so,-rpath,/usr/lib,--as-needed,-z,noexecstack,-z,relro', '-lm', '-lpthread', path.join(srcDir, 'libbase_dyn.c'), '-o', libBasePath], {stdio: 'inherit'});
execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libmath_dyn.c'), libBasePath, '-o', libMathPath], {stdio: 'inherit'});
execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libplugin.c'), '-o', libPluginPath], {stdio: 'inherit'});
execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libcustom.c'), '-o', libCustomPath], {stdio: 'inherit'});
execFileSync(vmiaCxx, ['-O2', '-std=c++17', '-shared', path.join(srcDir, 'libcpp_dyn.cpp'), '-o', libCppPath], {stdio: 'inherit'});
// Build mutual NEEDED cycle: libcyc_a.so <-> libcyc_b.so
execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libcyc_a.c'), '-o', libCycAPath], {stdio: 'inherit'});
execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libcyc_b.c'), libCycAPath, '-o', libCycBPath], {stdio: 'inherit'});
execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libcyc_a.c'), libCycBPath, '-o', libCycAPath], {stdio: 'inherit'});
execFileSync(vmiaCc, ['-O2', path.join(srcDir, 'main_dyn.c'), libMathPath, '-o', mainDynPath], {stdio: 'inherit'});
execFileSync(vmiaCc, ['-O2', path.join(srcDir, 'main_static_dlopen.c'), '-ldl', '-o', mainStaticPath], {stdio: 'inherit'});
execFileSync(vmiaCc, ['-O2', '-rdynamic', path.join(srcDir, 'main_rdynamic_dlopen.c'), '-o', mainRdynPath], {stdio: 'inherit'});
execFileSync(vmiaCxx, ['-O2', '-std=c++17', path.join(srcDir, 'main_cpp_dyn.cpp'), libCppPath, '-o', mainCppPath], {stdio: 'inherit'});
execFileSync(vmiaCc, ['-O2', path.join(srcDir, 'main_libc_stress.c'), '-o', mainStressPath], {stdio: 'inherit'});
execFileSync(vmiaCc, ['-O2', '-rdynamic', path.join(srcDir, 'main_cyclic.c'), '-o', mainCyclicPath], {stdio: 'inherit'});
const miniShPath = path.join(rootDir, 'bin', 'sh');
execFileSync(vmiaCc, ['-O2', path.join(srcDir, 'mini_sh.c'), '-o', miniShPath], {stdio: 'inherit'});
fs.chmodSync(miniShPath, 0o755);

// Verify dylink.0 metadata & zero WASI imports
for (const p of [libBasePath, libMathPath, libPluginPath, libCustomPath, libCppPath, mainDynPath, mainStaticPath, mainRdynPath, mainCppPath]) {
  const bytes = fs.readFileSync(p);
  const mod = new WebAssembly.Module(bytes);
  for (const imp of WebAssembly.Module.imports(mod)) {
    if (imp.module.startsWith('wasi_')) {
      throw new Error(`unexpected WASI import ${imp.module}.${imp.name} in ${p}`);
    }
  }
  const dy = parseDylinkSection(mod);
  if (p === mainStaticPath) {
    if (dy !== null) throw new Error(`static executable ${p} should not have dylink.0`);
  } else {
    if (!dy) throw new Error(`missing dylink.0 section in ${p}`);
    if (p === libMathPath && !dy.needed.includes('libbase_dyn.so')) {
      throw new Error(`libmath_dyn.so missing transitive needed libbase_dyn.so: ${JSON.stringify(dy)}`);
    }
    if (p === mainDynPath && !dy.needed.includes('libmath_dyn.so')) {
      throw new Error(`main_dyn.wasm missing needed libmath_dyn.so: ${JSON.stringify(dy)}`);
    }
  }
}

const packPath = path.join(tmpDir, 'root.pack');
execFileSync('python3', ['runtime/tools/pack_rootfs.py', rootDir, packPath], {stdio: 'inherit'});

const vmiaWasm = fs.readFileSync(vmiaWasmPath);
const packBytes = fs.readFileSync(packPath);
const dec = new TextDecoder();

async function runProg(prog, extraArgs = [], progArgs = []) {
  let out = '', err = '';
  const vm = await Vmia.load(vmiaWasm, {
    stdout: b => { out += dec.decode(b, {stream: true}); },
    stderr: b => { err += dec.decode(b, {stream: true}); },
  });
  vm.image('root', packBytes);
  const status = await vm.run(['run', '--root', 'root', ...extraArgs, prog, ...progArgs]);
  return {status, out, err};
}

// Run 1: PIE dynamic executable (transitive NEEDED + callbacks + dlopen/dlsym/dlclose + fork)
{
  const r = await runProg('/bin/main_dyn.wasm');
  if (r.status !== 0) {
    console.error('FAIL main_dyn status=', r.status, 'stdout=', r.out, 'stderr=', r.err);
    process.exit(1);
  }
  const lines = r.out.trim().split('\n');
  const expected = [
    'TRANSITIVE:47,16',
    'FNPTR:109,42',
    'DLERR_LIB:1,1,1',
    'DLERR_SYM:1,1,1',
    'DLOPEN:14,hello-from-vfs,8,55',
    'CHILD:12,99,15|PARENT:9,8,1',
    'DLCLOSE:0,1',
  ];
  for (let i = 0; i < expected.length; i++) {
    if (lines[i] !== expected[i]) {
      console.error(`MISMATCH main_dyn line ${i}:\n  got:      ${JSON.stringify(lines[i])}\n  expected: ${JSON.stringify(expected[i])}\nfull stdout:\n${r.out}\nstderr:\n${r.err}`);
      process.exit(1);
    }
  }
}

// Run 2: Static executable loading a self-contained .so plugin with RTLD_LOCAL + fork()
{
  const r = await runProg('/bin/main_static_dlopen.wasm');
  if (r.status !== 0 || r.out.trim() !== 'STATIC_DLOPEN:42,5,177,77') {
    console.error('FAIL main_static_dlopen status=', r.status, 'stdout=', r.out, 'stderr=', r.err);
    process.exit(1);
  }
}

// Run 3: -rdynamic executable: dlopen(NULL), RTLD_LOCAL->RTLD_GLOBAL promotion, dlclose cleanup, LD_LIBRARY_PATH
{
  const r = await runProg('/bin/main_rdynamic_dlopen.wasm', ['-e', 'LD_LIBRARY_PATH=/opt/custom_libs']);
  if (r.status !== 0 || r.out.trim() !== 'RDYNAMIC_DLOPEN:210,7,1,1,42') {
    console.error('FAIL main_rdynamic_dlopen status=', r.status, 'stdout=', r.out, 'stderr=', r.err);
    process.exit(1);
  }
}

// Run 4: C++17 + Wasm EH shared library (std::vector + std::string + throw/catch inside .so)
{
  const r = await runProg('/bin/main_cpp_dyn.wasm');
  if (r.status !== 0 || r.out.trim() !== 'CPP_SO:30,1055') {
    console.error('FAIL main_cpp_dyn status=', r.status, 'stdout=', r.out, 'stderr=', r.err);
    process.exit(1);
  }
}

// Run 5: libc O(1) malloc, aligned_alloc/realloc/free, calloc overflow, heapsort qsort, iterative fnmatch
{
  const t0 = performance.now();
  const r = await runProg('/bin/main_libc_stress.wasm', [], ['--flag', 'hello world', '', '42']);
  const ms = performance.now() - t0;
  if (r.status !== 0 || r.out.trim() !== 'SH:exit0\nLIBC_STRESS_OK') {
    console.error('FAIL main_libc_stress status=', r.status, 'stdout=', r.out, 'stderr=', r.err);
    process.exit(1);
  }
  if (ms > 3000) {
    console.error(`FAIL main_libc_stress too slow (${ms.toFixed(1)} ms > 3000 ms — possible O(n^2) regression)`);
    process.exit(1);
  }
}

// Run 6: Mutually NEEDED cyclic shared libraries (libcyc_a.so <-> libcyc_b.so, with cyclic ctor)
{
  const r = await runProg('/bin/main_cyclic.wasm');
  if (r.status !== 0 || r.out.trim() !== 'CYCLIC:41') {
    console.error('FAIL main_cyclic status=', r.status, 'stdout=', r.out, 'stderr=', r.err);
    process.exit(1);
  }
}

console.log('wasm: native wasm32 dynamic linking (transitive+cyclic NEEDED, callbacks, dlopen(NULL)/LOCAL->GLOBAL/cleanup/LD_LIBRARY_PATH, static+rdynamic, C++17+EH .so, fork, libc O(1)/KMP stress) ok');
