// Reuse the compiled code only. Each run has a new address space and table.
import assert from 'node:assert/strict';
import {webcrypto} from 'node:crypto';
import {readFileSync} from 'node:fs';
import {Vmia, VmiaJitCache} from '../../runtime/embed/js/vmia.mjs';

const worker = await WebAssembly.compile(readFileSync(process.argv[2]));
const pack = readFileSync(process.argv[3]);
const cache = new VmiaJitCache();
const decoder = new TextDecoder();

async function run(jitCache, name = '/written', options = [], codegen = {}) {
  let out = '', err = '';
  const vm = await Vmia.load(jitCache?.worker ?? worker, {
    jitCache, ...codegen,
    stdout: bytes => { out += decoder.decode(bytes); },
    stderr: bytes => { err += decoder.decode(bytes); },
  });
  vm.image('root', pack);
  assert.equal(await vm.run(['run', ...options, 'root', name]), 0, err);
  // The guest rewrites step() to x + 2 after calling the original in a hot loop.
  const first = name === '/written' ? 5000050000 : 5000250000;
  assert.equal(out, [first, 5000150000, 5000150000, ''].join('\n'));
  return vm.jitCacheStats();
}

// Of what a run records, step() as the guest wrote it: one module of one block. Another run begins with
// the file's step(), so its replay must refuse that module, and only it.
const WRITTEN = 1;

assert.equal(await run(undefined), null);
const cold = await run(cache);
assert.ok(cold.recorded > 0 && cold.bytes > 0);
const warm = await run(cache);
assert.equal(warm.reused, cold.recorded - WRITTEN);
assert.equal(warm.blocks, cold.blocks - WRITTEN);
assert.ok(warm.bytes < cold.bytes);
assert.equal(warm.rejected, WRITTEN);
assert.equal(cold.repeatBytes, 0);
assert.equal(cold.hotBudget, 6 << 20);
assert.ok(warm.repeatBytes > 0 && warm.hotBudget > cold.hotBudget);
assert.ok(warm.hotBytes <= warm.hotBudget && warm.hotBudget <= 16 << 20);
// Same linked address, different immediate. Replaying step() would give the wrong sum.
assert.ok((await run(cache, '/written3')).rejected > 0);
assert.equal((await run(cache, '/written', ['--debug', 'aot=off'])).reused, 0);
const v1 = await run(cache, '/written', ['--cpu', 'x86-64-v1']);
assert.equal(v1.reused, 0);
assert.equal(v1.rejected, cold.recorded);
assert.equal(v1.repeatBytes, 0);
assert.equal(v1.hotBudget, cold.hotBudget);
assert.equal(v1.hotBytes, 0);
assert.equal((await run(cache)).repeatBytes, 0);
// Neither compiled L1 entries nor L2 bytecode can cross a code generation change.
for (const opts of [{jitEdgeRegisters: true}]) {
  const changed = await run(cache, '/written', [], opts);
  assert.equal(changed.reused, 0);
  assert.equal(changed.rejected, cold.recorded);
}
// Training emits private counter addresses. Only a consumed PC plan is cacheable.
await assert.rejects(Vmia.load(worker, {jitCache: cache, jitTrainEdges: true}), TypeError);
await assert.rejects(Vmia.load(worker, {jitHotEdges: [{from: '0x10', to: -1}]}), TypeError);
await assert.rejects(Vmia.load(worker, {jitHotEdges: Array(129).fill({})}), RangeError);
assert.equal(await run(undefined, '/written', [], {jitTrainEdges: true}), null);
const planned = new VmiaJitCache();
const plan = {jitHotEdges: [{from: '0x1000', to: '0x2000'}]};
const trained = await run(planned, '/written', [], plan);
assert.ok(trained.recorded > 0);
assert.equal((await run(planned, '/written', [], plan)).reused, trained.recorded - WRITTEN);
const otherPlan = {jitHotEdges: [{from: '0x1000', to: '0x2010'}]};
assert.equal((await run(planned, '/written', [], otherPlan)).rejected, trained.recorded);
assert.equal((await run(planned)).rejected, trained.recorded);
const tiny = await run(new VmiaJitCache({maxBytes: 1}));
assert.ok(tiny.skipped > 0 && !tiny.bytes);
await assert.rejects(Vmia.load(await WebAssembly.compile(readFileSync(process.argv[2])), {jitCache: cache}),
                     /different worker/);
cache.clear();
assert.ok((await run(cache)).recorded > 0);
console.log('wasm: live JIT reuse, changed code and protection changes ok');

// One slot must produce real hits in both tiers. L2 stays usable after L1 eviction.
const limited = new VmiaJitCache({maxHotModules: 1});
const one = await run(limited);
assert.equal(one.hotModules, 1);
const both = await run(limited);
assert.equal(both.l1Hits, 1);
assert.ok(both.l2Hits > 0);
assert.equal(both.l1Hits + both.l2Hits, one.recorded - WRITTEN);
const bytes = new VmiaJitCache({maxHotBytes: 1});
const only = await run(bytes);
assert.equal(only.hotBytes, 0);
assert.equal(only.hotBudget, 1);
assert.equal((await run(new VmiaJitCache({maxHotModules: 0}))).hotModules, 0);
assert.equal((await run(bytes)).l2Hits, only.recorded - WRITTEN);
assert.throws(() => new VmiaJitCache({maxHotModules: -1}), RangeError);

