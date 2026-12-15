// End-to-end native desktop vmia <-> browser/Node vmia.wasm interop test:
//   1. Runs real wasm32-vmia-musl binaries directly on native desktop `vmia` (\0asm magic):
//      - test_dladdr (dlopen + dlsym + dladdr fn/data/static)
//      - test_rtld_next (3-layer RTLD_NEXT interposition chain)
//      - Lua 5.4.7 + myext.so (dlopen + cross-.so setjmp/longjmp pcall) [if present]
//      - SQLite 3.47.2 CLI (-pthread) [if present]
//   2. Bidirectional VMIAWASM v3 live snapshot migration with loaded .so modules:
//      - Browser/Node vmia.wasm -> Native desktop `vmia restore` (static+dlopen AND PIC+NEEDED)
//      - Native desktop `vmia run --debug wasm-snap-out` -> Browser/Node vmia.wasm restore
//
// Usage: node tests/wasm/native_wasm_desktop_interop.mjs NATIVE_VMIA VMIA_WASM ADV_TEST_DIR [REAL_PKGS_ROOT]
import fs from 'node:fs';
import path from 'node:path';
import { execFileSync } from 'node:child_process';
import { Vmia } from '../../runtime/embed/js/vmia.mjs';

const [, , nativeVmia, vmiaWasmPath, advDir, realPkgsRoot, alpineAarch64Root] = process.argv;
if (!nativeVmia || !vmiaWasmPath || !advDir) {
  console.error('usage: node tests/wasm/native_wasm_desktop_interop.mjs NATIVE_VMIA VMIA_WASM ADV_TEST_DIR [REAL_PKGS_ROOT]');
  process.exit(2);
}

const advRoot = path.join(advDir, 'root');
const advPack = path.join(advDir, 'adv.pack');
const wasmBytes = fs.readFileSync(vmiaWasmPath);
const packBytes = fs.readFileSync(advPack);
const dec = new TextDecoder();

function runNative(args) {
  return execFileSync(nativeVmia, args, { encoding: 'utf8', stdio: ['ignore', 'pipe', 'pipe'] });
}

// 1. Direct native desktop execution of wasm32-vmia-musl binaries
{
  const o1 = runNative(['run', '--sandbox', 'none', '--root', advRoot, '/bin/test_dladdr']);
  if (!o1.includes('DLADDR_ALL_OK')) throw new Error(`native dladdr failed: ${o1}`);
  console.log('PASS native_desktop_dladdr');

  const o2 = runNative(['run', '--sandbox', 'none', '--root', advRoot, '/bin/test_rtld_next']);
  if (!o2.includes('RTLD_NEXT_OK:6,120')) throw new Error(`native rtld_next failed: ${o2}`);
  console.log('PASS native_desktop_rtld_next');

  if (realPkgsRoot && fs.existsSync(path.join(realPkgsRoot, 'usr', 'bin', 'lua'))) {
    const o3 = runNative([
      'run', '--sandbox', 'none', '--root', realPkgsRoot,
      '-e', 'LUA_CPATH=/usr/lib/lua/5.4/?.so',
      '/usr/bin/lua', '-e',
      'local e=require("myext"); local ok,m=pcall(e.boom); print("MAC_LUA_OK:" .. e.mul(6,7) .. ":" .. tostring(ok) .. ":" .. tostring(m))',
    ]);
    if (!o3.includes('MAC_LUA_OK:42:false:EXT_BOOM_42')) throw new Error(`native lua failed: ${o3}`);
    console.log('PASS native_desktop_lua54_myext_sjlj');
  }

  if (realPkgsRoot && fs.existsSync(path.join(realPkgsRoot, 'usr', 'bin', 'sqlite3'))) {
    const o4 = runNative([
      'run', '--sandbox', 'none', '--root', realPkgsRoot,
      '/usr/bin/sqlite3', ':memory:', 'SELECT "MAC_SQLITE_OK:" || sqlite_version() || ":" || (6*7);',
    ]);
    if (!o4.includes('MAC_SQLITE_OK:3.47.2:42')) throw new Error(`native sqlite3 failed: ${o4}`);
    console.log('PASS native_desktop_sqlite3');
  }
}

