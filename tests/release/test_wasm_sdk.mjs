// Copied outside the checkout by wasm_sdk.sh. Every import must resolve from the installed archive.
import assert from 'node:assert/strict';
import {readFile} from 'node:fs/promises';
import {Vmia, createRuntime, WispNetwork, connectPostCopyWs} from '@vmia/runtime';
import * as web from './site/sdk.mjs';

const [label, commit, checkout] = process.argv.slice(2);
const manifest = JSON.parse(await readFile('node_modules/@vmia/runtime/package.json', 'utf8'));
assert.equal(manifest.name, '@vmia/runtime');
assert.equal(manifest.gitHead, commit);
assert.equal(manifest.version, label.startsWith('v') ? label.slice(1) : '0.0.0-dev.' + commit.slice(0, 12));
assert.equal(typeof WispNetwork, 'function');
assert.equal(typeof connectPostCopyWs, 'function');

const image = await readFile('site/rootfs.pack');
for (const threads of [false, true]) {
  const moduleName = threads ? 'vmia-mt.wasm' : 'vmia.wasm';
  const bytes = await readFile('node_modules/@vmia/runtime/' + moduleName);
  assert.ok(!bytes.includes(checkout + '/'), moduleName + ' contains the build directory');
  const output = [];
  const vm = await createRuntime({threads, workers: 2, stdout: bytes => output.push(bytes),
    stderr: bytes => process.stderr.write(bytes)});
  assert.ok(vm instanceof Vmia);
  vm.image('root', image);
  assert.equal(await vm.run(['run', 'root', '/bin/hello']), 0);
  assert.equal(Buffer.concat(output).toString(), 'hello\n');
  const compiled = await web.compileRuntime({threads});
  const shared = WebAssembly.Module.imports(compiled).some(i => i.module === 'env' && i.name === 'memory');
  assert.equal(shared, threads);
  console.log('SDK guest passed, threads=' + threads);
}
