// Regression test for advanced wasm32-vmia-musl dynamic linking & VMIAWASM v3 snapshots:
//   1. dladdr(): function pointers (dlsym, exported & static), data pointers (exported & static),
//      main executable symbols, ring-buffer non-clobbering, and NULL/invalid address handling.
//   2. RTLD_NEXT: 3-layer interposition chain (main -> libwrap1.so -> libwrap2.so -> NULL)
//      proving caller-aware RTLD_NEXT never infinitely recurses into the calling .so.
//   3. VMIAWASM v3 snapshot & restore with loaded .so modules:
//      3a. Static main + dlopen(libsnap.so), snapshotted while executing INSIDE libsnap.so,
//          restored into a fresh Vmia instance without re-running .so constructors.
//      3b. PIC main with dylink.0 NEEDED libsnap.so, snapshotted & restored mid-execution.
//
// Usage: node tests/wasm/native_wasm_dylink_advanced.mjs VMIA_WASM MUSL_SDK_DIR WORK_DIR
import fs from 'node:fs';
import path from 'node:path';
import { execFileSync } from 'node:child_process';
import { Vmia } from '../../runtime/embed/js/vmia.mjs';

const [, , vmiaWasmPath, sdkDir, workDir] = process.argv;
if (!vmiaWasmPath || !sdkDir || !workDir) {
  console.error('usage: node tests/wasm/native_wasm_dylink_advanced.mjs VMIA_WASM MUSL_SDK_DIR WORK_DIR');
  process.exit(2);
}

const repoRoot = path.resolve(path.dirname(new URL(import.meta.url).pathname), '..', '..');
const packRootfs = path.join(repoRoot, 'runtime', 'tools', 'pack_rootfs.py');
const vmiaCc = path.join(sdkDir, 'bin', 'wasm32-vmia-musl-cc');

fs.rmSync(workDir, { recursive: true, force: true });
const rootDir = path.join(workDir, 'root');
fs.mkdirSync(path.join(rootDir, 'bin'), { recursive: true });
fs.mkdirSync(path.join(rootDir, 'usr', 'lib', 'wasm32'), { recursive: true });

// ---- 1. Build dladdr() test (libplug.so + test_dladdr) ----
const plugC = path.join(workDir, 'libplug.c');
fs.writeFileSync(plugC, `
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stddef.h>

int g_plugin_var = 777;
static int s_plugin_anchor = 888;

static int plugin_static_fn(int x) { return x + 1; }

int plugin_fn(int x) { return plugin_static_fn(x) * 2; }

void *plugin_get_static_fn(void) { return (void *)&plugin_static_fn; }
void *plugin_get_static_var(void) { return (void *)&s_plugin_anchor; }
void *plugin_get_exported_fn(void) { return (void *)&plugin_fn; }
void *plugin_get_exported_var(void) { return (void *)&g_plugin_var; }
`);
const plugSo = path.join(rootDir, 'usr', 'lib', 'wasm32', 'libplug.so');
execFileSync(vmiaCc, ['-O2', '-shared', plugC, '-o', plugSo], { stdio: 'inherit' });

