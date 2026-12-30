// The Web Worker of the page (page.mjs; refactor/39-terminals.md, section 6): fetches vmia.wasm
// and rootfs.pack beside it, and runs `vmia run -t -w /root rootfs /bin/sh -l` through the
// embedder every JavaScript host shares (vmia.mjs), with the guest's console as the terminal.
// Or, for a desktop (refactor/40-display.md), `vmia run --gui -w /root rootfs COMMAND...` with the
// page's canvas, which the worker draws on itself (desktop.mjs, screen.mjs). With `gpu`, the guest
// has a GPU (--gpu) on this worker's WebGL2 (gl.mjs; refactor/41-gpu.md).
//
// With a Wisp relay (the page's ?wisp=wss://RELAY/; refactor/40-wisp.md), the shell runs with
// `--egress` that relay, over the browser's WebSocket, and ?dns=RULES as its --dns; without one
// nothing leaves the page.
//
// Code made ahead of time (refactor/39-aot.md, section 10): the image shipped beside the pack
// (rootfs.aot, its modules in rootfs.aot.d/), whose modules are fetched and compiled, never on the
// page's main thread, once the pack is in and while the shell already runs, and kept (store.mjs) so
// that the next visit neither fetches nor translates them again; the images the page made before of what ran here; and what
// the interpreter runs now that none of them has, which another worker (translator.mjs) translates
// a region at a time, and which this instance takes as soon as it comes back. The page's query
// `?aot=off` runs everything in the interpreter (`--debug aot=off`), to compare; `?preload=off` takes
// the images but compiles a module only when a block of it is about to run (vmia.mjs, aot), not all
// of them as soon as the shell starts; `?translate=off` starts no translator.
//
// The modules come by import(), not by static imports: a module that cannot load (a file the site
// lacks, a syntax error) is then told to the page ('fatal'), which a static import's failure is not
// in every browser (Firefox fires no error at the Worker, and the page would say it was starting for
// ever). What the page sends meanwhile waits in `beforeLoaded` and is handled once the handler is there.
const beforeLoaded = [];
onmessage = ({data}) => beforeLoaded.push(data);
const [
  {Vmia, AotTier2Scheduler, compileRuntime, connectPostCopyWs, WispNetwork},
  {AotStore},
  {AppInstaller},
  {WebGL2Gl},
  {WebGPUGl},
  {WebGPUVk},
  {Desktop},
  {createScreen, SCREENS},
] = await Promise.all([
  import('./sdk.mjs'),
  import('./store.mjs'),
  import('./installer.mjs'),
  import('./gl.mjs'),
  import('./webgpu_gl.mjs'),
  import('./webgpu_vk.mjs'),
  import('./desktop.mjs'),
  import('./screen.mjs'),
]).catch(error => {
  postMessage({type: 'fatal', text: `the worker failed to start: ${error.message}`});
  throw error;
});
// From here an error the worker throws is not its failure to start (page.mjs, workerFailed).
postMessage({type: 'started'});

const TRANSLATE_EVERY_MS = 1000; // how often the interpreter's new blocks go to the translator
// Parallel AOT translator worker pool: 2-3 workers on multi-core hosts cut cold-start translation
// latency by 2-3x while leaving remaining cores for vmia-mt.wasm guest compute. Each worker is
// lazily spawned and terminates independently after TRANSLATOR_IDLE_MS to return memory to the browser.
const TRANSLATOR_POOL_SIZE = Math.min(3, Math.max(1, (navigator.hardwareConcurrency || 4) >= 8 ? 3
  : (navigator.hardwareConcurrency || 4) >= 4 ? 2 : 1));
// How long the translator worker stays without a request before it ends. A wasm memory never
// shrinks while its module lives, and the translator's instance grows with what it translated: a
// worker that ends gives the browser all of it back, and the next request starts another (the
// compiled vmia.wasm is shared; its instance is made again in a few milliseconds).
const TRANSLATOR_IDLE_MS = 10000;
const TRANSLATOR_MAX_REQS = 16; // also recycle under continuous load so its wasm memory cannot grow unboundedly

// Where the page's root file system is: rootfs.pack, or compressed where the site has it so and says
// how long it is unpacked (site.json's packed; tools/build_web.sh) and the browser can unpack it. Not
// for another root (rootfsUrl), nor for one read by ranges (lazyRoot), which need the pack's own bytes.
async function rootPack(data, label) {
  const packed = data.rootfsUrl ? null : data.packed;
  if (packed?.url && packed.size > 0 && typeof DecompressionStream === 'function') {
    const root = await fetchPack(packed.url, label, packed.size).catch(error => {
      console.warn(`vmia: ${error.message}: taking rootfs.pack instead`);
      return null;
    });
    if (root) return root;
  }
  return fetchPack(data.rootfsUrl || 'rootfs.pack', label);
}

// The same in one piece of JavaScript's, for an instance that may be made twice (loadSnapshot).
async function rootPackBytes(data) {
  const root = await rootPack(data, 'the root file system');
  if (root.size === null) return root.bytes;
  const bytes = new Uint8Array(root.size);
  let at = 0;
  for await (const chunk of root.chunks) {
    if (at + chunk.length > bytes.length) throw new Error(`the root file system is longer than ${root.size} bytes`);
    bytes.set(chunk, at);
    at += chunk.length;
  }
  if (at !== bytes.length) throw new Error(`the root file system ended after ${at} of ${root.size} bytes`);
  return bytes;
}

// The root file system, read as it comes from the start (so the download never waits for
// vmia.wasm) and given to the instance chunk by chunk once it is there (Vmia.imageFrom): no copy
// of the whole pack is made in JavaScript, where it would wait for the collector, the worker being
// idle, as long as the shell runs. {size, chunks}: size null where the server gives no
// Content-Length, and then the bytes instead. With `unpacked`, the file is gzip's and that long
// unpacked: the browser unpacks it as it comes.
async function fetchPack(name, label, unpacked = 0) {
  const response = await fetch(new URL(name, import.meta.url));
  if (!response.ok) throw new Error(`${name}: ${response.status} ${response.statusText}`);
  const size = unpacked || Number(response.headers.get('content-length')) || 0;
  if (!response.body || !size) return {size: null, bytes: new Uint8Array(await response.arrayBuffer())};
  const reader = (unpacked ? response.body.pipeThrough(new DecompressionStream('gzip')) : response.body).getReader();
  const queue = [];
  let ended = false, failed = null, wake = null, came = 0, shown = -1;
  (async () => {
    try {
      for (;;) {
        const {value, done} = await reader.read();
        if (done) break;
        queue.push(value);
        came += value.length;
        const percent = Math.floor((100 * Math.min(came, size)) / size);
        if (percent !== shown) {
          shown = percent;
          postMessage({type: 'status', text: `Loading ${label}: ${(came / 1048576).toFixed(1)} of ${(size / 1048576).toFixed(1)} MiB`});
        }
        wake?.();
      }
    } catch (error) {
      failed = error;
    }
    ended = true;
    wake?.();
  })();
  const chunks = {async *[Symbol.asyncIterator]() {
    for (;;) {
      while (queue.length) yield queue.shift();
      if (failed) throw failed;
      if (ended) return;
      await new Promise(resolve => wake = resolve);
      wake = null;
    }
  }};
  return {size, chunks};
}

// The JSON of `name`, or null when the server has none.
async function fetchJson(name) {
  const response = await fetch(new URL(name, import.meta.url));
  return response.ok ? response.json() : null;
}

// A step of the start, for the page's trail (page.mjs): `replace` takes the place of the last
// `running:` step.
const trail = (text, replace = false) => postMessage({type: 'trail', text, replace});

