// End-to-end Alpine hybrid Overlay repository test for wasm32-vmia-musl:
//   1. Generates RSA-2048 signing keypair via runtime/tools/vmia_mkapk.py keygen.
//   2. Builds a native wasm32 shared library (/usr/lib/wasm32/libcalc_apk.so) and
//      dynamically linked executable (/usr/bin/calc-app) with dylink.0 NEEDED.
//   3. Packs signed Alpine v2 .apk archives (PAX APK-TOOLS.checksum.SHA1 + RSA)
//      and dual-arch (x86_64 + aarch64) signed APKINDEX.tar.gz via vmia_mkapk.py.
//   4. Boots unmodified Alpine 3.21.3 /bin/sh inside vmia.wasm and verifies:
//      - `apk verify` passes on valid .apk and rejects a tampered .apk
//      - `apk add --no-network calc-app` (NO --allow-untrusted) verifies RSA signature,
//        auto-resolves `wasm32-so:libcalc_apk.so` -> installs `libcalc-wasm` + `calc-app`
//        with 0 warnings and 0 errors
//      - ELF `/bin/sh` runs `calc-app 21` -> `CALC_APK_OK:142`
//      - `apk del --no-network calc-app` cleanly removes both packages
//
// Usage: node tests/wasm/native_wasm_apk_overlay.mjs VMIA_WASM MUSL_SDK_DIR ALPINE_TAR_GZ WORK_DIR
import fs from 'node:fs';
import path from 'node:path';
import { execFileSync } from 'node:child_process';
import { Vmia } from '../../runtime/embed/js/vmia.mjs';

const [, , vmiaWasmPath, sdkDir, alpineTarGz, workDir] = process.argv;
if (!vmiaWasmPath || !sdkDir || !alpineTarGz || !workDir) {
  console.error('usage: node tests/wasm/native_wasm_apk_overlay.mjs VMIA_WASM MUSL_SDK_DIR ALPINE_TAR_GZ WORK_DIR');
  process.exit(2);
}

const repoRoot = path.resolve(path.dirname(new URL(import.meta.url).pathname), '..', '..');
const mkapk = path.join(repoRoot, 'runtime', 'tools', 'vmia_mkapk.py');
const packRootfs = path.join(repoRoot, 'runtime', 'tools', 'pack_rootfs.py');
const vmiaCc = path.join(sdkDir, 'bin', 'wasm32-vmia-musl-cc');

fs.rmSync(workDir, { recursive: true, force: true });
fs.mkdirSync(workDir, { recursive: true });

// 1. Keygen
const keysDir = path.join(workDir, 'keys');
execFileSync('python3', [mkapk, 'keygen', '--out-dir', keysDir, '--name', 'vmia.rsa'], { stdio: 'inherit' });
const privKey = path.join(keysDir, 'vmia.rsa');
const pubKey = path.join(keysDir, 'vmia.rsa.pub');

// 2. Compile native wasm32 shared lib + dynamically linked executable
const stageLib = path.join(workDir, 'stage', 'libcalc');
const stageApp = path.join(workDir, 'stage', 'calcapp');
fs.mkdirSync(path.join(stageLib, 'usr', 'lib', 'wasm32'), { recursive: true });
fs.mkdirSync(path.join(stageApp, 'usr', 'bin'), { recursive: true });

const libC = path.join(workDir, 'libcalc.c');
fs.writeFileSync(libC, `
int calc_formula(int x) { return x * 2 + 100; }
`);
const appC = path.join(workDir, 'calcapp.c');
fs.writeFileSync(appC, `
#include <stdio.h>
#include <stdlib.h>
extern int calc_formula(int x);
int main(int argc, char **argv) {
    int x = argc > 1 ? atoi(argv[1]) : 0;
    printf("CALC_APK_OK:%d\\n", calc_formula(x));
    return 0;
}
`);