const dladdrC = path.join(workDir, 'test_dladdr.c');
fs.writeFileSync(dladdrC, `
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

int main_helper(int v) { return v + 42; }

int main(void) {
    Dl_info info = {0};
    if (dladdr(NULL, &info) != 0) { puts("FAIL:null"); return 1; }
    if (dladdr((void *)0xdeadbeef, &info) != 0) { puts("FAIL:invalid"); return 2; }

    void *h = dlopen("libplug.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) { printf("FAIL:dlopen:%s\\n", dlerror()); return 3; }

    void *p_fn = dlsym(h, "plugin_fn");
    void *(*get_sfn)(void) = dlsym(h, "plugin_get_static_fn");
    void *(*get_svar)(void) = dlsym(h, "plugin_get_static_var");
    void *(*get_efn)(void) = dlsym(h, "plugin_get_exported_fn");
    void *(*get_evar)(void) = dlsym(h, "plugin_get_exported_var");
    if (!p_fn || !get_sfn || !get_svar || !get_efn || !get_evar) { puts("FAIL:dlsym"); return 4; }

    // 1a. dlsym function pointer
    Dl_info i1 = {0}, i2 = {0};
    if (!dladdr(p_fn, &i1)) { puts("FAIL:dladdr_pfn"); return 5; }
    if (!i1.dli_fname || strcmp(i1.dli_fname, "/usr/lib/wasm32/libplug.so") != 0) {
        printf("FAIL:fname1:%s\\n", i1.dli_fname ? i1.dli_fname : "NULL"); return 6;
    }
    if (!i1.dli_sname || strcmp(i1.dli_sname, "plugin_fn") != 0) {
        printf("FAIL:sname1:%s\\n", i1.dli_sname ? i1.dli_sname : "NULL"); return 7;
    }
    if (i1.dli_saddr != p_fn || i1.dli_fbase == NULL) { puts("FAIL:saddr1"); return 8; }

    // 1b. Main executable symbol (also tests ring buffer doesn't clobber i1!)
    if (!dladdr((void *)&main_helper, &i2)) { puts("FAIL:dladdr_main"); return 9; }
    if (!i2.dli_fname || strcmp(i2.dli_fname, "/bin/test_dladdr") != 0) {
        printf("FAIL:fname2:%s\\n", i2.dli_fname ? i2.dli_fname : "NULL"); return 10;
    }
    if (!i2.dli_sname || strcmp(i2.dli_sname, "main_helper") != 0) {
        printf("FAIL:sname2:%s\\n", i2.dli_sname ? i2.dli_sname : "NULL"); return 11;
    }
    // Verify i1 strings were NOT clobbered by i2!
    if (strcmp(i1.dli_fname, "/usr/lib/wasm32/libplug.so") != 0 || strcmp(i1.dli_sname, "plugin_fn") != 0) {
        puts("FAIL:ring_clobber"); return 12;
    }

    // 1c. Internal static function inside .so -> fname matches, sname == NULL
    Dl_info i3 = {0};
    if (!dladdr(get_sfn(), &i3)) { puts("FAIL:dladdr_sfn"); return 13; }
    if (!i3.dli_fname || strcmp(i3.dli_fname, "/usr/lib/wasm32/libplug.so") != 0 || i3.dli_fbase != i1.dli_fbase || i3.dli_sname != NULL) {
        printf("FAIL:sfn:%s/%s\\n", i3.dli_fname ? i3.dli_fname : "NULL", i3.dli_sname ? i3.dli_sname : "NULL"); return 14;
    }

    // 1d. Exported data variable inside .so -> fname & sname both match
    Dl_info i4 = {0};
    void *evar = get_evar();
    if (!dladdr(evar, &i4)) { puts("FAIL:dladdr_evar"); return 15; }
    if (!i4.dli_fname || strcmp(i4.dli_fname, "/usr/lib/wasm32/libplug.so") != 0 ||
        !i4.dli_sname || strcmp(i4.dli_sname, "g_plugin_var") != 0 || i4.dli_saddr != evar) {
        printf("FAIL:evar:%s/%s\\n", i4.dli_fname ? i4.dli_fname : "NULL", i4.dli_sname ? i4.dli_sname : "NULL"); return 16;
    }

    // 1e. Static data anchor inside .so (Python/GLib pattern!) -> fname matches, sname == NULL
    Dl_info i5 = {0};
    if (!dladdr(get_svar(), &i5)) { puts("FAIL:dladdr_svar"); return 17; }
    if (!i5.dli_fname || strcmp(i5.dli_fname, "/usr/lib/wasm32/libplug.so") != 0 || i5.dli_fbase != i1.dli_fbase || i5.dli_sname != NULL) {
        puts("FAIL:svar"); return 18;
    }

    // 1f. Direct exported function pointer taken inside .so (&plugin_fn)
    Dl_info i6 = {0};
    if (!dladdr(get_efn(), &i6) || !i6.dli_sname || strcmp(i6.dli_sname, "plugin_fn") != 0) {
        puts("FAIL:efn"); return 19;
    }

    puts("DLADDR_ALL_OK");
    return 0;
}
`);
execFileSync(vmiaCc, ['-O2', '-rdynamic', dladdrC, '-ldl', '-o', path.join(rootDir, 'bin', 'test_dladdr')], { stdio: 'inherit' });