// What happened to the code made ahead of time, for the page (and the test, tests/web).
const aot = {
  enabled: true,
  shipped: 0, // modules of the shipped image
  modules: {fromStore: 0, fetched: 0, failed: 0}, // modules compiled, of both kinds of image
  made: {loaded: 0, built: 0, blocks: 0, failed: 0, translateMs: 0},
  pending: false, // a request is with the translator
  startMs: 0, // from the worker's start to the shell's start
  taken: false, // every module that is compiled ahead of its use is: in the background, the shell running
  takeMs: 0, // from vmia.wasm's instance to that
  counts: null, // Vmia.aotCounts
};

// A module's bytes compiled: as they stream where the browser can (a Response or a Blob, whose bytes
// then never come into JavaScript, to wait there for the collector as long as the shell runs), else
// from their bytes.
async function compileFrom(source) {
  if (source instanceof Blob) source = new Response(source, {headers: {'content-type': 'application/wasm'}});
  if (!(source instanceof Response)) return WebAssembly.compile(source);
  if (WebAssembly.compileStreaming) {
    const streamed = await WebAssembly.compileStreaming(source.clone()).catch(() => null);
    if (streamed) return streamed;
  }
  return WebAssembly.compile(await source.arrayBuffer());
}

// Subresource Integrity's form of a hex SHA-256: the browser checks what it fetched against it.
const integrity = digest => `sha256-${btoa(String.fromCharCode(...digest.match(/../g).map(h => parseInt(h, 16))))}`;

// The module named `name` (its SHA-256), compiled: from the store, or else fetched from `url` (the
// browser checking its digest) and kept, as a Blob (store.mjs). One promise a name.
function moduleLoader(store, url, onUse = null) {
  const loading = new Map();
  const load = async name => {
    const kept = await store?.module(name).catch(() => undefined);
    if (kept) {
      ++aot.modules.fromStore;
      trail(`module ${name.slice(0, 8)} from the store (${kept.module instanceof WebAssembly.Module ? 'compiled' : 'bytes'})`);
      const module = kept.module instanceof WebAssembly.Module ? kept.module : await compileFrom(kept.bytes);
      trail(`module ${name.slice(0, 8)} compiled`);
      return module;
    }
    trail(`module ${name.slice(0, 8)} fetched`);
    const response = await fetch(url(name), {integrity: integrity(name)});
    if (!response.ok) throw new Error(`${name}: ${response.status}`);
    const [module, blob] = await Promise.all([compileFrom(response.clone()), response.blob()]);
    trail(`module ${name.slice(0, 8)} compiled (${blob.size} bytes)`);
    ++aot.modules.fetched;
    store?.putModule(name, blob, module).catch(() => {});
    return module;
  };
  const compiled = new Map(); // what came: given as it is, so that the instance takes it at once
  return (name, preload = false) => {
    if (!preload) onUse?.(name);
    if (compiled.has(name)) return compiled.get(name);
    if (!loading.has(name)) loading.set(name, load(name).then(module => {
      compiled.set(name, module);
      return module;
    }, error => {
      ++aot.modules.failed;
      throw error;
    }));
    return loading.get(name);
  };
}

let vmia = null;
let desktop = null;
let screen = null; // the desktop's screen (screen.mjs), whichever kind draws now
let appInstaller = null;
let currentAppKey = null;
const early = []; // input and sizes that came before the instance started

// A screen that can be lost (screen.mjs, `lost`: WebGPU's device, WebGL2's context) is followed:
// once it is, at whatever time, the desktop draws on the next kind of `prefer` below the lost one
// (WebGPU, then WebGL2, then 2D), on a new canvas the page gives (its context stays with the old one): `need-canvas` to the
// page, `canvas` back. The page is told the kind that draws now (`drawn-with`). A guest's GPU
// (output.gl, output.vk) made on the lost device is not made again (refactor/40-display.md, section 4).
let canvasWanted = null;
function follow(lost, prefer) {
  lost.lost?.then(async ({message}) => {
    if (screen !== lost) return;
    console.warn(`vmia: screen: ${message}`);
    trail(`screen: ${message}`);
    screen = null;
    desktop.replaceScreen(null);
    // Down the list only (WebGPU, WebGL2, 2D): what ?screen= put first is not taken up again.
    const rest = prefer.filter(kind => SCREENS.indexOf(kind) > SCREENS.indexOf(lost.kind));
    try {
      const canvas = await new Promise(resolve => {
        canvasWanted = resolve;
        postMessage({type: 'need-canvas'});
      });
      screen = await createScreen(canvas, rest);
      desktop.replaceScreen(screen);
      postMessage({type: 'drawn-with', kind: screen.kind, text: `${message}: now drawn with ${screen.kind}`});
      follow(screen, rest);
    } catch (error) {
      postMessage({type: 'error', text: `vmia: ${message}, and then: ${error.message}`});
    }
  });
}
const rangeReaders = [];

// Creates a synchronous HTTP 206 Range reader inside the Web Worker using synchronous
// XMLHttpRequest (supported in Web Workers across Chrome, Safari, and Firefox without needing
// nested Workers or SharedArrayBuffer/COOP/COEP).
async function createCosRangeReader(rawUrl) {
  const url = new URL(rawUrl, import.meta.url).href;
  const head = await fetch(url, {method: 'HEAD', cache: 'no-store'});
  if (!head.ok) throw new Error(`${rawUrl}: HTTP ${head.status}`);
  const size = Number(head.headers.get('content-length')) || 0;
  const etag = head.headers.get('etag') || '';
  if (!size) throw new Error(`${rawUrl}: missing Content-Length`);

  const stats = {reqs: 0, bytes: 0};
  const readRangeSync = (offsetBig, length, dst) => {
    try {
      const xhr = new XMLHttpRequest();
      xhr.open('GET', url, false);
      xhr.responseType = 'arraybuffer';
      xhr.setRequestHeader('Range', `bytes=${offsetBig}-${offsetBig + BigInt(length) - 1n}`);
      if (etag) xhr.setRequestHeader('If-Match', etag);
      xhr.send(null);
      if (xhr.status === 206) {
        const bytes = new Uint8Array(xhr.response);
        if (bytes.length !== length) return -5;
        dst.set(bytes);
        stats.reqs++;
        stats.bytes += length;
        return 0;
      }
      if (xhr.status === 412) return -116; // -ESTALE
      return -5;
    } catch {
      return -5;
    }
  };
  const readRangeAsync = async (offset, length) => {
    const headers = {Range: `bytes=${offset}-${offset + length - 1}`};
    if (etag) headers['If-Match'] = etag;
    const res = await fetch(url, {headers, cache: 'no-store'});
    if (res.status !== 206 && res.status !== 200) throw new Error(`${rawUrl}: HTTP ${res.status}`);
    const bytes = new Uint8Array(await res.arrayBuffer());
    stats.reqs++;
    stats.bytes += bytes.length;
    return bytes;
  };
  const reader = {url, size, etag, stats, readRangeSync, readRangeAsync, close: () => {}, lazy: true};
  rangeReaders.push(reader);
  return reader;
}

// `bytes` with a carriage return before each line feed that has none.
function crlf(bytes) {
  let feeds = 0;
  for (let i = 0; i < bytes.length; ++i) if (bytes[i] === 10 && (i === 0 || bytes[i - 1] !== 13)) ++feeds;
  if (!feeds) return bytes;
  const out = new Uint8Array(bytes.length + feeds);
  for (let i = 0, o = 0; i < bytes.length; ++i) {
    if (bytes[i] === 10 && (i === 0 || bytes[i - 1] !== 13)) out[o++] = 13;
    out[o++] = bytes[i];
  }
  return out;
}