const libSo = path.join(stageLib, 'usr', 'lib', 'wasm32', 'libcalc_apk.so');
const appBin = path.join(stageApp, 'usr', 'bin', 'calc-app');
execFileSync(vmiaCc, ['-O2', '-shared', libC, '-o', libSo], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', appC, libSo, '-o', appBin], { stdio: 'inherit' });
fs.chmodSync(appBin, 0o755);

// 3. Pack .apk files & build dual-arch signed APKINDEX.tar.gz
const repoDir = path.join(workDir, 'repo');
fs.mkdirSync(repoDir, { recursive: true });

const libPackOut = execFileSync('python3', [
  mkapk, 'pack',
  '--root', stageLib,
  '--out', path.join(repoDir, 'libcalc-wasm-1.0-r0.apk'),
  '--name', 'libcalc-wasm',
  '--ver', '1.0-r0',
  '--key', privKey,
], { encoding: 'utf8' });
console.log(libPackOut.trim());
if (!libPackOut.includes("provides=['wasm32-so:libcalc_apk.so']")) {
  throw new Error(`expected auto-detected provides in libcalc-wasm: ${libPackOut}`);
}

const appPackOut = execFileSync('python3', [
  mkapk, 'pack',
  '--root', stageApp,
  '--out', path.join(repoDir, 'calc-app-1.0-r0.apk'),
  '--name', 'calc-app',
  '--ver', '1.0-r0',
  '--key', privKey,
], { encoding: 'utf8' });
console.log(appPackOut.trim());
if (!appPackOut.includes("depends=['wasm32-so:libcalc_apk.so']")) {
  throw new Error(`expected auto-detected dylink.0 NEEDED depends in calc-app: ${appPackOut}`);
}

execFileSync('python3', [
  mkapk, 'index',
  '--repo', repoDir,
  '--arches', 'x86_64,aarch64',
  '--key', privKey,
], { stdio: 'inherit' });

for (const arch of ['x86_64', 'aarch64']) {
  const idx = path.join(repoDir, arch, 'APKINDEX.tar.gz');
  if (!fs.existsSync(idx) || fs.statSync(idx).size < 100) {
    throw new Error(`missing or empty dual-arch index: ${idx}`);
  }
}

// Create a tampered copy to verify RSA signature enforcement
const tamperedApk = path.join(workDir, 'tampered.apk');
const origBytes = Buffer.from(fs.readFileSync(path.join(repoDir, 'calc-app-1.0-r0.apk')));
origBytes[origBytes.length - 10] ^= 0xff;
fs.writeFileSync(tamperedApk, origBytes);

// 4. Prepare Alpine minirootfs with our public key + local overlay repo
const alpineDir = path.join(workDir, 'alpine');
fs.mkdirSync(alpineDir, { recursive: true });
if (fs.statSync(alpineTarGz).isDirectory()) {
  fs.cpSync(alpineTarGz, alpineDir, { recursive: true, verbatimSymlinks: true });
} else {
  execFileSync('tar', ['-xzf', alpineTarGz, '-C', alpineDir], { stdio: 'inherit' });
}
fs.copyFileSync(pubKey, path.join(alpineDir, 'etc', 'apk', 'keys', 'vmia.rsa.pub'));
fs.writeFileSync(path.join(alpineDir, 'etc', 'apk', 'repositories'), '/var/cache/vmia-repo\n');
fs.cpSync(repoDir, path.join(alpineDir, 'var', 'cache', 'vmia-repo'), { recursive: true });
fs.copyFileSync(tamperedApk, path.join(alpineDir, 'tmp', 'tampered.apk'));

const packPath = path.join(workDir, 'alpine_overlay.pack');
execFileSync('python3', [packRootfs, alpineDir, packPath], { stdio: 'inherit' });

// 5. Run real unmodified Alpine `apk` inside vmia.wasm
const wasmBytes = fs.readFileSync(vmiaWasmPath);
const packBytes = fs.readFileSync(packPath);

const dec = new TextDecoder();

async function runSh(script) {
  let out = '';
  let err = '';
  const vm = await Vmia.load(wasmBytes, {
    stdout: (c) => { out += dec.decode(c, { stream: true }); },
    stderr: (c) => { err += dec.decode(c, { stream: true }); },
  });
  vm.image('root', packBytes);
  const code = await vm.run(['run', '--root', 'root', '/bin/sh', '-c', script]);
  return { code, out, err };
}

const script = `
set -e
# Materialize /etc/apk and /lib/apk/db in the pack's writable memfs upper layer so
# apk's openat(root_fd, "etc/apk/world.new", O_CREAT) persists /etc/apk/world & /lib/apk/db/installed.
touch /etc/apk/.init /lib/apk/db/.init
apk verify -v /var/cache/vmia-repo/noarch/calc-app-1.0-r0.apk
if apk verify /tmp/tampered.apk >/dev/null 2>&1; then
  echo "TAMPER_SHOULD_FAIL"
  exit 1
else
  echo "TAMPER_REJECTED_OK"
fi
apk add --no-network calc-app
apk info -v | grep -E '^(libcalc-wasm|calc-app)-' | sort
calc-app 21
apk del --no-network calc-app
test ! -e /usr/bin/calc-app
test ! -e /usr/lib/wasm32/libcalc_apk.so
echo "APK_DEL_CLEAN_OK"
`;

const res = await runSh(script);
console.log(res.out);
if (res.err) console.error('STDERR:', res.err);

// apk itself goes on, with status 0, when a package's script or trigger fails.
if (/^ERROR:/m.test(res.err)) throw new Error('apk reported an error');
if (res.code !== 0) {
  throw new Error(`Alpine apk overlay test exited with code ${res.code}`);
}
if (res.out.includes('WARNING:') || res.err.includes('WARNING:')) {
  throw new Error(`Unexpected apk warning:\nOUT: ${res.out}\nERR: ${res.err}`);
}
for (const needle of [
  '0 - OK',
  'TAMPER_REJECTED_OK',
  'Installing libcalc-wasm (1.0-r0)',
  'Installing calc-app (1.0-r0)',
  'libcalc-wasm-1.0-r0',
  'calc-app-1.0-r0',
  'CALC_APK_OK:142',
  'APK_DEL_CLEAN_OK',
]) {
  if (!res.out.includes(needle)) {
    throw new Error(`Missing expected output "${needle}":\n${res.out}`);
  }
}

console.log('ALL ALPINE APK OVERLAY TESTS PASSED (6/6)');
