#!/usr/bin/env node
// End-to-end test for VMIA native wasm32 dynamic linking (dylink.0 + dlopen/dlsym/dlclose + fork).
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

// 1. Shared library libmath_dyn.so (with constructor + global + function)
fs.writeFileSync(path.join(srcDir, 'libmath_dyn.c'), `
#include <stdio.h>
int g_math_scale = 1;
__attribute__((constructor))
static void math_ctor(void) {
    g_math_scale = 10;
}
int math_mul_add(int a, int b) {
    return a * g_math_scale + b;
}
`);

// 2. Shared library libplugin.so (loaded dynamically via dlopen, calls libc + VFS syscalls)
fs.writeFileSync(path.join(srcDir, 'libplugin.c'), `
#include <stdio.h>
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
`);

// 3. Dynamically-linked PIE main executable (links libmath_dyn.so at startup + dlopen libplugin.so + fork)
fs.writeFileSync(path.join(srcDir, 'main_dyn.c'), `
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <dlfcn.h>

extern int g_math_scale;
extern int math_mul_add(int a, int b);

typedef int (*plugin_fn_t)(char *out, int cap);

int main(void) {
    // Test 1: startup NEEDED shared library + constructor + global mutation
    int r1 = math_mul_add(4, 2); // 4 * 10 + 2 = 42
    g_math_scale = 3;
    int r2 = math_mul_add(4, 2); // 4 * 3 + 2 = 14
    printf("NEEDED:%d,%d\\n", r1, r2);

    // Test 2: dlopen missing library -> dlerror() non-null
    void *bad = dlopen("/lib/does_not_exist.so", RTLD_NOW);
    const char *err = dlerror();
    printf("BAD_DLOPEN:%d,%d\\n", bad == NULL ? 1 : 0, (err && err[0]) ? 1 : 0);

    // Test 3: dlopen + dlsym (function + data symbol) + VFS syscall inside .so
    void *h = dlopen("libplugin.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) { fprintf(stderr, "dlopen failed: %s\\n", dlerror()); return 10; }
    plugin_fn_t fn = (plugin_fn_t)dlsym(h, "plugin_read_vfs");
    int *cnt = (int *)dlsym(h, "g_plugin_counter");
    if (!fn || !cnt) { fprintf(stderr, "dlsym failed: %s\\n", dlerror()); return 11; }
    char buf[64] = {0};
    int n = fn(buf, (int)sizeof(buf));
    printf("DLOPEN:%d,%s,%d\\n", n, buf, *cnt);

    // Test 4: fork() with dynamically-linked .so + dlopen plugin state isolation
    int pfd[2];
    if (pipe(pfd) != 0) return 12;
    pid_t pid = fork();
    if (pid < 0) return 13;
    if (pid == 0) {
        close(pfd[0]);
        *cnt = 99;
        g_math_scale = 5;
        char cmsg[64];
        int clen = snprintf(cmsg, sizeof(cmsg), "CHILD:%d,%d", math_mul_add(2, 1), *cnt);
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

    if (dlclose(h) != 0) return 14;
    return 0;
}
`);

const libMathPath = path.join(rootDir, 'lib', 'libmath_dyn.so');
const libPluginPath = path.join(rootDir, 'lib', 'libplugin.so');
const mainPath = path.join(rootDir, 'bin', 'main_dyn.wasm');

execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libmath_dyn.c'), '-o', libMathPath], {stdio: 'inherit'});
execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libplugin.c'), '-o', libPluginPath], {stdio: 'inherit'});
execFileSync(vmiaCc, ['-O2', path.join(srcDir, 'main_dyn.c'), libMathPath, '-o', mainPath], {stdio: 'inherit'});

// Verify dylink.0 metadata & zero WASI imports on all generated binaries
for (const p of [libMathPath, libPluginPath, mainPath]) {
  const bytes = fs.readFileSync(p);
  const mod = new WebAssembly.Module(bytes);
  const imports = WebAssembly.Module.imports(mod);
  for (const imp of imports) {
    if (imp.module.startsWith('wasi_')) {
      throw new Error(`unexpected WASI import ${imp.module}.${imp.name} in ${p}`);
    }
  }
  const dy = parseDylinkSection(mod);
  if (!dy) throw new Error(`missing dylink.0 section in ${p}`);
  if (p === mainPath && !dy.needed.includes('libmath_dyn.so')) {
    throw new Error(`main_dyn.wasm missing libmath_dyn.so in dylink.0 needed: ${JSON.stringify(dy)}`);
  }
}

// Pack rootfs and run inside vmia.wasm
const packPath = path.join(tmpDir, 'root.pack');
execFileSync('python3', ['runtime/tools/pack_rootfs.py', rootDir, packPath], {stdio: 'inherit'});

const vmiaWasm = fs.readFileSync(vmiaWasmPath);
const packBytes = fs.readFileSync(packPath);
let out = '', err = '';
const dec = new TextDecoder();
const vm = await Vmia.load(vmiaWasm, {
  stdout: b => { out += dec.decode(b, {stream: true}); },
  stderr: b => { err += dec.decode(b, {stream: true}); },
});
vm.image('root', packBytes);
const status = await vm.run(['run', '--root', 'root', '/bin/main_dyn.wasm']);

if (status !== 0) {
  console.error('FAIL status=', status, 'stdout=', out, 'stderr=', err);
  process.exit(1);
}

const lines = out.trim().split('\n');
const expected = [
  'NEEDED:42,14',
  'BAD_DLOPEN:1,1',
  'DLOPEN:14,hello-from-vfs,8',
  'CHILD:11,99|PARENT:7,8,1',
];
for (let i = 0; i < expected.length; i++) {
  if (lines[i] !== expected[i]) {
    console.error(`MISMATCH line ${i}:\n  got:      ${JSON.stringify(lines[i])}\n  expected: ${JSON.stringify(expected[i])}\nfull stdout:\n${out}\nstderr:\n${err}`);
    process.exit(1);
  }
}

console.log('wasm: native wasm32 dynamic linking (dylink.0 NEEDED, dlopen/dlsym/dlclose, fork isolation) ok');