async function pushBackSnapshot(targetUrl) {
  if (!vmia) return;
  try {
    const snap = await vmia.snapshotAsync('rootfs');
    if (!snap || !snap.length) {
      postMessage({type: 'error', text: `vmia: no snapshot: ${vmia.snapshotError}`});
      return;
    }
    const url = new URL(targetUrl || '/cos/from-web.snap', import.meta.url).href;
    const res = await fetch(url, {method: 'PUT', body: snap});
    if (!res.ok) throw new Error(`PUT ${targetUrl}: HTTP ${res.status}`);
    const info = await res.json().catch(() => ({}));
    postMessage({type: 'pushed', url: targetUrl || '/cos/from-web.snap', size: snap.length, path: info.path || ''});
  } catch (error) {
    postMessage({type: 'error', text: `vmia: push back failed: ${error.message}`});
  }
}

// Save (page.mjs): a live snapshot of the instance, as `vmia snapshot` writes one natively, handed
// to the page as a Blob made from the module's memory a part at a time (Vmia.snapshotBlob), which
// the page downloads. With `stop` the guest is not run again: the page ends this worker once it has
// the Blob (`vmia snapshot --exit`). When none can be taken, core's reason, and the guest runs on.
async function saveSnapshot(stop) {
  if (!vmia) return;
  try {
    const began = performance.now();
    const blob = await vmia.snapshotAsync('rootfs', {blob: true, stop});
    if (!blob || !blob.size) {
      postMessage({type: 'error', text: `vmia: no snapshot: ${vmia.snapshotError}`, save: true});
      return;
    }
    if (stop) stopped = true;
    postMessage({type: 'saved', blob, size: blob.size, ms: performance.now() - began, stop: Boolean(stop)});
  } catch (error) {
    postMessage({type: 'error', text: `vmia: save failed: ${error.message}`, save: true});
  }
}
let stopped = false; // saved with `stop`: the page ends this worker

// Load (page.mjs): `vmia restore` of a snapshot file the reader picked, with the page's root file
// system and its terminal. The file is read as the restore asks for it (FileReaderSync, where a
// worker has it: every browser of today), not copied whole into JavaScript first; the restore is
// eager, so that nothing is read of it once the guest runs. The root is matched as core matches it
// (a pack by its SHA-256, refactor/11-snapshot.md "跨主机迁移"); a snapshot whose root was another
// kind (a host directory) is tried again with `--remap /`, its files then found by path in the
// page's pack, and the page says so. A restore that fails says core's reason.
function syncHandleSource(handle, size) {
  if (!handle) return null;
  // SharedArrayBuffer views cannot be passed directly to SyncAccessHandle.read();
  // use a reusable non-shared scratch buffer when `into.buffer` is shared.
  let scratch = null;
  return (offset, length, into) => {
    const at = Number(offset);
    if (at < 0 || at + length > size) return -5; // -EIO
    try {
      let target = into;
      const isShared = typeof SharedArrayBuffer === 'function' && into.buffer instanceof SharedArrayBuffer;
      if (isShared) {
        if (!scratch || scratch.byteLength < length) scratch = new Uint8Array(Math.max(65536, length));
        target = scratch.subarray(0, length);
      }
      const n = handle.read(target, {at});
      if (n !== length) return -5; // -EIO
      if (isShared) into.set(target);
      return 0;
    } catch {
      return -5; // -EIO
    }
  };
}

function fileSource(file) {
  if (!file) return null;
  if (typeof FileReaderSync === 'function') {
    const reader = new FileReaderSync();
    return (offset, length, into) => {
      const at = Number(offset);
      if (at < 0 || at + length > file.size) return -5; // -EIO
      try {
        into.set(new Uint8Array(reader.readAsArrayBuffer(file.slice(at, at + length))));
        return 0;
      } catch {
        return -5; // -EIO
      }
    };
  }
  return null;
}

async function loadSnapshot(data, wasm, output, settings) {
  const file = data.load;
  const head = new Uint8Array(await file.slice(0, 8).arrayBuffer());
  const magic8 = new TextDecoder().decode(head);
  if (magic8.slice(0, 4) !== 'VMIA')
    throw new Error(`${data.loadName || 'the file'} is not a vmia snapshot`);
  if (magic8 === 'VMIAWASM') {
    postMessage({type: 'status', text: `Loading VMIAWASM snapshot ${data.loadName} (${(file.size / 1024).toFixed(1)} KiB)…`});
    const pack = await rootPackBytes(data);
    const bytes = new Uint8Array(await file.arrayBuffer());
    const began = performance.now();
    const instance = await Vmia.load(wasm, output);
    instance.image('rootfs', pack);
    vmia = instance;
    for (const message of early.splice(0)) if (message.type !== 'resize') apply(message);
    postMessage({type: 'ready', restored: true, terminal: true, text: `Loaded ${data.loadName} ` +
      `(${(file.size / 1024).toFixed(1)} KiB VMIAWASM, restored in ${(performance.now() - began).toFixed(0)} ms)`});
    const status = await instance.restoreNativeWasm(bytes, 'rootfs', null, {terminal: data.size});
    if (!stopped) postMessage({type: 'exit', status});
    return;
  }
  postMessage({type: 'status', text: `Loading ${data.loadName} (${(file.size / 1048576).toFixed(1)} MiB)…`});
  const pack = await rootPackBytes(data);
  let read = fileSource(file);
  if (!read) {
    const bytes = new Uint8Array(await file.arrayBuffer());
    read = (offset, length, into) => {
      const at = Number(offset);
      if (at < 0 || at + length > bytes.length) return -5;
      into.set(bytes.subarray(at, at + length));
      return 0;
    };
  }
  let said = '';
  const attempt = async remap => {
    said = '';
    const errors = new TextDecoder();
    const instance = await Vmia.load(wasm, {...output, stderr: bytes => {
      said += errors.decode(bytes, {stream: true});
      output.stderr(bytes);
    }});
    instance.image('rootfs', pack);
    instance.snapshotSource(file.size, read);
    const args = ['restore', ...settings, '--root', 'rootfs', ...(remap ? ['--remap', '/'] : []), 'file.vmia-snap'];
    let restored = false;
    const began = performance.now();
    const running = instance.run(args, {terminal: data.size, onStep: () => {
      if (!restored) {
        restored = true;
        vmia = instance;
        for (const message of early.splice(0)) if (message.type !== 'resize') apply(message);
        // A terminal (a shell saved with its pseudo-terminal) takes the page's size; a program saved
        // with pipes has none, and the page then echoes and ends lines itself.
        const terminal = instance.resize(data.size.cols, data.size.rows) === 0;
        postMessage({type: 'ready', restored: true, terminal, text: `Loaded ${data.loadName} ` +
          `(${(file.size / 1048576).toFixed(1)} MiB, restored in ${(performance.now() - began).toFixed(0)} ms` +
          `${remap ? ', its root remapped to the page\'s rootfs.pack' : ''})`});
      }
      return stopped;
    }});
    const status = await running;
    return {restored, status};
  };
  let result = await attempt(false);
  if (!result.restored && /restore failed/.test(said) && /(^|\s)\/( |:|$)|kind|identity|remap/.test(said)) {
    postMessage({type: 'output', bytes: new TextEncoder().encode('\r\nvmia: trying again with --remap /\r\n')});
    result = await attempt(true);
  }
  if (!result.restored) {
    const reason = said.split('\n').filter(line => line.trim()).pop() || `vmia restore exited with ${result.status}`;
    postMessage({type: 'error', text: reason.startsWith('vmia') ? reason : `vmia: ${reason}`, load: true});
    return;
  }
  if (!stopped) postMessage({type: 'exit', status: result.status});
}

