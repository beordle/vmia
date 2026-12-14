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
fs.writeFileSync(path.join(rootDir, 'etc', 'greeting.txt'), 'hello-from-vfs');

const vmiaCc = path.join(sdkDir, 'bin', 'vmia-cc');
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

int plugin_read_vfs(char *out, int cap) {
    int fd = open("/etc/greeting.txt", O_RDONLY, 0);
    if (fd < 0) return -1;
    ssize_t n = read(fd, out, (size_t)(cap - 1));
    close(fd);
    if (n < 0) return -2;
    out[n] = '\\0';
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

    // 4. dlopen dedup/refcount + missing symbol dlerror + RTLD_DEFAULT + VFS/heap inside .so
    void *h1 = dlopen("libplugin.so", RTLD_NOW | RTLD_GLOBAL);
    void *h2 = dlopen("libplugin.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h1 || h1 != h2) { fprintf(stderr, "dlopen dedup failed\\n"); return 10; }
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

// 5. Ordinary static-linked main executable loading a self-contained .so via dlopen()
fs.writeFileSync(path.join(srcDir, 'main_static_dlopen.c'), `
#include <stdio.h>
#include <dlfcn.h>

typedef int (*base_fn_t)(int x);

int main(void) {
    void *h = dlopen("/lib/libbase_dyn.so", RTLD_NOW);
    if (!h) { fprintf(stderr, "static dlopen failed: %s\\n", dlerror()); return 1; }
    base_fn_t fn = (base_fn_t)dlsym(h, "base_add_bias");
    int *bias = (int *)dlsym(h, "g_base_bias");
    if (!fn || !bias) { fprintf(stderr, "static dlsym failed: %s\\n", dlerror()); return 2; }
    printf("STATIC_DLOPEN:%d,%d\\n", fn(37), *bias);
    dlclose(h);
    return 0;
}
`);

// 6. -rdynamic main executable (no startup NEEDED) loading a .so that calls back into host libc
fs.writeFileSync(path.join(srcDir, 'main_rdynamic_dlopen.c'), `
#include <stdio.h>
#include <dlfcn.h>

typedef int (*plugin_sum_t)(int n);

int main(void) {
    void *h = dlopen("/lib/libplugin.so", RTLD_NOW);
    if (!h) { fprintf(stderr, "rdynamic dlopen failed: %s\\n", dlerror()); return 1; }
    plugin_sum_t sum_fn = (plugin_sum_t)dlsym(h, "plugin_sum_heap");
    int *cnt = (int *)dlsym(h, "g_plugin_counter");
    if (!sum_fn || !cnt) { fprintf(stderr, "rdynamic dlsym failed: %s\\n", dlerror()); return 2; }
    printf("RDYNAMIC_DLOPEN:%d,%d\\n", sum_fn(20), *cnt);
    dlclose(h);
    return 0;
}
`);

const libBasePath = path.join(rootDir, 'lib', 'libbase_dyn.so');
const libMathPath = path.join(rootDir, 'lib', 'libmath_dyn.so');
const libPluginPath = path.join(rootDir, 'lib', 'libplugin.so');
const mainDynPath = path.join(rootDir, 'bin', 'main_dyn.wasm');
const mainStaticPath = path.join(rootDir, 'bin', 'main_static_dlopen.wasm');
const mainRdynPath = path.join(rootDir, 'bin', 'main_rdynamic_dlopen.wasm');

execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libbase_dyn.c'), '-o', libBasePath], {stdio: 'inherit'});
execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libmath_dyn.c'), libBasePath, '-o', libMathPath], {stdio: 'inherit'});
execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libplugin.c'), '-o', libPluginPath], {stdio: 'inherit'});
execFileSync(vmiaCc, ['-O2', path.join(srcDir, 'main_dyn.c'), libMathPath, '-o', mainDynPath], {stdio: 'inherit'});
execFileSync(vmiaCc, ['-O2', path.join(srcDir, 'main_static_dlopen.c'), '-ldl', '-o', mainStaticPath], {stdio: 'inherit'});
execFileSync(vmiaCc, ['-O2', '-rdynamic', path.join(srcDir, 'main_rdynamic_dlopen.c'), '-o', mainRdynPath], {stdio: 'inherit'});

// Verify dylink.0 metadata & zero WASI imports
for (const p of [libBasePath, libMathPath, libPluginPath, mainDynPath, mainStaticPath, mainRdynPath]) {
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

async function runProg(prog) {
  let out = '', err = '';
  const vm = await Vmia.load(vmiaWasm, {
    stdout: b => { out += dec.decode(b, {stream: true}); },
    stderr: b => { err += dec.decode(b, {stream: true}); },
  });
  vm.image('root', packBytes);
  const status = await vm.run(['run', '--root', 'root', prog]);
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

// Run 2: Static executable loading a self-contained .so plugin via dlopen()
{
  const r = await runProg('/bin/main_static_dlopen.wasm');
  if (r.status !== 0 || r.out.trim() !== 'STATIC_DLOPEN:42,5') {
    console.error('FAIL main_static_dlopen status=', r.status, 'stdout=', r.out, 'stderr=', r.err);
    process.exit(1);
  }
}

// Run 3: -rdynamic executable (no startup NEEDED) loading a .so that calls back into host libc
{
  const r = await runProg('/bin/main_rdynamic_dlopen.wasm');
  if (r.status !== 0 || r.out.trim() !== 'RDYNAMIC_DLOPEN:210,7') {
    console.error('FAIL main_rdynamic_dlopen status=', r.status, 'stdout=', r.out, 'stderr=', r.err);
    process.exit(1);
  }
}

console.log('wasm: native wasm32 dynamic linking (transitive NEEDED, callbacks, dlopen/refcount/RTLD_DEFAULT, static+rdynamic dlopen, fork) ok');
