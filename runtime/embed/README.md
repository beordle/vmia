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

To prepare and run an OCI image, install the SDK from the repository root and run:

```sh
npm install --prefix . --no-save --no-package-lock @vmia/runtime@alpha
python3 runtime/tools/vmia_image.py build alpine:3.22 --platform linux/arm64 -o dist/alpine
python3 runtime/tools/vmia_image.py run dist/alpine uname -m
```

The image directory contains `rootfs.pack` and `image.json`. The tool reads the pack on demand and
uses the image's entrypoint, command, environment, working directory and user. Arguments after
the image directory replace its default command arguments. Use `run -t dist/alpine` for
Alpine's default interactive shell.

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

While the server does not answer, `createRuntime` and `compileRuntime` ask again for five minutes before
they reject. Pass `waiting: error => …` to show it: it is called with the error each time, and with null
once there is an answer.

The default runtime uses one thread. Use `createRuntime({threads: true, workers: 2})`
for threaded guests. Browser threads require cross-origin isolation and SharedArrayBuffer.
Use `compileRuntime({threads: true})` and `Vmia.load(module, options)` to reuse a compiled
module across instances. Create a fresh instance per run. The package includes SECURITY.md
with the trust model.

For a standalone HTML page, use the Wasm built from the same checkout as the HTML worker:

```sh
sh runtime/tools/build_wasm.sh dist/image-runtime
python3 runtime/tools/vmia_image.py export --wasm dist/image-runtime/vmia.wasm -o dist/alpine.html dist/alpine
```

Open `dist/alpine.html` to start the Alpine shell. To serve a large pack separately, pass
`--rootfs-url ./alpine/rootfs.pack` before the image directory and serve both files over HTTP
with Range support.