onmessage = async ({data}) => {
  if (data.type === 'canvas') { // the page's new canvas, for follow
    canvasWanted?.(data.canvas);
    canvasWanted = null;
    return;
  }
  if (data.type !== 'start') {
    if (vmia) apply(data);
    else early.push(data);
    return;
  }
  try {
    const began = performance.now();
    aot.enabled = data.aot !== 'off';
    aot.preload = data.preload !== 'off';
    aot.translate = data.translate !== 'off';
    // The pack comes while vmia.wasm is compiled and the images made ahead of time are taken.
    const rootfsPath = data.rootfsUrl || 'rootfs.pack';
    const useLazyRoot = Boolean(data.restore || data.lazyRoot === '1' || data.lazyRoot === true) && data.lazyRoot !== 'off';
    const pack = useLazyRoot || data.load ? null : rootPack(data, 'the root file system');
    const canMt = data.mt !== '0' && data.mt !== 'off' && data.mt !== 'false' &&
      typeof SharedArrayBuffer !== 'undefined' &&
      (typeof crossOriginIsolated === 'undefined' || crossOriginIsolated);
    let isMt = false;
    const wasm = canMt
      ? await compileRuntime({threads: true}).then(m => { isMt = true; return m; }).catch(() => compileRuntime())
      : await compileRuntime();
    const manifest = aot.enabled && !data.load
      ? (isMt
          ? fetchJson('rootfs-mt.aot.json').then(m => m || fetchJson('rootfs.aot.json')).catch(() => null)
          : fetchJson('rootfs.aot.json').catch(() => null))
      : null;
    trail(isMt ? 'vmia-mt.wasm compiled' : 'vmia.wasm compiled');
    let nextAudioId = 1;
    const output = {
      stdout: bytes => postMessage({type: 'output', bytes}, [bytes.buffer]),
      // vmia's own messages: the guest's go through its terminal, which ends lines as a terminal
      // does; these come past it, so each line feed is given its carriage return here.
      stderr: bytes => {
        const lines = crlf(bytes);
        postMessage({type: 'output', bytes: lines}, [lines.buffer]);
      },
      network: data.wisp ? new WispNetwork({ticket: data.ticket}) : undefined,
      audio: data.audio ? {
        open: (rate, channels, bits) => {
          const id = nextAudioId++;
          postMessage({type: 'audio-open', id, rate, channels, bits});
          return id;
        },
        write: (id, pcm) => {
          const len = pcm.byteLength;
          postMessage({type: 'audio-write', id, pcm}, [pcm.buffer]);
          return len;
        },
        close: id => postMessage({type: 'audio-close', id}),
      } : undefined,
      aotModule: (name, functions, state) =>
        trail(`module ${name.slice(0, 8)} ${state} (${functions} blocks)`, state === 'instantiated'),
      ioActivity: info => postMessage({type: 'io', ...info}),
    };
    const audio = data.audio ? ['--audio'] : [];
    const isDesktop = Array.isArray(data.gui) && data.gui.length > 0;
    let gpuBackend = '';
    let overlayScreen = null;
    if (data.canvas) overlayScreen = screen = await createScreen(data.canvas, data.prefer);
    if (data.gpu) {
      if (data.gpu !== 'webgl2' && overlayScreen && overlayScreen.kind === 'webgpu' && overlayScreen.device) {
        output.gl = WebGPUGl.fromDevice(overlayScreen.device, overlayScreen.adapterInfo);
        await output.gl.initCompiler();
        output.vk = WebGPUVk.fromDevice(overlayScreen.device, overlayScreen.adapterInfo);
        await output.vk.initCompiler();
        gpuBackend = ', GPU: WebGPU zero-copy (GLES + Vulkan)';
      } else if (data.gpu !== 'webgl2') {
        const wgpu = await WebGPUGl.create();
        if (wgpu) {
          output.gl = wgpu;
          await output.gl.initCompiler();
          output.vk = WebGPUVk.fromDevice(wgpu.device, wgpu.adapterInfo);
          await output.vk.initCompiler();
          gpuBackend = ', GPU: WebGPU (GLES + Vulkan)';
        }
      }
      if (!output.gl) {
        try {
          output.gl = new WebGL2Gl();
          gpuBackend = data.gpu === 'webgpu' ? ', GPU: WebGL2 (WebGPU unavailable, downgraded)' : ', GPU: WebGL2';
        } catch {
          if (data.gpu !== 'auto') throw new Error('WebGL2 unavailable');
        }
      }
    }
    const gpu = !data.gpu ? ['--no-gpu'] : (output.gl || data.gpu !== 'auto') ? ['--gpu'] : [];
    // A loaded session has the GPU and audio a started one has (core/snapshot/snapshot.c reopens a
    // driver file it held by its path, under the drivers' mount only --gpu makes).
    if (data.load) return await loadSnapshot(data, wasm, output, [...gpu, ...audio, ...egressOf(data), ...sourceOf(data)]);
    let guiOverlayArgs = [];
    if (overlayScreen) {
      const proxy = new Proxy({}, {get: (_, name) => (...args) => vmia[name](...args)});
      const texResolver = (output.gl || output.vk) ? {
        getExportedTexture: id => output.gl?.getExportedTexture?.(id) || output.vk?.getExportedTexture?.(id) || null,
        isYFlipped: id => Boolean(output.gl?.getExportedTexture?.(id)),
        blitExportedToCanvas: (id, w, h) => output.gl?.blitExportedToCanvas?.(id, w, h) || null,
        readExportedPixels: (id, w, h) => output.gl?.readExportedPixels?.(id, w, h) || null,
      } : null;
      desktop = isDesktop
        ? new Desktop(overlayScreen, proxy, texResolver)
        : new Desktop(overlayScreen, proxy, texResolver, info => postMessage({type: 'gui_window', ...info}));
      output.display = desktop;
      follow(overlayScreen, data.prefer ?? SCREENS);
      guiOverlayArgs = ['--gui'];
    }
    vmia = await Vmia.load(wasm, output);
    if (desktop && data.width && data.height) {
      desktop.input({type: 'screen', width: data.width, height: data.height, ratio: data.ratio || 1});
      vmia.screen(data.width, data.height);
    }
    const taking = aot.enabled && !data.postcopy ? takeImages(wasm, manifest) : null;
    const skipWarm = data.noWarm === '1' || data.noWarm === 'true' || data.noWarm === true;
    currentAppKey = AppInstaller.appKey({
      gui: isDesktop ? data.gui : null,
      command: Array.isArray(data.command) && data.command.length ? data.command : null,
      rootfsUrl: rootfsPath,
      gpu: data.gpu,
    });
    const installerReady = !data.webrtcPort && !data.postcopy && !data.restore
      ? AppInstaller.open(vmia.translator()).then(async inst => {
          const w = !skipWarm && inst.available ? await inst.loadWarmSnapshot(currentAppKey) : null;
          return {inst, warm: w};
        })
      : null;
    trail('vmia.wasm instantiated');
    if (useLazyRoot) {
      const rootReader = await createCosRangeReader(rootfsPath);
      await vmia.imageSourceAsync('rootfs', rootReader.size, rootReader.readRangeAsync, {
        url: rootReader.url,
        syncFallback: rootReader.readRangeSync,
      });
      trail(`lazy COS rootfs mounted (${rootfsPath}, async 1 MiB Range blocks)`);
    } else {
      await takeRoot(pack);
    }
    // The images' indexes are in before the shell starts, so that nothing they have is translated
    // again; their modules come from here on, after what the prompt waits for, while the shell runs.
    const images = await taking;
    images?.loadModules();
    let size = {cols: data.cols, rows: data.rows};
    for (const message of early.splice(0)) {
      if (isDesktop) desktop.input(message);
      else if (message.type === 'resize') size = {cols: message.cols, rows: message.rows};
      else apply(message);
    }
    const startAotSchedulers = () => {
      aot.startMs = performance.now() - began;
      if (images && aot.translate) setInterval(() => translateMore(images), TRANSLATE_EVERY_MS);
      setInterval(report, 500);
      report();
    };
    if (data.webrtcPort) {
      postMessage({type: 'status', text: 'Restoring via WebRTC P2P Post-copy…'});
      const port = data.webrtcPort;
      let reqId = 1;
      const pending = new Map();
      port.onmessage = ({data: msg}) => {
        const p = pending.get(msg.id);
        if (!p) return;
        pending.delete(msg.id);
        if (msg.ok) p.resolve(msg.bytes);
        else p.reject(new Error(msg.error || 'webrtc read failed'));
      };
      const readRange = (offset, length) => new Promise((resolve, reject) => {
        const id = reqId++;
        pending.set(id, {resolve, reject});
        port.postMessage({type: 'read', id, offset, length});
      });
      vmia.snapshotSourceAsync(data.webrtcSize, readRange, {headBytes: data.webrtcHeadSize});
      const restoreArgs = ['restore', '--lazy', '--remap', '/', '--remap', '/tmp', '--root', 'rootfs', 'postcopy://snap'];
      const running = vmia.run(restoreArgs, {stdin: true});
      const stopDrain = vmia.startBackgroundDrain(() => port.postMessage({type: 'finish'}));
      const ms = (performance.now() - began).toFixed(0);
      postMessage({
        type: 'ready',
        text: `WebRTC P2P Post-copy live migrated (${(data.webrtcSize / 1024).toFixed(0)} KiB, eager head ${(data.webrtcHeadSize / 1024).toFixed(0)} KiB, ${ms}ms)`,
      });
      const status = await running;
      stopDrain();
      port.postMessage({type: 'finish'});
      postMessage({type: 'exit', status});
      return;
    }
    if (data.postcopy) {
      postMessage({type: 'status', text: `Connecting to Post-copy live migration ${data.postcopy}…`});
      const pc = await connectPostCopyWs(data.postcopy);
      vmia.snapshotSourceAsync(pc.size, (off, len) => pc.readRange(off, len), {headBytes: pc.headSize});
      const restoreArgs = ['restore', '--lazy', '--remap', '/', '--remap', '/tmp', '--root', 'rootfs', 'postcopy://snap'];
      const running = vmia.run(restoreArgs, {stdin: true});
      const stopDrain = vmia.startBackgroundDrain(() => pc.finish());
      const ms = (performance.now() - began).toFixed(0);
      postMessage({
        type: 'ready',
        text: `Post-copy live migrated from ${data.postcopy} (${(pc.size / 1024).toFixed(0)} KiB, eager head ${(pc.headSize / 1024).toFixed(0)} KiB, ${ms}ms)`,
      });
      const status = await running;
      stopDrain();
      await pc.finish();
      postMessage({type: 'exit', status});
      return;
    }
    if (data.restore) {
      const canSab = Boolean(data.isolated && typeof SharedArrayBuffer === 'function');
      postMessage({type: 'status', text: `Restoring ${data.restore} lazily over HTTP 206 Range${canSab ? '' : ' (async no-SAB)'}…`});
      const restoreArgs = ['restore', ...(isDesktop ? ['--gui'] : []), ...gpu, ...audio, '--lazy', '--remap', '/', '--remap', '/tmp', '--root', 'rootfs', 'cos://snap'];
      let snapSize = 0;
      let reqLabel = '';
      if (canSab) {
        const snapReader = await createCosRangeReader(data.restore);
        snapSize = snapReader.size;
        vmia.snapshotSource(snapReader.size, snapReader.readRangeSync, {url: snapReader.url});
        reqLabel = `, ${snapReader.stats.reqs} Range reqs`;
      } else {
        const asyncReader = await createAsyncHttpRangeReader(data.restore);
        snapSize = asyncReader.size;
        vmia.onBaseSourceOpen(async (url) => createAsyncHttpRangeReader(url));
        vmia.snapshotSourceAsync(asyncReader.size, asyncReader.asyncReadRange, {
          url: asyncReader.url || data.restore, etag: asyncReader.etag, blockSize: 65536,
        });
        reqLabel = ' (async no-SAB)';
      }
      const running = vmia.run(restoreArgs, isDesktop ? {} : {stdin: true});
      const ms = (performance.now() - began).toFixed(0);
      const mtLabel = vmia.workers > 1 ? `, ${vmia.workers} cores` : '';
      postMessage({
        type: 'ready',
        text: `Live migrated from ${data.restore} (${(snapSize / 1024).toFixed(0)} KiB${reqLabel}${mtLabel}${gpuBackend}, ${ms}ms)`,
      });
      postMessage({type: 'exit', status: await running});
      return;
    }
    const aotFlag = aot.enabled ? [] : ['--debug', 'aot=off'];
    const instRes = installerReady ? await installerReady : null;
    appInstaller = instRes?.inst || await AppInstaller.open(vmia.translator());
    const warm = instRes ? instRes.warm : (!skipWarm && appInstaller.available ? await appInstaller.loadWarmSnapshot(currentAppKey) : null);
    postMessage({
      type: 'install_state',
      available: appInstaller.available,
      installed: Boolean(warm),
      size: warm?.size || 0,
      meta: warm?.meta || null,
      appKey: currentAppKey,
    });
    if (isDesktop) {
      if (warm) {
        const readWarm = syncHandleSource(warm.handle, warm.size) || fileSource(warm.file);
        if (readWarm) vmia.snapshotSource(warm.size, readWarm);
        else if (warm.file) {
          vmia.snapshotSourceAsync(warm.size, async (off, len) =>
            new Uint8Array(await warm.file.slice(off, off + len).arrayBuffer()), {blockSize: 65536});
        }
        const restoreArgs = ['restore', '--lazy', '--gui', ...gpu, ...audio, ...egressOf(data),
                             ...sourceOf(data), ...aotFlag, '--remap', '/', '--remap', '/tmp',
                             '--root', 'rootfs', 'opfs://warm'];
        trail(`instant-booting from warm OPFS snapshot (${(warm.size / 1048576).toFixed(1)} MiB)`);
        const running = vmia.run(restoreArgs);
        startAotSchedulers();
        const kind = screen?.kind ?? 'nothing yet';
        const bootMs = (performance.now() - began).toFixed(0);
        postMessage({
          type: 'ready',
          warmRestored: true,
          bootMs: Number(bootMs),
          text: `Instant-Boot (${bootMs} ms, ${(warm.size / 1048576).toFixed(1)} MiB warm snapshot): ${data.gui.join(' ')} (${kind}${gpuBackend})${networkOf(data)}`,
          screen: screen?.kind,
        });
        const status = await running;
        if (status !== 0 && (performance.now() - began) < 4000) {
          await appInstaller.clearWarmSnapshot(currentAppKey);
          postMessage({type: 'install_state', available: appInstaller.available, installed: false, size: 0, meta: null, appKey: currentAppKey});
        }
        postMessage({type: 'exit', status});
        return;
      }
      const args = ['run', data.guiSettings ? `--gui=${data.guiSettings}` : '--gui', ...gpu, ...audio, ...egressOf(data), ...sourceOf(data), ...aotFlag,
                    '-w', '/root', 'rootfs', ...data.gui];
      trail('starting desktop');
      const running = vmia.run(args);
      startAotSchedulers();
      const kind = screen?.kind ?? 'nothing yet';
      postMessage({
        type: 'ready',
        text: `Alpine Linux in vmia.wasm: ${data.gui.join(' ')} (drawn with ${kind}${gpuBackend})${networkOf(data)}`,
        screen: screen?.kind,
      });
      postMessage({type: 'exit', status: await running});
      return;
    }
    if (Array.isArray(data.command) && data.command.length) {
      const args = ['run', ...gpu, ...audio, ...egressOf(data), ...sourceOf(data), ...aotFlag,
                    '-w', '/root', 'rootfs', ...data.command];
      const running = vmia.run(args, {stdin: true});
      startAotSchedulers();
      postMessage({type: 'ready', text: `Running ${data.command[0]}${gpuBackend}`});
      postMessage({type: 'exit', status: await running});
      return;
    }
    const args = ['run', ...guiOverlayArgs, ...gpu, ...audio, ...egressOf(data), ...sourceOf(data),
                  ...aotFlag, '-w', '/root', 'rootfs', '/bin/sh', '-l'];
    trail('starting the shell');
    const running = vmia.run(args, {terminal: size});
    trail('shell started');
    startAotSchedulers();
    // In plain words for the status line; how it runs (isolated, threads, the code made ahead of
    // time) for whoever opens the console.
    console.info(`vmia: ${data.isolated ? 'cross-origin isolated (vmia-mt.wasm)' : 'not cross-origin isolated (vmia.wasm)'}` +
                 `${aot.enabled ? '' : ', every block in the interpreter'}`);
    postMessage({type: 'ready', text: `Ready: an Alpine Linux shell, running in this tab${gpuBackend}${data.audio ? ', Audio: WebAudio' : ''}${networkOf(data)}`});
    postMessage({type: 'exit', status: await running});
  } catch (error) {
    console.error('vmia worker error:', error?.stack || error);
    postMessage({type: 'error', text: `vmia: ${error.message}`, load: Boolean(data.load)});
  }
};
for (const data of beforeLoaded.splice(0)) onmessage({data});

