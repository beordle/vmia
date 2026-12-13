// The same resident ELFROOT pack must have the same snapshot identity through the
// synchronous host, Web Crypto and portable fallback. A changed payload must not match.
import assert from 'node:assert/strict';
import {createHash} from 'node:crypto';
import {readFileSync} from 'node:fs';
import {Vmia, VmiaJitCache} from '../../runtime/embed/js/vmia.mjs';

const wasm = await WebAssembly.compile(readFileSync(process.argv[2]));
const pack = readFileSync(process.argv[3]);
const expected = createHash('sha256').update(pack).digest('hex');
const decoder = new TextDecoder();
let snapshot, out = '';
// The early return after capture must leave the cache unpublished.
const cache = new VmiaJitCache();
const vm = await Vmia.load(wasm, {jitCache: cache, stdout: b => { out += decoder.decode(b); }});
const input = Buffer.from(pack);
vm.image('root', input);
input.fill(0); // Only the copy registered with the worker describes the mounted file system.
const script = 'echo ready; i=0; while [ $i -lt 1000 ]; do i=$((i+1)); done; echo done';
assert.equal(await vm.run(['run', 'root', '/bin/busybox', 'sh', '-c', script], {
  onStep() {
    if (!out.includes('ready')) return false;
    snapshot = vm.snapshot();
    return true;
  },
}), 0);
assert.ok(snapshot && Buffer.from(snapshot).includes(expected), 'missing or incorrect pack SHA-256');

async function restore(bytes, match, jitCache) {
  let output = '', errors = '';
  const r = await Vmia.load(wasm, {
    jitCache,
    stdout: b => { output += decoder.decode(b); },
    stderr: b => { errors += decoder.decode(b); },
  });
  await r.imageFrom('root', [bytes.subarray(0, 100), bytes.subarray(100)], bytes.length);
  r.snapshotSource(snapshot.length, (off, len, dst) => {
    dst.set(snapshot.subarray(Number(off), Number(off) + len));
    return 0;
  });
  const result = await r.run(['restore', '--root', 'root', 'test.snap']);
  if (match) {
    assert.equal(result, 0, errors);
    assert.match(output, /done/);
    return r.jitCacheStats();
  } else {
    assert.notEqual(result, 0);
    assert.match(errors, /another .* file system/, errors);
  }
}
// Exercise Web Crypto without Node's synchronous hook. The worker must hash the
// registered pack again in the new instance, not reuse the digest from the snapshot.
const builtin = process.getBuiltinModule;
try {
  if (builtin) process.getBuiltinModule = undefined;
  await restore(pack, true);
} finally {
  if (builtin) process.getBuiltinModule = builtin;
}
// Restore twice into independent workers. Snapshot identity is still verified before reuse.
const cold = await restore(pack, true, cache);
const warm = await restore(pack, true, cache);
assert.ok(cold.recorded > 0 && warm.reused > 0);
const changed = Buffer.from(pack);
changed[changed.length - 1] ^= 1;
await restore(changed, false, cache);
console.log('wasm: resident pack snapshot identity ok');