// Round-trip only L2. Exercise a new worker object and a different build
// (a legal empty custom section preserves behavior while changing its digest).
globalThis.crypto ??= webcrypto;
const makeKey = () => crypto.subtle.generateKey({name: 'AES-GCM', length: 256}, false, ['encrypt', 'decrypt']);
const key = await makeKey();
const wasmBytes = readFileSync(process.argv[2]);
const writer = await VmiaJitCache.create(wasmBytes);
assert.equal(await writer.seal(key), null);
const original = await run(writer);
const blob = await writer.seal(key);
assert.ok(blob.length > original.bytes);
const reader = await VmiaJitCache.create(wasmBytes);
const damaged = blob.slice();
damaged[damaged.length - 1] ^= 1;
assert.equal(await reader.open(damaged, key), false);
assert.equal(await reader.open(blob, await makeKey()), false);
assert.equal(await reader.open(blob.subarray(0, 15), key), false);
const small = await VmiaJitCache.create(wasmBytes, {maxBytes: original.bytes - 1});
assert.equal(await small.open(blob, key), false);
const other = await VmiaJitCache.create(Buffer.concat([wasmBytes, Buffer.from([0, 1, 0])]));
assert.equal(await other.open(blob, key), false);
assert.equal(await reader.open(blob, key), true);
assert.equal(await reader.open(blob, key), false);
const first = await run(reader);
assert.equal(first.l1Hits, 0);
assert.equal(first.l2Hits, original.recorded - WRITTEN);
assert.ok((await run(reader)).l1Hits > 0);
reader.clear();
assert.equal(await reader.open(blob, key), true);
assert.ok((await run(reader, '/written3')).rejected > 0);
console.log('wasm: bounded JIT tiers, authenticated L2 and promotion ok');

// A deferred entry is only a hint. The first dispatcher miss must validate
// against the new process, and a subsequent mprotect must still revoke it.
const lazy = await VmiaJitCache.create(wasmBytes, {onDemand: true, maxHotModules: 1});
assert.ok(await lazy.open(blob, key));
const deferred = await run(lazy);
assert.equal(deferred.queued, original.recorded);
assert.ok(deferred.requested > 0 && deferred.requested <= deferred.queued);
// The module of the step() that was written is asked for first and refused, then the one of the file's.
assert.equal(deferred.rejected, WRITTEN);
assert.equal(deferred.l2Hits, original.recorded - WRITTEN);
assert.equal(deferred.requested, original.recorded);
const mixed = await run(lazy);
assert.equal(mixed.l1Hits, 1);
assert.equal(mixed.queued + mixed.l1Hits, original.recorded);
lazy.clear();
assert.ok(await lazy.open(blob, key));
const changed = await run(lazy, '/written3');
assert.ok(changed.rejected > 0);
assert.equal(changed.requested, changed.rejected + changed.l2Hits);
console.log('wasm: first-use JIT replay, promotion and invalidation ok');

// BusyBox's early batches are superseded by a consolidated module. Evict
// whole batches only from the archive and revalidate the survivors.
const root = readFileSync(process.argv[4]);
const compact = await VmiaJitCache.create(wasmBytes, {onDemand: true});
async function checksum(cache) {
  let text = '';
  const vm = await Vmia.load(cache.worker, {jitCache: cache, stdout: b => { text += decoder.decode(b); }});
  vm.image('root', root);
  assert.equal(await vm.run(['run', 'root', '/bin/busybox', 'md5sum', '/bin/busybox']), 0);
  return {text, stats: vm.jitCacheStats()};
}
const before = await checksum(compact);
const full = await compact.seal(key);
const reduced = await compact.seal(key, {dropShadowed: true});
assert.ok(reduced.length < full.length);
assert.equal((await compact.seal(key)).length, full.length);
compact.clear();
assert.ok(await compact.open(reduced, key));
const after = await checksum(compact);
assert.equal(after.text, before.text);
assert.ok(after.stats.queued > 0 && after.stats.queued < before.stats.recorded);
assert.ok(after.stats.l2Hits > 0 && !after.stats.rejected);
console.log('wasm: shadowed batches omitted from the sealed archive ok');

// Same executable, a shorter path. Registration alone must not instantiate
// the batches that only the digest loop needs.
compact.clear();
assert.ok(await compact.open(full, key));
const short = await Vmia.load(compact.worker, {jitCache: compact});
short.image('root', root);
assert.equal(await short.run(['run', 'root', '/bin/busybox', 'true']), 0);
const shortStats = short.jitCacheStats();
assert.ok(shortStats.requested < shortStats.queued && shortStats.pendingBytes > 0);
console.log('wasm: unused L2 modules remain uninstantiated ok');