// Pure async HTTP 206 Range reader requiring no SharedArrayBuffer / COOP-COEP (fallback for
// ?restore= and SNAPSHOT_BASE_REF incremental bases in non-isolated browser contexts).
async function createAsyncHttpRangeReader(rawUrl) {
  const url = new URL(rawUrl, location.href).href;
  const head = await fetch(url, {method: 'HEAD'});
  if (!head.ok) throw new Error(`HTTP ${head.status} for ${url}`);
  const size = Number(head.headers.get('content-length') || 0);
  if (!size) throw new Error(`missing Content-Length for ${url}`);
  const etag = head.headers.get('etag') || '';
  return {
    size,
    etag,
    blockSize: 65536,
    asyncReadRange: async (off, len) => {
      const end = Math.min(size - 1, off + len - 1);
      const res = await fetch(url, {headers: {Range: `bytes=${off}-${end}`}});
      if (!res.ok && res.status !== 206) throw new Error(`HTTP Range ${res.status} for ${url}`);
      return new Uint8Array(await res.arrayBuffer());
    },
  };
}

// The root file system that fetchPack brings, into the instance: in one piece, or as it came.
async function takeRoot(pack) {
  const root = await pack;
  if (root.size === null) vmia.image('rootfs', root.bytes);
  else await vmia.imageFrom('rootfs', root.chunks, root.size);
  trail('root file system in');
}