// 2. Direction A: Browser/Node vmia.wasm -> Native desktop `vmia restore`
async function testBrowserToDesktop(label, prog) {
  let preOut = '', snapPromise = null;
  const vm = await Vmia.load(wasmBytes, {
    stdout: c => {
      preOut += dec.decode(c, { stream: true });
      if (!snapPromise && preOut.includes('STEP:2:3:1')) {
        snapPromise = vm.snapshotNativeWasm({ exit: true });
      }
    },
    stderr: () => {},
  });
  vm.image('root', packBytes);
  const st = await vm.run(['run', '--root', 'root', prog]);
  if (st !== 0 || !snapPromise) throw new Error(`FAIL ${label} browser pre-snap: st=${st} out=${preOut}`);
  const snapBytes = await snapPromise;
  const snapFile = path.join(advDir, `${label}.snap`);
  fs.writeFileSync(snapFile, snapBytes);

  const postOut = runNative(['restore', '--sandbox', 'none', '--root', advRoot, snapFile]);
  const combined = preOut + postOut;
  if (!postOut.includes('STEP:5:15:1') || !postOut.includes('SNAP_DONE:15:1:25') ||
      postOut.includes('STEP:1:') ||
      !combined.includes('STEP:1:1:1\nSTEP:2:3:1\nSTEP:3:6:1\nSTEP:4:10:1\nSTEP:5:15:1\nSNAP_DONE:15:1:25\n')) {
    throw new Error(`FAIL ${label} desktop restore:\npre=${JSON.stringify(preOut)}\npost=${JSON.stringify(postOut)}`);
  }
  console.log(`PASS ${label} (browser -> native desktop): snap=${snapBytes.length}B -> SNAP_DONE:15:1:25`);
}

// 3. Direction B: Native desktop `vmia` -> Browser/Node vmia.wasm restore
async function testDesktopToBrowser(label, prog) {
  const guestSnapPath = `/${label}.snap`;
  const hostSnapFile = path.join(advRoot, `${label}.snap`);
  fs.rmSync(hostSnapFile, { force: true });
  const preOut = runNative([
    'run', '--sandbox', 'none',
    '--debug', `wasm-snap-out=${guestSnapPath}`,
    '--debug', 'wasm-snap-after=2',
    '--root', advRoot, prog,
  ]);
  if (!fs.existsSync(hostSnapFile)) throw new Error(`FAIL ${label}: desktop did not write snapshot ${hostSnapFile}`);
  const snapBytes = fs.readFileSync(hostSnapFile);

  let postOut = '', postErr = '';
  const vm = await Vmia.load(wasmBytes, {
    stdout: c => { postOut += dec.decode(c, { stream: true }); },
    stderr: c => { postErr += dec.decode(c, { stream: true }); },
  });
  vm.image('root', packBytes);
  const st = await vm.restoreNativeWasm(snapBytes, 'root', prog);
  const combined = preOut + postOut;
  if (st !== 0 || !postOut.includes('STEP:5:15:1') || !postOut.includes('SNAP_DONE:15:1:25') ||
      postOut.includes('STEP:1:') ||
      !combined.includes('STEP:1:1:1\nSTEP:2:3:1\nSTEP:3:6:1\nSTEP:4:10:1\nSTEP:5:15:1\nSNAP_DONE:15:1:25\n')) {
    throw new Error(`FAIL ${label} browser restore: st=${st}\npre=${JSON.stringify(preOut)}\npost=${JSON.stringify(postOut)}\nerr=${JSON.stringify(postErr)}`);
  }
  console.log(`PASS ${label} (native desktop -> browser): snap=${snapBytes.length}B -> SNAP_DONE:15:1:25`);
}

await testBrowserToDesktop('browser_to_mac_static_dlopen', '/bin/test_snap_dlopen');
await testBrowserToDesktop('browser_to_mac_pic_needed', '/bin/test_snap_pic');
await testDesktopToBrowser('mac_to_browser_static_dlopen', '/bin/test_snap_dlopen');
await testDesktopToBrowser('mac_to_browser_pic_needed', '/bin/test_snap_pic');

// 4. ELF /bin/sh -> execve("\0asm") + pipe hybrid test on native desktop
if (alpineAarch64Root && fs.existsSync(path.join(alpineAarch64Root, 'bin', 'busybox'))) {
  const shOut = runNative([
    'run', '--sandbox', 'none', '--root', alpineAarch64Root, '/bin/sh', '-c',
    'set -e; LUA_CPATH=/usr/lib/lua/5.4/?.so lua -e \'local e=require("myext"); print("SH_TO_LUA:" .. e.mul(6,7))\'; sqlite3 :memory: \'SELECT "SH_TO_SQLITE:" || sqlite_version() || ":" || (6*7);\'; test_rtld_next; echo "PIPE_CHECK:" $(lua -e \'print("hello wasm pipe")\' | wc -w)',
  ]);
  for (const needle of ['SH_TO_LUA:42', 'SH_TO_SQLITE:3.47.2:42', 'RTLD_NEXT_OK:6,120', 'PIPE_CHECK: 3']) {
    if (!shOut.includes(needle)) throw new Error(`FAIL elf_sh_execve_wasm missing "${needle}": ${shOut}`);
  }
  console.log('PASS native_desktop_elf_sh_execve_wasm_and_pipe');
}

console.log('ALL DESKTOP <-> BROWSER INTEROP & LIVE MIGRATION TESTS PASSED');
