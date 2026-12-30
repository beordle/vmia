// Profile and replay the same snapshot. A second snapshot changes one
// window at the same address, so only its unchanged neighbour can load.
import assert from 'node:assert/strict';
import {mkdirSync, mkdtempSync, readFileSync, readdirSync, rmSync, writeFileSync} from 'node:fs';
import {execFileSync} from 'node:child_process';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {fileURLToPath} from 'node:url';
import {Vmia, VmiaJitCache} from '../../runtime/embed/js/vmia.mjs';

const wasm = await WebAssembly.compile(readFileSync(process.argv[2]));
const pack = readFileSync(process.argv[3]);
async function capture(args) {
  let snapshot, text = '';
  const vm = await Vmia.load(wasm, {stderr: b => process.stderr.write(b), stdout: b => { text += Buffer.from(b); }});
  vm.image('root', pack);
  assert.equal(await vm.run(['run', '--debug', 'aot-profile', 'root', '/large', ...args], {
    onStep() {
      if (!text.includes('ready')) return false;
      snapshot = vm.snapshot();
      return true;
    },
  }), 0);
  assert.ok(snapshot);
  return {snapshot, start: parseInt(text.match(/ready ([0-9a-f]+)/)[1], 16)};
}

async function restore({snapshot}, expected, images = [], profile = 'aot-profile', jitCache) {
  let out = '', loaded = 0;
  const vm = await Vmia.load(wasm, {
    jitCache, stderr: b => process.stderr.write(b), stdout: b => { out += Buffer.from(b); },
  });
  vm.image('root', pack);
  for (const image of images) {
    assert.ok(vm.aot(image.index, name => {
      ++loaded;
      return image.modules.find(m => m.name === name).bytes;
    }) >= 0);
  }
  vm.snapshotSource(snapshot.length, (off, n, dst) => {
    dst.set(snapshot.subarray(Number(off), Number(off) + n));
    return 0;
  });
  assert.equal(await vm.run(['restore', '--debug', profile, '--root', 'root', 'test.snap']), 0);
  assert.match(out, new RegExp('sum ' + expected));
  return {vm, loaded};
}

const original = await capture([]);
const {vm} = await restore(original, 600000);
const builder = await Vmia.load(wasm);
const images = [];
const windows = [];
for (let req; (req = vm.aotPending(1));) {
  const start = parseInt(req.region.split(' ')[4], 16);
  const offset = start - original.start;
  if (offset < 0 || offset >= (17 << 20)) continue;
  windows.push([offset, req.bytes.length]);
  images.push(builder.aotBuild(req));
}
assert.deepEqual(windows.sort((a, b) => a[0] - b[0]), [[0, 4 << 20], [16 << 20, 1 << 20]]);
assert.equal((await restore(original, 600000, images)).loaded, 2);
// Training keeps the live compiler enabled and records the selected entries.
const hot = (await restore(original, 600000, [], 'aot-profile-hot')).vm;
assert.ok(hot.aotCounts().modules > 0);
for (const [offset] of windows)
  assert.ok(hot.aotProfile().includes(' ' + (original.start + offset).toString(16) + ' '));
// The CLI must export actual region bytes, not just a list of offsets.
const dir = mkdtempSync(join(tmpdir(), 'vmia-regions-'));
try {
  const snap = join(dir, 'test.snap'), profile = join(dir, 'profile');
  writeFileSync(snap, original.snapshot);
  const node = fileURLToPath(new URL('../../runtime/embed/js/node.mjs', import.meta.url));
  execFileSync(process.execPath, [node, '--wasm', process.argv[2], '--image', 'root=' + process.argv[3],
    '--snapshot', snap, '--aot-profile', profile, '--aot-regions', join(dir, 'regions'),
    'restore', '--debug', 'aot-profile-hot', '--root', 'root', snap]);
  const lines = readFileSync(profile, 'utf8').split('\n');
  for (const [offset, size] of windows) {
    const start = (original.start + offset).toString(16);
    const key = lines.find(l => l.startsWith('region ') && l.split(' ')[4] === start);
    assert.ok(key);
    const bytes = readFileSync(join(dir, 'regions', key.split(' ')[1]));
    assert.equal(bytes.length, size);
    assert.equal(bytes[offset ? size - 4096 + 2 : 2], offset ? 2 : 1);
  }
  // What a page hands over (aotTraining) is the same, takes no work from the live translators, and
  // makes the image its site ships: every window's code comes from it, and nothing is made again.
  const trained = (await restore(original, 600000, [], 'aot-profile-hot')).vm;
  const {profile: heat, regions} = await trained.aotTraining();
  for (const [offset, size] of windows) {
    const start = (original.start + offset).toString(16);
    const key = heat.split('\n').find(l => l.startsWith('region ') && l.split(' ')[4] === start);
    assert.equal(regions.get(key.split(' ')[1])?.length, size);
  }
  const training = join(dir, 'training'), site = join(dir, 'site');
  mkdirSync(training), mkdirSync(site);
  writeFileSync(join(training, 'profile'), heat);
  for (const [digest, bytes] of regions) writeFileSync(join(training, digest), bytes);
  const tool = fileURLToPath(new URL('../../runtime/tools/aot_page_image.sh', import.meta.url));
  execFileSync('sh', [tool, site, training], {stdio: ['ignore', 'ignore', 'inherit']});
  const manifest = JSON.parse(readFileSync(join(site, 'rootfs.aot.json'), 'utf8'));
  assert.ok(manifest);
  const made = new Set();
  const shipped = {index: readFileSync(join(site, 'rootfs.aot')), modules: {
    find: test => {
      const name = readdirSync(join(site, 'rootfs.aot.d')).map(f => f.replace(/\.wasm$/, '')).find(n => test({name: n}));
      made.add(name);
      return {bytes: readFileSync(join(site, 'rootfs.aot.d', `${name}.wasm`))};
    }}};
  const page = await restore(original, 600000, [shipped]);
  assert.ok(made.size > 0);
  assert.ok(page.vm.aotCounts().aot > 100 * page.vm.aotCounts().interpreted, JSON.stringify(page.vm.aotCounts(), (k, v) => typeof v === 'bigint' ? Number(v) : v));
} finally {
  rmSync(dir, {recursive: true, force: true});
}
// Loading an offline index still excludes replay of the live JIT archive.
const cache = new VmiaJitCache();
const seed = await restore(original, 600000, [], 'aot=stats', cache);
assert.ok(seed.vm.jitCacheStats().recorded > 0);
const mixed = await restore(original, 600000, images, 'aot=stats', cache);
assert.equal(mixed.loaded, 2);
assert.equal(mixed.vm.jitCacheStats().reused, 0);
const changed = await capture(['change']);
assert.equal(changed.start, original.start);
assert.equal((await restore(changed, 800000, images)).loaded, 1);
console.log('wasm: sparse restored AOT windows and changed code ok');