// The guest's network (refactor/40-wisp.md): `--egress` the page's relay and its --dns, or none.
const egressOf = data => (data.wisp ? ['--egress', data.wisp, ...(data.dns ? ['--dns', data.dns] : [])] : []);
// Where the page's rootfs.pack is published (page.mjs): a snapshot records it with the pack's
// digest, and a native `vmia restore` without --root fetches the pack from there once
// (refactor/11-snapshot.md, "根从哪里来").
const sourceOf = data => (data.rootSource ? ['--root-source', data.rootSource] : []);
const networkOf = data => (data.wisp ? `, network through ${new URL(data.wisp).host}` : ', no network');

// The index of the shipped image the manifest names (build_web.sh), as kept by its digest or else
// fetched (the browser checking its digest) and kept; null when there is none.
async function shippedIndex(store, manifest) {
  if (!manifest?.sha256) return null;
  const kept = await store?.module(manifest.sha256).catch(() => undefined);
  if (kept) return kept.bytes instanceof Blob ? new Uint8Array(await kept.bytes.arrayBuffer()) : kept.bytes;
  const response = await fetch(new URL(manifest.index, import.meta.url), {integrity: integrity(manifest.sha256)})
    .catch(() => null);
  if (!response?.ok) return null;
  const blob = await response.blob();
  store?.putModule(manifest.sha256, blob).catch(() => {});
  return new Uint8Array(await blob.arrayBuffer());
}

// The indexes of the shipped image and of the ones the page made, handed to the instance before it
// starts. Their modules come with loadModules(), which nothing waits for: until a module is there its
// blocks run as those no image has (vmia.mjs, aot). And what translateMore needs: vmia.wasm compiled,
// for the translator worker it starts when it has a request, and each region's image's number.
async function takeImages(wasm, manifest) {
  const began = performance.now();
  const store = await AotStore.open(vmia.translator());
  if (store) trail(`AOT cache: ${store.backend}`);
  const resolvedManifest = await manifest;
  const manifestSha = resolvedManifest?.sha256 || '';
  const modDir = resolvedManifest?.index ? `${resolvedManifest.index}.d` : 'rootfs.aot.d';
  const HOT_PRELOAD_LIMIT = 96;
  const usedShards = new Set();
  const shippedSet = new Set();
  let saveHotTimer = null;
  const recordHotShard = name => {
    if (!manifestSha || !shippedSet.has(name) || usedShards.has(name) || usedShards.size >= HOT_PRELOAD_LIMIT) return;
    usedShards.add(name);
    if (!saveHotTimer) {
      saveHotTimer = setTimeout(() => {
        saveHotTimer = null;
        store?.putHotModules(manifestSha, [...usedShards]).catch(() => {});
      }, 1500);
    }
  };
  const load = moduleLoader(store, name => new URL(`${modDir}/${name}.wasm`, import.meta.url), recordHotShard);
  const wanted = []; // the modules compiled ahead of their use, in this order
  const index = await shippedIndex(store, resolvedManifest);
  if (index) {
    const number = vmia.aot(index, load);
    const names = number >= 0 ? vmia.aotModules(number).map(module => module.name) : [];
    for (const name of names) shippedSet.add(name);
    if (aot.preload) {
      wanted.push(...names);
    } else if (manifestSha && names.length) {
      const hot = await store?.hotModules(manifestSha).catch(() => []) ?? [];
      for (const name of hot) {
        if (shippedSet.has(name)) {
          usedShards.add(name);
          wanted.push(name);
        }
      }
    }
    aot.shipped = names.length;
  }
  const regions = new Map(); // a region's `region` line -> the number of the image the page made of it
  for (const image of await store?.images().catch(() => []) ?? []) {
    const number = vmia.aot(image.index, load);
    if (number < 0) continue;
    regions.set(image.region, number);
    ++aot.made.loaded;
    for (const {name} of vmia.aotModules(number)) wanted.push(name);
  }
  // Bounded concurrency, so that what the guest asks for meanwhile is not behind all of it.
  const loadModules = async () => {
    const queue = aot.preload ? wanted : wanted.slice(0, HOT_PRELOAD_LIMIT + 32);
    if (queue.length) trail(`code made ahead of time: ${queue.length} modules in the background`);
    await Promise.all(Array.from({length: Math.min(6, queue.length)}, async () => {
      while (queue.length) {
        try {
          await load(queue.shift(), true); // the module itself where a block already asked for it
        } catch {} // counted (aot.modules.failed): its blocks go on as those no image has
      }
    }));
    aot.takeMs = performance.now() - began;
    aot.taken = true;
    trail(`code made ahead of time taken: ${aot.modules.fromStore + aot.modules.fetched} modules, ${aot.modules.failed} failed`);
  };
  vmia.aotRecord();
  return {
    loadModules, wasm, regions, tier2: new AotTier2Scheduler(),
    pool: [], inFlight: new Set(), deferred: [],
  };
}