// ---- 2. Build RTLD_NEXT 3-layer chain test (libwrap1.so, libwrap2.so, test_rtld_next) ----
const wrap1C = path.join(workDir, 'libwrap1.c');
fs.writeFileSync(wrap1C, `
#define _GNU_SOURCE
#include <dlfcn.h>
int chain_val(int x) {
    int (*next_fn)(int) = (int (*)(int))dlsym(RTLD_NEXT, "chain_val");
    if (!next_fn) return -100;
    return next_fn(x) * 10;
}
`);
const wrap2C = path.join(workDir, 'libwrap2.c');
fs.writeFileSync(wrap2C, `
#define _GNU_SOURCE
#include <dlfcn.h>
int chain_val(int x) {
    // Must return NULL (no infinite recursion into self or wrap1!)
    void *after = dlsym(RTLD_NEXT, "chain_val");
    if (after != (void *)0) return -200;
    return x + 7;
}
`);
execFileSync(vmiaCc, ['-O2', '-shared', wrap1C, '-o', path.join(rootDir, 'usr', 'lib', 'wasm32', 'libwrap1.so')], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', '-shared', wrap2C, '-o', path.join(rootDir, 'usr', 'lib', 'wasm32', 'libwrap2.so')], { stdio: 'inherit' });

const rtldNextC = path.join(workDir, 'test_rtld_next.c');
fs.writeFileSync(rtldNextC, `
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>

int chain_val(int x) { return x + 1; }

int main(void) {
    if (!dlopen("libwrap1.so", RTLD_NOW | RTLD_GLOBAL)) { puts("FAIL:open1"); return 1; }
    if (!dlopen("libwrap2.so", RTLD_NOW | RTLD_GLOBAL)) { puts("FAIL:open2"); return 2; }
    // Direct call from main hits main's own chain_val(5) == 6
    int r0 = chain_val(5);
    // RTLD_NEXT from main skips main -> calls libwrap1.so -> RTLD_NEXT -> libwrap2.so -> (5+7)*10 == 120
    int (*next_fn)(int) = (int (*)(int))dlsym(RTLD_NEXT, "chain_val");
    if (!next_fn) { puts("FAIL:next_null"); return 3; }
    int r1 = next_fn(5);
    printf("RTLD_NEXT_OK:%d,%d\\n", r0, r1);
    return (r0 == 6 && r1 == 120) ? 0 : 4;
}
`);
execFileSync(vmiaCc, ['-O2', '-rdynamic', rtldNextC, '-ldl', '-o', path.join(rootDir, 'bin', 'test_rtld_next')], { stdio: 'inherit' });

// ---- 3. Build VMIAWASM v3 snapshot test (libsnap.so + static dlopen main + PIC NEEDED main) ----
const snapLibC = path.join(workDir, 'libsnap.c');
fs.writeFileSync(snapLibC, `
#include <stdio.h>
#include <unistd.h>

static int g_ctor_count = 0;
static int g_so_counter = 0;

__attribute__((constructor))
static void snap_ctor(void) { g_ctor_count++; }

static int add_ten(int v) { return v + 10; }
static int (*volatile g_fp)(int) = add_ten;

int snap_run_steps(void) {
    for (int i = 1; i <= 5; ++i) {
        g_so_counter += i;
        printf("STEP:%d:%d:%d\\n", i, g_so_counter, g_ctor_count);
        fflush(stdout);
        usleep(5000);
    }
    int fp_res = g_fp(g_so_counter);
    printf("SNAP_DONE:%d:%d:%d\\n", g_so_counter, g_ctor_count, fp_res);
    fflush(stdout);
    return (g_so_counter == 15 && g_ctor_count == 1 && fp_res == 25) ? 0 : 9;
}
`);
const snapSo = path.join(rootDir, 'usr', 'lib', 'wasm32', 'libsnap.so');
execFileSync(vmiaCc, ['-O2', '-shared', snapLibC, '-o', snapSo], { stdio: 'inherit' });

const snapDlopenMainC = path.join(workDir, 'test_snap_dlopen.c');
fs.writeFileSync(snapDlopenMainC, `
#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>
int main(void) {
    usleep(0);
    void *h = dlopen("/usr/lib/wasm32/libsnap.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) { printf("FAIL:dlopen:%s\\n", dlerror()); return 1; }
    int (*fn)(void) = (int (*)(void))dlsym(h, "snap_run_steps");
    if (!fn) { puts("FAIL:dlsym"); return 2; }
    return fn();
}
`);
execFileSync(vmiaCc, [
  '-O2', snapDlopenMainC, '-ldl',
  '-Wl,--export=printf,--export=fflush,--export=usleep,--export=stdout',
  '-o', path.join(rootDir, 'bin', 'test_snap_dlopen'),
], { stdio: 'inherit' });

const snapPicMainC = path.join(workDir, 'test_snap_pic.c');
fs.writeFileSync(snapPicMainC, `
extern int snap_run_steps(void);
int main(void) { return snap_run_steps(); }
`);
execFileSync(vmiaCc, ['-O2', snapPicMainC, snapSo, '-o', path.join(rootDir, 'bin', 'test_snap_pic')], { stdio: 'inherit' });

// Pack rootfs
const packPath = path.join(workDir, 'adv.pack');
execFileSync('python3', [packRootfs, rootDir, packPath], { stdio: 'inherit' });

const wasmBytes = fs.readFileSync(vmiaWasmPath);
const packBytes = fs.readFileSync(packPath);
const dec = new TextDecoder();

async function runSimple(label, prog, expected) {
  let out = '', err = '';
  const vm = await Vmia.load(wasmBytes, {
    stdout: c => { out += dec.decode(c, { stream: true }); },
    stderr: c => { err += dec.decode(c, { stream: true }); },
  });
  vm.image('root', packBytes);
  const code = await vm.run(['run', '--root', 'root', prog]);
  if (code !== 0 || !out.includes(expected)) {
    throw new Error(`FAIL ${label}: code=${code} out=${JSON.stringify(out)} err=${JSON.stringify(err)}`);
  }
  console.log(`PASS ${label}: ${out.trim()}`);
}

await runSimple('dladdr', '/bin/test_dladdr', 'DLADDR_ALL_OK');
await runSimple('rtld_next', '/bin/test_rtld_next', 'RTLD_NEXT_OK:6,120');

async function runSnapshotTest(label, prog, expectPic) {
  let preOut = '', preErr = '';
  let snapPromise = null;
  const vm1 = await Vmia.load(wasmBytes, {
    stdout: c => {
      preOut += dec.decode(c, { stream: true });
      if (!snapPromise && preOut.includes('STEP:2:3:1')) {
        snapPromise = vm1.snapshotNativeWasm({ exit: true });
      }
    },
    stderr: c => { preErr += dec.decode(c, { stream: true }); },
  });
  vm1.image('root', packBytes);
  const code1 = await vm1.run(['run', '--root', 'root', prog]);
  if (code1 !== 0 || !snapPromise) {
    throw new Error(`FAIL ${label} pre-snap: code=${code1} out=${JSON.stringify(preOut)} err=${JSON.stringify(preErr)}`);
  }
  const snapBytes = await snapPromise;
  const decoded = Vmia.decodeNativeWasmSnapshot(snapBytes);
  if (!decoded.dylinkMeta || decoded.dylinkMeta.libs.length !== 1 ||
      decoded.dylinkMeta.libs[0].path !== '/usr/lib/wasm32/libsnap.so') {
    throw new Error(`FAIL ${label} bad dylinkMeta: ${JSON.stringify(decoded.dylinkMeta)}`);
  }
  if (Boolean(decoded.flags & 1) !== expectPic) {
    throw new Error(`FAIL ${label} isPicMain flag mismatch: flags=${decoded.flags}`);
  }

  let postOut = '', postErr = '';
  const vm2 = await Vmia.load(wasmBytes, {
    stdout: c => { postOut += dec.decode(c, { stream: true }); },
    stderr: c => { postErr += dec.decode(c, { stream: true }); },
  });
  vm2.image('root', packBytes);
  const code2 = await vm2.restoreNativeWasm(snapBytes, 'root', prog);
  const combined = preOut + postOut;
  if (code2 !== 0 || !postOut.includes('STEP:5:15:1') ||
      !postOut.includes('SNAP_DONE:15:1:25') || postOut.includes('STEP:1:') ||
      !combined.includes('STEP:1:1:1\nSTEP:2:3:1\nSTEP:3:6:1\nSTEP:4:10:1\nSTEP:5:15:1\nSNAP_DONE:15:1:25\n')) {
    throw new Error(`FAIL ${label} restore: code=${code2} preOut=${JSON.stringify(preOut)} postOut=${JSON.stringify(postOut)} postErr=${JSON.stringify(postErr)}`);
  }
  console.log(`PASS ${label}: snap=${snapBytes.length}B, libs=${decoded.dylinkMeta.libs.length}, resumed cleanly -> SNAP_DONE:15:1:25`);
}

await runSnapshotTest('snap_v3_static_dlopen', '/bin/test_snap_dlopen', false);
await runSnapshotTest('snap_v3_pic_needed', '/bin/test_snap_pic', true);

console.log('ALL ADVANCED DYLINK & SNAPSHOT V3 TESTS PASSED (4/4)');
