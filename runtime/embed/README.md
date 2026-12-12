# @vmia/runtime

Run a trusted Linux ELF program in Node.js 22+ or a browser. The package includes both
WebAssembly runtimes, JavaScript bindings, worker modules and the Wisp client.
Supply your own trusted ELFROOT filesystem pack with a guest executable.

## Node.js

Install the alpha with `npm install @vmia/runtime@alpha`. For an offline build, use
`npm install ./vmia-runtime.tar.gz` with the SDK archive. Save this example as `hello.mjs`.

```js
import {readFile} from 'node:fs/promises';
import {createRuntime} from '@vmia/runtime';

const vm = await createRuntime({
  stdout: bytes => process.stdout.write(bytes),
  stderr: bytes => process.stderr.write(bytes),
});
vm.image('root', await readFile('rootfs.pack'));
process.exitCode = await vm.run(['run', 'root', '/bin/busybox', 'echo', 'hello']);
```

## Browser

Copy the installed package to a static directory such as `/vmia/`, keeping relative paths
intact. Serve modules as JavaScript and Wasm as `application/wasm`. In a module script or worker:

```js
import {createRuntime} from '/vmia/sdk.mjs';

const output = new TextDecoder();
const vm = await createRuntime({stdout: bytes => console.log(output.decode(bytes))});
const pack = await fetch('/rootfs.pack');
if (!pack.ok) throw new Error(pack.statusText);
vm.image('root', new Uint8Array(await pack.arrayBuffer()));
await vm.run(['run', 'root', '/bin/busybox', 'echo', 'hello']);
```

The default runtime uses one thread. Use `createRuntime({threads: true, workers: 2})`
for threaded guests. Browser threads require cross-origin isolation and SharedArrayBuffer.
Use `compileRuntime({threads: true})` and `Vmia.load(module, options)` to reuse a compiled
module across instances. Create a fresh instance per run. The package includes SECURITY.md
with the trust model.