let activeImages = null;
function updatePendingFlag(images) {
  aot.pending = images.pool.some(s => s.busy);
  aot.busySuper = images.pool.some(s => s.busy && s.superResolve);
  if (vmia) report();
}

// Lazily start (or reuse) a translator worker slot. Each slot tracks its own `knownRegions`
// cache and idle timer so cold-start bursts fan out across TRANSLATOR_POOL_SIZE workers and
// idle workers release their Wasm linear memory independently.
function ensureSlotWorker(images, slot) {
  clearTimeout(slot.idle);
  if (slot.worker) return slot.worker;
  trail(`translator #${slot.id} started`);
  const worker = slot.worker = new Worker(new URL('translator.mjs', import.meta.url), {type: 'module'});
  worker.postMessage({type: 'start', module: images.wasm});
  worker.onmessage = ({data}) => {
    slot.busy = false;
    if (slot.activeRegion) {
      images.inFlight.delete(slot.activeRegion);
      slot.activeRegion = null;
    }
    updatePendingFlag(images);
    slot.idle = setTimeout(() => {
      if (slot.busy) return;
      worker.terminate();
      if (slot.worker === worker) {
        slot.worker = null;
        slot.knownRegions.clear();
      }
    }, TRANSLATOR_IDLE_MS);
    if (Array.isArray(data.cached)) slot.knownRegions = new Set(data.cached);
    if (data.type === 'built_super') {
      const compiled = new Map(data.modules.map(m => [m.name, m.module]));
      const number = vmia.aot(data.index, name => compiled.get(name));
      trail(`translator #${slot.id} built Tier-2 super-module (${data.blocks} blocks, ${data.modules.length} mod, ${data.ms.toFixed(0)}ms)`);
      ++aot.made.built;
      aot.superBuilt = (aot.superBuilt || 0) + 1;
      aot.made.blocks += data.blocks;
      aot.made.translateMs += data.ms;
      const resolve = slot.superResolve;
      slot.superResolve = null;
      resolve?.({imageNumber: number, blocks: data.blocks, modules: data.modules.length});
      report();
      setTimeout(() => translateMore(images), 50);
      return;
    }
    if (data.type !== 'built') {
      ++aot.made.failed;
      if (data.region) slot.knownRegions.delete(data.region);
      if (String(data.text || '').includes('missing bytes')) slot.knownRegions.clear();
      console.warn(`vmia: no translation of ${data.region}: ${data.text}`);
      const resolve = slot.superResolve;
      slot.superResolve = null;
      resolve?.(null);
      setTimeout(() => translateMore(images), 50);
      return;
    }
    trail(`translator #${slot.id} built ${data.blocks} blocks of ${String(data.region ?? '').split(' ').pop()}`);
    const compiled = new Map(data.modules.map(m => [m.name, m.module]));
    const number = vmia.aot(data.index, name => compiled.get(name));
    if (number < 0) return;
    if (images.regions.has(data.region)) vmia.retire(images.regions.get(data.region));
    images.regions.set(data.region, number);
    if (slot.lastReq && slot.lastReq.region === data.region) {
      images.tier2.recordTier1(slot.lastReq, number);
      slot.lastReq = null;
    }
    ++aot.made.built;
    aot.made.blocks += data.blocks;
    aot.made.translateMs += data.ms;
    report();
    setTimeout(() => translateMore(images), 50);
  };
  worker.onerror = event => {
    console.warn(`vmia: translator #${slot.id}: ${event.message}`);
    slot.busy = false;
    if (slot.activeRegion) {
      images.inFlight.delete(slot.activeRegion);
      slot.activeRegion = null;
    }
    updatePendingFlag(images);
    worker.terminate();
    if (slot.worker === worker) {
      slot.worker = null;
      slot.knownRegions.clear();
    }
  };
  return worker;
}

function acquireFreeSlot(images, preferRegion = null) {
  if (preferRegion) {
    const affine = images.pool.find(s => !s.busy && s.worker && s.knownRegions.has(preferRegion));
    if (affine) return affine;
  }
  const idleLive = images.pool.find(s => !s.busy && s.worker);
  if (idleLive) return idleLive;
  const idleCold = images.pool.find(s => !s.busy);
  if (idleCold) return idleCold;
  if (images.pool.length < TRANSLATOR_POOL_SIZE) {
    const slot = {id: images.pool.length, worker: null, busy: false, idle: 0,
      knownRegions: new Set(), lastReq: null, activeRegion: null, superResolve: null};
    images.pool.push(slot);
    return slot;
  }
  return null;
}

function dispatchBuild(images, slot, request) {
  slot.busy = true;
  slot.activeRegion = request.region;
  if (request.region) images.inFlight.add(request.region);
  updatePendingFlag(images);
  // Translator caches region bytes in Wasm linear memory, so main worker keeps only metadata + profile.
  slot.lastReq = {region: request.region, profile: request.profile, bytes: null, cpu: request.cpu, owner: request.owner};
  trail(`to translator #${slot.id}: ${String(request.region ?? '').split(' ').pop()}`);
  const worker = ensureSlotWorker(images, slot);
  if (request.bytes)
    worker.postMessage({type: 'build', request}, [request.bytes.buffer]);
  else
    worker.postMessage({type: 'build', request});
}

