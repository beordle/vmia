// The Web Worker of the page (page.mjs; refactor/39-terminals.md, section 6): fetches vmia.wasm
// and rootfs.pack beside it, and runs `vmia run -t -w /root rootfs /bin/sh -l` through the
// embedder every JavaScript host shares (vmia.mjs), with the guest's console as the terminal.
// Or, for a desktop (refactor/40-display.md), `vmia run --gui -w /root rootfs COMMAND...` with the
// page's canvas, which the worker draws on itself (desktop.mjs, screen.mjs). With `gpu`, the guest
// has a GPU (--gpu) on this worker's WebGL2 (gl.mjs; refactor/41-gpu.md).
import {Vmia} from './vmia.mjs';
import {WebGL2Gl} from './gl.mjs';
import {Desktop} from './desktop.mjs';
import {createScreen} from './screen.mjs';

// The bytes of `name`, telling the page how far it got.
async function fetchBytes(name, label) {
  const response = await fetch(new URL(name, import.meta.url));
  if (!response.ok) throw new Error(`${name}: ${response.status} ${response.statusText}`);
  const total = Number(response.headers.get('content-length')) || 0;
  if (!response.body || !total) return new Uint8Array(await response.arrayBuffer());
  const bytes = new Uint8Array(total);
  const reader = response.body.getReader();
  let done = 0, shown = -1;
  for (;;) {
    const {value, done: finished} = await reader.read();
    if (finished) break;
    if (done + value.length > total) throw new Error(`${name}: longer than its Content-Length`);
    bytes.set(value, done);
    done += value.length;
    const percent = Math.floor((100 * done) / total);
    if (percent !== shown) {
      shown = percent;
      postMessage({type: 'status', text: `Loading ${label}: ${(done / 1048576).toFixed(1)} of ${(total / 1048576).toFixed(1)} MiB`});
    }
  }
  return done === total ? bytes : bytes.subarray(0, done);
}

let vmia = null;
let desktop = null;
const early = []; // input and sizes that came before the instance started

onmessage = async ({data}) => {
  if (data.type !== 'start') {
    if (vmia) apply(data);
    else early.push(data);
    return;
  }
  try {
    const [wasm, pack] = await Promise.all([
      fetchBytes('vmia.wasm', 'vmia.wasm').then(bytes => WebAssembly.compile(bytes)),
      fetchBytes('rootfs.pack', 'the root file system'),
    ]);
    postMessage({type: 'status', text: 'Starting…'});
    const output = {
      stdout: bytes => postMessage({type: 'output', bytes}, [bytes.buffer]),
      stderr: bytes => postMessage({type: 'output', bytes}, [bytes.buffer]),
    };
    const gpu = data.gpu ? ['--gpu'] : [];
    if (data.gpu) output.gl = new WebGL2Gl();
    if (data.gui) return await startDesktop(wasm, pack, output, data, gpu);
    vmia = await Vmia.load(wasm, output);
    vmia.image('rootfs', pack);
    let size = {cols: data.cols, rows: data.rows};
    for (const message of early.splice(0)) {
      if (message.type === 'resize') size = {cols: message.cols, rows: message.rows};
      else apply(message);
    }
    const running = vmia.run(['run', ...gpu, '-w', '/root', 'rootfs', '/bin/sh', '-l'], {terminal: size});
    postMessage({type: 'ready', text: `Alpine Linux in vmia.wasm${data.isolated ? '' : ' (not cross-origin isolated)'}`});
    postMessage({type: 'exit', status: await running});
  } catch (error) {
    postMessage({type: 'error', text: `vmia: ${error.message}`});
  }
};

// The desktop: the guest's windows on the page's canvas, the page's input to them.
async function startDesktop(wasm, pack, output, data, gpu) {
  const screen = await createScreen(data.canvas, data.prefer);
  let instance = null;
  // The display's calls come while the module runs, so the desktop exists before it: it reaches
  // the instance through `instance` once Vmia.load gave it.
  const proxy = new Proxy({}, {get: (_, name) => (...args) => instance[name](...args)});
  desktop = new Desktop(screen, proxy);
  vmia = instance = await Vmia.load(wasm, {...output, display: desktop});
  vmia.image('rootfs', pack);
  for (const message of early.splice(0)) desktop.input(message);
  desktop.input({type: 'screen', width: data.width, height: data.height, ratio: data.ratio});
  vmia.screen(data.width, data.height);
  const running = vmia.run(['run', '--gui', ...gpu, '-w', '/root', 'rootfs', ...data.gui]);
  postMessage({type: 'ready', text: `Alpine Linux in vmia.wasm: ${data.gui.join(' ')} (drawn with ${screen.kind})`,
               screen: screen.kind});
  postMessage({type: 'exit', status: await running});
}

function apply(message) {
  if (desktop) return desktop.input(message);
  if (message.type === 'input') vmia.input(message.bytes);
  else if (message.type === 'resize') vmia.resize(message.cols, message.rows);
}
