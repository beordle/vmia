// The Web Worker of the page (page.mjs; refactor/39-terminals.md, section 6): fetches vmia.wasm
// and rootfs.pack beside it, and runs `vmia run -t -w /root rootfs /bin/sh -l` through the
// embedder every JavaScript host shares (vmia.mjs), with the guest's console as the terminal.
// With a Wisp relay (the page's ?wisp=wss://RELAY/; refactor/40-wisp.md), the shell runs with
// `--egress` that relay, over the browser's WebSocket, and ?dns=RULES as its --dns; without one
// nothing leaves the page.
import {Vmia} from './vmia.mjs';
import {WispNetwork} from './wisp/client.mjs';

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
    vmia = await Vmia.load(wasm, {
      stdout: bytes => postMessage({type: 'output', bytes}, [bytes.buffer]),
      stderr: bytes => postMessage({type: 'output', bytes}, [bytes.buffer]),
      network: data.wisp ? new WispNetwork() : undefined,
    });
    vmia.image('rootfs', pack);
    let size = {cols: data.cols, rows: data.rows};
    for (const message of early.splice(0)) {
      if (message.type === 'resize') size = {cols: message.cols, rows: message.rows};
      else apply(message);
    }
    const egress = data.wisp ? ['--egress', data.wisp, ...(data.dns ? ['--dns', data.dns] : [])] : [];
    const running = vmia.run(['run', ...egress, '-w', '/root', 'rootfs', '/bin/sh', '-l'], {terminal: size});
    const network = data.wisp ? `, network through ${new URL(data.wisp).host}` : ', no network';
    postMessage({type: 'ready', text: `Alpine Linux in vmia.wasm${network}${data.isolated ? '' : ' (not cross-origin isolated)'}`});
    postMessage({type: 'exit', status: await running});
  } catch (error) {
    postMessage({type: 'error', text: `vmia: ${error.message}`});
  }
};

function apply(message) {
  if (message.type === 'input') vmia.input(message.bytes);
  else if (message.type === 'resize') vmia.resize(message.cols, message.rows);
}