// Drain pending hot regions across up to TRANSLATOR_POOL_SIZE parallel translator workers.
// Checks Tier-2 super-module consolidation first on the richest idle slot so continuous
// Tier-1 tail blocks never starve cross-module inlining.
function translateMore(images, forceSuper = false) {
  activeImages = images;
  // 1. Tier-2 super-module consolidation on the idle slot with the most cached regions.
  if (forceSuper || images.tier2.shouldConsolidate(vmia)) {
    const bestSlot = images.pool
      .filter(s => !s.busy && s.worker && s.knownRegions.size >= 2)
      .sort((a, b) => b.knownRegions.size - a.knownRegions.size)[0];
    if (bestSlot) {
      bestSlot.busy = true;
      void images.tier2.consolidate(vmia, (requests, roRegions, hotProfile) => {
        const cached = requests.filter(r => bestSlot.knownRegions.has(r.region) && !images.inFlight.has(r.region));
        if (cached.length < 2) {
          bestSlot.busy = false;
          updatePendingFlag(images);
          return Promise.resolve(null);
        }
        return new Promise(resolve => {
          bestSlot.superResolve = resolve;
          updatePendingFlag(images);
          trail(`to translator #${bestSlot.id}: Tier-2 super-module (${cached.length} regions, ${roRegions.length} RO)`);
          ensureSlotWorker(images, bestSlot).postMessage({type: 'build_super', requests: cached, roRegions, hotProfile});
        });
      });
    }
  }

  // 2. Drain any deferred requests whose regions are no longer in flight.
  for (let i = 0; i < images.deferred.length; ) {
    const req = images.deferred[i];
    if (images.inFlight.has(req.region)) { ++i; continue; }
    const slot = acquireFreeSlot(images, req.region);
    if (!slot) break;
    images.deferred.splice(i, 1);
    if (!req.bytes && !slot.knownRegions.has(req.region)) {
      // Region bytes weren't cached on this slot; let aotPending re-fetch them next cycle.
      continue;
    }
    if (req.region) slot.knownRegions.add(req.region);
    dispatchBuild(images, slot, req);
  }

  // 3. Fan out newly hot regions across all remaining idle translator slots in parallel.
  const minBlocks = aot.made.built < 20 ? 4 : 16;
  for (let guard = 0; guard < TRANSLATOR_POOL_SIZE; ++guard) {
    const slot = acquireFreeSlot(images);
    if (!slot) break;
    const hadRegion = new Set(slot.knownRegions);
    const request = vmia.aotPending(minBlocks, slot.knownRegions);
    if (!request) break;
    if (request.region && images.inFlight.has(request.region)) {
      // Same region is already compiling on a sibling worker: defer without duplicating work.
      if (!hadRegion.has(request.region)) slot.knownRegions.delete(request.region);
      images.deferred.push(request);
      continue;
    }
    dispatchBuild(images, slot, request);
  }
}

function report() {
  aot.counts = vmia.aotCounts();
  trail(`running: ${aot.counts.aot} blocks ahead of time, ${aot.counts.interpreted} interpreted`, true);
  postMessage({type: 'aot', aot});
}

async function runAppInstall() {
  if (!vmia || !appInstaller || !currentAppKey) return;
  const drainAot = async onStep => {
    if (!activeImages || !aot.enabled || !aot.translate) return;
    const deadline = performance.now() + 20000;
    let forcedSuper = false;
    translateMore(activeImages, true);
    for (let tick = 0; performance.now() < deadline; ++tick) {
      const busy = activeImages.pool.some(s => s.busy);
      const counts = vmia.aotCounts();
      const total = (counts.aot || 0) + (counts.interpreted || 0);
      const pct = total > 0 ? ((counts.aot / total) * 100).toFixed(1) : '0.0';
      onStep?.({
        done: Math.min(1, (tick + 1) / 16),
        detail: `AOT: ${aot.made.built} mods, Tier-2×${aot.superBuilt || 0} (${pct}% compiled)…`,
      });
      if (!busy) {
        if (!forcedSuper) {
          forcedSuper = true;
          translateMore(activeImages, true);
          if (activeImages.pool.some(s => s.busy)) {
            await new Promise(r => setTimeout(r, 250));
            continue;
          }
        }
        break;
      }
      await new Promise(r => setTimeout(r, 250));
    }
  };
  const captureSnapshot = async () => {
    const blob = await vmia.snapshotAsync('rootfs', {blob: true});
    if (!blob || !blob.size) throw new Error(vmia.snapshotError || 'snapshot unavailable');
    return {blob, size: blob.size};
  };
  const result = await appInstaller.install({
    appKey: currentAppKey,
    drainAot,
    captureSnapshot,
    getAotStats: () => ({built: aot.made.built, superBuilt: aot.superBuilt || 0}),
    onProgress: progress => postMessage({type: 'install_progress', ...progress}),
  });
  if (result.ok && result.snapSaved) {
    postMessage({
      type: 'install_state',
      available: appInstaller.available,
      installed: true,
      size: result.snapSize,
      meta: {aotBuilt: aot.made.built, superBuilt: aot.superBuilt || 0, installedAt: Date.now()},
      appKey: currentAppKey,
    });
  }
}

function apply(message) {
  if (message.type === 'install_app') {
    void runAppInstall();
    return;
  }
  if (message.type === 'uninstall_app') {
    if (appInstaller && currentAppKey) {
      void appInstaller.clearWarmSnapshot(currentAppKey).then(() => {
        postMessage({
          type: 'install_state',
          available: appInstaller.available,
          installed: false,
          size: 0,
          meta: null,
          appKey: currentAppKey,
        });
      });
    }
    return;
  }
  if (message.type === 'optimize_now') {
    if (activeImages) translateMore(activeImages, true);
    if (!aot.busySuper && vmia) report();
    return;
  }
  if (message.type === 'webview_event') {
    vmia?.webviewEvent?.(message.json);
    return;
  }
  if (message.type === 'drop_file') {
    const safeName = String(message.name || 'dropped.bin').replace(/[^A-Za-z0-9._-]/g, '_');
    const bytes = new Uint8Array(message.bytes);
    const rc = vmia.writeTmpFile(safeName, bytes, 0o755);
    if (rc < 0) {
      postMessage({type: 'error', text: `vmia: failed to write /tmp/${safeName} (${rc})`});
      return;
    }
    const isElf = bytes.length >= 4 && bytes[0] === 0x7f && bytes[1] === 0x45 && bytes[2] === 0x4c && bytes[3] === 0x46;
    const isWasm = bytes.length >= 4 && bytes[0] === 0x00 && bytes[1] === 0x61 && bytes[2] === 0x73 && bytes[3] === 0x6d;
    const isExe = bytes.length >= 2 && bytes[0] === 0x4d && bytes[1] === 0x5a;
    const isScript = bytes.length >= 2 && bytes[0] === 0x23 && bytes[1] === 0x21;
    const kind = isElf ? 'ELF' : isWasm ? 'WASM' : isExe ? 'EXE' : isScript ? 'SCRIPT' : 'FILE';
    postMessage({type: 'dropped', name: safeName, path: `/tmp/${safeName}`, kind, size: bytes.byteLength});
    if (message.autoRun !== false && (isElf || isWasm || isExe || isScript)) {
      // With binfmt_misc registered (:DOSWin:M::MZ::/usr/bin/wine:), both ELF and EXE execute
      // uniformly via execve("/tmp/<name>").
      const cmd = isExe
        ? `W=$(command -v wine || echo ""); if [ -n "$W" ]; then /tmp/${safeName}; else echo "[EXE detected: /tmp/${safeName} (${bytes.byteLength} bytes)] binfmt_misc -> wine (Wine not installed in this image)"; fi\n`
        : `/tmp/${safeName}\n`;
      vmia.input(new TextEncoder().encode(cmd));
    }
    return;
  }
  if (message.type === 'snapshot') {
    sendSnapshot(vmia).catch(error => postMessage({type: 'error', text: String(error)}));
    return;
  }
  if (message.type === 'push_back') {
    pushBackSnapshot(message.url);
    return;
  }
  if (message.type === 'save') {
    saveSnapshot(message.stop);
    return;
  }
  if (message.type === 'lose-screen') { // for the test only: page.mjs's vmiaLoseScreen
    screen?.lose?.();
    return;
  }
  if (message.type === 'input') vmia.input(message.bytes);
  else if (message.type === 'resize') vmia.resize(message.cols, message.rows);
  else if (desktop) desktop.input(message);
}

async function sendSnapshot(instance) {
  const snap = await instance.snapshotAsync('rootfs');
  if (!snap || !snap.length) {
    postMessage({type: 'error', text: `vmia: no snapshot: ${instance.snapshotError}`});
  } else {
    postMessage({type: 'snapshot', bytes: snap}, [snap.buffer]);
  }
}
