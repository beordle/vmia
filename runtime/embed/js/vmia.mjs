// The embedder of vmia.wasm (runtime/tools/build_wasm.sh; refactor/34-wasm.md, sections 4 and 13):
// instantiates the module, gives it the little of WASI it imports, hands it root file system
// images, and runs an instance a step at a time from the event loop, which it never blocks.
//
// Only what every JavaScript host has is used here: WebAssembly, performance, crypto and timers,
// so the same file serves a page and Node. Where the bytes come from and where output goes is the
// caller's: node.mjs is the command line for Node.
//
//   const vmia = await Vmia.load(wasmBytes, {stdout: bytes => ..., stderr: bytes => ...});
//   vmia.image('alpine', packBytes);                 // an ELFROOT pack (tools/pack_rootfs.py)
//   await vmia.imageFrom('alpine', chunks, size);    // or one read into the module as it comes
//   const status = await vmia.run(['run', 'alpine', '/bin/busybox', 'sh', '-c', 'ls / | wc -l']);
//
// run resolves with the instance's exit status: the guest's, 125 when vmia could not start it, 2
// for a command line it does not understand, as `vmia run` exits. stdin(bytes) and stdinEnd() feed
// the guest's standard input while it runs; without them it reads end of file once stdinEnd is
// called (run calls it when the caller set no `stdin: true`).
//
// A terminal (refactor/39-terminals.md, section 4): with `terminal: {cols, rows}` the guest's
// standard streams are a pseudo-terminal of that size (`vmia run -t --tty-size COLSxROWS`), its
// controlling terminal. input(bytes) is what is typed or pasted at it (^C, ^D and the rest work
// as the guest's terminal modes say), stdout gets the screen's bytes, and resize(cols, rows)
// tells the guest the window's new size (SIGWINCH):
//
//   const running = vmia.run(['run', '-w', '/root', 'alpine', '/bin/sh', '-l'], {terminal: {cols: 80, rows: 24}});
//   vmia.input(new TextEncoder().encode('ls\r'));
//   vmia.resize(100, 30);
//
// Code made ahead of time (refactor/39-aot.md, sections 6 and 10): aot(index, load) hands the
// module an image of modules (vmia-aot-build --target wasm32) and the function that gets one of its
// modules by name (the hex SHA-256 of its bytes): its bytes, a WebAssembly.Module, or a promise of
// either, when a block of it is about to run; before run or while it runs. aotProfile() is the
// profile `--debug aot-profile` (or aotRecord()) recorded, for vmia-aot-build. The same translator
// is in the module: aotPending() gives what the interpreter ran of a region, aotBuild(request)
// translates it into one more image (in another instance of the module, which runs nothing), and
// aot() hands that to the instance that ran it, retire() the image it replaces. Where images and
// modules are kept between runs is the embedder's (embed/web/store.mjs in a page), keyed by
// translator() and the modules' digests. `aotModule(name, functions, state)` in load's second
// argument, when there, hears of each module as it is instantiated ('instantiating', then
// 'instantiated'): where a host that dies without a word died (embed/web/worker.mjs's trail).
//
//   const pending = vmia.aotPending();                 // in the instance that runs
//   const built = translatorVmia.aotBuild(pending);    // anywhere: {index, modules: [{name, bytes}]}
//   vmia.aot(built.index, name => built.modules.find(m => m.name === name).bytes);
//
// The network (refactor/40-wisp.md): with `network` in load's second argument (a WispNetwork,
// runtime/embed/wisp/client.mjs), what `--egress wss://RELAY/` sends out goes through that relay
// (net.mjs wires it); without it nothing leaves the instance.
//
// A display (refactor/40-display.md): with `output.display` and `vmia run --gui ...`, the guest has a
// Wayland compositor (WAYLAND_DISPLAY), and each window it shows comes to the display's methods:
//
//   create({id, width, height, title, decorated, parent, x, y}) -> true when it is shown
//   destroy(id), title(id, text), resize(id, width, height), move(id, x, y) (a popup's place on its
//   parent), request(id, what, argument) ('move', 'resize' with edges, 'minimize', 'maximize' 0|1, 'fullscreen' 0|1),
//   clipboard(text): the guest copied text
//   present(id, pixels, {width, height, stride, scale, alpha}): a frame, `pixels` a Uint8Array of the
//     module's memory (B, G, R, A bytes; A is 255 without `alpha`), valid only during the call
//
// Input goes back with pointer(id, x, y), button(id, code, pressed), axis(id, axis, value),
// touch(id, touch, phase, x, y) (a finger of a touchscreen, `touch` its id, `phase` 'down', 'move',
// 'up' or 'cancel'), leave(id), key(id, code, pressed, modifiers, locked), focus(id, focused), configure(id, width,
// height, maximized, resizing), close(id) and clipboard(text): coordinates in the window's logical
// pixels, codes Linux's evdev ones (BTN_LEFT 0x110, KEY_A 30), modifiers display_hal.h's bits.
// screen(width, height, scale), before run, is the size of the screen the guest is told of.
//
// A GPU (refactor/41-gpu.md): with `output.gl`, an object whose imports(memory) is the module "gl"
// the GPU's GL calls import (embed/web/gl.mjs makes one on WebGL2; `memory()` is the module's
// memory), `vmia run --gpu ...` gives the guest /dev/dri/renderD128. Without one, --gpu fails.
import {audioImports} from './audio.mjs';
import {netImports} from './net.mjs';
import {nextTurn, WakeWord} from './turns.mjs';
import {emulateFpCasts} from './wasm_fpcast_emu.mjs';
import {
  instrumentNativeWasm, readVmiaMeta, VMIA_META_PRE_INSTRUMENTED, VMIA_META_HAS_FPCAST_EMU,
} from './wasm_stream_instrument.mjs';
import {parseDylinkSection, WasmDylinkContext} from './wasm_dylink.mjs';
import {handleSharedFutex} from './native_wasm_mt_worker.mjs';
import {RangeBlocks, rangeReader} from './blocks.mjs';

// A lazy source over HTTP is read in blocks of 1 MiB (a request each, or fewer), of which the instance
// keeps 128 MiB at most, whatever the number of its workers (blocks.mjs).
const SOURCE_BLOCK_BYTES = 1024 * 1024, SOURCE_BLOCKS = 128;
// Enough for every worker's read at once: core asks for 4 MiB at most (core/fs/imagefs.c,
// block_cache_read), and a read that waits is done only when all its blocks are there.
const SOURCE_LEAST_BYTES = 32 * 1024 * 1024;

const TOUCH_PHASES = {down: 0, move: 1, up: 2, cancel: 3}; // display_hal.h's DISPLAY_TOUCH_*

function parseImportedMemoryLimits(bytes) {
  const buf = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
  let p = 8;
  const uleb = () => {
    let v = 0, s = 0;
    for (;;) { const b = buf[p++]; v |= (b & 0x7f) << s; if (!(b & 0x80)) return v >>> 0; s += 7; }
  };
  while (p < buf.length) {
    const id = buf[p++];
    const sz = uleb();
    const end = p + sz;
    if (id === 2) {
      const n = uleb();
      for (let i = 0; i < n; ++i) {
        const mlen = uleb();
        const m = new TextDecoder().decode(buf.subarray(p, p + mlen)); p += mlen;
        const nlen = uleb();
        const nm = new TextDecoder().decode(buf.subarray(p, p + nlen)); p += nlen;
        const kind = buf[p++];
        if (kind === 0) { uleb(); }
        else if (kind === 1) { p++; const fl = uleb(); uleb(); if (fl & 1) uleb(); }
        else if (kind === 2) {
          const fl = uleb();
          const initial = uleb();
          const maximum = (fl & 1) ? uleb() : undefined;
          if (m === 'env' && nm === 'memory') {
            return {initial: Math.max(initial, 1), maximum: maximum ?? 4096, shared: (fl & 2) !== 0};
          }
        } else if (kind === 3) { p += 2; }
        else if (kind === 4) { p++; uleb(); }
      }
      break;
    }
    p = end;
  }
  return null;
}

const STEP_WAIT = -1n; // instance_step (core/instance/launch.h): nothing to do until an event
const STEP_DONE = -2n; // the instance ended
const SLICE_NS = 20_000_000n; // how long one step may run before the event loop has its turn

// The module through which vmia.wasm calls a block of a module made ahead of time: call(function,
// context, fuel) is call_indirect of the blocks' table, (i32 context, i32 fuel) -> i32 (the
// imports "vmia" "aot_call" and "vmia" "table"; runtime/arch/ir/wasm.h).
const AOT_TRAMPOLINE = new Uint8Array([
  0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
  0x01, 0x0e, 0x02, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x03, 0x7f, 0x7f, 0x7f, 0x01, 0x7f, // types
  0x02, 0x10, 0x01, 0x04, 0x76, 0x6d, 0x69, 0x61, 0x05, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x01, 0x70, 0x00, 0x00, // import
  0x03, 0x02, 0x01, 0x01, // one function of type 1
  0x07, 0x08, 0x01, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x00, // export "call"
  0x0a, 0x0d, 0x01, 0x0b, 0x00, 0x20, 0x01, 0x20, 0x02, 0x20, 0x00, 0x11, 0x00, 0x00, 0x0b, // its code
]);

// The module through which a block of the live JIT goes on in another module (arch/ir/wasm.h,
// IR_WASM_F_DETACHED): tail(context, fuel, function) is return_call_indirect of the blocks' table,
// jump(...) call_indirect (WebKit's, refactor/39-aot.md section 10.7). Only it and the modules made
// ahead of time import the table, so a module of the live JIT goes once the table no longer holds
// its blocks, even where an engine keeps every instance that imports a table as long as the table
// (V8 12.4, Node 22; section 10.14).
export const JIT_GATE = new Uint8Array([
  0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
  0x01, 0x0e, 0x02, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x03, 0x7f, 0x7f, 0x7f, 0x01, 0x7f, // types
  0x02, 0x10, 0x01, 0x04, 0x76, 0x6d, 0x69, 0x61, 0x05, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x01, 0x70, 0x00, 0x00, // import
  0x03, 0x03, 0x02, 0x01, 0x01, // two functions of type 1
  0x07, 0x0f, 0x02, 0x04, 0x74, 0x61, 0x69, 0x6c, 0x00, 0x00, 0x04, 0x6a, 0x75, 0x6d, 0x70, 0x00, 0x01, // exports
  0x0a, 0x19, 0x02,
  0x0b, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0x13, 0x00, 0x00, 0x0b, // tail
  0x0b, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0x11, 0x00, 0x00, 0x0b, // jump
]);

// The module "gl" of an embedder without a GL: no context can be made (host/wasm/gl.c), and no
// other command is called then.
function noGl(module) {
  const commands = {};
  for (const {module: from, name} of WebAssembly.Module.imports(module)) if (from === 'gl') commands[name] = () => 0;
  return commands;
}

function noVk(module) {
  const commands = {};
  for (const {module: from, name} of WebAssembly.Module.imports(module)) if (from === 'vk') commands[name] = () => 0;
  return commands;
}
// Bytes as lower-case hex: the name of a module, a digest.
const hex = bytes => Array.from(bytes, b => b.toString(16).padStart(2, '0')).join('');

// WASI errno values (wasi_snapshot_preview1).
const ESUCCESS = 0, EBADF = 8, EINVAL = 28, ESPIPE = 70;

class Exit extends Error {
  constructor(code) {
    super(`exit ${code}`);
    this.code = code;
    this.vmiaControlFlow = true;
  }
}

class ExecveReplaced {
  constructor() {
    this.vmiaControlFlow = true;
  }
}

// The event loop's next turn, as soon as it can be had: setImmediate where there is one (Node), a
// message to ourselves elsewhere (a page clamps setTimeout(0) to 4 ms after a few nestings).
// Nanoseconds since the page or the process started, on the monotonic clock the module reads.
const monotonicNs = () => BigInt(Math.round(performance.now() * 1e6));
const realtimeNs = () => BigInt(Math.round((performance.timeOrigin + performance.now()) * 1e6));

// L2 keeps the worker's encodings. L1 retains a bounded subset of compiled
// modules, never instances or memories. All byte limits refer to encodings.
const jitCaches = new WeakMap();
const jitMaxEntries = 2048;
const jitSlots = 262144; // WASM_AOT_JUMP_MAX, higher table slots simply miss L1

// A later module may cover all public entry PCs of an earlier batch. Keep
// whole modules: private functions and their indices are local to the module.
// This is eviction only. A different mapping still has to pass jit_digest.
function withoutShadowed(entries) {
  const seen = new Set(), keep = [];
  for (let i = entries.length - 1; i >= 0; --i) {
    const {receipt, functions} = entries[i];
    // JitReceipt and JitRange in wasm_x86_64.c. On an unknown layout,
    // preserve the original archive and let the worker validate it.
    const view = new DataView(receipt.buffer, receipt.byteOffset, receipt.length);
    if (receipt.length < 40 || view.getUint32(0, true) !== receipt.length ||
        40 + 16 * view.getUint32(4, true) !== receipt.length) return entries;
    let count = 0;
    const before = seen.size;
    for (let at = 40; at < receipt.length; at += 16) {
      if (!view.getUint8(at + 12)) continue;
      ++count;
      seen.add(view.getBigUint64(at, true) | BigInt(view.getUint8(at + 13)) << 64n); // JitRange.compat
    }
    if (count !== functions) return entries;
    if (seen.size !== before) keep.push(entries[i]);
  }
  return keep.reverse();
}

export class VmiaJitCache {
  constructor({maxBytes = 48 * 1024 * 1024, maxHotBytes = 16 * 1024 * 1024, maxHotModules = 512, onDemand = false, incremental = false} = {}) {
    for (const n of [maxBytes, maxHotBytes, maxHotModules]) {
      if (!Number.isSafeInteger(n) || n < 0) throw new RangeError('invalid JIT cache budget');
    }
    jitCaches.set(this, {maxBytes, maxHotBytes, maxHotModules, onDemand, incremental: !!incremental});
  }

  // A persistent cache needs the exact worker bytes. Compile and fingerprint
  // one private copy so an embedder cannot accidentally mix two builds.
  static async create(workerBytes, options) {
    const bytes = new Uint8Array(new Uint8Array(workerBytes));
    const result = new VmiaJitCache(options);
    const cache = jitCaches.get(result);
    const [worker, digest] = await Promise.all([
      WebAssembly.compile(bytes), crypto.subtle.digest('SHA-256', bytes),
    ]);
    cache.worker = worker;
    const version = new TextEncoder().encode('VMIA JIT L2 v1');
    cache.identity = new Uint8Array(version.length + digest.byteLength);
    cache.identity.set(version);
    cache.identity.set(new Uint8Array(digest), version.length);
    return result;
  }

  get worker() { return jitCaches.get(this).worker; }

  // The host owns a dedicated secret key and storage. Never accept a key
  // from the guest or from the same untrusted source as the cache blob.
  async seal(key, {dropShadowed = false} = {}) {
    const {entries: source, identity} = jitCaches.get(this);
    if (!identity) throw new Error('persistent caches require VmiaJitCache.create');
    if (!source) return null;
    const entries = dropShadowed ? withoutShadowed(source) : source;
    const bytes = new Uint8Array(4 + entries.reduce((n, e) => n + 12 + e.size, 0));
    const view = new DataView(bytes.buffer);
    view.setUint32(0, entries.length, true);
    let at = 4;
    for (const {functions, encoded, receipt} of entries) {
      view.setUint32(at, functions, true);
      view.setUint32(at + 4, encoded.length, true);
      view.setUint32(at + 8, receipt.length, true);
      at += 12;
      bytes.set(encoded, at);
      at += encoded.length;
      bytes.set(receipt, at);
      at += receipt.length;
    }
    const iv = crypto.getRandomValues(new Uint8Array(12));
    const encrypted = await crypto.subtle.encrypt({name: 'AES-GCM', iv, additionalData: identity}, key, bytes);
    const blob = new Uint8Array(iv.length + encrypted.byteLength);
    blob.set(iv);
    blob.set(new Uint8Array(encrypted), iv.length);
    return blob;
  }

  // Authentication precedes parsing. Invalid, oversized and stale snapshots
  // leave the cache unchanged. Compiled modules are always local to L1.
  async open(blob, key) {
    const cache = jitCaches.get(this);
    if (!cache.identity) throw new Error('persistent caches require VmiaJitCache.create');
    if (cache.entries || !(blob instanceof Uint8Array) ||
        blob.length < 32 || blob.length > cache.maxBytes + 32 + 12 * jitMaxEntries) return false;
    let buffer;
    try {
      buffer = await crypto.subtle.decrypt({
        name: 'AES-GCM', iv: blob.subarray(0, 12), additionalData: cache.identity,
      }, key, blob.subarray(12));
    } catch {
      return false;
    }
    const view = new DataView(buffer);
    const count = view.getUint32(0, true);
    if (!count || count > jitMaxEntries || buffer.byteLength - 4 - 12 * count > cache.maxBytes) return false;
    const entries = [];
    let at = 4;
    for (let i = 0; i < count; ++i) {
      if (at + 12 > buffer.byteLength) return false;
      const functions = view.getUint32(at, true);
      const len = view.getUint32(at + 4, true), meta = view.getUint32(at + 8, true);
      at += 12;
      if (!functions || !len || !meta || at + len + meta > buffer.byteLength) return false;
      entries.push({functions, size: len + meta, encoded: new Uint8Array(buffer, at, len),
                    receipt: new Uint8Array(buffer, at + len, meta)});
      at += len + meta;
    }
    if (at !== buffer.byteLength || cache.entries || cache !== jitCaches.get(this)) return false;
    cache.entries = entries;
    return true;
  }

  // Compiles opened L2 modules asynchronously on the host's background compiler threads
  // so subsequent on-demand replays do not stall the worker on synchronous compilation.
  precompile(concurrency = 6) {
    const cache = jitCaches.get(this);
    const entries = cache?.entries;
    if (!entries || !entries.length) return Promise.resolve(0);
    let next = 0, done = 0;
    const n = Math.min(Math.max(1, concurrency), entries.length);
    const workers = [];
    for (let w = 0; w < n; ++w) {
      workers.push((async () => {
        while (next < entries.length) {
          const entry = entries[next++];
          if (entry.compiled || entry.precompiled) continue;
          try {
            entry.precompiled = await WebAssembly.compile(entry.encoded);
            ++done;
          } catch {}
        }
      })());
    }
    return Promise.all(workers).then(() => done);
  }

  clear() {
    const {maxBytes, maxHotBytes, maxHotModules, onDemand, incremental, worker, identity} = jitCaches.get(this);
    jitCaches.set(this, {maxBytes, maxHotBytes, maxHotModules, onDemand, incremental, identity, worker: identity && worker});
  }
}

export class Vmia {
  // `module`: a WebAssembly.Module or the bytes of vmia.wasm. `output.stdout` and `output.stderr`
  // take a Uint8Array each time the module writes (the guest's standard output and error, and
  // vmia's own messages on the latter); the array is the caller's to keep.
  static async load(module, output = {}) {
    const vmia = new Vmia(output);
    const compiled = module instanceof WebAssembly.Module ? module : await WebAssembly.compile(module);
    const needsSharedMem = WebAssembly.Module.imports(compiled).some(i => i.module === 'env' && i.name === 'memory');
    if (output.jitTrainEdges || output.jitHotEdges != null) {
      if (needsSharedMem || output.jitEdgeRegisters || (output.jitTrainEdges && (output.jitCache || output.jitHotEdges)))
        throw new TypeError('edge training requires a private, uncached worker. Use one register policy at a time');
      const edges = output.jitHotEdges ?? [];
      if (!Array.isArray(edges) || edges.length > 128) throw new RangeError('expected at most 128 JIT edges');
      const pc = value => {
        if (typeof value !== 'string' || !/^0x[0-9a-f]{1,16}$/i.test(value)) throw new TypeError('invalid JIT edge PC');
        return BigInt(value);
      };
      if (output.jitTrainEdges || edges.length)
        vmia.#paths = {training: !!output.jitTrainEdges, pairs: edges.map(e => [pc(e.from), pc(e.to)])};
    }
    if (output.jitCache != null) {
      const cache = jitCaches.get(output.jitCache);
      if (!cache || module !== compiled) throw new TypeError('jitCache requires VmiaJitCache and a compiled worker');
      if (cache.worker && cache.worker !== compiled) throw new TypeError('jitCache belongs to a different worker');
      cache.worker = compiled;
      vmia.#jitCache = cache;
    }
    if (needsSharedMem) {
      const maxPages = Math.max(256, Math.min(65535, output.maxMemoryPages ?? 65535));
      vmia.#memory = new WebAssembly.Memory({initial: 256, maximum: maxPages, shared: true});
    }
    const getMemory = () => vmia.#memory ?? vmia.#exports.memory;
    // The blocks' table: slot 0 is no block (arch/ir/wasm.h, IrWasmJump).
    vmia.#table = new WebAssembly.Table({element: 'anyfunc', initial: 1});
    // Made synchronously: WebKit sometimes never settles the promise of an asynchronous
    // WebAssembly.instantiate of bytes made right after a worker starts (refactor/39-terminals.md
    // section 6.5), and the page then waits for ever. The module is 71 bytes: no browser limits a
    // synchronous compile of it, on the main thread or off it.
    const trampoline = {instance: new WebAssembly.Instance(new WebAssembly.Module(AOT_TRAMPOLINE), {vmia: {table: vmia.#table}})};
    vmia.#jitGate = new WebAssembly.Instance(new WebAssembly.Module(JIT_GATE), {vmia: {table: vmia.#table}}).exports;
    const imports = {wasi_snapshot_preview1: vmia.#wasi(), vmia: {
      aot_load: (number, sha256, functions, image) => vmia.#aotLoad(number, sha256, functions, image),
      aot_call: trampoline.instance.exports.call,
      aot_jit: (ptr, len, functions) => vmia.#aotJit(ptr, len, functions),
      aot_jit_free: (base, functions) => vmia.#tableRelease(base >>> 0, functions >>> 0),
      snapshot_size: () => vmia.#snapshotSize,
      snapshot_read: (offset, length, dstPtr) => vmia.#onSnapshotRead(offset, length, dstPtr),
      snapshot_write: (srcPtr, length) => vmia.#onSnapshotWrite(srcPtr, length),
      snapshot_keep: (ptr, size) => vmia.#onSnapshotKeep(ptr >>> 0, size >>> 0),
      snapshot_kept: (part, offset, ptr, size) => vmia.#onSnapshotKept(part >>> 0, offset >>> 0, ptr >>> 0, size >>> 0),
      snapshot_drop: part => { if (part >>> 0 === 0xffffffff) vmia.#snapKept = []; else vmia.#snapKept[part] = null; },
      snapshot_emit: (ptr, length) => vmia.#onSnapshotEmit(ptr, length),
      snapshot_base_open: (urlPtr, urlLen, etagPtr, etagLen, sizeOutPtr) =>
        vmia.#onSnapshotBaseOpen(urlPtr, urlLen, etagPtr, etagLen, sizeOutPtr),
      snapshot_base_read: (handle, offset, length, dstPtr) =>
        vmia.#onSnapshotBaseRead(handle, offset, length, dstPtr),
      image_sha256: (ptr, length, out) => vmia.#imageSha256(ptr >>> 0, length >>> 0, out >>> 0),
      image_read: (offset, length, dstPtr) => vmia.#onImageRead(offset, length, dstPtr),
      native_wasm_load: (proc, ptr, size) => vmia.#nativeWasmLoad(proc >>> 0, ptr >>> 0, size >>> 0),
      native_wasm_run: (proc, tid) => vmia.#nativeWasmRun(proc >>> 0, tid >>> 0),
      native_wasm_resume: (proc, tid, ret) => vmia.#nativeWasmResume(proc >>> 0, tid >>> 0, ret),
      native_wasm_drop: proc => vmia.#nativeWasmDrop(proc >>> 0),
      ...vmia.#displayImports(),
      ...audioImports(output.audio, () => new Uint8Array(getMemory().buffer)),
      ...netImports(output.network, () => getMemory().buffer, () => vmia.#poke()),
      ...hostfsImports(output.hostfs, () => getMemory()),
    }};
    if (vmia.#memory) imports.env = {memory: vmia.#memory};
    const gpuWake = () => {
      vmia.#exports?.vmia_gpu_wake?.();
      vmia.#poke();
    };
    imports.gl = output.gl?.imports(() => getMemory(), gpuWake) ?? noGl(compiled);
    imports.vk = output.vk?.imports(() => getMemory(), gpuWake) ?? noVk(compiled);
    const instance = await WebAssembly.instantiate(compiled, imports);
    vmia.#exports = instance.exports;
    vmia.#exports._initialize();
    if (vmia.#paths && !vmia.#exports.vmia_jit_paths) throw new Error('worker does not support JIT edge profiles');
    if (!instance.exports.vmia_jit_record || !instance.exports.vmia_jit_replay) vmia.#jitCache = undefined;
    // Cross-instance return_call_indirect crashes iOS WebKit/JSC (refactor/39-aot.md §10.7);
    // enable on V8 (Node/Chrome/Edge) and SpiderMonkey (Firefox).
    const ua = globalThis.navigator?.userAgent ?? '';
    const isWebKit = /AppleWebKit\//.test(ua) && !/Chrome\/|Chromium\/|Edg\/|OPR\/|Firefox\/|FxiOS\//.test(ua);
    vmia.#exports.vmia_aot_set_cross_tail?.(isWebKit ? 0 : 1);
    if (output.jitEdgeRegisters) {
      vmia.#exports.vmia_jit_set_codegen(+!!output.jitEdgeRegisters);
    }
    if (needsSharedMem) {
      await vmia.#startMtWorkers(compiled, output.workers);
    }
    return vmia;
  }

  #exports;
  #memory = null; // SharedArrayBuffer-backed WebAssembly.Memory for vmia-mt.wasm
  #vmiaModule = null; // compiled vmia-mt.wasm WebAssembly.Module for spawning guest pthread workers
  #nodeWorkerCtor = null; // node:worker_threads Worker constructor (when running in Node)
  #workers = [];  // M:N helper workers (Node worker_threads or browser Web Workers)
  #guestPool = []; // Pre-spawned native_wasm_mt_worker.mjs pool (avoids WebKit nested-Worker Atomics.wait deadlock)
  #guestPoolBuf = null;
  #guestPoolI32 = null;
  #guestPoolCount = 0;
  #guestPoolGen = 0;
  #wakeWord = null; // the scheduler's, when helpers run guest threads too (turns.mjs)
  #workerAotAcks = new Map(); // module number or batch key -> {remaining, resolve}
  #aotBatch = []; // queued MT AOT modules waiting for batched broadcast
  #aotBatchTimer = null;
  #aotBatchSeq = 1;
  #jitBroadcastGen = 0;
  #jitBroadcastQueue = [];
  #output;
  #table; // the blocks of the modules made ahead of time and of the live JIT's
  #jitGate; // JIT_GATE's exports
  #tableFree = []; // [base, count]: runs of #table let go of, by base, none adjacent
  #aotLoaders = []; // aot()'s loads, by image
  #regionCache = new Map(); // region header -> {ptr, size} kept in translator Wasm linear memory
  #regionCacheBytes = 0;
  #started = false;
  #inMain = false;
  #wake = null; // resolves the wait of a step that had nothing to do
  #input = []; // standard input not yet taken
  #inputEnded = false; // no more comes
  #inputClosed = false; // and the module was told so
  #size = null; // the terminal's size, when it changed before the instance started
  #snapshotSize = 0n;
  #baseSources = new Map(); // url -> { size, readRange, etag }
  #openBases = [];          // handle -> { size, readRange }
  #baseOpener = null;       // optional (url, etag) => { size, readRange }
  #snapshotRead = null; // (offset: bigint, length: number, dst: Uint8Array) => number (0 or -errno)
  #snapshotEmit = null; // (chunk: Uint8Array) => void
  #asyncSnapshot = null; // cooperative async range cache for pages without COOP/COEP / SharedArrayBuffer
  #capture = null; // keep the guest between slices while Web Crypto prepares a snapshot
  #snapshotError = ''; // why the last snapshot() gave null (snapshotError)
  #activeSteps = 0; // count of runnable CPU slices (next === 0n), for host idle/active detection
  #packs = new Map(); // name -> registered Wasm address and length, never the caller's mutable buffer
  #imageRead = null;    // (offset: bigint, length: number, dst: Uint8Array) => number (0 or -errno)
  #aheadWorker = null;  // reads the lazy sources ahead (readAhead)
  #asyncImage = null;   // non-blocking async range cache for rootfs.pack (per-thread kernel I/O park)
  #nativeWasm = new Map(); // proc -> { rawBytes, mod, instance, memory, actionPtr, childPtr, asyncGlobal, asyncBase, dynamicAsyncBase, mappedBytes, instrumented, stats, pendingFork, parked, parkedCall, snapCaptured }
  #nativeLdPaths = [];     // LD_LIBRARY_PATH dirs passed via -e to vmia run
  #nativeSnapReq = null;   // { exit: boolean, resolve: fn }
  #nativeSnapRestore = null; // { rawBytes, asyncBase, memBytes, pages: [{idx, data}] }

  static #parseSharedMemoryImport(buf) {
    if (!buf || buf.length < 8 || buf[0] !== 0 || buf[1] !== 0x61 || buf[2] !== 0x73 || buf[3] !== 0x6d) return null;
    const uleb = (p) => {
      let v = 0, s = 0;
      while (p < buf.length) { const b = buf[p++]; v |= (b & 0x7f) << s; if (!(b & 0x80)) return [v >>> 0, p]; s += 7; }
      return [v >>> 0, p];
    };
    const str = (p) => { const [n, q] = uleb(p); return [new TextDecoder().decode(buf.subarray(q, q + n)), q + n]; };
    let pos = 8;
    while (pos < buf.length) {
      const id = buf[pos++];
      let sz; [sz, pos] = uleb(pos);
      const end = Math.min(pos + sz, buf.length);
      if (id === 2) {
        let cnt, p = pos; [cnt, p] = uleb(p);
        for (let i = 0; i < cnt && p < end; ++i) {
          let mod, name; [mod, p] = str(p); [name, p] = str(p);
          const kind = buf[p++];
          if (kind === 0) { [, p] = uleb(p); }
          else if (kind === 1) { p++; const fl = buf[p++]; [, p] = uleb(p); if (fl & 1) [, p] = uleb(p); }
          else if (kind === 2) {
            const fl = buf[p++];
            let initial; [initial, p] = uleb(p);
            let maximum = initial;
            if (fl & 1) [maximum, p] = uleb(p);
            if (fl & 2) return {module: mod, name, initial, maximum: Math.max(maximum, initial + 16)};
          }
          else if (kind === 3) { p += 2; }
          else if (kind === 4) { p++; [, p] = uleb(p); }
        }
        return null;
      }
      pos = end;
    }
    return null;
  }

  #nativeWasmMakeInstance(proc, mod, dynamicAsyncBase, initialAsyncBase = 0, sharedMem = null, sharedMemSpec = null, rawBytes = null) {
    const asyncGlobal = dynamicAsyncBase
      ? new WebAssembly.Global({value: 'i32', mutable: true}, initialAsyncBase)
      : null;
    const vmiaImports = {
      syscall: (nr, a0, a1, a2, a3, a4, a5) =>
        this.#nativeWasmSyscall(proc, nr, a0, a1, a2, a3, a4, a5),
      syscall_noblock: (nr, a0, a1, a2, a3, a4, a5) =>
        this.#nativeWasmSyscall(proc, nr, a0, a1, a2, a3, a4, a5, true),
    };
    if (asyncGlobal) vmiaImports.__async_base = asyncGlobal;
    const importsObj = {vmia: vmiaImports};
    let importedMem = null;
    let isSharedMem = false;
    if (sharedMem && sharedMemSpec) {
      importedMem = sharedMem;
      isSharedMem = true;
      importsObj[sharedMemSpec.module] = {[sharedMemSpec.name]: sharedMem};
    } else {
      const needsEnvMem = WebAssembly.Module.imports(mod)
        .some(i => i.module === 'env' && i.name === 'memory' && i.kind === 'memory');
      if (needsEnvMem) {
        const lim = rawBytes ? parseImportedMemoryLimits(rawBytes) : null;
        isSharedMem = lim ? lim.shared : true;
        const desc = isSharedMem
          ? {initial: Math.max(lim?.initial ?? 16, 16), maximum: Math.max(lim?.maximum ?? 4096, 4096), shared: true}
          : {initial: Math.max(lim?.initial ?? 16, 16)};
        importedMem = new WebAssembly.Memory(desc);
        importsObj.env = {memory: importedMem};
      }
    }
    const instance = new WebAssembly.Instance(mod, importsObj);
    const memory = importedMem || instance.exports.memory;
    if (isSharedMem && memory && typeof instance.exports.__wasm_init_tls === 'function') {
      const prev = memory.grow(1);
      instance.exports.__wasm_init_tls((prev << 16) >>> 0);
    }
    return {instance, asyncGlobal, memory, isSharedMem};
  }

  #nativeWasmSyncMapped(proc, entry) {
    const curBytes = entry.memory.buffer.byteLength >>> 0;
    if (curBytes > entry.mappedBytes) {
      if (this.#exports.vmia_native_wasm_map) {
        // Demand-paged virtual mapping: 0 physical shadow bytes allocated until a syscall touches a chunk.
        this.#exports.vmia_native_wasm_map(proc, curBytes);
      } else {
        for (let c = entry.mappedBytes >>> 16; c < (curBytes >>> 16); c++) {
          this.#exports.vmia_native_wasm_chunk(proc, c);
        }
      }
      entry.mappedBytes = curBytes;
    }
  }

  #nativeWasmReadVfsFile(proc, entry, pathStr) {
    if (pathStr === '/proc/self/environ' && typeof this.#exports.vmia_native_wasm_arg_pack === 'function') {
      const cap = 65536;
      const tmp = this.#alloc(cap);
      if (tmp) {
        try {
          const n = this.#exports.vmia_native_wasm_arg_pack(proc, 1, tmp, cap);
          if (n > 0) return this.#bytes().slice(tmp, tmp + n);
        } finally {
          this.#exports.vmia_free(tmp);
        }
      }
      return new Uint8Array(0);
    }
    if (!entry.dlScratchBase) {
      const prevPages = entry.memory.grow(1);
      entry.dlScratchBase = (prevPages << 16) >>> 0;
      this.#nativeWasmSyncMapped(proc, entry);
    }
    const base = entry.dlScratchBase;
    const pathBytes = new TextEncoder().encode(pathStr);
    if (pathBytes.length >= 4095) return null;
    const gBuf = new Uint8Array(entry.memory.buffer);
    gBuf.set(pathBytes, base);
    gBuf[base + pathBytes.length] = 0;
    this.#nativeWasmSyncRange(proc, entry.memory, base, pathBytes.length + 1, true);
    // NR_OPENAT = 56, AT_FDCWD = -100, O_RDONLY | O_NONBLOCK = 0x800
    const fd = this.#exports.vmia_native_wasm_syscall(
      proc, 56n, -100n, BigInt(base), 0x800n, 0n, 0n, 0n, entry.actionPtr, entry.childPtr,
    );
    const openAct = this.#view().getInt32(entry.actionPtr, true);
    if (openAct === 1) throw new Exit(Number(fd & 0xffn));
    if ((openAct !== 0 && openAct !== 4) || fd < 0n) return null;
    const readBuf = base + 4096;
    const chunkCap = 61440;
    const chunks = [];
    let total = 0;
    let readErr = false;
    try {
      while (true) {
        // NR_READ = 63
        const n = this.#exports.vmia_native_wasm_syscall(
          proc, 63n, fd, BigInt(readBuf), BigInt(chunkCap), 0n, 0n, 0n, entry.actionPtr, entry.childPtr,
        );
        const readAct = this.#view().getInt32(entry.actionPtr, true);
        if (readAct === 1) throw new Exit(Number(n & 0xffn));
        if (readAct !== 0 && readAct !== 4) { readErr = true; break; }
        if (n === -4n || n === -512n) continue; // -EINTR / -ERESTARTSYS
        if (n < 0n) { readErr = true; break; }
        if (n === 0n) break;
        const len = Number(n);
        this.#nativeWasmSyncRange(proc, entry.memory, readBuf, len, false);
        const cur = new Uint8Array(entry.memory.buffer);
        chunks.push(cur.slice(readBuf, readBuf + len));
        total += len;
      }
    } finally {
      // NR_CLOSE = 57
      this.#exports.vmia_native_wasm_syscall(
        proc, 57n, fd, 0n, 0n, 0n, 0n, 0n, entry.actionPtr, entry.childPtr,
      );
    }
    if (readErr) return null;
    const out = new Uint8Array(total);
    let off = 0;
    for (const c of chunks) { out.set(c, off); off += c.length; }
    return out;
  }

  // For static fpCastEmu modules, map exported functions to their existing fpCastEmu-wrapped table slots
  // so dlsym(RTLD_DEFAULT, name) returns a callable fpCastEmu function pointer.
  #nativeWasmBindExportSlots(rawBytes, dylink) {
    const b = rawBytes instanceof Uint8Array ? rawBytes : new Uint8Array(rawBytes);
    if (b.length < 8) return;
    const readU = p => { let v = 0, s = 0; for (;;) { const x = b[p++]; v |= (x & 0x7f) << s; if (!(x & 0x80)) return [v >>> 0, p]; s += 7; } };
    const readS = p => { let v = 0, s = 0, x; do { x = b[p++]; v |= (x & 0x7f) << s; s += 7; } while (x & 0x80); if (s < 32 && (x & 0x40)) v |= (~0 << s); return [v, p]; };
    const dec = new TextDecoder();
    const funcToNames = new Map();
    let elemSec = null;
    let p = 8;
    while (p < b.length) {
      const id = b[p++]; let len; [len, p] = readU(p);
      const end = p + len;
      if (id === 7) {
        let cnt, q; [cnt, q] = readU(p);
        for (let i = 0; i < cnt; ++i) {
          let nl; [nl, q] = readU(q);
          const name = dec.decode(b.subarray(q, q + nl)); q += nl;
          const kind = b[q++];
          let idx; [idx, q] = readU(q);
          if (kind === 0 && dylink.symbols.has(name)) {
            let list = funcToNames.get(idx);
            if (!list) { list = []; funcToNames.set(idx, list); }
            list.push(name);
          }
        }
      } else if (id === 9) {
        elemSec = {start: p, end};
      }
      p = end;
    }
    if (!elemSec || funcToNames.size === 0) return;
    let [cnt, q] = readU(elemSec.start);
    for (let i = 0; i < cnt && q < elemSec.end; ++i) {
      let flags; [flags, q] = readU(q);
      if (flags !== 0 || b[q++] !== 0x41) break;
      let base; [base, q] = readS(q);
      if (b[q++] !== 0x0b) break;
      let n; [n, q] = readU(q);
      for (let j = 0; j < n; ++j) {
        let fi; [fi, q] = readU(q);
        const names = funcToNames.get(fi);
        if (names) {
          for (const name of names) {
            const sym = dylink.symbols.get(name);
            if (sym && sym.tableIdx === undefined) sym.tableIdx = (base + j) >>> 0;
          }
        }
      }
    }
  }

  #nativeWasmMakeTrampoline(table, paramTypes, resultTypes, jsFn) {
    // Minimal Wasm module: (import "e" "f" (func ...)) (export "f" (func 0))
    const encU = v => { const a = []; do { let b = v & 0x7f; v >>>= 7; if (v) b |= 0x80; a.push(b); } while (v); return a; };
    const typeBody = [0x01, 0x60, ...encU(paramTypes.length), ...paramTypes, ...encU(resultTypes.length), ...resultTypes];
    const impBody = [0x01, 0x01, 0x65, 0x01, 0x66, 0x00, 0x00];
    const expBody = [0x01, 0x01, 0x66, 0x00, 0x00];
    const bytes = new Uint8Array([
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x01, ...encU(typeBody.length), ...typeBody,
      0x02, ...encU(impBody.length), ...impBody,
      0x07, ...encU(expBody.length), ...expBody,
    ]);
    const fn = new WebAssembly.Instance(new WebAssembly.Module(bytes), {e: {f: jsFn}}).exports.f;
    const slot = table.grow(1);
    table.set(slot, fn);
    return slot >>> 0;
  }

  #nativeWasmResolveGlFallback(entry, symName) {
    const fpTable = entry.instance?.exports?.__vmia_fp_table instanceof WebAssembly.Table
      ? entry.instance.exports.__vmia_fp_table : null;
    const realTable = fpTable || (entry.instance?.exports?.__indirect_function_table instanceof WebAssembly.Table
      ? entry.instance.exports.__indirect_function_table : null);
    if (!realTable) return 0;
    let fpArity = 0;
    if (fpTable) {
      if (entry.fpTableArity === undefined) {
        for (let i = 1; i < Math.min(fpTable.length, 256); ++i) {
          const f = fpTable.get(i);
          if (typeof f === 'function') { entry.fpTableArity = f.length; break; }
        }
      }
      fpArity = entry.fpTableArity || 0;
      if (!fpArity) return 0;
    }
    if (!entry.glFallbackSlots) entry.glFallbackSlots = new Map();
    if (entry.glFallbackSlots.has(symName)) return entry.glFallbackSlots.get(symName);
    if (!entry.glCoreFns) entry.glCoreFns = new Map();
    const f32Buf = new ArrayBuffer(4);
    const f32View = new DataView(f32Buf);
    const toF32 = u => { f32View.setUint32(0, u >>> 0, true); return f32View.getFloat32(0, true); };
    const fromF32 = f => { f32View.setFloat32(0, f, true); return f32View.getUint32(0, true); };
    const callGl = (name, argTypes, ...args) => {
      // Suppress preemptive Asyncify unwinds (fuel / slice) during nested synchronous GL helper calls!
      entry.sigDepth = (entry.sigDepth || 0) + 1;
      try {
        let fn = entry.glCoreFns.get(name);
        if (fn === undefined) {
          fn = null;
          const gpa = entry.instance?.exports?.eglGetProcAddress;
          if (typeof gpa === 'function' && entry.asyncBase) {
            const scratch = (entry.asyncBase + 65408) >>> 0;
            const u8 = new Uint8Array(entry.memory.buffer);
            if (scratch + name.length + 1 <= u8.length) {
              for (let i = 0; i < name.length; ++i) u8[scratch + i] = name.charCodeAt(i);
              u8[scratch + name.length] = 0;
              const slot = gpa(scratch) >>> 0;
              if (slot && slot < realTable.length) fn = realTable.get(slot);
            }
          }
          entry.glCoreFns.set(name, fn);
        }
        if (!fn) return 0;
        if (fpTable) {
          const padded = new Array(fpArity).fill(0n);
          for (let i = 0; i < args.length && i < fpArity; ++i) {
            padded[i] = argTypes[i] === 0x7d ? BigInt(fromF32(args[i]) >>> 0) : BigInt(args[i] >>> 0);
          }
          return Number(fn(...padded) & 0xffffffffn) | 0;
        }
        return fn(...args);
      } finally {
        entry.sigDepth--;
      }
    };
    const I = 0x7f, F = 0x7d, I64 = 0x7e;
    const noop = () => {};
    const specs = {
      __vmia_gl_get_proc: [[I], [I], namePtr => {
        const p = namePtr >>> 0;
        const u8 = new Uint8Array(entry.memory.buffer);
        let end = p;
        while (end < u8.length && u8[end] !== 0 && end - p < 128) ++end;
        const n = new TextDecoder().decode(u8.slice(p, end));
        if (n === 'glDrawElementsInstanced' && this.#output?.gl?.drawElementsInstanced) {
          return this.#nativeWasmResolveGlFallback(entry, 'glDrawElementsInstanced');
        }
        if (n === 'glDepthMask' && this.#output?.gl?.depthMask) {
          return this.#nativeWasmResolveGlFallback(entry, 'glDepthMask');
        }
        const gpa = entry.instance?.exports?.eglGetProcAddress;
        if (typeof gpa === 'function') {
          entry.sigDepth = (entry.sigDepth || 0) + 1;
          try { return gpa(p) >>> 0; } finally { entry.sigDepth--; }
        }
        return 0;
      }],
      glDrawElementsInstanced: [[I, I, I, I, I], [], (mode, count, type, indices, primcount) => {
        if (primcount < 1) return;
        if (this.#output?.gl?.drawElementsInstanced) {
          callGl('glFlush', []);
          this.#output.gl.drawElementsInstanced(mode, count, type, indices >>> 0, primcount);
        } else {
          callGl('glDrawElements', [I, I, I, I], mode, count, type, indices);
        }
      }],
      glDepthMask: [[I], [], flag => {
        callGl('glFlush', []);
        this.#output?.gl?.depthMask?.(flag);
      }],
      glBindFragDataLocation: [[I, I, I], [], noop],
      glBindAttribLocation: [[I, I, I], [], noop],
      glTexBuffer: [[I, I, I], [], (target, internalFmt, bufId) => {
        callGl('glBindBuffer', [I, I], 0x8C2A, bufId);
        callGl('glFlush', []);
        this.#output?.gl?.texBuffer?.(target, internalFmt);
      }],
      glPointSize: [[F], [], noop],
      glPrimitiveRestartIndex: [[I], [], noop],
      glValidateProgram: [[I], [], noop],
      glBeginQuery: [[I, I], [], noop],
      glEndQuery: [[I], [], noop],
      glBlendColor: [[F, F, F, F], [], noop],
      glClearBufferiv: [[I, I, I], [], noop],
      glClearBufferuiv: [[I, I, I], [], noop],
      glClearBufferfv: [[I, I, I], [], (buf, _db, ptr) => {
        const p = ptr >>> 0;
        if (!p) return;
        const dv = new DataView(entry.memory.buffer);
        if (buf === 0x1800) {
          callGl('glClearColor', [F, F, F, F], dv.getFloat32(p, true), dv.getFloat32(p + 4, true), dv.getFloat32(p + 8, true), dv.getFloat32(p + 12, true));
          callGl('glClear', [I], 0x4000);
        } else if (buf === 0x1801) {
          callGl('glClearDepthf', [F], dv.getFloat32(p, true));
          callGl('glClear', [I], 0x0100);
        }
      }],
      glClearBufferfi: [[I, I, F, I], [], (_buf, _db, d, s) => {
        callGl('glClearDepthf', [F], d);
        callGl('glClearStencil', [I], s);
        callGl('glClear', [I], 0x0500);
      }],
      glDrawArraysInstanced: [[I, I, I, I], [], (mode, first, count, instCount) => {
        if (instCount < 1) return;
        if (this.#output?.gl?.drawArraysInstanced) {
          callGl('glFlush', []);
          this.#output.gl.drawArraysInstanced(mode, first, count, instCount);
        } else {
          callGl('glDrawArrays', [I, I, I], mode, first, count);
        }
      }],
      glDrawRangeElements: [[I, I, I, I, I, I], [], (mode, _s, _e, count, type, idx) => {
        callGl('glDrawElements', [I, I, I, I], mode, count, type, idx);
      }],
      glUniform1fv: [[I, I, I], [], (loc, cnt, ptr) => {
        if (cnt >= 1 && ptr) callGl('glUniform1f', [I, F], loc, new DataView(entry.memory.buffer).getFloat32(ptr >>> 0, true));
      }],
      glUniform1iv: [[I, I, I], [], (loc, cnt, ptr) => {
        if (cnt >= 1 && ptr) callGl('glUniform1i', [I, I], loc, new DataView(entry.memory.buffer).getInt32(ptr >>> 0, true));
      }],
      glUniform2i: [[I, I, I], [], (loc, v0, v1) => {
        if (this.#output?.gl?.uniform2i) {
          callGl('glFlush', []);
          this.#output.gl.uniform2i(loc, v0, v1);
        } else {
          callGl('glUniform2f', [I, F, F], loc, v0, v1);
        }
      }],
      glUniform3i: [[I, I, I, I], [], (loc, v0, v1, v2) => callGl('glUniform3f', [I, F, F, F], loc, v0, v1, v2)],
      glUniform4i: [[I, I, I, I, I], [], (loc, v0, v1, v2, v3) => callGl('glUniform4f', [I, F, F, F, F], loc, v0, v1, v2, v3)],
      glUniform1ui: [[I, I], [], (loc, v0) => callGl('glUniform1i', [I, I], loc, v0)],
      glUniform2ui: [[I, I, I], [], (loc, v0, v1) => callGl('glUniform2f', [I, F, F], loc, v0 >>> 0, v1 >>> 0)],
      glUniform3ui: [[I, I, I, I], [], (loc, v0, v1, v2) => callGl('glUniform3f', [I, F, F, F], loc, v0 >>> 0, v1 >>> 0, v2 >>> 0)],
      glUniform4ui: [[I, I, I, I, I], [], (loc, v0, v1, v2, v3) => callGl('glUniform4f', [I, F, F, F, F], loc, v0 >>> 0, v1 >>> 0, v2 >>> 0, v3 >>> 0)],
      glVertexAttribIPointer: [[I, I, I, I, I], [], (idx, sz, type, stride, ptr) => {
        if (this.#output?.gl?.vertexAttribIPointer) {
          callGl('glFlush', []);
          this.#output.gl.vertexAttribIPointer(idx, sz, type, stride, ptr >>> 0);
        } else {
          callGl('glVertexAttribPointer', [I, I, I, I, I, I], idx, sz, type, 0, stride, ptr);
        }
      }],
      glStencilFuncSeparate: [[I, I, I, I], [], (_f, func, ref, mask) => callGl('glStencilFunc', [I, I, I], func, ref, mask)],
      glStencilMaskSeparate: [[I, I], [], (_f, mask) => callGl('glStencilMask', [I], mask)],
    };
    const spec = specs[symName];
    if (!spec) return 0;
    try {
      let slot;
      if (fpTable) {
        const pTypes = spec[0];
        const rTypes = spec[1];
        const rawFn = spec[2];
        const wrappedFn = (...bigArgs) => {
          const decoded = new Array(pTypes.length);
          for (let i = 0; i < pTypes.length; ++i) {
            const lo = Number(bigArgs[i] & 0xffffffffn) >>> 0;
            decoded[i] = pTypes[i] === F ? toF32(lo) : (lo | 0);
          }
          const res = rawFn(...decoded);
          return rTypes.length ? BigInt((res || 0) >>> 0) : 0n;
        };
        slot = this.#nativeWasmMakeTrampoline(fpTable, new Array(fpArity).fill(I64), [I64], wrappedFn);
      } else {
        slot = this.#nativeWasmMakeTrampoline(realTable, spec[0], spec[1], spec[2]);
      }
      entry.glFallbackSlots.set(symName, slot);
      return slot;
    } catch {
      return 0;
    }
  }

  #nativeWasmInitDylink(proc, entry) {
    if (!entry.pendingDylinkInit) return true;
    entry.pendingDylinkInit = false;
    entry.inInit = (entry.inInit || 0) + 1;
    try {
      return this.#nativeWasmInitDylinkBody(proc, entry);
    } finally {
      entry.inInit--;
    }
  }

  #nativeWasmInitDylinkBody(proc, entry) {
    const ctx = entry.dylink;
    if (entry.pendingSnapRestore) {
      const snap = entry.pendingSnapRestore;
      entry.pendingSnapRestore = null;
      const mem = entry.memory;
      const needPages = snap.memBytes > mem.buffer.byteLength
        ? (snap.memBytes - mem.buffer.byteLength) >>> 16 : 0;
      if (needPages > 0) mem.grow(needPages);
      const restoredMain = ctx.restoreFromSnapshot(
        snap.dylinkMeta, entry.mod, entry.isPicMain, entry.dynamicAsyncBase,
      );
      if (restoredMain) entry.instance = restoredMain;
      const dst = new Uint8Array(mem.buffer);
      dst.fill(0, 0, snap.memBytes);
      for (const {idx, data} of snap.pages) {
        dst.set(data, idx * 65536);
      }
      entry.asyncBase = snap.asyncBase;
      if (entry.mainThread) entry.mainThread.asyncBase = snap.asyncBase;
      if (entry.asyncGlobal) entry.asyncGlobal.value = snap.asyncBase;
      if (snap.stackPointer) {
        const spGlobal = entry.instance?.exports?.__stack_pointer instanceof WebAssembly.Global
          ? entry.instance.exports.__stack_pointer : ctx.stackPointer;
        if (spGlobal) spGlobal.value = snap.stackPointer >>> 0;
      }
      if (snap.dylinkMeta?.tlsBase && entry.instance?.exports?.__tls_base instanceof WebAssembly.Global) {
        try { entry.instance.exports.__tls_base.value = snap.dylinkMeta.tlsBase >>> 0; } catch {}
      }
      new DataView(mem.buffer).setInt32(snap.asyncBase, 2, true); // REWINDING
      this.#nativeWasmSyncMapped(proc, entry);
      if (Array.isArray(snap.dylinkMeta?.threads) && snap.dylinkMeta.threads.length > 0 && entry.isSharedMem) {
        for (const t of snap.dylinkMeta.threads) {
          this.#spawnNativeMtWorker(proc, entry, {
            fnIdx: t.fnIdx >>> 0,
            stackTop: t.sp >>> 0,
            arg: t.arg >>> 0,
            tlsTp: t.tlsTp >>> 0,
            ctid: t.ctid >>> 0,
            guestTlsBase: t.tlsBase >>> 0,
            asyncBase: t.asyncBase >>> 0,
            restoring: true,
          });
        }
      }
      return true;
    }
    const info = entry.dylinkInfo;
    // Load NEEDED shared libraries from guest VFS before instantiating PIC main module
    for (const dep of info.needed) {
      const r = ctx.loadLibrary(dep, 0x102 /* RTLD_NOW | RTLD_GLOBAL */, false);
      if (!r.handle) {
        this.#output?.stderr?.(new TextEncoder().encode(`vmia: ${r.error}\n`));
        return false;
      }
    }
    const mainMemBase = ctx.allocPages(Math.max(info.memSize, 64), info.memAlign);
    const mainTableBase = ctx.allocTable(info.tableSize);
    const mainImports = ctx.buildImports(entry.mod, mainMemBase, mainTableBase, entry.dynamicAsyncBase);
    const inst = new WebAssembly.Instance(entry.mod, mainImports);
    entry.instance = inst;
    ctx.mainModule = entry.mod;
    ctx.mainInstance = inst;
    ctx.mainMemBase = mainMemBase;
    ctx.mainMemSize = info.memSize >>> 0;
    ctx.mainTableBase = mainTableBase;
    ctx.mainTableSize = info.tableSize >>> 0;
    ctx.mainDynamicAsyncBase = entry.dynamicAsyncBase;
    ctx.registerExports(inst, mainMemBase, true);

    // Pass 1: apply ALL data relocations across all NEEDED libraries and main BEFORE any ctors run.
    for (const lib of ctx.libs.values()) {
      if (typeof lib.instance.exports.__wasm_apply_data_relocs === 'function') {
        lib.instance.exports.__wasm_apply_data_relocs();
      }
    }
    if (typeof inst.exports.__wasm_apply_data_relocs === 'function') {
      inst.exports.__wasm_apply_data_relocs();
    }
    // Initialize Wasm TLS (__tls_base) for PIC binaries compiled with +atomics so _Thread_local never aliases addr 0!
    if (typeof inst.exports.__wasm_init_tls === 'function') {
      inst.exports.__wasm_init_tls(ctx.allocPages(64, 4));
    } else if (inst.exports.__tls_base instanceof WebAssembly.Global && (inst.exports.__tls_base.value >>> 0) === 0) {
      try { inst.exports.__tls_base.value = ctx.allocPages(64, 4); } catch {}
    }
    // Initialize musl libc (TLS / page_size / argv / envp) BEFORE any .so or main constructor runs!
    if (typeof inst.exports.__vmia_init_libc_once === 'function') {
      inst.exports.__vmia_init_libc_once();
    }
    // Pass 2: run constructors for all NEEDED libraries, then main.
    for (const lib of ctx.libs.values()) {
      if (typeof lib.instance.exports.__wasm_call_ctors === 'function') {
        lib.instance.exports.__wasm_call_ctors();
      }
    }
    if (typeof inst.exports.__wasm_call_ctors === 'function') {
      inst.exports.__wasm_call_ctors();
    }
    this.#nativeWasmSyncMapped(proc, entry);
    return true;
  }

  #nativeWasmLoad(proc, ptr, size) {
    let actionPtr = 0;
    let childPtr = 0;
    try {
      const rawBytes = this.#bytes().slice(ptr, ptr + size);
      const preMeta = readVmiaMeta(rawBytes);
      const isPreInstrumented = !!(preMeta && (preMeta.flags & VMIA_META_PRE_INSTRUMENTED));
      const fpBytes = (isPreInstrumented || this.#output.fpCastEmu === false)
        ? rawBytes
        : emulateFpCasts(rawBytes, {
            skipFloatSigs: this.#output.fpCastSkipFloat !== false,
          });
      const fpCastEmu = isPreInstrumented
        ? !!(preMeta.flags & VMIA_META_HAS_FPCAST_EMU)
        : (fpBytes !== rawBytes);
      const sharedSpec = Vmia.#parseSharedMemoryImport(rawBytes);
      const isShared = !!(sharedSpec && typeof SharedArrayBuffer !== 'undefined');
      const res = this.#output.nativeWasmInstrument === false
        ? {
            bytes: fpBytes,
            dynamicAsyncBase: false,
            asyncBase: 0,
            instrumented: false,
            stats: {
              hasMeta: !!preMeta,
              fastBypass: true,
              preInstrumented: false,
              totalFuncs: 0,
              rewrittenFuncs: 0,
              passthroughBytes: fpBytes.length,
              totalCodeBytes: 0,
            },
          }
        : instrumentNativeWasm(fpBytes, {
            extended: true,
            loopFuel: isShared ? false : this.#output.loopFuel,
          });
      this.#output.nativeWasmStats?.(res.stats, rawBytes.length, res.bytes.length);
      const mod = new WebAssembly.Module(res.bytes);
      const dylinkInfo = parseDylinkSection(mod);
      actionPtr = this.#alloc(4);
      childPtr = this.#alloc(4);
      let inst = null;
      let asyncGlobal = null;
      let mem = null;
      let dylink = null;
      let isPicMain = false;
      let isSharedMem = false;
      let pendingDylinkInit = false;

      if (dylinkInfo) {
        isPicMain = true;
        pendingDylinkInit = true;
        asyncGlobal = res.dynamicAsyncBase
          ? new WebAssembly.Global({value: 'i32', mutable: true}, 0)
          : null;
        const stackPages = 4; // 256 KiB stack at [65536 .. 65536 + 262144)
        const initPages = Math.max(16, 1 + stackPages + ((dylinkInfo.memSize + 65535) >>> 16));
        mem = new WebAssembly.Memory({initial: initPages});
        const table = new WebAssembly.Table({
          initial: Math.max(dylinkInfo.tableSize + 64, 64),
          element: 'anyfunc',
        });
        const stackPointer = new WebAssembly.Global(
          {value: 'i32', mutable: true},
          65536 + stackPages * 65536,
        );
        dylink = new WasmDylinkContext({
          memory: mem,
          table,
          stackPointer,
          asyncGlobal,
          syscallFn: (nr, a0, a1, a2, a3, a4, a5, noblock = false) =>
            this.#nativeWasmSyscall(proc, nr, a0, a1, a2, a3, a4, a5, noblock),
          readFileFn: pathStr => {
            const e = this.#nativeWasm.get(proc);
            return e ? this.#nativeWasmReadVfsFile(proc, e, pathStr) : null;
          },
        });
        dylink.isPicMain = true;
      } else {
        let sharedMem = null;
        if (isShared) {
          sharedMem = new WebAssembly.Memory({
            initial: sharedSpec.initial,
            maximum: sharedSpec.maximum,
            shared: true,
          });
        }
        const made = this.#nativeWasmMakeInstance(proc, mod, res.dynamicAsyncBase, 0, sharedMem, sharedSpec, res.bytes);
        inst = made.instance;
        asyncGlobal = made.asyncGlobal;
        mem = made.memory;
        isSharedMem = made.isSharedMem;
        if (!mem) {
          this.#exports.vmia_free(actionPtr);
          this.#exports.vmia_free(childPtr);
          return 0;
        }
        if (isShared && this.#workers.length > 0) {
          this.#exports.vmia_native_wasm_set_shared?.(proc, 1);
          for (const w of this.#workers) {
            w.postMessage({
              type: 'native_wasm_load',
              proc,
              mod,
              memory: sharedMem,
              sharedSpec,
              dynamicAsyncBase: res.dynamicAsyncBase,
              instrumented: res.instrumented,
            });
          }
        }
        const table = inst.exports.__indirect_function_table instanceof WebAssembly.Table
          ? inst.exports.__indirect_function_table
          : new WebAssembly.Table({initial: 64, element: 'anyfunc'});
        const stackPointer = inst.exports.__stack_pointer instanceof WebAssembly.Global
          ? inst.exports.__stack_pointer
          : new WebAssembly.Global({value: 'i32', mutable: true}, 65536 + 262144);
        dylink = new WasmDylinkContext({
          memory: mem,
          table,
          stackPointer,
          asyncGlobal,
          syscallFn: (nr, a0, a1, a2, a3, a4, a5, noblock = false) =>
            this.#nativeWasmSyscall(proc, nr, a0, a1, a2, a3, a4, a5, noblock),
          readFileFn: pathStr => {
            const e = this.#nativeWasm.get(proc);
            return e ? this.#nativeWasmReadVfsFile(proc, e, pathStr) : null;
          },
        });
        dylink.mainModule = mod;
        dylink.mainRawBytes = rawBytes;
        dylink.mainInstance = inst;
        dylink.mainMemBase = 0;
        dylink.mainTableBase = 0;
        dylink.mainDynamicAsyncBase = res.dynamicAsyncBase;
        dylink.registerExports(inst, 0, true);
        this.#nativeWasmBindExportSlots(rawBytes, dylink);
      }
      if (dylink && this.#nativeLdPaths.length > 0) {
        dylink.seedSearchPaths = [...this.#nativeLdPaths];
      }

      let asyncBase = res.asyncBase;
      let pendingSnapRestore = null;
      if (this.#nativeSnapRestore) {
        const snap = this.#nativeSnapRestore;
        this.#nativeSnapRestore = null;
        if (isPicMain || snap.dylinkMeta) {
          // Defer restoration to #nativeWasmInitDylink so VFS reads for loaded .so files work cleanly.
          pendingSnapRestore = snap;
          pendingDylinkInit = true;
          asyncBase = snap.asyncBase;
        } else {
          const needPages = snap.memBytes > mem.buffer.byteLength
            ? (snap.memBytes - mem.buffer.byteLength) >>> 16 : 0;
          if (needPages > 0) mem.grow(needPages);
          const dst = new Uint8Array(mem.buffer);
          dst.fill(0);
          for (const {idx, data} of snap.pages) {
            dst.set(data, idx * 65536);
          }
          if (!res.dynamicAsyncBase && snap.asyncBase !== res.asyncBase) {
            throw new Error('native wasm snapshot asyncBase mismatch');
          }
          asyncBase = snap.asyncBase;
          if (asyncGlobal) asyncGlobal.value = asyncBase;
          if (snap.stackPointer) {
            const spGlobal = inst?.exports?.__stack_pointer instanceof WebAssembly.Global
              ? inst.exports.__stack_pointer : dylink?.stackPointer;
            if (spGlobal) spGlobal.value = snap.stackPointer >>> 0;
          }
          new DataView(mem.buffer).setInt32(asyncBase, 2, true); // REWINDING
        }
      } else if (res.dynamicAsyncBase) {
        // Dynamically allocate 1 dedicated 64 KiB page at the top of guest memory for async_stack:
        // zero collision with guest data/stack, no --global-base linker flag required!
        const prevPages = mem.grow(1);
        asyncBase = (prevPages << 16) >>> 0;
        asyncGlobal.value = asyncBase;
      }
      // Note: if execve() is replacing an existing entry on `proc`, #nativeWasmSyscall will
      // detect `this.#nativeWasm.get(proc) !== entry`, free the old entry's actionPtr/childPtr,
      // and yield to run the new image on the next slice.
      const mainThread = {
        tid: 0, isMain: true, fn: 0, arg: 0, tp: null, ctid: 0,
        asyncBase, sp: null, state: 'RUNNABLE',
        parked: false, parkedCall: null, postRewindRestartCall: null,
        yielded: false, yieldRet: 0n, exited: null,
      };
      let guestPoolGen = 0;
      if (isSharedMem && this.#guestPool.length > 0 && this.#guestPoolI32) {
        guestPoolGen = ++this.#guestPoolGen;
        for (let i = 0; i < this.#guestPoolCount; ++i) {
          Atomics.store(this.#guestPoolI32, i * POOL_STRIDE, 0);
        }
        for (const pw of this.#guestPool) {
          pw.postMessage({type: 'bind_guest', guestGen: guestPoolGen, proc, guestModule: mod, guestMemory: mem});
        }
      }
      this.#nativeWasm.set(proc, {
        rawBytes, mod, instance: inst, memory: mem, actionPtr, childPtr,
        asyncGlobal, asyncBase, dynamicAsyncBase: res.dynamicAsyncBase,
        mappedBytes: mem.buffer.byteLength >>> 0,
        memoryLimit: (isSharedMem && sharedSpec ? sharedSpec.maximum : 65536) * 65536,
        instrumented: res.instrumented, fpCastEmu, stats: res.stats, isShared,
        pendingFork: null, parked: false, parkedCall: null, snapCaptured: false, yielded: false,
        dylink, dylinkInfo, isPicMain, isSharedMem, pendingDylinkInit, pendingSnapRestore,
        dlScratchBase: 0, guestWorkers: new Set(), guestPoolGen, guestThreadSpawned: false, mtWorkers: new Set(), stwSab: null, stw: null,
        mainThread, threads: new Map(), curTid: 0,
      });
      return mem.buffer.byteLength >>> 0;
    } catch {
      if (actionPtr) this.#exports.vmia_free(actionPtr);
      if (childPtr) this.#exports.vmia_free(childPtr);
      return 0;
    }
  }

  // O(len) targeted byte-range sync between guest linear memory and VMIA WasmSpace chunks.
  #nativeWasmSyncRange(proc, guestMem, addr, len, toKernel) {
    let a = Number(addr) >>> 0;
    let rem = Number(len) >>> 0;
    if (!rem) return;
    const guestBuf = new Uint8Array(guestMem.buffer);
    if (a >= guestBuf.byteLength) return;
    if (a + rem > guestBuf.byteLength) rem = guestBuf.byteLength - a;
    while (rem > 0) {
      const c = a >>> 16;
      const offInChunk = a & 0xffff;
      const take = Math.min(rem, 65536 - offInChunk);
      if (c > 0) {
        const hostPtr = this.#exports.vmia_native_wasm_chunk(proc, c) >>> 0;
        if (hostPtr) {
          const vmiaBytes = this.#bytes();
          if (toKernel) vmiaBytes.set(guestBuf.subarray(a, a + take), hostPtr + offInChunk);
          else guestBuf.set(vmiaBytes.subarray(hostPtr + offInChunk, hostPtr + offInChunk + take), a);
        }
      }
      a += take;
      rem -= take;
    }
  }

  #nativeWasmSyncCstr(proc, guestMem, addr, limit = 4096) {
    const a = Number(addr) >>> 0;
    const guestBuf = new Uint8Array(guestMem.buffer);
    if (a === 0 || a >= guestBuf.byteLength) return;
    const max = Math.min(limit, guestBuf.byteLength - a);
    let len = 0;
    while (len < max && guestBuf[a + len] !== 0) ++len;
    this.#nativeWasmSyncRange(proc, guestMem, a, Math.min(len + 1, max), true);
  }

  #nativeWasmSyncAll(proc, guestMem, toKernel) {
    const entry = this.#nativeWasm.get(proc);
    const skipChunk = (!toKernel && entry?.dynamicAsyncBase) ? (entry.asyncBase >>> 16) : -1;
    const guestBuf = new Uint8Array(guestMem.buffer);
    let savedAsync = null;
    if (!toKernel && entry && !entry.dynamicAsyncBase && entry.asyncBase && entry.asyncBase + 24 <= guestBuf.byteLength) {
      const sp = new DataView(guestMem.buffer).getInt32(entry.asyncBase + 4, true) >>> 0;
      const saveEnd = Math.min(guestBuf.byteLength, Math.max(entry.asyncBase + 24, sp));
      if (saveEnd > entry.asyncBase) savedAsync = guestBuf.slice(entry.asyncBase, saveEnd);
    }
    const chunks = guestBuf.byteLength >>> 16;
    for (let c = 1; c < chunks; ++c) {
      if (c === skipChunk) continue; // never clobber the live Asyncify unwind stack page
      const hostPtr = this.#exports.vmia_native_wasm_chunk(proc, c) >>> 0;
      if (!hostPtr) continue;
      const off = c * 65536;
      const vmiaBytes = this.#bytes();
      if (toKernel) vmiaBytes.set(guestBuf.subarray(off, off + 65536), hostPtr);
      else guestBuf.set(vmiaBytes.subarray(hostPtr, hostPtr + 65536), off);
    }
    if (savedAsync) guestBuf.set(savedAsync, entry.asyncBase);
  }

  // Targeted per-syscall memory sync (Linux aarch64/asm-generic syscall numbers).
  // Returns true if handled with exact range sync, false to fall back to full sync.
  #nativeWasmSyncSyscall(proc, guestMem, nr, a0, a1, a2, a3, a4, a5, toKernel, retVal = 0n) {
    const n = Number(nr);
    switch (n) {
      // Pure scalar syscalls: 0 bytes synced even if guest heap is 500 MB!
      case 19: case 20: case 23: case 24: case 32: case 46: case 47: case 55: case 57: case 62:
      case 81: case 82: case 83: case 93: case 94: case 124: case 129: case 131:
      case 166: case 172: case 173: case 174: case 175: case 176: case 177: case 178:
      case 198: case 201: case 210: case 215: case 226: case 233:
        return true;
      case 222: { // mmap (device MAP_SHARED | MAP_FIXED mappings such as /dev/dri/renderD128)
        const len = Number(a1) >>> 0;
        const flags = Number(a3) >>> 0;
        const fd = Number(a4) | 0;
        if (toKernel) {
          const addr = Number(a0) >>> 0;
          if (addr && len > 0 && (flags & 0x10)) {
            // Advance native_wasm_mem_bytes before kernel mm_map installs the device mapping.
            this.#exports.vmia_native_wasm_chunk(proc, ((addr + len - 1) >>> 16));
          }
        } else if (retVal >= 0n && (flags & 1) && fd >= 0 && len > 0) {
          const addr = Number(retVal) >>> 0;
          const entry = this.#nativeWasm.get(proc);
          if (entry) {
            if (!entry.sharedMaps) entry.sharedMaps = [];
            entry.sharedMaps = entry.sharedMaps.filter((m) => !(m.addr === addr && m.len === len));
            entry.sharedMaps.push({ fd, addr, len });
          }
          this.#nativeWasmSyncRange(proc, guestMem, addr, len, false);
        }
        return true;
      }
      case 25: { // fcntl (pointer args for F_GETLK/F_SETLK/F_SETLKW/F_OFD_* and F_GETOWN_EX/F_SETOWN_EX)
        const cmd = Number(a1) | 0;
        if (cmd === 5 || cmd === 6 || cmd === 7 || cmd === 36 || cmd === 37 || cmd === 38) {
          if (a2) this.#nativeWasmSyncRange(proc, guestMem, a2, 32, toKernel);
        } else if (cmd === 15 || cmd === 16) {
          if (a2) this.#nativeWasmSyncRange(proc, guestMem, a2, 8, toKernel);
        }
        return true;
      }
      case 21: // epoll_ctl (struct epoll_event = 16 bytes on aarch64/wasm32)
        if (toKernel && a3) this.#nativeWasmSyncRange(proc, guestMem, a3, 16, true);
        return true;
      case 22: // epoll_pwait
        if (toKernel && a4) this.#nativeWasmSyncRange(proc, guestMem, a4, 8, true);
        if (!toKernel && retVal > 0n && a1) {
          this.#nativeWasmSyncRange(proc, guestMem, a1, Number(retVal) * 16, false);
        }
        return true;
      case 29: { // ioctl (Linux _IOC_SIZE(req) + legacy TTY/socket ioctls + DRM virtgpu nested pointers)
        const req = Number(a1) >>> 0;
        let size = (req >>> 16) & 0x3fff;
        if (size === 0) {
          if (req === 0x5401 || req === 0x5402 || req === 0x5403 || req === 0x5404) size = 60; // TCGETS/TCSETS*
          else if (req === 0x5413 || req === 0x5414) size = 8; // TIOCGWINSZ/TIOCSWINSZ
          else if (req === 0x541b || req === 0x5421 || req === 0x540f || req === 0x5410) size = 4; // FIONREAD/FIONBIO/TIOCGPGRP/TIOCSPGRP
          else if (a2) return false; // unlisted legacy ioctl with pointer arg: fall back to full sync
        }
        if (a2 && size > 0) this.#nativeWasmSyncRange(proc, guestMem, a2, size, toKernel);
        if (a2 && ((req >>> 8) & 0xff) === 0x64) {
          const drmNr = req & 0xff;
          const base = Number(a2) >>> 0;
          const dv = new DataView(guestMem.buffer);
          const blen = guestMem.buffer.byteLength;
          if (toKernel) {
            if (drmNr === 0x4b && base + 16 <= blen) { // VIRTGPU_CONTEXT_INIT
              const numParams = dv.getUint32(base, true);
              const ptr = Number(dv.getBigUint64(base + 8, true)) >>> 0;
              if (ptr && numParams > 0) this.#nativeWasmSyncRange(proc, guestMem, ptr, numParams * 16, true);
            } else if (drmNr === 0x42 && base + 32 <= blen) { // VIRTGPU_EXECBUFFER
              const cmdSize = dv.getUint32(base + 4, true);
              const cmdPtr = Number(dv.getBigUint64(base + 8, true)) >>> 0;
              const boPtr = Number(dv.getBigUint64(base + 16, true)) >>> 0;
              const numBo = dv.getUint32(base + 24, true);
              if (cmdPtr && cmdSize > 0) this.#nativeWasmSyncRange(proc, guestMem, cmdPtr, cmdSize, true);
              if (boPtr && numBo > 0) this.#nativeWasmSyncRange(proc, guestMem, boPtr, numBo * 4, true);
            } else if (drmNr === 0x4a && base + 40 <= blen) { // VIRTGPU_RESOURCE_CREATE_BLOB
              const cmdSize = dv.getUint32(base + 28, true);
              const cmdPtr = Number(dv.getBigUint64(base + 32, true)) >>> 0;
              if (cmdPtr && cmdSize > 0) this.#nativeWasmSyncRange(proc, guestMem, cmdPtr, cmdSize, true);
            }
          } else if (drmNr === 0x48 && retVal === 0n) { // VIRTGPU_WAIT: pull host-written DRM reply blobs
            const entry = this.#nativeWasm.get(proc);
            const fd = Number(a0) | 0;
            if (entry?.sharedMaps?.length) {
              for (const m of entry.sharedMaps) {
                if (m.fd === fd) this.#nativeWasmSyncRange(proc, guestMem, m.addr, m.len, false);
              }
            }
          }
        }
        return true;
      }
      case 73: { // ppoll
        const nfds = Number(a1) >>> 0;
        if (a0 && nfds > 0) this.#nativeWasmSyncRange(proc, guestMem, a0, nfds * 8, toKernel);
        if (a2) this.#nativeWasmSyncRange(proc, guestMem, a2, 16, toKernel);
        if (toKernel && a3) this.#nativeWasmSyncRange(proc, guestMem, a3, 8, true);
        return true;
      }
      case 199: // socketpair
        if (!toKernel && retVal === 0n && a3) this.#nativeWasmSyncRange(proc, guestMem, a3, 8, false);
        return true;
      case 200: // bind
      case 203: // connect
        if (toKernel && a1 && a2 > 0n) this.#nativeWasmSyncRange(proc, guestMem, a1, a2, true);
        return true;
      case 202: case 204: case 205: { // accept / getsockname / getpeername
        if (toKernel) {
          if (a2) this.#nativeWasmSyncRange(proc, guestMem, a2, 4, true);
        } else if (retVal >= 0n && a2) {
          const lenAddr = Number(a2) >>> 0;
          const dv = new DataView(guestMem.buffer);
          const hasLen = lenAddr + 4 <= guestMem.buffer.byteLength;
          const inLen = hasLen ? dv.getUint32(lenAddr, true) : 0;
          this.#nativeWasmSyncRange(proc, guestMem, a2, 4, false);
          if (a1 && hasLen) {
            const outLen = dv.getUint32(lenAddr, true);
            const take = Math.min(inLen, outLen);
            if (take > 0) this.#nativeWasmSyncRange(proc, guestMem, a1, take, false);
          }
        }
        return true;
      }
      case 206: // sendto
        if (toKernel) {
          if (a1 && a2 > 0n) this.#nativeWasmSyncRange(proc, guestMem, a1, a2, true);
          if (a4 && a5 > 0n) this.#nativeWasmSyncRange(proc, guestMem, a4, a5, true);
        }
        return true;
      case 207: { // recvfrom
        if (toKernel) {
          if (a5) this.#nativeWasmSyncRange(proc, guestMem, a5, 4, true);
        } else if (retVal >= 0n) {
          const payTake = a2 <= 0n ? 0n : (retVal > a2 ? a2 : retVal);
          if (a1 && payTake > 0n) this.#nativeWasmSyncRange(proc, guestMem, a1, payTake, false);
          if (a5) {
            const lenAddr = Number(a5) >>> 0;
            const dv = new DataView(guestMem.buffer);
            const hasLen = lenAddr + 4 <= guestMem.buffer.byteLength;
            const inLen = hasLen ? dv.getUint32(lenAddr, true) : 0;
            this.#nativeWasmSyncRange(proc, guestMem, a5, 4, false);
            if (a4 && hasLen) {
              const outLen = dv.getUint32(lenAddr, true);
              const take = Math.min(inLen, outLen);
              if (take > 0) this.#nativeWasmSyncRange(proc, guestMem, a4, take, false);
            }
          }
        }
        return true;
      }
      case 208: // setsockopt
        if (toKernel && a3 && a4 > 0n) this.#nativeWasmSyncRange(proc, guestMem, a3, a4, true);
        return true;
      case 209: { // getsockopt
        if (toKernel) {
          if (a4) this.#nativeWasmSyncRange(proc, guestMem, a4, 4, true);
        } else if (retVal === 0n && a4) {
          const lenAddr = Number(a4) >>> 0;
          const dv = new DataView(guestMem.buffer);
          const hasLen = lenAddr + 4 <= guestMem.buffer.byteLength;
          const inLen = hasLen ? dv.getUint32(lenAddr, true) : 0;
          this.#nativeWasmSyncRange(proc, guestMem, a4, 4, false);
          if (a3 && hasLen) {
            const outLen = dv.getUint32(lenAddr, true);
            const take = Math.min(inLen, outLen);
            if (take > 0) this.#nativeWasmSyncRange(proc, guestMem, a3, take, false);
          }
        }
        return true;
      }
      case 211: case 212: { // sendmsg / recvmsg (Linux 64-bit msghdr = 56 bytes, iovec = 16 bytes)
        const mhAddr = Number(a1) >>> 0;
        if (!mhAddr) return true;
        const dv = new DataView(guestMem.buffer);
        if (mhAddr + 56 > guestMem.buffer.byteLength) return false;
        const namePtr = Number(dv.getBigUint64(mhAddr + 0, true)) >>> 0;
        const nameLen = dv.getUint32(mhAddr + 8, true);
        const iovPtr = Number(dv.getBigUint64(mhAddr + 16, true)) >>> 0;
        const iovLenBig = dv.getBigUint64(mhAddr + 24, true);
        if (iovPtr && iovLenBig > 64n) return false;
        const iovLen = Number(iovLenBig) >>> 0;
        if (iovPtr && iovLen > 0 && iovPtr + iovLen * 16 > guestMem.buffer.byteLength) return false;
        const ctrlPtr = Number(dv.getBigUint64(mhAddr + 32, true)) >>> 0;
        const ctrlLen = Number(dv.getBigUint64(mhAddr + 40, true)) >>> 0;
        if (toKernel) {
          this.#nativeWasmSyncRange(proc, guestMem, mhAddr, 56, true);
          if (namePtr && nameLen) this.#nativeWasmSyncRange(proc, guestMem, namePtr, nameLen, true);
          if (iovPtr && iovLen > 0) {
            this.#nativeWasmSyncRange(proc, guestMem, iovPtr, iovLen * 16, true);
            if (n === 211) {
              for (let i = 0; i < iovLen; ++i) {
                const base = Number(dv.getBigUint64(iovPtr + i * 16, true)) >>> 0;
                const len = Number(dv.getBigUint64(iovPtr + i * 16 + 8, true)) >>> 0;
                if (base && len) this.#nativeWasmSyncRange(proc, guestMem, base, len, true);
              }
            }
          }
          if (n === 211 && ctrlPtr && ctrlLen) this.#nativeWasmSyncRange(proc, guestMem, ctrlPtr, ctrlLen, true);
        } else if (n === 212 && retVal >= 0n) {
          this.#nativeWasmSyncRange(proc, guestMem, mhAddr, 56, false);
          const outNameLen = dv.getUint32(mhAddr + 8, true);
          const syncNameLen = Math.min(nameLen, outNameLen);
          if (namePtr && syncNameLen) this.#nativeWasmSyncRange(proc, guestMem, namePtr, syncNameLen, false);
          const outCtrlLen = Number(dv.getBigUint64(mhAddr + 40, true)) >>> 0;
          const syncCtrlLen = Math.min(ctrlLen, outCtrlLen);
          if (ctrlPtr && syncCtrlLen) this.#nativeWasmSyncRange(proc, guestMem, ctrlPtr, syncCtrlLen, false);
          let rem = Number(retVal) >>> 0;
          if (iovPtr && iovLen > 0) {
            for (let i = 0; i < iovLen && rem > 0; ++i) {
              const base = Number(dv.getBigUint64(iovPtr + i * 16, true)) >>> 0;
              const len = Number(dv.getBigUint64(iovPtr + i * 16 + 8, true)) >>> 0;
              const take = Math.min(rem, len);
              if (base && take) this.#nativeWasmSyncRange(proc, guestMem, base, take, false);
              rem -= take;
            }
          }
        }
        return true;
      }
      case 279: // memfd_create
        if (toKernel) this.#nativeWasmSyncCstr(proc, guestMem, a0);
        return true;
      case 64: case 68: // write / pwrite64
        if (toKernel) this.#nativeWasmSyncRange(proc, guestMem, a1, a2, true);
        return true;
      case 63: case 67: // read / pread64
        if (!toKernel && retVal > 0n) this.#nativeWasmSyncRange(proc, guestMem, a1, retVal, false);
        return true;
      case 65: case 66: case 69: case 70: { // readv / writev / preadv / pwritev (16-byte iovec64)
        const iovPtr = Number(a1) >>> 0;
        const iovCnt = Number(a2) | 0;
        if (!iovPtr || iovCnt <= 0) return true;
        if (iovCnt > 64 || iovPtr + iovCnt * 16 > guestMem.buffer.byteLength) return false;
        const dv = new DataView(guestMem.buffer);
        const isWrite = (n === 66 || n === 70);
        if (toKernel) {
          this.#nativeWasmSyncRange(proc, guestMem, iovPtr, iovCnt * 16, true);
          if (isWrite) {
            for (let i = 0; i < iovCnt; ++i) {
              const base = Number(dv.getBigUint64(iovPtr + i * 16, true)) >>> 0;
              const len = Number(dv.getBigUint64(iovPtr + i * 16 + 8, true)) >>> 0;
              if (base && len) this.#nativeWasmSyncRange(proc, guestMem, base, len, true);
            }
          }
        } else if (!isWrite && retVal > 0n) {
          let rem = Number(retVal) >>> 0;
          for (let i = 0; i < iovCnt && rem > 0; ++i) {
            const base = Number(dv.getBigUint64(iovPtr + i * 16, true)) >>> 0;
            const len = Number(dv.getBigUint64(iovPtr + i * 16 + 8, true)) >>> 0;
            const take = Math.min(rem, len);
            if (base && take) this.#nativeWasmSyncRange(proc, guestMem, base, take, false);
            rem -= take;
          }
        }
        return true;
      }
      case 71: // sendfile(out_fd, in_fd, offset_ptr, count)
        if (a2) {
          if (toKernel || retVal >= 0n) this.#nativeWasmSyncRange(proc, guestMem, a2, 8, toKernel);
        }
        return true;
      case 291: // statx(dirfd, pathname, flags, mask, statxbuf)
        if (toKernel) this.#nativeWasmSyncCstr(proc, guestMem, a1);
        else if (retVal === 0n && a4) this.#nativeWasmSyncRange(proc, guestMem, a4, 256, false);
        return true;
      case 278: // getrandom(buf, buflen, flags)
        if (!toKernel && retVal > 0n && a0) this.#nativeWasmSyncRange(proc, guestMem, a0, retVal, false);
        return true;
      case 88: // utimensat(dirfd, pathname, times, flags)
        if (toKernel) {
          if (a1) this.#nativeWasmSyncCstr(proc, guestMem, a1);
          if (a2) this.#nativeWasmSyncRange(proc, guestMem, a2, 32, true);
        }
        return true;
      case 43: // statfs(path, buf)
        if (toKernel) this.#nativeWasmSyncCstr(proc, guestMem, a0);
        else if (retVal === 0n && a1) this.#nativeWasmSyncRange(proc, guestMem, a1, 120, false);
        return true;
      case 44: // fstatfs(fd, buf)
        if (!toKernel && retVal === 0n && a1) this.#nativeWasmSyncRange(proc, guestMem, a1, 120, false);
        return true;
      case 96: // set_tid_address
        if (toKernel && a0) this.#nativeWasmSyncRange(proc, guestMem, a0, 4, true);
        return true;
      case 98: { // futex
        const fop = Number(a1) & 0x7f;
        if (toKernel) {
          if (a0) this.#nativeWasmSyncRange(proc, guestMem, a0, 4, true);
          if ((fop === 0 || fop === 9 || fop === 6 || fop === 11) && a3) {
            this.#nativeWasmSyncRange(proc, guestMem, a3, 16, true);
          }
          if ((fop === 3 || fop === 4 || fop === 5 || fop === 11 || fop === 12) && a4) {
            this.#nativeWasmSyncRange(proc, guestMem, a4, 4, true);
          }
        } else {
          if ((fop === 6 || fop === 7 || fop === 8 || fop === 11 || fop === 12) && a0) {
            this.#nativeWasmSyncRange(proc, guestMem, a0, 4, false);
          }
          if (fop === 5 && a4) {
            this.#nativeWasmSyncRange(proc, guestMem, a4, 4, false);
          }
        }
        return true;
      }
      case 165: // getrusage
        if (!toKernel && retVal === 0n && a1) this.#nativeWasmSyncRange(proc, guestMem, a1, 144, false);
        return true;
      case 169: // gettimeofday
        if (!toKernel && retVal === 0n) {
          if (a0) this.#nativeWasmSyncRange(proc, guestMem, a0, 16, false);
          if (a1) this.#nativeWasmSyncRange(proc, guestMem, a1, 8, false);
        }
        return true;
      case 179: // sysinfo
        if (!toKernel && retVal === 0n && a0) this.#nativeWasmSyncRange(proc, guestMem, a0, 112, false);
        return true;
      case 123: // sched_getaffinity(pid, cpusetsize, mask)
        if (!toKernel && retVal > 0n && a2) this.#nativeWasmSyncRange(proc, guestMem, a2, retVal, false);
        return true;
      case 148: case 150: // getresuid / getresgid
        if (!toKernel && retVal === 0n) {
          if (a0) this.#nativeWasmSyncRange(proc, guestMem, a0, 4, false);
          if (a1) this.#nativeWasmSyncRange(proc, guestMem, a1, 4, false);
          if (a2) this.#nativeWasmSyncRange(proc, guestMem, a2, 4, false);
        }
        return true;
      case 167: { // prctl
        const opt = Number(a0) | 0;
        if (opt === 15 && toKernel && a1) this.#nativeWasmSyncRange(proc, guestMem, a1, 16, true); // PR_SET_NAME
        else if (opt === 16 && !toKernel && retVal === 0n && a1) this.#nativeWasmSyncRange(proc, guestMem, a1, 16, false); // PR_GET_NAME
        return true;
      }
      case 261: // prlimit64
        if (toKernel && a2) this.#nativeWasmSyncRange(proc, guestMem, a2, 16, true);
        if (!toKernel && retVal === 0n && a3) this.#nativeWasmSyncRange(proc, guestMem, a3, 16, false);
        return true;
      case 34: case 35: case 48: case 53: case 54: // mkdirat / unlinkat / faccessat / fchmodat / fchownat
        if (toKernel) this.#nativeWasmSyncCstr(proc, guestMem, a1);
        return true;
      case 36: // symlinkat(target, newdirfd, linkpath)
        if (toKernel) {
          this.#nativeWasmSyncCstr(proc, guestMem, a0);
          this.#nativeWasmSyncCstr(proc, guestMem, a2);
        }
        return true;
      case 37: // linkat(olddirfd, oldpath, newdirfd, newpath, flags)
      case 38: // renameat
      case 276: // renameat2
        if (toKernel) {
          this.#nativeWasmSyncCstr(proc, guestMem, a1);
          this.#nativeWasmSyncCstr(proc, guestMem, a3);
        }
        return true;
      case 78: // readlinkat(dirfd, pathname, buf, bufsiz)
        if (toKernel) this.#nativeWasmSyncCstr(proc, guestMem, a1);
        else if (retVal > 0n && a2) this.#nativeWasmSyncRange(proc, guestMem, a2, retVal, false);
        return true;
      case 49: // chdir
        if (toKernel) this.#nativeWasmSyncCstr(proc, guestMem, a0);
        return true;
      case 56: // openat
        if (toKernel) this.#nativeWasmSyncCstr(proc, guestMem, a1);
        return true;
      case 59: // pipe2
        if (!toKernel && retVal === 0n) this.#nativeWasmSyncRange(proc, guestMem, a0, 8, false);
        return true;
      case 61: // getdents64
        if (!toKernel && retVal > 0n) this.#nativeWasmSyncRange(proc, guestMem, a1, retVal, false);
        return true;
      case 17: // getcwd
        if (!toKernel && retVal > 0n) this.#nativeWasmSyncRange(proc, guestMem, a0, retVal, false);
        return true;
      case 79: // newfstatat
        if (toKernel) this.#nativeWasmSyncCstr(proc, guestMem, a1);
        else if (retVal === 0n) this.#nativeWasmSyncRange(proc, guestMem, a2, 128, false);
        return true;
      case 80: // fstat
        if (!toKernel && retVal === 0n) this.#nativeWasmSyncRange(proc, guestMem, a1, 128, false);
        return true;
      case 101: // nanosleep
        if (toKernel) this.#nativeWasmSyncRange(proc, guestMem, a0, 16, true);
        else if (retVal === -4n && a1) this.#nativeWasmSyncRange(proc, guestMem, a1, 16, false);
        return true;
      case 115: // clock_nanosleep
        if (toKernel && a2) this.#nativeWasmSyncRange(proc, guestMem, a2, 16, true);
        else if (retVal === -4n && a3) this.#nativeWasmSyncRange(proc, guestMem, a3, 16, false);
        return true;
      case 133: // rt_sigsuspend
        if (toKernel && a0) this.#nativeWasmSyncRange(proc, guestMem, a0, 8, true);
        return true;
      case 137: // rt_sigtimedwait(set, info, timeout, sigsetsize)
        if (toKernel) {
          if (a0) this.#nativeWasmSyncRange(proc, guestMem, a0, 8, true);
          if (a2) this.#nativeWasmSyncRange(proc, guestMem, a2, 16, true);
        } else if (retVal > 0n && a1) {
          this.#nativeWasmSyncRange(proc, guestMem, a1, 128, false);
        }
        return true;
      case 113: case 114: // clock_gettime / clock_getres
        if (!toKernel && retVal === 0n && a1) this.#nativeWasmSyncRange(proc, guestMem, a1, 16, false);
        return true;
      case 160: // uname
        if (!toKernel && retVal === 0n) this.#nativeWasmSyncRange(proc, guestMem, a0, 390, false);
        return true;
      case 220: // clone (fork: no user pointer args unless tid ptrs set)
        if (a2) this.#nativeWasmSyncRange(proc, guestMem, a2, 4, toKernel);
        if (a4) this.#nativeWasmSyncRange(proc, guestMem, a4, 4, toKernel);
        return true;
      case 134: // rt_sigaction(sig, act64, oldact64, sigsetsize)
        if (toKernel && a1) this.#nativeWasmSyncRange(proc, guestMem, a1, 32, true);
        if (!toKernel && retVal === 0n && a2) this.#nativeWasmSyncRange(proc, guestMem, a2, 32, false);
        return true;
      case 135: // rt_sigprocmask(how, set, oldset, sigsetsize)
        if (toKernel && a1) this.#nativeWasmSyncRange(proc, guestMem, a1, 8, true);
        if (!toKernel && retVal === 0n && a2) this.#nativeWasmSyncRange(proc, guestMem, a2, 8, false);
        return true;
      case 123: // sched_getaffinity(pid, cpusetsize, mask)
        if (!toKernel && retVal > 0n && a2) {
          this.#nativeWasmSyncRange(proc, guestMem, a2, retVal, false);
        }
        return true;
      case 221: { // execve(path, argv64, envp64)
        if (toKernel) {
          this.#nativeWasmSyncCstr(proc, guestMem, a0);
          const syncStrVec64 = vecAddr => {
            const base = Number(vecAddr) >>> 0;
            if (!base) return;
            const dv = new DataView(guestMem.buffer);
            const maxLen = guestMem.buffer.byteLength;
            let count = 0;
            while (count < 4096 && base + (count + 1) * 8 <= maxLen) {
              const ptr = Number(dv.getBigUint64(base + count * 8, true)) >>> 0;
              count++;
              if (ptr === 0) break;
              this.#nativeWasmSyncCstr(proc, guestMem, ptr, 131072);
            }
            if (count > 0) this.#nativeWasmSyncRange(proc, guestMem, base, count * 8, true);
          };
          syncStrVec64(a1);
          syncStrVec64(a2);
        }
        return true;
      }
      case 260: // wait4
        if (!toKernel && retVal > 0n) {
          if (a1) this.#nativeWasmSyncRange(proc, guestMem, a1, 4, false);
          if (a3) this.#nativeWasmSyncRange(proc, guestMem, a3, 144, false);
        }
        return true;
      default:
        return false;
    }
  }

  #spawnNativeMtWorker(proc, entry, opts) {
    if (!entry.isSharedMem || !this.#memory || !this.#vmiaModule ||
        typeof this.#exports.vmia_native_wasm_thread_new !== 'function' ||
        typeof entry.instance?.exports?.__vmia_thread_entry !== 'function') {
      return -38;
    }
    const tidPtr = this.#alloc(4);
    if (!tidPtr) return -12;
    let threadPtr = 0, tid = 0;
    try {
      threadPtr = this.#exports.vmia_native_wasm_thread_new(proc, tidPtr) >>> 0;
      tid = this.#view().getUint32(tidPtr, true);
    } finally {
      this.#exports.vmia_free(tidPtr);
    }
    if (!threadPtr || !tid) return -12;
    if (!entry.stwSab) {
      entry.stwSab = new SharedArrayBuffer(64);
      entry.stw = new Int32Array(entry.stwSab);
    }
    if (!entry.mtWorkers) entry.mtWorkers = new Set();
    const wsSab = new SharedArrayBuffer(16);
    const ws = new Int32Array(wsSab);
    Atomics.store(ws, 0, opts.stackTop >>> 0);
    Atomics.add(entry.stw, 2, 1); // activeWorkers++

    const vmiaStackSize = 256 * 1024;
    const vmiaTlsSize = Math.max(64, this.#exports.__tls_size?.value ?? 1024);
    const vmiaStackBase = this.#exports.vmia_mt_alloc(vmiaStackSize);
    const vmiaStackTop = (vmiaStackBase + vmiaStackSize) & ~15;
    const vmiaTlsBase = this.#exports.vmia_mt_alloc(vmiaTlsSize);
    const workerUrl = new URL('./native_wasm_mt_worker.mjs', import.meta.url);
    const payload = {
      vmiaModule: this.#vmiaModule,
      vmiaMemory: this.#memory,
      vmiaStackTop,
      vmiaTlsBase,
      proc,
      threadPtr,
      guestModule: entry.mod,
      guestMemory: entry.memory,
      fnIdx: opts.fnIdx >>> 0,
      stackTop: opts.stackTop >>> 0,
      arg: opts.arg >>> 0,
      tlsTp: opts.tlsTp >>> 0,
      ctid: opts.ctid >>> 0,
      guestTlsBase: opts.guestTlsBase >>> 0,
      asyncBase: opts.asyncBase >>> 0,
      stwSab: entry.stwSab,
      workerStateSab: wsSab,
      restoring: !!opts.restoring,
    };
    let w = null;
    const rec = {
      worker: null, tid,
      fnIdx: payload.fnIdx, arg: payload.arg, tlsTp: payload.tlsTp,
      ctid: payload.ctid, guestTlsBase: payload.guestTlsBase,
      asyncBase: payload.asyncBase, ws,
    };
    const onDone = m => {
      if (m && m.type === 'done') {
        entry.guestWorkers?.delete(w);
        entry.mtWorkers?.delete(rec);
        w?.terminate?.();
      }
    };
    if (this.#nodeWorkerCtor) {
      w = new this.#nodeWorkerCtor(workerUrl, {workerData: payload, execArgv: []});
      w.on('message', onDone);
    } else if (typeof Worker === 'function') {
      w = new Worker(workerUrl, {type: 'module'});
      w.onmessage = ev => onDone(ev.data);
      w.postMessage(payload);
    } else {
      Atomics.sub(entry.stw, 2, 1);
      this.#exports.vmia_native_wasm_thread_exit(proc, threadPtr);
      return -38;
    }
    rec.worker = w;
    entry.guestWorkers?.add(w);
    entry.mtWorkers.add(rec);
    return tid;
  }

  #nativeWasmSyscall(proc, nr, a0, a1, a2, a3, a4, a5, noblock = false) {
    const entry = this.#nativeWasm.get(proc);
    if (!entry) return -38n; // -ENOSYS
    // If guest called memory.grow (e.g. malloc), extend VMIA WasmSpace mapping before core/ accesses it!
    this.#nativeWasmSyncMapped(proc, entry);
    const bNr = BigInt(nr), b0 = BigInt(a0), b1 = BigInt(a1), b2 = BigInt(a2),
      b3 = BigInt(a3), b4 = BigInt(a4), b5 = BigInt(a5);

    const nrPriv = Number(bNr);
    const cur = entry.threads.get(entry.curTid) || entry.mainThread;
    // VMIA native wasm32 loop-fuel preemption hook (zero-syscall spinlocks & long pure-compute loops; b1==0 && b2==0)
    if (nrPriv === 0x564d0005 && b1 === 0n && b2 === 0n) {
      if (this.#nativeSnapReq && entry.instrumented && !entry.inInit && !entry.sigDepth && !cur.parked && !entry.pendingFork) {
        entry.snapCaptured = true;
        const dv = new DataView(entry.memory.buffer);
        dv.setInt32(cur.asyncBase, 1, true); // UNWINDING
        dv.setInt32(cur.asyncBase + 4, cur.asyncBase + 24, true);
        dv.setBigInt64(cur.asyncBase + 8, 0n, true);
        return 0n;
      }
      if (entry.threads.size > 1 && entry.instrumented && !entry.sigDepth && !cur.parked && !entry.pendingFork &&
          performance.now() - cur._sliceStart >= 10) {
        cur.yielded = true;
        cur.yieldRet = 0n;
        const dv = new DataView(entry.memory.buffer);
        dv.setInt32(cur.asyncBase, 1, true); // UNWINDING
        dv.setInt32(cur.asyncBase + 4, cur.asyncBase + 24, true);
      }
      return 0n;
    }
    // VMIA native wasm32 post-rewind signal delivery + SA_RESTART hook (runs on the live rewound Wasm stack!)
    if (nrPriv === 0x564d0004) {
      const savedCall = cur.postRewindRestartCall;
      cur.postRewindRestartCall = null;
      this.#nativeWasmDeliverSignals(proc, entry, cur);
      if (savedCall && !cur.parked && !entry.pendingFork) {
        return this.#nativeWasmSyscall(
          proc, savedCall.nr, savedCall.a0, savedCall.a1, savedCall.a2, savedCall.a3, savedCall.a4, savedCall.a5,
        );
      }
      return b0;
    }

    // VMIA native wasm32 pthread spawn on vmia-mt.wasm: 0x564d0006(fnIdx, stack, arg, tls, ptid, ctid) -> tid
    if (nrPriv === 0x564d0006) {
      if (!entry.isSharedMem || !this.#memory || !this.#vmiaModule ||
          typeof this.#exports.vmia_native_wasm_thread_new !== 'function' ||
          typeof entry.instance?.exports?.__vmia_thread_entry !== 'function') {
        return -38n; // -ENOSYS (single-threaded vmia.wasm or non-shared guest)
      }
      this.#nativeWasmSyncMapped(proc, entry);
      const ptid = Number(b4) >>> 0;
      const ctid = Number(b5) >>> 0;

      // Carve isolated 4 KiB asyncBase + guest TLS block from top of new thread's stack (matches wasm32_vm.c v4)
      const guestTlsSize = Math.max(64, (entry.instance.exports.__tls_size?.value ?? 64) >>> 0);
      const alignedTls = (guestTlsSize + 15) & ~15;
      let sp = (Number(b1) >>> 0) & ~15;
      sp = (sp - 4096) >>> 0;
      const threadAsyncBase = sp;
      new Uint8Array(entry.memory.buffer, threadAsyncBase, 4096).fill(0);
      sp = (sp - alignedTls) >>> 0;
      const guestTlsBase = sp;
      new Uint8Array(entry.memory.buffer, guestTlsBase, alignedTls).fill(0);

      const tid = this.#spawnNativeMtWorker(proc, entry, {
        fnIdx: Number(b0) >>> 0,
        stackTop: sp,
        arg: Number(b2) >>> 0,
        tlsTp: Number(b3) >>> 0,
        ctid,
        guestTlsBase,
        asyncBase: threadAsyncBase,
        restoring: false,
      });
      if (tid < 0) return BigInt(tid);
      const gi32 = new Int32Array(entry.memory.buffer);
      if (ptid && ptid + 4 <= entry.memory.buffer.byteLength) Atomics.store(gi32, ptid >>> 2, tid);
      return BigInt(tid);
    }

    // Fast-path shared-memory futex directly via Atomics.wait / Atomics.notify only when OS guestWorkers are active.
    // On the main thread, cap FUTEX_WAIT to a short slice (5ms) and yield via Asyncify on timeout so the JS event loop
    // (timers, stdout flush, snapshotNativeWasm, signals) is never deadlocked during pthread_join / pthread_cond_wait!
    if (entry.isSharedMem && entry.guestWorkers?.size > 0 && bNr === 98n) {
      if (this.#nativeSnapReq && entry.instrumented && !entry.inInit && !entry.sigDepth && !cur.parked && !entry.pendingFork) {
        entry.snapCaptured = true;
        const dv = new DataView(entry.memory.buffer);
        dv.setInt32(cur.asyncBase, 1, true); // UNWINDING
        dv.setInt32(cur.asyncBase + 4, cur.asyncBase + 24, true);
        dv.setBigInt64(cur.asyncBase + 8, 0n, true); // spurious wakeup on restore
        return 0n;
      }
      const cmd = (Number(b1) | 0) & 0x7f;
      if ((cmd === 0 || cmd === 9) && entry.instrumented && !entry.inInit && !entry.sigDepth && !cur.parked && !entry.pendingFork) {
        const addr = Number(b0) >>> 0;
        if ((addr & 3) === 0 && addr + 4 <= entry.memory.buffer.byteLength) {
          const i32 = new Int32Array(entry.memory.buffer);
          const r = Atomics.wait(i32, addr >>> 2, Number(b2) | 0, 5);
          if (r === 'not-equal') return -11n; // -EAGAIN
          if (r === 'ok') return 0n;
          // Timed out after 5ms: yield to JS event loop, then rewind as spurious wakeup (0n)
          cur.yielded = true;
          cur.yieldRet = 0n;
          const dv = new DataView(entry.memory.buffer);
          dv.setInt32(cur.asyncBase, 1, true); // UNWINDING
          dv.setInt32(cur.asyncBase + 4, cur.asyncBase + 24, true);
          return 0n;
        }
      }
      const fr = handleSharedFutex(entry.memory, b0, b1, b2, b3, b4, b5);
      if (fr !== null) return fr;
    }

    // VMIA native wasm32 argv/envp pack syscall: 0x564d0005(which: 0=argv|1=envp, dstBuf, dstCap) -> bytes
    if (nrPriv === 0x564d0005) {
      if (typeof this.#exports.vmia_native_wasm_arg_pack !== 'function') return -38n;
      const which = Number(b0) >>> 0;
      const dst = Number(b1) >>> 0;
      const cap = Number(b2) >>> 0;
      const gbuf = new Uint8Array(entry.memory.buffer);
      if (!dst || cap === 0 || dst >= gbuf.byteLength) return -14n;
      const take = Math.min(cap, gbuf.byteLength - dst);
      const tmp = this.#alloc(take);
      if (!tmp) return -12n;
      try {
        const n = this.#exports.vmia_native_wasm_arg_pack(proc, which, tmp, take);
        if (n < 0) return -22n;
        if (n > 0) gbuf.set(this.#bytes().subarray(tmp, tmp + n), dst);
        return BigInt(n);
      } finally {
        this.#exports.vmia_free(tmp);
      }
    }

    // Kernel-scheduled POSIX threads: each CLONE_THREAD spawns a real WasmThread + KernelTask in core/sched/
    if (entry.asyncGlobal) {
      if (nrPriv === 220 && (Number(b0) & 0x00010000) !== 0) { // NR_CLONE with CLONE_THREAD
        const stackTop = Number(b1) >>> 0;
        const fnPtr = Number(b2) >>> 0;
        const argPtr = Number(b3) >>> 0;
        const tAsyncBase = Number(b4) >>> 0;
        const newTls = Number(b5) >>> 0;
        const dv = new DataView(entry.memory.buffer);
        const ctid = tAsyncBase + 24 <= dv.byteLength ? dv.getUint32(tAsyncBase + 20, true) : 0;
        const newTid = (entry.isShared && this.#exports.vmia_native_wasm_spawn_thread_mt)
          ? this.#exports.vmia_native_wasm_spawn_thread_mt(proc, ctid, fnPtr, argPtr, stackTop, newTls, tAsyncBase)
          : this.#exports.vmia_native_wasm_spawn_thread(proc, ctid);
        if (newTid < 0) return BigInt(newTid);
        const tidU32 = newTid >>> 0;
        entry.threads.set(tidU32, {
          tid: tidU32, isMain: false, fn: fnPtr, arg: argPtr, tp: newTls, ctid,
          asyncBase: tAsyncBase, sp: stackTop, state: 'NEW',
          parked: false, parkedCall: null, postRewindRestartCall: null,
          yielded: false, yieldRet: 0n, exited: null,
        });
        return BigInt(tidU32);
      }
      if (nrPriv === 96) { // NR_SET_TID_ADDRESS (used by musl __pthread_exit to release __thread_list_lock)
        cur.ctid = Number(b0) >>> 0;
      }
      if (nrPriv === 124 && entry.threads.size > 1 && entry.instrumented && !entry.sigDepth) { // NR_SCHED_YIELD
        cur.yielded = true;
        cur.yieldRet = 0n;
        const dv = new DataView(entry.memory.buffer);
        dv.setInt32(cur.asyncBase, 1, true); // UNWINDING
        dv.setInt32(cur.asyncBase + 4, cur.asyncBase + 24, true);
        return 0n;
      }
    }

    // VMIA native wasm32 dynamic linking private syscalls (dlopen / dlsym / dlclose / dladdr)
    if (nrPriv === 0x564d0001 || nrPriv === 0x564d0002 || nrPriv === 0x564d0003 || nrPriv === 0x564d0007) {
      const readCstr = addr => {
        const a = Number(addr) >>> 0;
        if (!a) return null;
        const buf = new Uint8Array(entry.memory.buffer);
        let end = a;
        while (end < buf.length && buf[end] !== 0 && end - a < 4096) end++;
        return new TextDecoder().decode(buf.slice(a, end));
      };
      const writeErr = (errPtr, errCap, msg) => {
        const ptr = Number(errPtr) >>> 0;
        const cap = Number(errCap) >>> 0;
        const buf = new Uint8Array(entry.memory.buffer);
        if (!ptr || cap < 2 || !msg || ptr >= buf.length) return;
        const enc = new TextEncoder().encode(msg);
        const n = Math.min(enc.length, cap - 1, buf.length - ptr - 1);
        buf.set(enc.subarray(0, n), ptr);
        buf[ptr + n] = 0;
      };
      if (nrPriv === 0x564d0001) { // NR_VMIA_DLOPEN(path, flags, errBuf, errCap)
        if (b0 === 0n) return 1n; // dlopen(NULL, flags) -> valid main-program handle (1)
        const name = readCstr(b0);
        if (!name) {
          writeErr(b2, b3, 'dlopen: empty library name');
          return -1n;
        }
        if (name === '/proc/self/exe') return 1n; // dlopen("/proc/self/exe") -> main handle (1)
        let r;
        entry.inInit = (entry.inInit || 0) + 1;
        try {
          r = entry.dylink.loadLibrary(name, Number(b1) | 0, true);
        } finally {
          entry.inInit--;
          this.#nativeWasmSyncMapped(proc, entry);
        }
        if (!r.handle) {
          if (/^lib(GL|EGL|GLESv2|vulkan)\.so(\.\d+)?$/.test(name)) return 1n; // statically linked GL/EGL/Vulkan in main image
          writeErr(b2, b3, r.error);
          return -1n;
        }
        return BigInt(r.handle);
      }
      if (nrPriv === 0x564d0002) { // NR_VMIA_DLSYM(handle, sym, errBuf, errCap)
        const symName = readCstr(b1);
        if (!symName) {
          writeErr(b2, b3, 'dlsym: null symbol');
          return 0n;
        }
        let r = entry.dylink.resolveSymbol(Number(b0) >>> 0, symName);
        if (r.error && (symName === 'glXGetProcAddressARB' || symName === 'glXGetProcAddress')) {
          const gpaSlot = this.#nativeWasmResolveGlFallback(entry, '__vmia_gl_get_proc');
          if (gpaSlot) return BigInt(gpaSlot >>> 0);
          r = entry.dylink.resolveSymbol(Number(b0) >>> 0, 'eglGetProcAddress');
        }
        if (r.error && (Number(b0) >>> 0) === 1 && symName.startsWith('gl')) {
          const slot = this.#nativeWasmResolveGlFallback(entry, symName);
          if (slot) return BigInt(slot >>> 0);
        }
        if (r.error) {
          writeErr(b2, b3, r.error);
          return 0n;
        }
        return BigInt(r.addr >>> 0);
      }
      if (nrPriv === 0x564d0007) { // NR_VMIA_DLADDR(addr, outPtrs[2], fnameBuf, fnameCap, snameBuf, snameCap)
        const info = entry.dylink?.dladdr(Number(b0) >>> 0);
        if (!info) return 0n;
        const outPtr = Number(b1) >>> 0;
        const buf = new Uint8Array(entry.memory.buffer);
        if (outPtr && outPtr + 8 <= buf.length) {
          const dv = new DataView(entry.memory.buffer);
          dv.setUint32(outPtr, info.fbase >>> 0, true);
          dv.setUint32(outPtr + 4, info.saddr >>> 0, true);
        }
        if (info.fname) writeErr(b2, b3, info.fname);
        let mask = 1n;
        if (info.sname) {
          writeErr(b4, b5, info.sname);
          mask |= 2n;
        }
        return mask;
      }
      return BigInt(entry.dylink.closeLibrary(Number(b0) >>> 0));
    }
    if (!this.#nativeWasmSyncSyscall(proc, entry.memory, bNr, b0, b1, b2, b3, b4, b5, true)) {
      this.#nativeWasmSyncAll(proc, entry.memory, true);
    }
    const ret = this.#exports.vmia_native_wasm_syscall(
      proc, bNr, b0, b1, b2, b3, b4, b5, entry.actionPtr, entry.childPtr,
    );
    if (this.#nativeWasm.get(proc) !== entry) {
      // execve() replaced this process (either with a new native wasm32 image or an ELF image).
      if (entry.actionPtr) { this.#exports.vmia_free(entry.actionPtr); entry.actionPtr = 0; }
      if (entry.childPtr) { this.#exports.vmia_free(entry.childPtr); entry.childPtr = 0; }
      if (entry.sigBufPtr) { this.#exports.vmia_free(entry.sigBufPtr); entry.sigBufPtr = 0; }
      throw new ExecveReplaced();
    }
    const action = this.#view().getInt32(entry.actionPtr, true);
    if (action === 1) {
      if (!cur.isMain && cur.ctid) {
        const dv = new DataView(entry.memory.buffer);
        if (cur.ctid + 4 <= dv.byteLength) dv.setInt32(cur.ctid, 0, true);
      }
      if (entry.instrumented && !entry.sigDepth) {
        cur.exited = Number(ret & 0xffn);
        const dv = new DataView(entry.memory.buffer);
        dv.setInt32(cur.asyncBase, 1, true); // UNWINDING
        dv.setInt32(cur.asyncBase + 4, cur.asyncBase + 24, true);
        return 0n;
      }
      throw new Exit(Number(ret & 0xffn));
    }
    if (action === 2) {
      cur.parked = true;
      cur.parkedCall = {nr: bNr, a0: b0, a1: b1, a2: b2, a3: b3, a4: b4, a5: b5};
      const dv = new DataView(entry.memory.buffer);
      dv.setInt32(cur.asyncBase, 1, true); // UNWINDING
      dv.setInt32(cur.asyncBase + 4, cur.asyncBase + 24, true); // sp
      return 0n;
    }
    if (action === 3) {
      if (!this.#nativeWasmSyncSyscall(proc, entry.memory, bNr, b0, b1, b2, b3, b4, b5, false, ret)) {
        this.#nativeWasmSyncAll(proc, entry.memory, false);
      }
      const childProc = this.#view().getUint32(entry.childPtr, true);
      entry.pendingFork = {childProc, childPid: ret};
      const dv = new DataView(entry.memory.buffer);
      dv.setInt32(cur.asyncBase, 1, true); // UNWINDING
      dv.setInt32(cur.asyncBase + 4, cur.asyncBase + 24, true); // sp
      return 0n;
    }
    if (ret === -512n) { // synchronous SA_RESTART (-ERESTARTSYS)
      this.#nativeWasmDeliverSignals(proc, entry, cur);
      if (cur.parked || entry.pendingFork) return 0n;
      return this.#nativeWasmSyscall(proc, bNr, b0, b1, b2, b3, b4, b5);
    }
    if (!this.#nativeWasmSyncSyscall(proc, entry.memory, bNr, b0, b1, b2, b3, b4, b5, false, ret)) {
      this.#nativeWasmSyncAll(proc, entry.memory, false);
    }
    this.#nativeWasmDeliverSignals(proc, entry, cur);
    if (!noblock && this.#nativeSnapReq && entry.instrumented && !entry.inInit && !entry.sigDepth && !cur.parked && !entry.pendingFork) {
      // Freeze guest at this syscall boundary: unwind call stack into linear memory and save ret!
      entry.snapCaptured = true;
      const dv = new DataView(entry.memory.buffer);
      dv.setInt32(cur.asyncBase, 1, true); // UNWINDING
      dv.setInt32(cur.asyncBase + 4, cur.asyncBase + 24, true); // sp
      dv.setBigInt64(cur.asyncBase + 8, ret, true); // resume_ret
      return 0n;
    }
    if (!noblock && action === 4 && entry.instrumented && !entry.isSharedMem && !entry.inInit && !entry.sigDepth && !cur.parked && !entry.pendingFork) {
      // The slice is over (sched_yield, or its time): unwind to the scheduler, and return `ret`
      // when it runs again. A guest that cannot unwind runs on, as it would have.
      cur.yielded = true;
      cur.yieldRet = ret;
      const dv = new DataView(entry.memory.buffer);
      dv.setInt32(cur.asyncBase, 1, true); // UNWINDING
      dv.setInt32(cur.asyncBase + 4, cur.asyncBase + 24, true); // sp
      dv.setBigInt64(cur.asyncBase + 8, ret, true); // resume_ret
      return 0n;
    }
    if (!noblock && entry.threads.size > 1 && entry.instrumented && !entry.sigDepth && !cur.parked && !entry.pendingFork) {
      cur._sliceSc = (cur._sliceSc || 0) + 1;
      if ((cur._sliceSc & 63) === 0 && (cur._sliceSc >= 512 || performance.now() - cur._sliceStart >= 10)) {
        // Preemptively yield after 10ms or 512 syscalls so spin-wait loops (e.g. clock_gettime) never starve other WasmThreads.
        cur.yielded = true;
        cur.yieldRet = ret;
        const dv = new DataView(entry.memory.buffer);
        dv.setInt32(cur.asyncBase, 1, true); // UNWINDING
        dv.setInt32(cur.asyncBase + 4, cur.asyncBase + 24, true);
        return 0n;
      }
    }
    return ret;
  }

  #nativeWasmDeliverSignals(proc, entry, cur) {
    if (!entry || !this.#exports.vmia_native_wasm_pop_signal) return;
    if (!entry.sigBufPtr) {
      entry.sigBufPtr = this.#alloc(40);
      if (!entry.sigBufPtr) return;
    }
    const table = entry.dylink?.table || entry.instance?.exports?.__indirect_function_table;
    for (;;) {
      // Drain all currently queued signals in one batch BEFORE invoking any handler so a syscall
      // inside an inner handler cannot pop outer pending signals out of LIFO order.
      const batch = [];
      while (this.#exports.vmia_native_wasm_pop_signal(proc, entry.sigBufPtr)) {
        const dv = this.#view();
        batch.push({
          sig: dv.getInt32(entry.sigBufPtr, true),
          handler: dv.getUint32(entry.sigBufPtr + 4, true),
          flags: dv.getUint32(entry.sigBufPtr + 8, true),
          siErrno: dv.getInt32(entry.sigBufPtr + 12, true),
          siCode: dv.getInt32(entry.sigBufPtr + 16, true),
          siPid: dv.getUint32(entry.sigBufPtr + 20, true),
          siUid: dv.getUint32(entry.sigBufPtr + 24, true),
          savedMask: dv.getBigUint64(entry.sigBufPtr + 32, true),
        });
      }
      if (batch.length === 0) break;
      for (const s of batch) {
        const fn = table && s.handler > 1 && s.handler < table.length ? table.get(s.handler) : null;
        if (typeof fn === 'function') {
          let normalReturn = false;
          const depth = entry.sigDepth || 0;
          entry.sigDepth = depth + 1;
          const callSig = (f, a0, a1, a2) => {
            if (entry.fpCastEmu) {
              const args = new Array(f.length).fill(0n);
              if (args.length > 0) args[0] = BigInt(a0 >>> 0);
              if (args.length > 1) args[1] = BigInt(a1 >>> 0);
              if (args.length > 2) args[2] = BigInt(a2 >>> 0);
              return f(...args);
            }
            return (s.flags & 4) ? f(a0, a1, a2) : f(a0);
          };
          try {
            if (s.flags & 4) { // SA_SIGINFO: per-depth 128-byte siginfo_t slot (never aliases)
              let sigBase, sigFloor;
              if (entry.dynamicAsyncBase) {
                sigBase = entry.asyncBase;
                sigFloor = (entry.asyncBase + 32768) >>> 0;
              } else {
                if (!entry.sigScratchBase) {
                  const prev = entry.memory.grow(1);
                  entry.sigScratchBase = (prev << 16) >>> 0;
                  this.#nativeWasmSyncMapped(proc, entry);
                }
                sigBase = entry.sigScratchBase;
                sigFloor = sigBase;
              }
              const siAddr = (sigBase + 65536 - (depth + 1) * 128) >>> 0;
              const gbuf = new Uint8Array(entry.memory.buffer);
              if (siAddr >= sigFloor && siAddr + 128 <= gbuf.length) {
                gbuf.fill(0, siAddr, siAddr + 128);
                const gdv = new DataView(entry.memory.buffer);
                gdv.setInt32(siAddr, s.sig, true);
                gdv.setInt32(siAddr + 4, s.siErrno, true);
                gdv.setInt32(siAddr + 8, s.siCode, true);
                gdv.setUint32(siAddr + 12, s.siPid, true);
                gdv.setUint32(siAddr + 16, s.siUid, true);
                callSig(fn, s.sig, siAddr, 0);
              } else {
                callSig(fn, s.sig, 0, 0);
              }
            } else {
              callSig(fn, s.sig, 0, 0);
            }
            if (!cur.parked && !entry.pendingFork) normalReturn = true;
          } finally {
            entry.sigDepth = depth;
            if (normalReturn) {
              const exitCode = this.#exports.vmia_native_wasm_sigreturn(proc, s.savedMask);
              if (exitCode >= 0) throw new Exit(exitCode & 0xff);
            }
          }
          if (cur.parked || entry.pendingFork) return;
        } else {
          const exitCode = this.#exports.vmia_native_wasm_sigreturn(proc, s.savedMask);
          if (exitCode >= 0) throw new Exit(exitCode & 0xff);
        }
      }
    }
  }

  #nativeWasmResume(proc, tid, retVal) {
    const entry = this.#nativeWasm.get(proc);
    if (!entry) return;
    const cur = entry.threads.get(tid) ||
      (entry.mainThread && (entry.mainThread.tid === tid || entry.mainThread.tid === 0) ? entry.mainThread : null);
    if (!cur) return;
    const c = cur.parkedCall;
    cur.parkedCall = null;
    const isRestart = BigInt(retVal) === -512n; // ERESTARTSYS from SA_RESTART
    if (!c && !isRestart) return;
    if (!isRestart) {
      if (!c || !this.#nativeWasmSyncSyscall(proc, entry.memory, c.nr, c.a0, c.a1, c.a2, c.a3, c.a4, c.a5, false, BigInt(retVal))) {
        this.#nativeWasmSyncAll(proc, entry.memory, false);
      }
    }
    const dv = new DataView(entry.memory.buffer);
    dv.setInt32(cur.asyncBase, 2, true); // REWINDING
    dv.setBigInt64(cur.asyncBase + 8, isRestart ? -4n : BigInt(retVal), true);
    // Defer signal delivery (and SA_RESTART) until AFTER Asyncify rewinds onto the live Wasm stack!
    cur.postRewindRestartCall = isRestart ? c : null;
    dv.setInt32(cur.asyncBase + 16, 1, true);
  }

  // A thread another worker spawned (mt_worker.mjs) runs first here: its context is the kernel's.
  #nativeWasmAdoptThread(proc, entry, tid) {
    if (typeof this.#exports.vmia_native_wasm_get_thread_ctx !== 'function') return null;
    const ctxPtr = this.#alloc(24);
    if (!ctxPtr) return null;
    try {
      if (this.#exports.vmia_native_wasm_get_thread_ctx(proc, tid, ctxPtr) !== 0) return null;
      const dv = this.#view();
      const cur = {
        tid, isMain: false,
        fn: dv.getUint32(ctxPtr, true), arg: dv.getUint32(ctxPtr + 4, true),
        sp: dv.getUint32(ctxPtr + 8, true), tp: dv.getUint32(ctxPtr + 12, true),
        asyncBase: dv.getUint32(ctxPtr + 16, true), ctid: dv.getUint32(ctxPtr + 20, true),
        state: 'NEW', parked: false, parkedCall: null, postRewindRestartCall: null,
        yielded: false, yieldRet: 0n, exited: null,
      };
      entry.threads.set(tid, cur);
      return cur;
    } finally {
      this.#exports.vmia_free(ctxPtr);
    }
  }

  #nativeWasmRun(proc, tid) {
    const entry = this.#nativeWasm.get(proc);
    if (!entry) return 125;
    let cur = entry.threads.get(tid);
    if (!cur && entry.mainThread && entry.mainThread.tid === 0) {
      entry.mainThread.tid = tid;
      entry.threads.set(tid, entry.mainThread);
      cur = entry.mainThread;
    }
    if (!cur) cur = this.#nativeWasmAdoptThread(proc, entry, tid);
    if (!cur) return 0;
    try {
      if (entry.pendingDylinkInit && !this.#nativeWasmInitDylink(proc, entry)) {
        return 125;
      }
      const start = entry.instance.exports._start;
      if (typeof start !== 'function') return 125;
      const spGlobal = entry.instance.exports.__stack_pointer instanceof WebAssembly.Global
        ? entry.instance.exports.__stack_pointer : null;
      const threadEntry = entry.instance.exports.__vmia_thread_entry || null;
      const getTp = entry.instance.exports.__vmia_get_tp || null;
      const setTp = entry.instance.exports.__vmia_set_tp || null;

      entry.curTid = tid;
      entry.asyncBase = cur.asyncBase;
      cur._sliceStart = performance.now();
      cur._sliceSc = 0;
      if (entry.asyncGlobal) entry.asyncGlobal.value = cur.asyncBase;
      if (spGlobal && cur.sp !== null) spGlobal.value = cur.sp;
      if (setTp && cur.tp !== null) setTp(cur.tp);

      let r;
      if (!cur.isMain && threadEntry) {
        if (cur.state === 'NEW') {
          cur.state = 'RUNNABLE';
          new DataView(entry.memory.buffer).setInt32(cur.asyncBase, 0, true);
        }
        r = threadEntry(cur.fn, cur.arg, cur.tp || 0);
      } else {
        r = start();
      }

      if (spGlobal) cur.sp = spGlobal.value;
      if (getTp) cur.tp = getTp() >>> 0;

      if (cur.exited !== null && cur.exited !== undefined) {
        const code = cur.exited;
        cur.exited = null;
        if (!cur.isMain) entry.threads.delete(tid);
        return code & 0xff;
      }
      if (cur.yielded) {
        cur.yielded = false;
        const dv = new DataView(entry.memory.buffer);
        dv.setInt32(cur.asyncBase, 2, true); // REWINDING
        dv.setBigInt64(cur.asyncBase + 8, cur.yieldRet, true);
        dv.setInt32(cur.asyncBase + 16, 0, true);
        return -2; // KERNEL_SLICE_YIELD
      }
      if (entry.snapCaptured) {
        entry.snapCaptured = false;
        const req = this.#nativeSnapReq;
        this.#nativeSnapReq = null;
        const hasMt = !!(entry.stw && Atomics.load(entry.stw, 2) > 0);
        if (hasMt) {
          Atomics.store(entry.stw, 0, 1); // STW_REQUESTED
          const deadline = performance.now() + 5000;
          while (performance.now() < deadline) {
            const active = Atomics.load(entry.stw, 2);
            const parked = Atomics.load(entry.stw, 1);
            if (parked >= active) break;
            try { Atomics.wait(entry.stw, 1, parked, 20); } catch {}
          }
        }
        try {
          const snapBytes = this.#encodeNativeWasmSnapshot(entry);
          req?.resolve(snapBytes);
          if (req?.exit) {
            if (hasMt) {
              Atomics.store(entry.stw, 0, 3); // STW_EXIT
              Atomics.notify(entry.stw, 0);
              for (const rec of entry.mtWorkers || []) {
                try { rec.worker?.terminate?.(); } catch {}
              }
              entry.mtWorkers?.clear();
              entry.guestWorkers?.clear();
            }
            return 0;
          }
        } catch (err) {
          req?.reject?.(err);
        }
        if (hasMt) {
          Atomics.store(entry.stw, 0, 2); // STW_RESUME
          Atomics.notify(entry.stw, 0);
          const deadline = performance.now() + 2000;
          while (Atomics.load(entry.stw, 1) > 0 && performance.now() < deadline) {
            try { Atomics.wait(entry.stw, 1, Atomics.load(entry.stw, 1), 10); } catch {}
          }
          Atomics.store(entry.stw, 0, 0); // RUNNING
        }
        // Live snapshot without --exit (or failed snapshot): rewind and continue running!
        new DataView(entry.memory.buffer).setInt32(cur.asyncBase, 2, true);
        return -2; // KERNEL_SLICE_YIELD
      }
      if (entry.yielded) {
        entry.yielded = false;
        new DataView(entry.memory.buffer).setInt32(entry.asyncBase, 2, true); // REWINDING
        return -2; // KERNEL_SLICE_YIELD
      }
      if (entry.pendingFork) {
        const {childProc, childPid} = entry.pendingFork;
        entry.pendingFork = null;
        const parentBytes = new Uint8Array(entry.memory.buffer);
        let childInst, childAsyncGlobal, childMem, childDylink;
        if (entry.dylink && (entry.isPicMain || entry.dylink.libs.size > 0)) {
          childAsyncGlobal = entry.dynamicAsyncBase
            ? new WebAssembly.Global({value: 'i32', mutable: true}, cur.asyncBase)
            : null;
          const cloned = entry.dylink.cloneForFork({
            parentMemBytes: parentBytes.byteLength,
            childAsyncGlobal,
            childSyscallFn: (nr, a0, a1, a2, a3, a4, a5, noblock = false) =>
              this.#nativeWasmSyscall(childProc, nr, a0, a1, a2, a3, a4, a5, noblock),
            childReadFileFn: pathStr => {
              const e = this.#nativeWasm.get(childProc);
              return e ? this.#nativeWasmReadVfsFile(childProc, e, pathStr) : null;
            },
          });
          childDylink = cloned.child;
          childInst = cloned.childMainInst;
          childMem = cloned.childMemory;
          // Overwrite AFTER instantiation so active data segments do not clobber parent state!
          new Uint8Array(childMem.buffer).set(parentBytes);
        } else {
          const made = this.#nativeWasmMakeInstance(childProc, entry.mod, entry.dynamicAsyncBase, cur.asyncBase);
          childInst = made.instance;
          childAsyncGlobal = made.asyncGlobal;
          childMem = childInst.exports.memory;
          const needPages = parentBytes.byteLength > childMem.buffer.byteLength
            ? (parentBytes.byteLength - childMem.buffer.byteLength) >>> 16 : 0;
          if (needPages > 0) childMem.grow(needPages);
          new Uint8Array(childMem.buffer).set(parentBytes);
          if (entry.instance?.exports?.__stack_pointer instanceof WebAssembly.Global &&
              childInst.exports.__stack_pointer instanceof WebAssembly.Global) {
            childInst.exports.__stack_pointer.value = entry.instance.exports.__stack_pointer.value;
          }
          const table = childInst.exports.__indirect_function_table instanceof WebAssembly.Table
            ? childInst.exports.__indirect_function_table
            : new WebAssembly.Table({initial: 64, element: 'anyfunc'});
          const sp = childInst.exports.__stack_pointer instanceof WebAssembly.Global
            ? childInst.exports.__stack_pointer
            : new WebAssembly.Global({value: 'i32', mutable: true}, 65536 + 262144);
          childDylink = new WasmDylinkContext({
            memory: childMem, table, stackPointer: sp, asyncGlobal: childAsyncGlobal,
            syscallFn: (nr, a0, a1, a2, a3, a4, a5) =>
              this.#nativeWasmSyscall(childProc, nr, a0, a1, a2, a3, a4, a5),
            readFileFn: pathStr => {
              const e = this.#nativeWasm.get(childProc);
              return e ? this.#nativeWasmReadVfsFile(childProc, e, pathStr) : null;
            },
          });
          childDylink.mainModule = entry.mod;
          childDylink.mainInstance = childInst;
          childDylink.mainMemBase = entry.dylink?.mainMemBase ?? 0;
          childDylink.mainTableBase = entry.dylink?.mainTableBase ?? 0;
          childDylink.mainDynamicAsyncBase = entry.dynamicAsyncBase;
          if (entry.dylink?.seedSearchPaths?.length) childDylink.seedSearchPaths = [...entry.dylink.seedSearchPaths];
          if (entry.dylink?.extraSearchPaths) childDylink.extraSearchPaths = [...entry.dylink.extraSearchPaths];
          childDylink.registerExports(childInst, 0, true);
        }
        const parentDv = new DataView(entry.memory.buffer);
        parentDv.setInt32(cur.asyncBase, 2, true); // REWINDING
        parentDv.setBigInt64(cur.asyncBase + 8, childPid, true);
        parentDv.setInt32(cur.asyncBase + 16, 1, true); // drain any signal queued at fork() exit
        const childDv = new DataView(childMem.buffer);
        childDv.setInt32(cur.asyncBase, 2, true); // REWINDING
        childDv.setBigInt64(cur.asyncBase + 8, 0n, true);
        childDv.setInt32(cur.asyncBase + 16, 0, true);
        const childActionPtr = this.#alloc(4);
        const childChildPtr = this.#alloc(4);
        const childMain = {
          tid: 0, isMain: true, fn: 0, arg: 0, tp: cur.tp, ctid: 0,
          asyncBase: cur.asyncBase, sp: cur.sp, state: 'RUNNABLE',
          parked: false, parkedCall: null, postRewindRestartCall: null,
          yielded: false, yieldRet: 0n, exited: null,
        };
        this.#nativeWasm.set(childProc, {
          rawBytes: entry.rawBytes, mod: entry.mod, instance: childInst, memory: childMem,
          actionPtr: childActionPtr, childPtr: childChildPtr,
          asyncGlobal: childAsyncGlobal, asyncBase: cur.asyncBase,
          dynamicAsyncBase: entry.dynamicAsyncBase,
          mappedBytes: childMem.buffer.byteLength >>> 0,
          memoryLimit: entry.memoryLimit,
          instrumented: entry.instrumented, fpCastEmu: entry.fpCastEmu, stats: entry.stats,
          pendingFork: null, parked: false, parkedCall: null, snapCaptured: false, yielded: false,
          dylink: childDylink, dylinkInfo: entry.dylinkInfo,
          isPicMain: entry.isPicMain, pendingDylinkInit: false,
          dlScratchBase: entry.dlScratchBase,
          sigScratchBase: entry.sigScratchBase || 0,
          mainThread: childMain, threads: new Map(), curTid: 0,
        });
        return -2; // KERNEL_SLICE_YIELD
      }
      if (cur.parked) {
        cur.parked = false;
        return -1; // KERNEL_SLICE_PARKED
      }
      if (!cur.isMain) {
        if (cur.ctid) {
          const dv = new DataView(entry.memory.buffer);
          if (cur.ctid + 4 <= dv.byteLength) dv.setInt32(cur.ctid, 0, true);
        }
        entry.threads.delete(tid);
        return 0;
      }
      return typeof r === 'number' ? (r & 0xff) : 0;
    } catch (e) {
      if (e instanceof ExecveReplaced) return -2; // KERNEL_SLICE_YIELD: run new execve image
      if (!cur.isMain) {
        if (cur.ctid) {
          const dv = new DataView(entry.memory.buffer);
          if (cur.ctid + 4 <= dv.byteLength) dv.setInt32(cur.ctid, 0, true);
        }
        entry.threads.delete(tid);
      }
      if (e instanceof Exit) return e.code & 0xff;
      if (globalThis.__vmiaLogTrap) console.error('vmia: native wasm trap:', e);
      return 125;
    }
  }

  #nativeWasmDrop(proc) {
    const entry = this.#nativeWasm.get(proc);
    if (!entry) return;
    if (entry.isShared && this.#workers.length > 0) {
      this.#tellHelpers({type: 'native_wasm_drop', proc});
    }
    if (entry.actionPtr) { this.#exports.vmia_free(entry.actionPtr); entry.actionPtr = 0; }
    if (entry.childPtr) { this.#exports.vmia_free(entry.childPtr); entry.childPtr = 0; }
    if (entry.sigBufPtr) { this.#exports.vmia_free(entry.sigBufPtr); entry.sigBufPtr = 0; }
    if (entry.guestPoolGen && this.#guestPoolI32 && this.#guestPoolCount > 0) {
      for (let i = 0; i < this.#guestPoolCount; ++i) {
        const base = i * POOL_STRIDE;
        Atomics.store(this.#guestPoolI32, base + 12, entry.guestPoolGen | 0);
        Atomics.notify(this.#guestPoolI32, base, 1);
      }
    }
    if (entry.guestWorkers && entry.guestWorkers.size > 0) {
      for (const w of entry.guestWorkers) { try { w.terminate?.(); } catch {} }
      entry.guestWorkers.clear();
    }
    this.#nativeWasm.delete(proc);
    if (this.#nativeWasm.size === 0 && this.#nativeSnapReq) {
      const req = this.#nativeSnapReq;
      this.#nativeSnapReq = null;
      req?.reject?.(new Error('native wasm guest exited before snapshot'));
    }
  }

  // Portable binary snapshot format ("VMIAWASM", v3; v1 & v2 still decoded) for native WASM guests:
  //   [0..8)   "VMIAWASM"
  //   [8..12)  u32 version = 3
  //   [12..16) u32 asyncBase
  //   [16..20) u32 memBytes
  //   [20..24) u32 rawWasmLen
  //   [24..28) u32 nonZeroPageCount
  //   [28..32) u32 stackPointer (v2+)
  //   [32..36) u32 flags (v3: bit0 = isPicMain, bit1 = hasDylinkMeta)
  //   [36..40) u32 dylinkMetaLen (v3: UTF-8 JSON length of loaded .so / GOT / table metadata)
  //   [...]    rawWasmBytes (uninstrumented, so any host/JIT can re-instrument & run it)
  //   [...]    for each non-zero 64 KiB page: u32 pageIdx + 65536 bytes
  //   [...]    dylinkMeta UTF-8 JSON (v3, when dylinkMetaLen > 0)
  #encodeNativeWasmSnapshot(entry) {
    const mem = new Uint8Array(entry.memory.buffer);
    const numPages = mem.byteLength >>> 16;
    const pages = [];
    for (let i = 0; i < numPages; ++i) {
      const slice = mem.subarray(i * 65536, (i + 1) * 65536);
      let nonZero = false;
      for (let k = 0; k < 65536; ++k) { if (slice[k] !== 0) { nonZero = true; break; } }
      if (nonZero) pages.push({idx: i, slice});
    }
    const hasDylink = !!(entry.dylink && (entry.isPicMain || entry.dylink.libs.size > 0));
    const tlsGlobal = entry.instance?.exports?.__tls_base instanceof WebAssembly.Global
      ? entry.instance.exports.__tls_base : null;
    const tlsBase = tlsGlobal ? (tlsGlobal.value >>> 0) : 0;
    const threads = [];
    if (entry.mtWorkers && entry.mtWorkers.size > 0) {
      const memDv = new DataView(entry.memory.buffer);
      for (const rec of entry.mtWorkers) {
        if (Atomics.load(rec.ws, 1) === 1 && rec.asyncBase &&
            rec.asyncBase + 4 <= mem.byteLength &&
            memDv.getUint32(rec.asyncBase, true) === 1) {
          threads.push({
            tid: rec.tid >>> 0,
            fnIdx: rec.fnIdx >>> 0,
            arg: rec.arg >>> 0,
            tlsTp: rec.tlsTp >>> 0,
            ctid: rec.ctid >>> 0,
            tlsBase: rec.guestTlsBase >>> 0,
            sp: Atomics.load(rec.ws, 0) >>> 0,
            asyncBase: rec.asyncBase >>> 0,
          });
        }
      }
    }
    let metaObj = null;
    if (hasDylink) {
      metaObj = entry.dylink.exportSnapshotMeta(tlsBase);
    } else if (threads.length > 0 || tlsBase !== 0) {
      metaObj = {
        mainMemBase: 0, mainMemSize: 0, mainTableBase: 0, mainTableSize: 0,
        mainPath: null, tableLength: 64, nextHandle: 2, tlsBase,
        seedSearchPaths: [], extraSearchPaths: null, libs: [],
        mainSymTableSlots: [], globalSymbols: [],
      };
    }
    if (metaObj && threads.length > 0) metaObj.threads = threads;
    const dylinkMetaBytes = metaObj
      ? new TextEncoder().encode(JSON.stringify(metaObj))
      : new Uint8Array(0);
    const flags = (entry.isPicMain ? 1 : 0) | (dylinkMetaBytes.length > 0 ? 2 : 0) | (threads.length > 0 ? 4 : 0);
    const version = threads.length > 0 ? 4 : 3;
    const spGlobal = entry.instance?.exports?.__stack_pointer instanceof WebAssembly.Global
      ? entry.instance.exports.__stack_pointer : entry.dylink?.stackPointer;
    const stackPointer = spGlobal ? (spGlobal.value >>> 0) : 0;
    const total = 40 + entry.rawBytes.length + pages.length * (4 + 65536) + dylinkMetaBytes.length;
    const out = new Uint8Array(total);
    const dv = new DataView(out.buffer);
    out.set([0x56, 0x4d, 0x49, 0x41, 0x57, 0x41, 0x53, 0x4d], 0); // "VMIAWASM"
    dv.setUint32(8, version, true);
    dv.setUint32(12, entry.asyncBase >>> 0, true);
    dv.setUint32(16, mem.byteLength >>> 0, true);
    dv.setUint32(20, entry.rawBytes.length >>> 0, true);
    dv.setUint32(24, pages.length >>> 0, true);
    dv.setUint32(28, stackPointer, true);
    dv.setUint32(32, flags >>> 0, true);
    dv.setUint32(36, dylinkMetaBytes.length >>> 0, true);
    let at = 40;
    out.set(entry.rawBytes, at);
    at += entry.rawBytes.length;
    for (const {idx, slice} of pages) {
      dv.setUint32(at, idx >>> 0, true);
      at += 4;
      out.set(slice, at);
      at += 65536;
    }
    if (dylinkMetaBytes.length > 0) {
      out.set(dylinkMetaBytes, at);
    }
    return out;
  }

  static decodeNativeWasmSnapshot(bytes) {
    const buf = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
    if (buf.length < 28) throw new Error('native wasm snapshot too short');
    const magic = new TextDecoder().decode(buf.subarray(0, 8));
    if (magic !== 'VMIAWASM') throw new Error(`bad snapshot magic: ${magic}`);
    const dv = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
    const version = dv.getUint32(8, true);
    if (version !== 1 && version !== 2 && version !== 3 && version !== 4) {
      throw new Error(`unsupported snapshot version: ${version}`);
    }
    const hdrSize = version >= 3 ? 40 : (version === 2 ? 32 : 28);
    if (buf.length < hdrSize) throw new Error('native wasm snapshot header truncated');
    const asyncBase = dv.getUint32(12, true);
    const memBytes = dv.getUint32(16, true);
    const rawLen = dv.getUint32(20, true);
    const pageCount = dv.getUint32(24, true);
    const stackPointer = version >= 2 ? dv.getUint32(28, true) : 0;
    const flags = version >= 3 ? dv.getUint32(32, true) : 0;
    const dylinkMetaLen = version >= 3 ? dv.getUint32(36, true) : 0;
    if ((memBytes & 0xffff) !== 0 || asyncBase + 24 > memBytes) {
      throw new Error('native wasm snapshot invalid memory bounds');
    }
    if (hdrSize + rawLen + pageCount * 65540 + dylinkMetaLen > buf.length) {
      throw new Error('native wasm snapshot truncated');
    }
    let at = hdrSize;
    const rawBytes = buf.slice(at, at + rawLen);
    at += rawLen;
    const pages = [];
    for (let i = 0; i < pageCount; ++i) {
      const idx = dv.getUint32(at, true);
      at += 4;
      if ((idx + 1) * 65536 > memBytes) {
        throw new Error(`native wasm snapshot page ${idx} out of range`);
      }
      const data = buf.subarray(at, at + 65536);
      at += 65536;
      pages.push({idx, data});
    }
    let dylinkMeta = null;
    if (dylinkMetaLen > 0) {
      dylinkMeta = JSON.parse(new TextDecoder().decode(buf.subarray(at, at + dylinkMetaLen)));
    }
    return {rawBytes, asyncBase, memBytes, stackPointer, flags, pages, dylinkMeta};
  }

  // Request a snapshot of the running native WASM guest at its next syscall boundary.
  snapshotNativeWasm({exit = false} = {}) {
    if (this.#nativeSnapReq) {
      const prev = this.#nativeSnapReq;
      this.#nativeSnapReq = null;
      prev?.reject?.(new Error('snapshot request superseded'));
    }
    return new Promise((resolve, reject) => {
      this.#nativeSnapReq = {exit, resolve, reject};
    });
  }

  static #insertFileIntoPack(baseBytes, guestPath, dataBytes) {
    const enc = new TextEncoder();
    const dec = new TextDecoder();
    const pathBytes = enc.encode(guestPath);
    const pathLen = pathBytes.length + 1;
    // Detect existing ELFROOT1/2/3 pack so we preserve every file/dir/symlink in the target rootfs.
    let recSz = 0;
    if (baseBytes && baseBytes.length >= 24) {
      const m = dec.decode(baseBytes.subarray(0, 8));
      if (m === 'ELFROOT3') recSz = 40;
      else if (m === 'ELFROOT2') recSz = 32;
      else if (m === 'ELFROOT1') recSz = 24;
    }
    if (!recSz) {
      const poolStart = 24 + 40;
      const poolEnd = poolStart + pathLen;
      const out = new Uint8Array(poolEnd + dataBytes.length);
      const dv = new DataView(out.buffer);
      out.set([0x45, 0x4c, 0x46, 0x52, 0x4f, 0x4f, 0x54, 0x33], 0);
      dv.setBigUint64(8, 1n, true);
      dv.setBigUint64(16, BigInt(poolEnd), true);
      dv.setBigUint64(24, BigInt(poolStart), true);
      dv.setBigUint64(32, BigInt(poolEnd), true);
      dv.setBigUint64(40, BigInt(dataBytes.length), true);
      dv.setUint32(48, 0o100755, true);
      out.set(pathBytes, poolStart);
      out[poolStart + pathBytes.length] = 0;
      out.set(dataBytes, poolEnd);
      return out;
    }
    const bdv = new DataView(baseBytes.buffer, baseBytes.byteOffset, baseBytes.byteLength);
    const oldCount = Number(bdv.getBigUint64(8, true));
    const oldPoolEnd = Number(bdv.getBigUint64(16, true));
    const oldRecEnd = 24 + oldCount * recSz;
    const oldPoolLen = oldPoolEnd - oldRecEnd;
    const oldDataLen = baseBytes.length - oldPoolEnd;
    // Find sorted insertion index (imagefs uses binary search over record paths).
    let ins = oldCount;
    for (let i = 0; i < oldCount; ++i) {
      const pOff = Number(bdv.getBigUint64(24 + i * recSz, true));
      let pEnd = pOff;
      while (pEnd < oldPoolEnd && baseBytes[pEnd] !== 0) pEnd++;
      const existing = dec.decode(baseBytes.subarray(pOff, pEnd));
      if (guestPath <= existing) { ins = i; break; }
    }
    const newPoolStart = oldRecEnd + recSz;
    const newPoolEnd = oldPoolEnd + recSz + pathLen;
    const out = new Uint8Array(newPoolEnd + oldDataLen + dataBytes.length);
    const dv = new DataView(out.buffer);
    out.set(baseBytes.subarray(0, 8), 0);
    dv.setBigUint64(8, BigInt(oldCount + 1), true);
    dv.setBigUint64(16, BigInt(newPoolEnd), true);
    // Copy records before `ins`, insert new record, then records from `ins`..oldCount-1
    const shiftRec = (srcIdx, dstIdx) => {
      const sOff = 24 + srcIdx * recSz;
      const dOff = 24 + dstIdx * recSz;
      out.set(baseBytes.subarray(sOff, sOff + recSz), dOff);
      const oldP = bdv.getBigUint64(sOff, true);
      const oldD = bdv.getBigUint64(sOff + 8, true);
      dv.setBigUint64(dOff, oldP + BigInt(recSz), true);
      // Symlinks store target inside string pool (< oldPoolEnd), regular files in data (>= oldPoolEnd)
      const shiftD = Number(oldD) < oldPoolEnd ? BigInt(recSz) : BigInt(recSz + pathLen);
      dv.setBigUint64(dOff + 8, oldD + shiftD, true);
    };
    for (let i = 0; i < ins; ++i) shiftRec(i, i);
    const insOff = 24 + ins * recSz;
    dv.setBigUint64(insOff, BigInt(newPoolStart + oldPoolLen), true);
    dv.setBigUint64(insOff + 8, BigInt(newPoolEnd + oldDataLen), true);
    dv.setBigUint64(insOff + 16, BigInt(dataBytes.length), true);
    if (recSz >= 32) dv.setUint32(insOff + 24, 0o100755, true);
    for (let i = ins; i < oldCount; ++i) shiftRec(i, i + 1);
    // String pool + appended path
    out.set(baseBytes.subarray(oldRecEnd, oldPoolEnd), newPoolStart);
    out.set(pathBytes, newPoolStart + oldPoolLen);
    out[newPoolStart + oldPoolLen + pathBytes.length] = 0;
    // Original file data + appended wasm binary
    out.set(baseBytes.subarray(oldPoolEnd), newPoolEnd);
    out.set(dataBytes, newPoolEnd + oldDataLen);
    return out;
  }

  // Restore a portable VMIAWASM snapshot in a fresh Vmia instance and resume execution!
  // If `progPath` is null/empty, injects snap.rawBytes into the mounted rootfs pack at
  // /.vmia_snap.wasm so snapshots from any host restore cleanly even on a bare rootfs.
  async restoreNativeWasm(snapBytes, rootName, progPath, options = {}) {
    const snap = Vmia.decodeNativeWasmSnapshot(snapBytes);
    this.#nativeSnapRestore = snap;
    if (!progPath) {
      const packInfo = this.#packs.get(rootName);
      const basePack = packInfo ? this.#bytes().slice(packInfo.at, packInfo.at + packInfo.size) : null;
      const merged = Vmia.#insertFileIntoPack(basePack, '/.vmia_snap.wasm', snap.rawBytes);
      this.image('__vmia_snap_root', merged);
      return this.run(['run', '--root', '__vmia_snap_root', '/.vmia_snap.wasm'], options);
    }
    return this.run(['run', '--root', rootName, progPath], options);
  }

  constructor(output) {
    this.#output = output;
  }

  #bytes() { return new Uint8Array((this.#memory ?? this.#exports.memory).buffer); }
  #viewed = null;
  #view() {
    const {buffer} = this.#memory ?? this.#exports.memory; // another when the memory has grown
    if (this.#viewed?.buffer !== buffer) this.#viewed = new DataView(buffer);
    return this.#viewed;
  }
  memoryBytes() { return (this.#memory ?? this.#exports?.memory)?.buffer?.byteLength ?? 0; }

  // Detailed Wasm linear-memory breakdown: live vs recycled 64 KiB chunks, RO dedup savings,
  // GuestPaged tables, and remaining host/malloc/stack overhead.
  memoryStats() {
    const linear = this.memoryBytes();
    if (!this.#exports?.vmia_memory_stats) {
      return {linearBytes: linear, liveChunksBytes: 0, freeChunksBytes: 0, waitingChunksBytes: 0, dedupSavedBytes: 0, dedupIndexedBytes: 0, tableBytes: 0, hostOtherBytes: linear};
    }
    const at = this.#alloc(56);
    if (!at) return null;
    this.#exports.vmia_memory_stats(at);
    const v = this.#view();
    const totalChunks = Number(v.getBigUint64(at, true));
    const liveChunks = Number(v.getBigUint64(at + 8, true));
    const freeChunks = Number(v.getBigUint64(at + 16, true));
    const dedupHits = Number(v.getBigUint64(at + 24, true));
    const dedupIndexed = Number(v.getBigUint64(at + 32, true));
    const tableBytes = Number(v.getBigUint64(at + 40, true));
    const waitingChunks = Number(v.getBigUint64(at + 48, true));
    this.#exports.vmia_free(at);
    const totalChunkBytes = totalChunks * 65536;
    return {
      linearBytes: linear,
      liveChunksBytes: liveChunks * 65536,
      freeChunksBytes: freeChunks * 65536,
      waitingChunksBytes: waitingChunks * 65536, // replaced by an equal chunk, free after the slices that run now
      dedupSavedBytes: dedupHits * 65536,
      dedupIndexedBytes: dedupIndexed * 65536,
      tableBytes,
      hostOtherBytes: Math.max(0, linear - totalChunkBytes - tableBytes),
    };
  }


  async #startMtWorkers(compiled, requestedWorkers) {
    this.#vmiaModule = compiled;
    const isNode = typeof process !== 'undefined' && !!process.versions?.node;
    const NodeWorker = isNode ? (await import('node:worker_threads')).Worker : null;
    this.#nodeWorkerCtor = NodeWorker;
    const defaultCount = typeof navigator !== 'undefined' && navigator.hardwareConcurrency
      ? Math.min(4, navigator.hardwareConcurrency) : 4;
    const count = Math.max(1, Math.min(16, requestedWorkers ?? defaultCount));
    const hostfsConfig = this.#output.hostfs?.baseUrl
      ? {baseUrl: this.#output.hostfs.baseUrl, token: this.#output.hostfs.token ?? ''}
      : null;
    // In browsers without a local HTTP hostfs server (in-memory JS hostfs), keep the vmia kernel
    // scheduler on worker 0 so all /workspace syscalls hit the JS hostfs, while still pre-spawning
    // #guestPool (native_wasm_mt_worker.mjs) for full multi-core guest pthreads.
    const kernelWorkers = (this.#output.hostfs && !hostfsConfig) ? 1 : count;
    this.#exports.vmia_mt_set_workers?.(kernelWorkers);
    const stackSize = 2 * 1024 * 1024;
    const tlsSize = Math.max(64, this.#exports.__tls_size?.value ?? 1024);
    const workerUrl = new URL('./mt_worker.mjs', import.meta.url);
    const onWorkerMsg = msg => {
      if (msg && msg.type === 'output') { // what vmia's C wrote on that worker
        (msg.fd === 1 ? this.#output.stdout : this.#output.stderr)?.(msg.bytes);
        return;
      }
      if (msg && msg.type === 'aot_ack') {
        const key = msg.batchId !== undefined ? `b:${msg.batchId}` : msg.number;
        const entry = this.#workerAotAcks.get(key);
        if (entry && --entry.remaining <= 0) {
          this.#workerAotAcks.delete(key);
          entry.resolve();
        }
        return;
      }
      this.#poke();
    };
    const wakeWord = this.#exports.vmia_mt_wake_word?.() ?? 0;
    this.#wakeWord = WakeWord.usable(this.#memory, wakeWord) ? new WakeWord(this.#memory, wakeWord) : null;
    for (let id = 1; id < kernelWorkers; ++id) {
      const stackBase = this.#exports.vmia_mt_alloc(stackSize);
      const stackTop = (stackBase + stackSize) & ~15;
      const tlsBase = this.#exports.vmia_mt_alloc(tlsSize);
      const payload = {
        module: compiled, memory: this.#memory, workerId: id, stackTop, tlsBase,
        hostfsConfig, timeOrigin: performance.timeOrigin,
      };
      const transfer = [];
      if (this.#output.audio) { // its own way to the player (audio.mjs)
        const {port1, port2} = new MessageChannel();
        this.#output.audio.postMessage({what: 'port', port: port1}, [port1]);
        payload.audio = port2;
        transfer.push(port2);
      }
      if (isNode) {
        const w = new NodeWorker(workerUrl, {workerData: payload, transferList: transfer, execArgv: []});
        w.on('message', onWorkerMsg);
        this.#workers.push(w);
      } else if (typeof Worker === 'function') {
        const w = new Worker(workerUrl, {type: 'module'});
        w.onmessage = ev => onWorkerMsg(ev.data);
        w.postMessage(payload, transfer);
        this.#workers.push(w);
      }
    }
  }

  async #stopMtWorkers() {
    if (this.#aotBatchTimer) { clearTimeout(this.#aotBatchTimer); this.#aotBatchTimer = null; }
    this.#aotBatch = [];
    this.#workerAotAcks.clear();
    const list = this.#workers;
    this.#workers = [];
    const pool = this.#guestPool;
    this.#guestPool = [];
    this.#guestPoolI32 = null;
    this.#guestPoolBuf = null;
    this.#guestPoolCount = 0;
    await Promise.all([...list, ...pool].map(w => w.terminate?.()));
  }

  #stopReadAhead() {
    this.#aheadWorker?.terminate();
    this.#aheadWorker = null;
  }

  #alloc(size) { return this.#exports.vmia_alloc(size) >>> 0; }

  // A copy of `bytes` in the module's memory, which the module keeps.
  #copyIn(bytes) {
    const at = this.#alloc(bytes.length);
    if (!at) throw new Error('vmia: no memory in the module');
    this.#bytes().set(bytes, at);
    return at;
  }

  #string(text) {
    return this.#copyIn(new TextEncoder().encode(text + '\0'));
  }

  #setPrimaryRef(options = {}) {
    if (options.url && this.#exports.vmia_snapshot_primary_ref) {
      const u = new TextEncoder().encode(options.url);
      const e = new TextEncoder().encode(options.etag ?? '');
      const uPtr = this.#copyIn(u);
      const ePtr = this.#copyIn(e);
      this.#exports.vmia_snapshot_primary_ref(uPtr, u.length, ePtr, e.length);
      this.#exports.vmia_free(uPtr);
      this.#exports.vmia_free(ePtr);
    }
  }

  #createAsyncSource(size, asyncReadRange, options = {}) {
    const total = Number(size);
    const blockSize = Math.max(4096, options.blockSize ?? 4096);
    const headBytes = Math.min(total, Math.max(blockSize, options.headBytes ?? (256 * 1024)));
    return {
      size: total,
      readRange: asyncReadRange,
      blockSize,
      headBytes,
      blocks: new Map(),   // blockIdx -> Uint8Array (up to blockSize); an image's are RangeBlocks
      inflight: new Map(), // blockIdx -> Promise<void>
      error: null,
      suspends: 0,
    };
  }

  get workers() { return this.#workers.length + 1; }

  // Registers a random-access snapshot source (e.g. local file or HTTP/COS Range Fetch Worker)
  // before `vmia.run(['restore', '--lazy', ...])`. With `{ url, etag }` an incremental snapshot
  // (`snapshot({incremental: true})`) can name what of it was not loaded. The other
  // workers of vmia-mt.wasm read it from `url` themselves, or from `readUrl`, a place to read that no
  // snapshot is to refer to (a local file); with neither, what needs it runs on the first worker.
  // Without `readRange` the first worker reads `url` as they do, with them through one cache.
  snapshotSource(size, readRange, options = {}) {
    let blocks = null;
    if (!readRange) {
      blocks = RangeBlocks.create(Number(size), SOURCE_BLOCK_BYTES, SOURCE_BLOCKS);
      readRange = rangeReader(options.url, blocks, options.etag);
    }
    this.#snapshotSize = BigInt(size);
    this.#snapshotRead = readRange;
    this.#asyncSnapshot = null;
    this.#setPrimaryRef(options);
    const rangeUrl = options.readUrl || options.url || '';
    this.#shareSource('snapshot_source', rangeUrl, Number(size), options.etag, blocks);
  }

  // Before the sources of the instance are registered: their blocks are read ahead from now on, by a
  // worker of its own, where one can be (shared memory, a browser). Nothing depends on it.
  async readAhead() {
    if (this.#aheadWorker || typeof SharedArrayBuffer === 'undefined' || typeof Worker !== 'function') return;
    let worker;
    try {
      worker = new Worker(new URL('./read_ahead_worker.mjs', import.meta.url), {type: 'module'});
    } catch {
      return;
    }
    // It must run by the time the first worker sleeps for a block, whose event loop starts it.
    const ready = await new Promise(resolve => {
      worker.onmessage = () => resolve(true);
      worker.onerror = event => { event.preventDefault?.(); resolve(false); };
    });
    if (ready) this.#aheadWorker = worker;
    else worker.terminate();
  }

  // Registers a referenced base snapshot source (for restoring SNAPSHOT_BASE_REF / SNAPSHOT_PAGE_REF
  // incremental snapshots in Wasm).
  baseSource(url, size, readRange, etag = '') {
    this.#baseSources.set(url, { size: BigInt(size), readRange, asyncSource: null, etag });
  }

  // Registers an asynchronous referenced base snapshot source (`async (offset, length) => Uint8Array`)
  // for restoring incremental snapshots without SharedArrayBuffer / COOP-COEP.
  baseSourceAsync(url, size, asyncReadRange, options = {}) {
    const asyncSource = this.#createAsyncSource(size, asyncReadRange, options);
    this.#baseSources.set(url, { size: BigInt(size), readRange: null, asyncSource, etag: options.etag ?? '' });
  }

  // Optional dynamic opener `(url, etag) => { size, readRange | asyncReadRange, etag?, blockSize? }`
  // (may return a Promise when restoring via `snapshotSourceAsync`) for SNAPSHOT_BASE_REF URLs not
  // pre-registered via `baseSource()` / `baseSourceAsync()`.
  onBaseSourceOpen(opener) { this.#baseOpener = opener; }

  #registerOpenedBase(url, etag, opened) {
    if (!opened) return null;
    const entry = opened.asyncReadRange
      ? {
          size: BigInt(opened.size),
          readRange: null,
          asyncSource: this.#createAsyncSource(opened.size, opened.asyncReadRange, opened),
          etag: opened.etag ?? etag,
        }
      : { size: BigInt(opened.size), readRange: opened.readRange, asyncSource: null, etag: opened.etag ?? etag };
    this.#baseSources.set(url, entry);
    return entry;
  }

  #onSnapshotBaseOpen(urlPtr, urlLen, etagPtr, etagLen, sizeOutPtr) {
    const buf = (this.#memory ?? this.#exports.memory).buffer;
    const mem = new Uint8Array(buf);
    const url = new TextDecoder().decode(mem.slice(urlPtr, urlPtr + urlLen));
    const etag = new TextDecoder().decode(mem.slice(etagPtr, etagPtr + etagLen));
    let entry = this.#baseSources.get(url);
    if (!entry && this.#baseOpener) {
      const opened = this.#baseOpener(url, etag);
      if (opened && typeof opened.then !== 'function') entry = this.#registerOpenedBase(url, etag, opened);
    }
    if (!entry) return -2; // -LINUX_ENOENT
    if (etag && entry.etag && etag !== entry.etag) return -116; // -LINUX_ESTALE
    const view = new DataView(buf);
    view.setBigUint64(sizeOutPtr, entry.size, true);
    const handle = this.#openBases.length;
    this.#openBases.push(entry);
    return handle;
  }

  #onSnapshotBaseRead(handle, offset, length, dstPtr) {
    const entry = this.#openBases[handle];
    if (!entry) return -5;
    const len = length >>> 0;
    const dst = new Uint8Array((this.#memory ?? this.#exports.memory).buffer, dstPtr >>> 0, len);
    if (entry.asyncSource) {
      const s = entry.asyncSource;
      if (s.error) return -5; // -EIO
      const off = Number(offset);
      if (len === 0) return 0;
      if (this.#readAsyncSourceCached(s, off, len, dst)) return 0;
      if ((this.#inMain || this.#inSave) && s.syncFallback) return s.syncFallback(offset, len, dst) | 0;
      const firstBlk = Math.floor(off / s.blockSize);
      const lastBlk = Math.floor((off + len - 1) / s.blockSize);
      s.suspends++;
      void this.#fetchAsyncSourceBlocks(s, firstBlk, lastBlk).catch(() => {});
      return -11; // -LINUX_EAGAIN -> cooperative INSTANCE_STEP_WAIT
    }
    if (!entry.readRange) return -5;
    const r = entry.readRange(offset, len, dst);
    return typeof r === 'number' ? r : 0;
  }

  // Registers an asynchronous random-access snapshot source (`async (offset, length) => Uint8Array`)
  // that requires NO SharedArrayBuffer / Atomics.wait / COOP-COEP headers. Metadata and section
  // headers are primed asynchronously before vmia_main(); runtime lazy faults cooperatively yield
  // INSTANCE_STEP_WAIT until the async Range fetch resolves, then resume via vmia_lazy_resume().
  // With `{ url, etag }` an incremental snapshot can name what of it was not loaded, and, where there is
  // XMLHttpRequest (a browser's worker), a snapshot that is not one reads that at once (#saving).
  snapshotSourceAsync(size, asyncReadRange, options = {}) {
    this.#snapshotSize = BigInt(Number(size));
    this.#snapshotRead = null;
    const s = this.#createAsyncSource(size, asyncReadRange, options);
    this.#asyncSnapshot = s;
    this.#setPrimaryRef(options);
    const rangeUrl = options.url || '';
    if (typeof options.syncFallback === 'function') {
      s.syncFallback = options.syncFallback;
    } else if (rangeUrl && typeof XMLHttpRequest === 'function') {
      let read = null; // made when a save needs it, with a few blocks of its own
      s.syncFallback = (offset, length, dst) =>
        (read ??= rangeReader(rangeUrl, RangeBlocks.create(s.size, SOURCE_BLOCK_BYTES, 8, false), options.etag))(offset, length, dst);
    }
    this.#shareSource('snapshot_source', rangeUrl, Number(size), options.etag);
  }

  asyncSnapshotStats() {
    let baseSuspends = 0;
    let baseCachedBlocks = 0;
    for (const entry of this.#openBases) {
      if (entry.asyncSource) {
        baseSuspends += entry.asyncSource.suspends;
        baseCachedBlocks += entry.asyncSource.blocks.size;
      }
    }
    if (!this.#asyncSnapshot) return {suspends: 0, cachedBlocks: 0, baseSuspends, baseCachedBlocks};
    return {
      suspends: this.#asyncSnapshot.suspends,
      cachedBlocks: this.#asyncSnapshot.blocks.size,
      baseSuspends,
      baseCachedBlocks,
    };
  }

  // Advances background lazy snapshot draining by one chunk.
  // Returns >0 if a chunk was filled, 0 when all missing chunks are drained, or <0 (-EAGAIN / error).
  lazyStep() {
    return this.#exports.vmia_lazy_step ? (this.#exports.vmia_lazy_step() | 0) : 0;
  }

  // Cooperatively drains remaining lazy snapshot chunks between guest slices without blocking
  // guest execution, then invokes `onDrained()` once all chunks are local (used by Post-copy
  // clients to send OP_DONE and release the source deterministically). Returns a cancel function.
  startBackgroundDrain(onDrained, intervalMs = 2) {
    let cancelled = false;
    let timer = null;
    const tick = () => {
      timer = null;
      if (cancelled) return;
      const r = this.lazyStep();
      if (r === 0) {
        cancelled = true;
        Promise.resolve(onDrained?.()).catch(() => {});
        return;
      }
      // -11 (-LINUX_EAGAIN): async fetch in flight; re-check shortly once it settles.
      timer = setTimeout(tick, r === -11 ? Math.max(5, intervalMs) : intervalMs);
    };
    timer = setTimeout(tick, intervalMs);
    return () => {
      cancelled = true;
      if (timer !== null) {
        clearTimeout(timer);
        timer = null;
      }
    };
  }

  #emitIoActivity() {
    if (typeof this.#output?.ioActivity !== 'function') return;
    const sources = [this.#asyncImage, this.#asyncSnapshot];
    let inflight = 0, blocks = 0, bytes = 0;
    for (const src of sources) {
      if (!src) continue;
      inflight += src.inflight.size;
      blocks += src.blocks.size;
      bytes += src.blocks.size * src.blockSize;
    }
    this.#output.ioActivity({active: inflight > 0, inflight, blocks, bytes});
  }

  async #fetchAsyncSourceBlocks(s, firstBlk, lastBlk) {
    // `list` is in flight until `work` ends; then the threads that wait for blocks look again.
    const bring = (list, work) => {
      const p = work.catch(err => {
        s.error = err;
      }).finally(() => {
        for (const b of list) s.inflight.delete(b);
        this.#emitIoActivity();
        if (this.#exports.vmia_lazy_resume) this.#exports.vmia_lazy_resume();
        this.#poke();
      });
      for (const b of list) s.inflight.set(b, p);
      this.#emitIoActivity();
    };
    const fetchBlocks = async list => { // in one request
      const start = list[0] * s.blockSize;
      const end = Math.min(s.size, (list[list.length - 1] + 1) * s.blockSize);
      const raw = await s.readRange(start, end - start);
      const bytes = raw instanceof Uint8Array ? raw : new Uint8Array(raw);
      // More is wrong as less is: a server that does not know Range sends the whole file.
      if (bytes.length !== end - start) throw new Error(`a read of ${end - start} bytes gave ${bytes.length}`);
      for (const b of list) {
        const bOff = b * s.blockSize - start;
        const block = bytes.subarray(bOff, bOff + s.blockSize);
        s.blocks.set(b, s.blocks instanceof RangeBlocks ? block : block.slice()); // which copies it itself
      }
    };
    const missing = [];
    for (let b = firstBlk; b <= lastBlk; ++b) {
      if (s.blocks.has(b) || s.inflight.has(b)) continue;
      if (s.blocks instanceof RangeBlocks && s.blocks.coming(b)) // a helper's request: not one more
        bring([b], s.blocks.arrived(b).then(() => s.blocks.has(b) ? undefined : fetchBlocks([b])));
      else missing.push(b);
    }
    if (missing.length && s.blocks instanceof RangeBlocks) for (const b of missing) s.blocks.use(b);
    if (missing.length) bring(missing, fetchBlocks(missing));
    const waits = [];
    for (let b = firstBlk; b <= lastBlk; ++b) {
      const p = s.inflight.get(b);
      if (p) waits.push(p);
    }
    if (waits.length) await Promise.all(waits);
    if (s.error) throw s.error;
  }

  #readAsyncSourceCached(s, off, len, dst) {
    if (s.blocks instanceof RangeBlocks) return s.blocks.read(off, dst.subarray(0, len));
    const firstBlk = Math.floor(off / s.blockSize);
    const lastBlk = Math.floor((off + len - 1) / s.blockSize);
    for (let b = firstBlk; b <= lastBlk; ++b) {
      if (!s.blocks.has(b)) return false;
    }
    let done = 0;
    while (done < len) {
      const pos = off + done;
      const b = Math.floor(pos / s.blockSize);
      const bOff = pos - b * s.blockSize;
      const blk = s.blocks.get(b);
      const take = Math.min(len - done, blk.length - bOff);
      dst.set(blk.subarray(bOff, bOff + take), done);
      done += take;
    }
    return true;
  }

  async #ensureAsyncRange(off, len) {
    const s = this.#asyncSnapshot;
    if (!len || off >= s.size) return;
    const end = Math.min(s.size, off + len);
    const firstBlk = Math.floor(off / s.blockSize);
    const lastBlk = Math.floor((end - 1) / s.blockSize);
    await this.#fetchAsyncSourceBlocks(s, firstBlk, lastBlk);
  }

  async #primeAsyncSections(base, limit) {
    const hdr = new Uint8Array(16);
    const view = new DataView(hdr.buffer);
    let pos = base + 16; // skip 16-byte VMIASNAP magic header
    while (pos + 16 <= limit) {
      await this.#ensureAsyncRange(pos, 4096);
      this.#readAsyncSourceCached(this.#asyncSnapshot, pos, 16, hdr);
      const type = view.getUint32(0, true);
      const length = Number(view.getBigUint64(8, true));
      pos += 16;
      if (pos + length > limit) break;
      if (type === 0) break; // SNAPSHOT_END
      if (type === 5 || type === 22) {
        // SNAPSHOT_PAGES / SNAPSHOT_PAGES_COMPRESSED: prime only the 16-byte page header, skip cold payload.
        await this.#ensureAsyncRange(pos, Math.min(length, 16));
      } else if (type === 23) {
        // SNAPSHOT_BASE_REF: prime record and pre-open async base sources via onBaseSourceOpen if needed.
        await this.#ensureAsyncRange(pos, length);
        if (this.#baseOpener && length >= 12) {
          const rec = new Uint8Array(length);
          this.#readAsyncSourceCached(this.#asyncSnapshot, pos, length, rec);
          const rv = new DataView(rec.buffer);
          const urlLen = rv.getUint32(4, true);
          if (8 + urlLen + 4 <= length) {
            const url = new TextDecoder().decode(rec.subarray(8, 8 + urlLen));
            const etagLen = rv.getUint32(8 + urlLen, true);
            const etag = (8 + urlLen + 4 + etagLen <= length)
              ? new TextDecoder().decode(rec.subarray(8 + urlLen + 4, 8 + urlLen + 4 + etagLen)) : '';
            if (!this.#baseSources.has(url)) {
              const opened = await this.#baseOpener(url, etag);
              this.#registerOpenedBase(url, etag, opened);
            }
          }
        }
      } else if (type === 16) {
        // SNAPSHOT_SESSION_MEMBER: prime member prefix + scan nested VMIASNAP headers.
        await this.#ensureAsyncRange(pos, Math.min(length, 64));
        const probe = new Uint8Array(Math.min(length, 64));
        this.#readAsyncSourceCached(this.#asyncSnapshot, pos, probe.length, probe);
        // Locate nested "VMIASNAP" magic inside the member record if present.
        let nested = -1;
        for (let i = 0; i + 8 <= probe.length; ++i) {
          if (probe[i] === 0x56 && probe[i + 1] === 0x4d && probe[i + 2] === 0x49 && probe[i + 3] === 0x41 &&
              probe[i + 4] === 0x53 && probe[i + 5] === 0x4e && probe[i + 6] === 0x41 && probe[i + 7] === 0x50) {
            nested = i;
            break;
          }
        }
        if (nested >= 0) {
          // Prime the member's eager head buffer (kernel_snapshot_restore_source reads up to
          // head_cap = 256 KiB at offset 0 of each member) before walking its sections.
          await this.#ensureAsyncRange(pos + nested, Math.min(length - nested, this.#asyncSnapshot.headBytes));
          await this.#primeAsyncSections(pos + nested, pos + length);
        } else {
          await this.#ensureAsyncRange(pos, length);
        }
      } else {
        await this.#ensureAsyncRange(pos, length);
      }
      pos += length;
    }
  }

  async #primeAsyncSnapshot() {
    const s = this.#asyncSnapshot;
    if (!s || !s.size) return;
    await this.#ensureAsyncRange(0, s.headBytes);
    await this.#primeAsyncSections(0, s.size);
  }

  #onSnapshotRead(offset, length, dstPtr) {
    const len = length >>> 0;
    const dst = this.#bytes().subarray(dstPtr >>> 0, (dstPtr >>> 0) + len);
    if (this.#asyncSnapshot) {
      const s = this.#asyncSnapshot;
      if (s.error) return -5; // -EIO
      const off = Number(offset);
      if (len === 0) return 0;
      if (this.#readAsyncSourceCached(s, off, len, dst)) return 0;
      if ((this.#inMain || this.#inSave) && s.syncFallback) return s.syncFallback(offset, len, dst) | 0;
      const firstBlk = Math.floor(off / s.blockSize);
      const lastBlk = Math.floor((off + len - 1) / s.blockSize);
      s.suspends++;
      void this.#fetchAsyncSourceBlocks(s, firstBlk, lastBlk).catch(() => {});
      return -11; // -LINUX_EAGAIN -> cooperative INSTANCE_STEP_WAIT
    }
    if (!this.#snapshotRead) return -5; // -EIO
    return this.#snapshotRead(offset, len, dst) | 0;
  }

  // The helpers read the source at `url` themselves, all through one cache of its blocks (blocks.mjs):
  // the first worker's own, when it has one.
  #shareSource(type, url, size, etag = '', blocks = null) {
    if (!url) return;
    if (this.#workers.length) {
      if (!url.startsWith('file:')) blocks ??= RangeBlocks.create(size, SOURCE_BLOCK_BYTES, SOURCE_BLOCKS);
      this.#tellHelpers({type, url, size, etag, blocks: blocks?.handle});
    }
    if (blocks?.shared) this.#aheadWorker?.postMessage({url, etag, blocks: blocks.handle});
  }

  // Registers a lazy ELFROOT3 rootfs image backed by random-access reads (e.g. COS HTTP 206 Range).
  imageSource(name, size, readRange, url = '') {
    this.#packs.delete(name);
    this.#asyncImage = null;
    this.#imageRead = readRange;
    const rangeUrl = url || readRange?.url || '';
    this.#shareSource('image_source', rangeUrl, Number(size));
    if (this.#exports.vmia_image_source(this.#string(name), BigInt(size)))
      throw new Error('vmia: no memory for the lazy image');
  }

  // Registers an asynchronous non-blocking ELFROOT3 rootfs image (`async (offset, length) => Uint8Array`).
  // Primes the ELFROOT header/record table/string pool asynchronously before boot; runtime misses return
  // -LINUX_EAGAIN so only the faulting guest thread parks while other processes and concurrent Range fetches run.
  async imageSourceAsync(name, size, asyncReadRange, options = {}) {
    this.#packs.delete(name);
    this.#imageRead = null;
    const s = this.#createAsyncSource(size, asyncReadRange,
                                      {...options, blockSize: options.blockSize || SOURCE_BLOCK_BYTES});
    const {blockSize} = s;
    const slots = Math.max(options.maxBlocks || SOURCE_BLOCKS, Math.ceil(SOURCE_LEAST_BYTES / blockSize));
    const shared = this.#workers.length > 0 || Boolean(this.#aheadWorker);
    s.blocks = RangeBlocks.create(s.size, blockSize, slots, shared);
    // What vmia_main reads before the guest runs cannot wait for the event loop.
    s.syncFallback = typeof options.syncFallback === 'function' ? options.syncFallback
      : options.url && typeof XMLHttpRequest === 'function' ? rangeReader(options.url, s.blocks, options.etag) : null;
    this.#asyncImage = s;
    // Prime ELFROOT header + record table + string pool (pool_end at bytes 16..24) before kernel_imagefs_open().
    await this.#fetchAsyncSourceBlocks(s, 0, 0);
    const hdr = new Uint8Array(24);
    if (this.#readAsyncSourceCached(s, 0, 24, hdr)) {
      const poolEnd = Number(new DataView(hdr.buffer).getBigUint64(16, true));
      if (poolEnd > blockSize && poolEnd <= size) {
        const lastHdrBlk = Math.floor((poolEnd - 1) / blockSize);
        await this.#fetchAsyncSourceBlocks(s, 1, lastHdrBlk);
      }
    }
    const rangeUrl = options.url || '';
    this.#shareSource('image_source', rangeUrl, Number(size), options.etag, s.blocks);
    if (this.#exports.vmia_image_source(this.#string(name), BigInt(size)))
      throw new Error('vmia: no memory for the lazy image');
  }

  // Of the lazy image's blocks: how many it keeps now and at most, and how many were fetched so far, by
  // any worker. A count far above the blocks that are read says that the cache is too small.
  imageBlocks() {
    const blocks = this.#asyncImage?.blocks;
    return blocks ? {kept: blocks.size, most: blocks.slots, fetched: blocks.fetched, bytes: blocks.blockSize} : null;
  }

  #onImageRead(offset, length, dstPtr) {
    const len = length >>> 0;
    const dst = this.#bytes().subarray(dstPtr >>> 0, (dstPtr >>> 0) + len);
    if (this.#asyncImage) {
      const s = this.#asyncImage;
      const off = Number(offset);
      if (s.error) return -5;
      if (this.#readAsyncSourceCached(s, off, len, dst)) return 0;
      if ((this.#inMain || this.#inSave) && s.syncFallback) return s.syncFallback(offset, len, dst) | 0;
      const firstBlk = Math.floor(off / s.blockSize);
      const lastBlk = Math.floor((off + len - 1) / s.blockSize);
      s.suspends++;
      void this.#fetchAsyncSourceBlocks(s, firstBlk, lastBlk).catch(() => {});
      return -11; // -LINUX_EAGAIN -> per-thread kernel async I/O park
    }
    if (!this.#imageRead) return -5; // -EIO
    return this.#imageRead(offset, len, dst) | 0;
  }

  // Takes a live snapshot of the running guest process (call between slices, e.g. from stdout
  // callback or timer). Returns a Uint8Array of VMIASNAP bytes, or null on failure, with the reason
  // core gave in snapshotError (as `vmia snapshot` says it natively after "no snapshot: ").
  #onSnapshotEmit(ptr, length) {
    if (!this.#snapshotEmit) return -5;
    try {
      this.#snapshotEmit(this.#bytes().subarray(ptr >>> 0, (ptr >>> 0) + (length >>> 0)));
      return 0;
    } catch { return -5; }
  }

  // Streams a live multi-process session snapshot directly to `onChunk` without buffering
  // the assembled output inside wasm32 linear memory.
  snapshotStream(onChunk, {incremental = false} = {}) {
    return this.#saving(incremental, () => this.#stream(onChunk));
  }

  #stream(onChunk) {
    this.#snapshotError = '';
    if (!this.#exports.vmia_snapshot_stream) {
      this.#snapshotError = 'vmia_snapshot_stream not exported';
      return false;
    }
    this.#snapshotEmit = onChunk;
    let err = 0;
    try {
      err = this.#exports.vmia_snapshot_stream() | 0;
    } finally {
      this.#snapshotEmit = null;
    }
    if (err !== 0) {
      this.#snapshotError = this.#takeSnapshotError() || `snapshot failed (${err})`;
      return false;
    }
    return true;
  }

  // Streams each live process's VMIASNAP image one at a time directly to `onMemberChunk(idx, pid, chunk)`
  // with zero member-buffer accumulation in wasm32 linear memory. Returns the array of PIDs, or null on error.
  snapshotMembersStream(onMemberChunk) {
    this.#snapshotError = '';
    if (!this.#exports.vmia_snapshot_members_begin) {
      this.#snapshotError = 'vmia_snapshot_members_begin not exported';
      return null;
    }
    const n = this.#exports.vmia_snapshot_members_begin() | 0;
    if (n <= 0) {
      this.#snapshotError = this.#takeSnapshotError() || `snapshot begin failed (${n})`;
      return null;
    }
    const pids = [];
    for (let i = 0; i < n; i++) {
      const pid = this.#exports.vmia_snapshot_member_pid(i) >>> 0;
      pids.push(pid);
      this.#snapshotEmit = chunk => onMemberChunk(i, pid, chunk);
      let err = 0;
      try { err = this.#exports.vmia_snapshot_member_stream(i) | 0; }
      finally { this.#snapshotEmit = null; }
      if (err !== 0) {
        this.#snapshotError = this.#takeSnapshotError() || `member ${i} failed (${err})`;
        return null;
      }
    }
    return pids;
  }

  // `incremental`: what a lazy restore has not loaded yet is named in the snapshot by the address its source
  // was given with (snapshotSource's url), not copied into it: small, and good only while that source is there.
  snapshot({incremental = false} = {}) {
    return this.#saving(incremental, () => this.#take(bytes => bytes.slice()));
  }

  // Runs `save`, a snapshot. It cannot wait for the event loop, so what it copies of a source that is read
  // asynchronously, and is not here yet, is read at once where that can be done (syncFallback).
  #inSave = false;
  #saving(incremental, save) {
    this.#exports.vmia_snapshot_incremental?.(incremental ? 1 : 0);
    this.#inSave = true;
    try {
      return save();
    } finally {
      this.#inSave = false;
    }
  }

  // The same as a Blob (where there is one: a browser, Node 18 and later), made from the module's
  // memory a part at a time (`part` bytes): no copy of the whole snapshot is made in JavaScript, so
  // a large one needs its size once more in the Blob's store, not twice on the collector's heap.
  // Parts of a shared memory (vmia-mt.wasm) are copied one by one first: a Blob takes no view of
  // a SharedArrayBuffer.
  #snapParts = null;
  #snapBuf = null;
  #snapBufPos = 0;

  // What a save has made and has no place in the stream yet (core's SnapshotSpool), out of the module's memory, which
  // the guest may have filled.
  #snapKept = [];

  #onSnapshotKeep(ptr, size) {
    try {
      this.#snapKept.push(this.#bytes().slice(ptr, ptr + size));
      return 0;
    } catch {
      return -12; // -ENOMEM
    }
  }

  #onSnapshotKept(part, offset, ptr, size) {
    const bytes = this.#snapKept[part];
    if (!bytes || offset + size > bytes.length) return -5; // -EIO
    this.#bytes().set(bytes.subarray(offset, offset + size), ptr);
    return 0;
  }

  #onSnapshotWrite(srcPtr, length) {
    if (!this.#snapParts) return -5;
    const len = length >>> 0;
    if (!len) return 0;
    const ptr = srcPtr >>> 0;
    const mem = this.#bytes();
    let off = 0;
    while (off < len) {
      if (!this.#snapBuf) {
        this.#snapBuf = new Uint8Array(4 << 20);
        this.#snapBufPos = 0;
      }
      const space = this.#snapBuf.length - this.#snapBufPos;
      const take = Math.min(space, len - off);
      this.#snapBuf.set(mem.subarray(ptr + off, ptr + off + take), this.#snapBufPos);
      this.#snapBufPos += take;
      off += take;
      if (this.#snapBufPos === this.#snapBuf.length) {
        this.#snapParts.push(this.#snapBuf);
        this.#snapBuf = null;
        this.#snapBufPos = 0;
      }
    }
    return 0;
  }

  snapshotBlob(part = 4 << 20, {incremental = false} = {}) {
    return this.#saving(incremental, () => this.#blob(part));
  }

  #blob(part) {
    if (this.#exports.vmia_snapshot_take_stream) {
      this.#snapshotError = '';
      this.#snapParts = [];
      this.#snapBuf = null;
      this.#snapBufPos = 0;
      try {
        const rc = this.#exports.vmia_snapshot_take_stream();
        if (rc !== 0) {
          this.#snapshotError = this.#takeSnapshotError() || 'no snapshot was made';
          return null;
        }
        if (this.#snapBuf && this.#snapBufPos > 0) {
          this.#snapParts.push(this.#snapBuf.subarray(0, this.#snapBufPos));
        }
        const blob = new Blob(this.#snapParts, {type: 'application/octet-stream'});
        return blob.size > 0 ? blob : null;
      } finally {
        this.#snapParts = null;
        this.#snapBuf = null;
        this.#snapBufPos = 0;
      }
    }
    return this.#take(bytes => {
      const shared = typeof SharedArrayBuffer !== 'undefined' && bytes.buffer instanceof SharedArrayBuffer;
      const parts = [];
      for (let at = 0; at < bytes.length; at += part) {
        const view = bytes.subarray(at, Math.min(bytes.length, at + part));
        parts.push(shared ? view.slice() : view);
      }
      return new Blob(parts, {type: 'application/octet-stream'});
    });
  }

  // vmia_snapshot_take, its bytes handed to `keep` (which copies what it keeps) and then freed.
  #take(keep) {
    this.#snapshotError = '';
    const sizePtr = this.#alloc(4);
    if (!sizePtr) {
      this.#snapshotError = 'out of memory';
      return null;
    }
    const ptr = this.#exports.vmia_snapshot_take(sizePtr);
    const size = this.#view().getUint32(sizePtr, true);
    this.#exports.vmia_free(sizePtr);
    if (!ptr || !size) {
      this.#snapshotError = this.#takeSnapshotError() || 'no snapshot was made';
      return null;
    }
    try {
      return keep(this.#bytes().subarray(ptr >>> 0, (ptr >>> 0) + size));
    } finally {
      this.#exports.vmia_free(ptr);
    }
  }

  // Why the last snapshot() returned null: core's reason, or '' after one that was taken.
  get snapshotError() {
    return this.#snapshotError;
  }

  // Monotonic count of runnable CPU slices (increments when a guest thread uses a slice without parking).
  get activeSteps() {
    return this.#activeSteps;
  }

  // The memory of the native wasm programs that run now, each of which has its own beside the kernel's:
  // {bytes, limit}, summed over them; zeros while none runs. Linear memory never shrinks, so a program's
  // share of `bytes` is also its peak. `limit` is what a shared memory was linked with, else 4 GiB: a
  // module's own maximum cannot be read from outside.
  get programMemory() {
    let bytes = 0, limit = 0;
    for (const entry of this.#nativeWasm.values()) {
      bytes += entry.memory.buffer.byteLength;
      limit += entry.memoryLimit;
    }
    return {bytes, limit};
  }

  #takeSnapshotError() {
    if (!this.#exports.vmia_snapshot_error) return '';
    const capacity = 512, at = this.#alloc(capacity);
    if (!at) return '';
    const length = this.#exports.vmia_snapshot_error(at, capacity);
    const text = new TextDecoder().decode(this.#bytes().slice(at, at + length));
    this.#exports.vmia_free(at);
    return text;
  }

  // The root file system image `name`: `vmia run NAME ...` runs in it.
  image(name, bytes) {
    const at = this.#copyIn(bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes));
    this.#registerPack(name, at, bytes.byteLength ?? bytes.length);
  }

  // The same, of `size` bytes that come as `chunks` (an async iterable of Uint8Array: a download's
  // body as it comes), each written into the module's memory as it comes: no copy of the image is
  // made or left in JavaScript, where one would wait for the collector long after (refactor/
  // 34-wasm.md, section 4.0). `progress(done)`, when given, hears of each chunk.
  async imageFrom(name, chunks, size, progress) {
    const at = this.#alloc(size);
    if (!at) throw new Error('vmia: no memory for the image');
    let done = 0;
    try {
      for await (const chunk of chunks) {
        if (done + chunk.length > size) throw new Error(`vmia: image ${name} is longer than ${size} bytes`);
        this.#bytes().set(chunk, at + done);
        done += chunk.length;
        progress?.(done);
      }
      if (done !== size) throw new Error(`vmia: image ${name} ended after ${done} of ${size} bytes`);
    } catch (error) {
      this.#exports.vmia_free(at);
      throw error;
    }
    this.#registerPack(name, at, size);
  }

  #registerPack(name, at, size) {
    if (this.#exports.vmia_image(this.#string(name), at, size)) throw new Error('vmia: no memory for the image');
    this.#packs.set(name, {at, size});
  }

  // Node can hash the mounted pack synchronously without copying it. Web Crypto is asynchronous:
  // prepare only for a snapshot/restore, never during ordinary startup or for a range-backed root.
  // `options.blob`: the snapshot as snapshotBlob gives it.
  async snapshotAsync(name, options = {}) {
    if (this.#nativeWasm.size > 0) {
      const snap = await this.snapshotNativeWasm({exit: Boolean(options.stop)});
      return options.blob ? new Blob([snap]) : snap;
    }
    while (this.#capture) await this.#capture;
    this.#capture = (async () => {
      await this.#prepareImageDigest(name);
      if (this.#output.gl?.prepareSnapshot) await this.#output.gl.prepareSnapshot();
    })();
    try {
      await this.#capture;
      return options.blob ? this.snapshotBlob() : this.snapshot();
    } finally {
      this.#capture = null;
    }
  }

  async #prepareImageDigest(name) {
    const pack = this.#packs.get(name);
    if (!pack || pack.digest || globalThis.process?.getBuiltinModule || !globalThis.crypto?.subtle) return;
    try {
      // Web Crypto does not accept a SharedArrayBuffer.
      const bytes = this.#bytes().subarray(pack.at, pack.at + pack.size);
      const result = await crypto.subtle.digest('SHA-256', this.#memory ? bytes.slice() : bytes);
      pack.digest = new Uint8Array(result);
    } catch { /* imagefs computes the same digest if the host cannot. */ }
  }

  #imageSha256(at, size, out) {
    // Only resident packs are immutable. Temporary code-window buffers
    // can be recycled at the same address with different contents.
    let pack;
    for (const candidate of this.#packs.values()) {
      if (candidate.at === at && candidate.size === size) {
        pack = candidate;
        break;
      }
    }
    let digest = pack?.digest;
    if (!digest) {
      try {
        const crypto = globalThis.process?.getBuiltinModule?.('node:crypto');
        if (!crypto) return 0;
        digest = crypto.createHash('sha256').update(this.#bytes().subarray(at, at + size)).digest();
        if (pack) pack.digest = digest;
      } catch { return 0; }
    }
    this.#bytes().set(digest, out);
    return 1;
  }

  // An image of modules made ahead of time (`index`, its bytes: vmia-aot-build --target wasm32, or
  // aotBuild's) and `load(name)`, which gives the module of that name (the hex SHA-256 of its bytes)
  // when a block of it is about to run: its bytes (a Uint8Array), a WebAssembly.Module, or a promise
  // of either. Before run or while it runs: a block in an image handed over later runs as its code
  // from then on. The image's number (for retire and aotModules), or -1 when the module does not take
  // it (made by another build: it says why on stderr, and interprets).
  aot(index, load) {
    const bytes = index instanceof Uint8Array ? index : new Uint8Array(index);
    const number = this.#exports.vmia_aot_index(this.#copyIn(bytes), bytes.length);
    if (number >= 0) this.#aotLoaders[number] = load;
    return number;
  }

  // Image `number` is replaced by one that has all of its blocks (aotBuild's of more of a region):
  // nothing more is looked up in it.
  retire(number) {
    this.#exports.vmia_aot_retire(number);
    delete this.#aotLoaders[number];
  }

  // The modules of image `number`: [{name, functions}], to fetch them before they are asked for.
  aotModules(number) {
    const at = this.#alloc(32), modules = [];
    for (let m = 0; ; ++m) {
      const functions = this.#exports.vmia_aot_module(number, m, at);
      if (functions < 0n) break;
      modules.push({name: hex(this.#bytes().subarray(at, at + 32)), functions: Number(functions)});
    }
    this.#exports.vmia_free(at);
    return modules;
  }

  // The digest of this build's translator, hex: what every image it takes was made by, and what an
  // embedder keys the images and modules it keeps by (with their content's digests).
  translator() {
    const at = this.#alloc(32);
    this.#exports.vmia_aot_translator(at);
    const digest = hex(this.#bytes().subarray(at, at + 32));
    this.#exports.vmia_free(at);
    return digest;
  }

  // `aot` is scheduling fuel charged to compiled code. A spin loop can spend many
  // units per iteration. `interpreted` counts interpreter blocks, `modules` counts
  // loaded modules, and `recorded` counts blocks in the profile.
  aotCounts() {
    const at = this.#alloc(32);
    this.#exports.vmia_aot_counts(at);
    const view = this.#view();
    const counts = {aot: view.getBigUint64(at, true), interpreted: view.getBigUint64(at + 8, true),
      modules: view.getBigUint64(at + 16, true), recorded: view.getBigUint64(at + 24, true)};
    this.#exports.vmia_free(at);
    const out = Object.fromEntries(Object.entries(counts).map(([k, v]) => [k, Number(v)]));
    if (this.#exports.vmia_aot_cross_jumps) out.crossJumps = Number(this.#exports.vmia_aot_cross_jumps());
    return out;
  }

  aotHotReset() {
    this.#exports.vmia_aot_hot_reset?.();
  }

  // Records, from now on, the blocks that run and no image has (as `run --debug aot-profile`): for
  // aotProfile, and for aotPending. With `hot`, only those the live JIT chose to make code of (as
  // `run --debug aot-profile-hot`). The live JIT runs either way.
  aotRecord({hot = false} = {}) {
    this.#exports.vmia_aot_record(+hot);
  }

  // The profile of the blocks the interpreter ran that no image had (aotRecord, or `run --debug
  // aot-profile ...`), as text: vmia-aot-build's input.
  aotProfile() {
    const size = this.#exports.vmia_aot_profile(0, 0);
    const at = this.#alloc(size + 1);
    this.#exports.vmia_aot_profile(at, size + 1);
    const text = new TextDecoder().decode(this.#bytes().slice(at, at + size));
    this.#exports.vmia_free(at);
    return text;
  }

  // Keeps a region's bytes cached in this translator instance's Wasm linear memory (LRU up to
  // 128 MiB) so repeated Tier-1 / Tier-2 builds of the same DLL copy 0 bytes across JS/Wasm.
  #regionPtr(region, bytes) {
    if (region) {
      const hit = this.#regionCache.get(region);
      if (hit) {
        // Refresh LRU order.
        this.#regionCache.delete(region);
        this.#regionCache.set(region, hit);
        return hit;
      }
    }
    if (!bytes) throw new Error(`vmia: missing bytes for uncached region ${region ?? ''}`);
    const ptr = this.#copyIn(bytes);
    const entry = {ptr, size: bytes.length, cached: Boolean(region)};
    if (region) {
      const MAX_CACHE = 128 * 1024 * 1024;
      while (this.#regionCacheBytes + bytes.length > MAX_CACHE && this.#regionCache.size > 0) {
        const [oldKey, oldVal] = this.#regionCache.entries().next().value;
        this.#regionCache.delete(oldKey);
        this.#regionCacheBytes -= oldVal.size;
        this.#exports.vmia_free(oldVal.ptr);
      }
      this.#regionCache.set(region, entry);
      this.#regionCacheBytes += bytes.length;
    }
    return entry;
  }

  // Regions currently held in this translator instance's linear memory cache.
  cachedRegions() { return [...this.#regionCache.keys()]; }

  // What to have translated next (refactor/39-aot.md, section 10): the region with the most blocks
  // recorded since the last call, if it has `atLeast` of them, as {region, profile, bytes, cpu}:
  // the profile's line that names the region (a key for it), the profile of those blocks, the
  // region's bytes as the guest maps them (null when already in `knownRegions`), and the CPU
  // baseline: aotBuild's request. null when none.
  aotPending(atLeast = 1, knownRegions = null) {
    const out = this.#alloc(24);
    try {
      if (!this.#exports.vmia_aot_pending(out, atLeast)) return null;
      const view = this.#view();
      const word = i => view.getUint32(out + 4 * i, true);
      const memory = this.#bytes();
      const profile = new TextDecoder().decode(memory.slice(word(0), word(0) + word(1)));
      this.#exports.vmia_free(word(0));
      const region = profile.split('\n').find(line => line.startsWith('region '));
      let bytes = null;
      if (!knownRegions || !region || !knownRegions.has(region)) {
        bytes = new Uint8Array(word(4));
        bytes.set(memory.subarray(word(2), word(2) + Math.min(word(3), word(4))));
        if (knownRegions && region) knownRegions.add(region);
      }
      const cpuEnd = memory.indexOf(0, word(5));
      const cpu = new TextDecoder().decode(memory.slice(word(5), cpuEnd));
      const owner = this.#exports.vmia_aot_pending_owner ? Number(this.#exports.vmia_aot_pending_owner()) : 0;
      return {region, profile, bytes, cpu, owner};
    } finally {
      this.#exports.vmia_free(out);
    }
  }

  // Translates in this module, with the translator vmia-aot-build has, `request.profile` (text, of
  // one region: aotPending's, several joined) of the region whose bytes are `request.bytes` (or
  // already cached by `request.region`), for `request.cpu`: {index, modules, units, translated, refused}.
  aotBuild(request) {
    const text = new TextEncoder().encode(request.profile);
    const profile = this.#copyIn(text);
    const reg = this.#regionPtr(request.region, request.bytes);
    const cpu = request.cpu ? this.#string(request.cpu) : 0;
    const built = this.#exports.vmia_aot_build(profile, text.length, reg.ptr, reg.size, cpu) >>> 0;
    this.#exports.vmia_free(profile);
    if (!reg.cached) this.#exports.vmia_free(reg.ptr);
    if (cpu) this.#exports.vmia_free(cpu);
    if (!built) throw new Error('vmia: no memory for the translation');
    const view = this.#view(), memory = this.#bytes();
    const word = i => view.getUint32(built + 4 * i, true);
    try {
      if (word(7)) throw new Error(`vmia: ${new TextDecoder().decode(memory.slice(word(7), memory.indexOf(0, word(7))))}`);
      const modules = [];
      for (let m = 0; m < word(2); ++m) {
        const at = word(3) + 40 * m;
        const start = view.getUint32(at + 32, true), size = view.getUint32(at + 36, true);
        modules.push({name: hex(memory.subarray(at, at + 32)), bytes: memory.slice(start, start + size)});
      }
      return {index: memory.slice(word(0), word(0) + word(1)), modules, units: word(4), translated: word(5),
        refused: word(6)};
    } finally {
      this.#exports.vmia_aot_build_free(built);
    }
  }

  aotActiveProcess() {
    return this.#exports.vmia_aot_active_process ? Number(this.#exports.vmia_aot_active_process()) : 0;
  }

  // Exports immutable read-only data regions (.rodata / RELRO .got / PE .rdata) adjacent to
  // executable AOT mappings of the active process for cross-segment constant folding.
  aotRoRegions() {
    if (!this.#exports.vmia_aot_ro_regions) return [];
    const list = this.#exports.vmia_aot_ro_regions() >>> 0;
    if (!list) return [];
    const view = this.#view(), memory = this.#bytes();
    try {
      const count = view.getUint32(list, true);
      const itemSize = view.getUint32(list + 4, true);
      const keySize = view.getUint32(list + 8, true);
      const items = view.getUint32(list + 12, true);
      const out = [];
      for (let i = 0; i < count; ++i) {
        const at = items + i * itemSize;
        const key = memory.slice(at, at + keySize);
        const bytesPtr = view.getUint32(at + keySize, true);
        const size = view.getUint32(at + keySize + 4, true);
        out.push({key, bytes: memory.slice(bytesPtr, bytesPtr + size)});
      }
      return out;
    } finally {
      this.#exports.vmia_aot_ro_regions_free(list);
    }
  }

  // Translates multiple region requests (from aotPending()) together into Multi-Region Super-Modules
  // so hot cross-library calls (e.g. app <-> libc / DLLs) stay inside one Wasm module.
  aotHotProfile(owner = 0) {
    if (!this.#exports.vmia_aot_hot_profile) return '';
    const p = this.#exports.vmia_aot_hot_profile(BigInt(owner ?? 0)) >>> 0;
    if (!p) return '';
    try {
      const m = this.#bytes();
      const end = m.indexOf(0, p);
      return new TextDecoder().decode(m.slice(p, end >= 0 ? end : p));
    } finally {
      this.#exports.vmia_free(p);
    }
  }

  // Optional `roRegions` (from aotRoRegions()) enables folding .rodata / RELRO .got / PE .rdata loads.
  aotBuildMulti(requests, roRegions = [], hotProfile = '') {
    if (!requests || !requests.length) throw new Error('vmia: empty multi-region build request');
    if (requests.length === 1 && (!roRegions || !roRegions.length)) return this.aotBuild(requests[0]);
    const joined = requests.map(r => r.profile).join('') + (hotProfile || '');
    const text = new TextEncoder().encode(joined);
    const profile = this.#copyIn(text);
    const ptrs = this.#alloc(4 * requests.length);
    const sizes = this.#alloc(4 * requests.length);
    const copied = [];
    for (let i = 0; i < requests.length; ++i) {
      const reg = this.#regionPtr(requests[i].region, requests[i].bytes);
      if (!reg.cached) copied.push(reg.ptr);
      this.#view().setUint32(ptrs + 4 * i, reg.ptr, true);
      this.#view().setUint32(sizes + 4 * i, reg.size, true);
    }
    const cpu = requests[0].cpu ? this.#string(requests[0].cpu) : 0;
    let built = 0;
    if (roRegions && roRegions.length && this.#exports.vmia_aot_build_super) {
      const keySize = roRegions[0].key.length;
      const roKeys = this.#alloc(keySize * roRegions.length);
      const roPtrs = this.#alloc(4 * roRegions.length);
      const roCopied = [];
      for (let i = 0; i < roRegions.length; ++i) {
        this.#bytes().set(roRegions[i].key, roKeys + i * keySize);
        const p = this.#copyIn(roRegions[i].bytes);
        roCopied.push(p);
        this.#view().setUint32(roPtrs + 4 * i, p, true);
      }
      built = this.#exports.vmia_aot_build_super(
        profile, text.length, ptrs, sizes, requests.length, roKeys, roPtrs, roRegions.length, cpu) >>> 0;
      this.#exports.vmia_free(roKeys);
      this.#exports.vmia_free(roPtrs);
      for (const p of roCopied) this.#exports.vmia_free(p);
    } else {
      built = this.#exports.vmia_aot_build_multi(profile, text.length, ptrs, sizes, requests.length, cpu) >>> 0;
    }
    this.#exports.vmia_free(profile);
    this.#exports.vmia_free(ptrs);
    this.#exports.vmia_free(sizes);
    for (const p of copied) this.#exports.vmia_free(p);
    if (cpu) this.#exports.vmia_free(cpu);
    if (!built) throw new Error('vmia: no memory for the translation');
    const view = this.#view(), memory = this.#bytes();
    const word = i => view.getUint32(built + 4 * i, true);
    try {
      if (word(7)) throw new Error(`vmia: ${new TextDecoder().decode(memory.slice(word(7), memory.indexOf(0, word(7))))}`);
      const modules = [];
      for (let m = 0; m < word(2); ++m) {
        const at = word(3) + 40 * m;
        const start = view.getUint32(at + 32, true), size = view.getUint32(at + 36, true);
        modules.push({name: hex(memory.subarray(at, at + 32)), bytes: memory.slice(start, start + size)});
      }
      return {index: memory.slice(word(0), word(0) + word(1)), modules, units: word(4), translated: word(5),
        refused: word(6)};
    } finally {
      this.#exports.vmia_aot_build_free(built);
    }
  }

  #paths;
  #profile;

  // No executable data is retained. The PCs only select candidates in newly lifted IR.
  jitEdgeProfile() { return this.#profile; }

  // Take the most valuable observed successor per source. Module ordinals
  // are local to training and must never serve as identities during replay.
  jitHotEdges(limit = 10) {
    if (!Number.isSafeInteger(limit) || limit < 1) throw new RangeError('invalid module count');
    const best = new Map();
    for (const m of this.#profile?.modules?.slice(0, limit) ?? []) {
      for (const e of m.edges) {
        const prev = best.get(e.from);
        if (!prev || e.hits * e.slots > prev.hits * prev.slots) best.set(e.from, e);
      }
    }
    return [...best.values()].sort((a, b) => b.hits * b.slots - a.hits * a.slots).slice(0, 128);
  }

  #startPaths() {
    const p = this.#paths;
    if (!p) return;
    const capacity = p.training ? 16384 : 0;
    const bytes = 32 * (capacity || p.pairs.length);
    p.ptr = this.#alloc(bytes);
    if (!p.ptr) throw new Error('cannot allocate JIT edge buffer');
    this.#bytes().fill(0, p.ptr, p.ptr + bytes);
    const view = this.#view();
    p.pairs.forEach(([from, to], i) => {
      view.setBigUint64(p.ptr + 32 * i, from, true);
      view.setBigUint64(p.ptr + 32 * i + 8, to, true);
    });
    this.#exports.vmia_jit_paths(p.ptr, p.pairs.length, capacity);
  }

  #finishPaths() {
    const p = this.#paths;
    if (!p) return;
    const stats = this.#exports.vmia_jit_path_stats;
    this.#profile = {batches: stats(1), specialized: stats(2), promoted: stats(3)};
    if (!p.training) {
      const view = this.#view();
      this.#profile.matched = p.pairs.map((_, i) => view.getUint32(p.ptr + 32 * i + 28, true));
      return;
    }
    const view = this.#view(), modules = new Map(), count = stats(0);
    for (let i = 0; i < count; ++i) {
      const at = p.ptr + 32 * i;
      const hits = Number(view.getBigUint64(at + 16, true));
      if (!hits) continue;
      const batch = view.getUint32(at + 24, true), slots = view.getUint32(at + 28, true);
      const from = '0x' + view.getBigUint64(at, true).toString(16);
      const to = '0x' + view.getBigUint64(at + 8, true).toString(16);
      if (!modules.has(batch)) modules.set(batch, {batch, weight: 0, edges: []});
      const m = modules.get(batch);
      m.weight += hits * slots;
      m.edges.push({from, to, hits, slots});
    }
    const ranked = [...modules.values()].sort((a, b) => b.weight - a.weight);
    for (const m of ranked) m.edges.sort((a, b) => b.hits * b.slots - a.hits * a.slots);
    Object.assign(this.#profile, {modules: ranked, full: count === 16384});
  }

  #jitCache;
  #jitRecording;
  #jitRecordedBytes = 0;
  #jitRunCompiled;
  #jitBinding;
  #jitStats;
  #jitWatch = 0;
  #jitCandidates;
  #jitDeferred = false;

  // Bytes count original Wasm encodings plus validation metadata, not engine RSS.
  jitCacheStats() { return this.#jitStats ? {...this.#jitStats} : null; }

  // Snapshots all recorded Live JIT entries into `output.jitCache` so long-running
  // interactive guests can persist the cache via `jitCache.seal()` without exiting.
  flushJitCache() {
    const cache = this.#jitCache;
    if (!cache || !this.#jitRecording || !this.#jitRecording.length) return 0;
    cache.entries = this.#jitRecording.slice();
    return cache.entries.length;
  }

  #startJitCache() {
    const cache = this.#jitCache;
    if (!cache || this.#asyncSnapshot) return;
    const stats = this.#jitStats = {
      recorded: 0, skipped: 0, reused: 0, rejected: 0, blocks: 0, bytes: 0,
      l1Hits: 0, l2Hits: 0, hotModules: 0, hotBytes: 0, hotBudget: 0, repeatBytes: 0,
      queued: 0, requested: 0, pendingBytes: 0,
    };
    this.#jitRunCompiled = new WeakMap();
    if (cache.maxHotBytes && cache.maxHotModules && cache.maxBytes) {
      this.#jitWatch = this.#exports.vmia_jit_watch?.(jitSlots) >>> 0;
      if (this.#jitWatch) this.#jitCandidates = [];
    }
    if (!cache.entries) {
      this.#jitRecording = [];
      this.#jitRecordedBytes = 0;
      return;
    }
    if (cache.incremental) {
      this.#jitRecording = cache.entries.slice();
      this.#jitRecordedBytes = this.#jitRecording.reduce((n, e) => n + e.size, 0);
    } else {
      this.#jitRecording = undefined;
      this.#jitRecordedBytes = 0;
    }
    if (cache.onDemand && this.#exports.vmia_jit_plan) {
      const functions = cache.entries.reduce((n, e) => n + (e.compiled ? 0 : e.functions), 0);
      this.#jitDeferred = !!this.#exports.vmia_jit_plan(functions, cache.entries.length);
    }
    for (const [i, entry] of cache.entries.entries()) {
      this.#loadJit(entry, this.#jitDeferred && !entry.compiled ? i + 1 : 0);
    }
  }

  #loadJit(entry, defer) {
    const stats = this.#jitStats;
    const ptr = this.#alloc(entry.receipt.length);
    if (!ptr) {
      ++stats.rejected;
      return 0;
    }
    try {
      this.#bytes().set(entry.receipt, ptr);
      if (defer && this.#exports.vmia_jit_queue(ptr, entry.receipt.length, entry.functions, defer)) {
        ++stats.queued;
        stats.pendingBytes += entry.encoded.length;
        return 0;
      }
      this.#jitBinding = entry;
      if (!this.#exports.vmia_jit_replay(ptr, entry.receipt.length, entry.functions, entry.encoded.length)) {
        ++stats.rejected;
        return 0;
      }
      ++stats.reused;
      if (entry.compiled) ++stats.l1Hits;
      else ++stats.l2Hits;
      stats.blocks += entry.functions;
      stats.bytes += entry.size;
      return 1;
    } finally {
      this.#jitBinding = undefined;
      this.#exports.vmia_free(ptr);
    }
  }

  // The first run has no evidence of reuse. Grow only for entries seen in
  // consecutive runs, including L2 hits that would benefit from promotion.
  // History lives with the cache, never in the serialized replay receipts.
  #finishJitCache() {
    const cache = this.#jitCache;
    if (!cache || !this.#jitStats) return;
    if (this.#jitRecording) {
      if ((!cache.entries || cache.incremental) && this.#jitRecording.length) {
        cache.entries = this.#jitRecording.slice();
      } else if (!cache.entries) {
        return;
      }
    }
    if (!this.#jitCandidates || !cache.entries) return;
    const stats = this.#jitStats;
    const hits = new Uint32Array(this.#bytes().buffer, this.#jitWatch >>> 0, jitSlots);
    for (const c of this.#jitCandidates) {
      let count = 0, active = 0;
      const end = Math.min(c.base + c.entry.functions, hits.length);
      for (let i = c.base; i < end; ++i) {
        count += hits[i];
        if (hits[i]) ++active;
      }
      const bytes = c.entry.encoded.length;
      const repeated = count && c.entry.active;
      if (repeated) stats.repeatBytes += bytes;
      // Baseline compilation is lazy. Reward breadth of execution as well
      // as hot loops, discounting large modules touched at very few entries.
      const coverage = active / c.entry.functions;
      c.score = Math.log2(1 + count) * Math.sqrt(bytes * coverage) * (repeated ? 2 : 1);
    }
    stats.hotBudget = Math.min(cache.maxHotBytes, 6 * 1024 * 1024 + Math.floor(stats.repeatBytes / 2));
    this.#jitCandidates.sort((a, b) => b.score - a.score);
    for (const entry of cache.entries) {
      entry.compiled = undefined;
      entry.active = false;
    }
    for (const {entry, compiled, score} of this.#jitCandidates) {
      if (!score) break;
      entry.active = true;
      if (stats.hotModules >= cache.maxHotModules || stats.hotBytes + entry.encoded.length > stats.hotBudget) continue;
      entry.compiled = compiled;
      stats.hotBytes += entry.encoded.length;
      ++stats.hotModules;
    }
  }

  #recordJit(encoded, functions) {
    const length = encoded.length;
    const stats = this.#jitStats;
    const left = this.#jitCache.maxBytes - this.#jitRecordedBytes;
    const ptr = length <= left && this.#jitRecording.length < jitMaxEntries ? this.#exports.vmia_jit_record(functions) >>> 0 : 0;
    if (!ptr) {
      ++stats.skipped;
      return;
    }
    try {
      const end = ptr + this.#view().getUint32(ptr, true);
      const size = length + end - ptr;
      if (size > left) {
        ++stats.skipped;
        return;
      }
      const receipt = this.#bytes().slice(ptr, end);
      const entry = {encoded, receipt, functions, size};
      this.#jitRecording.push(entry);
      this.#jitRecordedBytes += size;
      ++stats.recorded;
      stats.blocks += functions;
      stats.bytes += size;
      return entry;
    } finally {
      this.#exports.vmia_free(ptr);
    }
  }

  // Direct in-worker JIT: compiles a Wasm module emitted by arch/ir/wasm.c into #table and
  // returns its base table slot (or 0 if compilation/instantiation fails).
  #aotJit(ptr, len, functions) {
    // A dispatcher miss asks for a one-based module id, never guest bytes.
    // Replay verifies the full receipt before calling back for a table slot.
    if (!ptr && !functions && len && this.#jitDeferred && !this.#jitBinding) {
      const entry = this.#jitCache.entries[len - 1];
      if (!entry) return 0;
      ++this.#jitStats.requested;
      this.#jitStats.pendingBytes -= entry.encoded.length;
      return this.#loadJit(entry, 0);
    }
    // A zero-length import is a synchronous request from vmia_jit_replay.
    const binding = this.#jitBinding;
    if (!functions || (binding ? len || ptr || binding.functions !== functions : !len)) return 0;
    const imports = base => ({vmia: {
      memory: this.#memory ?? this.#exports.memory, table: this.#table,
      base: new WebAssembly.Global({value: 'i32', mutable: false}, base),
      helper: this.#exports.vmia_aot_helper, op: this.#exports.vmia_aot_op, access: this.#exports.vmia_aot_access,
      tail: this.#jitGate.tail, jump: this.#jitGate.jump,
    }});
    let base = 0;
    try {
      const encoded = binding?.encoded ?? this.#bytes().slice(ptr >>> 0, (ptr >>> 0) + (len >>> 0));
      const compiled = binding?.compiled ?? binding?.precompiled ?? this.#jitRunCompiled?.get(binding) ?? new WebAssembly.Module(encoded);
      if (binding && !binding.compiled && this.#jitRunCompiled) this.#jitRunCompiled.set(binding, compiled);
      base = this.#tablePlace(functions);
      const own = new WebAssembly.Instance(compiled, imports(base)).exports.t;
      // A detached module's blocks into the table; one that imports the table put them there.
      if (own) {
        if (own.length !== functions) throw new RangeError('module of another size');
        for (let i = 0; i < functions; ++i) this.#table.set(base + i, own.get(i));
      }
      if (this.#workers.length > 0) {
        if (!this.#jitBroadcastQueue.length) {
          const gen = ++this.#jitBroadcastGen;
          if (this.#exports.vmia_mt_jit_gen) this.#exports.vmia_mt_jit_gen(gen);
        }
        this.#jitBroadcastQueue.push({compiled, base, functions});
        if (this.#jitBroadcastQueue.length >= 32) this.#flushJitBroadcast();
      }
      const entry = !binding && this.#jitRecording ? this.#recordJit(encoded, functions) : binding;
      if (entry && this.#jitCandidates) this.#jitCandidates.push({entry, compiled, base});
      return base;
    } catch {
      if (base) this.#tableRelease(base, functions);
      return 0;
    }
  }

  // Where `functions` slots of the table for a module are: the first run let go of that is
  // long enough, else the table's end.
  #tablePlace(functions) {
    const free = this.#tableFree;
    for (let i = 0; i < free.length; ++i) {
      const run = free[i];
      if (run[1] < functions) continue;
      const base = run[0];
      if (run[1] === functions) free.splice(i, 1);
      else run[0] += functions, run[1] -= functions;
      return base;
    }
    return this.#table.grow(functions);
  }

  // A message to every helper, which one that sleeps wakes to read (turns.mjs, block).
  #tellHelpers(message) {
    for (const w of this.#workers) w.postMessage(message);
    this.#wakeWord?.nudge();
  }

  #flushJitBroadcast() {
    if (!this.#jitBroadcastQueue.length || !this.#workers.length) return;
    const items = this.#jitBroadcastQueue;
    this.#jitBroadcastQueue = [];
    const gen = this.#jitBroadcastGen;
    this.#tellHelpers({type: 'jit_batch', items, gen});
  }

  // The import "aot_jit_free": the live JIT let go of a module, or a retired image's went
  // (39-aot.md sections 10.14 and 10.18). Nothing
  // calls its slots again; the table no longer holds its functions, so its instance can go.
  #tableRelease(base, functions) {
    if (!base || !functions || base + functions > this.#table.length) return;
    this.#flushJitBroadcast();
    for (let i = 0; i < functions; ++i) this.#table.set(base + i, null);
    if (this.#workers.length > 0) {
      this.#tellHelpers({type: 'jit_free', base, functions});
    }
    if (this.#jitCandidates) this.#jitCandidates = this.#jitCandidates.filter(c => c.base !== base);
    const free = this.#tableFree;
    let at = 0;
    while (at < free.length && free[at][0] < base) ++at;
    free.splice(at, 0, [base, functions]);
    if (at + 1 < free.length && base + functions === free[at + 1][0]) {
      free[at][1] += free[at + 1][1];
      free.splice(at + 1, 1);
    }
    if (at > 0 && free[at - 1][0] + free[at - 1][1] === base) {
      free[at - 1][1] += free[at][1];
      free.splice(at, 1);
    }
  }

  // The import "aot_load": module `number` of image `image`, whose name is the SHA-256 at `sha256`,
  #flushAotBatch() {
    if (this.#aotBatchTimer) {
      clearTimeout(this.#aotBatchTimer);
      this.#aotBatchTimer = null;
    }
    if (!this.#aotBatch.length) return;
    const batch = this.#aotBatch;
    this.#aotBatch = [];
    if (!this.#workers.length) {
      for (const it of batch) it.resolve(it.base);
      return;
    }
    const batchId = this.#aotBatchSeq++;
    const items = batch.map(({number, compiled, base, functions}) => ({number, compiled, base, functions}));
    this.#workerAotAcks.set(`b:${batchId}`, {
      remaining: this.#workers.length,
      resolve: () => {
        for (const it of batch) it.resolve(it.base);
      },
    });
    this.#tellHelpers({type: 'aot_batch', batchId, items});
    this.#exports.vmia_mt_request_sync?.();
  }

  // of `functions` blocks, into the blocks' table. Where its first block went, or 0 when it comes
  // later (vmia_aot_ready), or -1.
  #aotLoad(number, sha256, functions, image) {
    const load = this.#aotLoaders[image];
    if (!load) return -1;
    const name = hex(this.#bytes().subarray(sha256 >>> 0, (sha256 >>> 0) + 32));
    const imports = base => ({vmia: {
      memory: this.#memory ?? this.#exports.memory, table: this.#table,
      base: new WebAssembly.Global({value: 'i32', mutable: false}, base),
      helper: this.#exports.vmia_aot_helper, op: this.#exports.vmia_aot_op, access: this.#exports.vmia_aot_access,
    }});
    // Instantiated at once where that is allowed (not on a page's main thread, for a large module).
    const told = state => this.#output.aotModule?.(name, functions, state);
    const broadcastMt = (compiled, base) => {
      if (!this.#workers.length) return base;
      return new Promise(resolve => {
        this.#aotBatch.push({number, compiled, base, functions, resolve});
        if (this.#aotBatch.length >= 8) {
          this.#flushAotBatch();
        } else if (!this.#aotBatchTimer) {
          this.#aotBatchTimer = setTimeout(() => this.#flushAotBatch(), 8);
        }
      });
    };
    const place = compiled => {
      const base = this.#tablePlace(functions);
      try {
        told('instantiating');
        new WebAssembly.Instance(compiled, imports(base));
        told('instantiated');
        return broadcastMt(compiled, base);
      } catch (error) {
        if (!(error instanceof RangeError)) {
          this.#tableRelease(base, functions);
          throw error;
        }
        return WebAssembly.instantiate(compiled, imports(base))
          .then(() => (told('instantiated'), broadcastMt(compiled, base)), later => {
            this.#tableRelease(base, functions);
            throw later;
          });
      }
    };
    const ready = base => this.#exports.vmia_aot_ready(number, base);
    const later = got => Promise.resolve(got)
      .then(got => got instanceof WebAssembly.Module ? got : WebAssembly.compile(got))
      .then(place)
      .then(ready, () => ready(0));
    try {
      const got = load(name);
      // Compile large modules (> 64 KiB, e.g. big Tier-1 and Tier-2 Super-Modules) asynchronously
      // on V8/JSC background compiler threads so the main execution loop never stalls.
      // Under MT (helper workers > 0), also broadcast the compiled WebAssembly.Module to every
      // worker before marking the module ready.
      if (!this.#workers.length &&
          (got instanceof WebAssembly.Module || (got instanceof Uint8Array && got.byteLength <= 65536))) {
        try {
          const base = place(got instanceof WebAssembly.Module ? got : new WebAssembly.Module(got));
          if (typeof base === 'number') return base;
          base.then(ready, () => ready(0));
          return 0;
        } catch (error) {
          if (!(error instanceof RangeError)) return -1; // compiling at once is not allowed here
        }
      }
      later(got);
      return 0;
    } catch {
      return -1;
    }
  }

  // The imports display/display_wasm.c calls: the windows of the guest's compositor.
  #displayImports() {
    const text = (at, length) => new TextDecoder().decode(this.#bytes().slice(at >>> 0, (at >>> 0) + length));
    const to = (method, ...args) => this.#output.display?.[method]?.(...args);
    const requests = ['', 'move', 'resize', 'minimize', 'maximize', 'fullscreen'];
    return {
      display_create: (id, width, height, title, length, flags, parent, x, y, minWidth, minHeight, maxWidth, maxHeight) =>
        to('create', {id, width, height, title: text(title, length), decorated: !(flags & 1), parent, x, y,
                      limits: {minWidth, minHeight, maxWidth, maxHeight}}) ? 0 : 1,
      display_destroy: id => to('destroy', id),
      display_title: (id, title, length) => to('title', id, text(title, length)),
      display_resize: (id, width, height) => to('resize', id, width, height),
      display_move: (id, x, y) => to('move', id, x, y),
      display_request: (id, what, argument) => to('request', id, requests[what] ?? '', argument),
      display_clipboard: (at, length) => to('clipboard', text(at, length)),
      display_clipboard_png: (at, length) => to('clipboardPng', this.#bytes().slice(at >>> 0, (at >>> 0) + (length >>> 0))),
      display_idle_inhibit: active => to('idleInhibit', active !== 0),
      display_ime_cursor: (id, x, y, w, h) => to('imeCursor', id, {x, y, width: w, height: h}),
      display_cursor_shape: (id, shape) => to('cursorShape', id, shape >>> 0),
      display_pointer_lock: (id, locked) => to('pointerLock', id, locked !== 0),
      display_policy: (id, minW, minH, maxW, maxH) => to('policy', id, {minWidth: minW, minHeight: minH, maxWidth: maxW, maxHeight: maxH}),
      display_webview_cmd: (at, length) => to('webviewCmd', text(at, length)),
      display_present: (id, pixels, width, height, stride, scale, alpha, dx = 0, dy = 0, dw = width, dh = height) => {
        const partial = dw > 0 && dh > 0 && (dx > 0 || dy > 0 || dw < width || dh < height);
        return to('present', id,
          new Uint8Array((this.#memory ?? this.#exports.memory).buffer, pixels >>> 0, stride * (height - 1) + width * 4),
          {width, height, stride, scale, alpha: alpha !== 0, damage: partial ? {x: dx, y: dy, width: dw, height: dh} : null});
      },
      display_present_gpu: (id, resource, width, height, scale, alpha) =>
        to('presentGpu', id, resource, {width, height, scale, alpha: alpha !== 0}),
    };
  }

  // Input to the guest's compositor (the class comment). Each is taken at the module's next step.
  #display(name, ...args) {
    this.#exports[`vmia_display_${name}`](...args);
    this.#poke();
  }
  screen(width, height, scale = 1) {
    this.#exports.vmia_display_screen(width, height, scale);
    this.#poke();
  }
  pointer(id, x, y) { this.#display('motion', id, x, y); }
  relativePointer(id, dx, dy) { this.#display('relative', id, dx, dy); }
  button(id, code, pressed) { this.#display('button', id, code, pressed ? 1 : 0); }
  axis(id, axis, value) { this.#display('axis', id, axis, value); }
  scrollPrecise(id, dx, dy, phase = 0, momentum = 0, precise = true) {
    this.#display('scroll_precise', id, dx, dy, phase, momentum, precise ? 1 : 0);
  }
  gesture(id, kind, value, mask = 0, phase = 2) {
    this.#display('gesture', id, kind, value, mask, phase);
  }
  leave(id) { this.#display('leave', id); }
  // A finger of the page's touchscreen: `touch` its id from 'down' to 'up' or 'cancel'.
  touch(id, touch, phase, x, y) { this.#display('touch', id, touch, TOUCH_PHASES[phase] ?? 3, x, y); }
  key(id, code, pressed, modifiers = 0, locked = 0) { this.#display('key', id, code, pressed ? 1 : 0, modifiers, locked); }
  focus(id, focused) { this.#display('focus', id, focused ? 1 : 0); }
  configure(id, width, height, maximized = false, resizing = false) {
    this.#display('configure', id, width, height, maximized ? 1 : 0, resizing ? 1 : 0);
  }
  close(id) { this.#display('close', id); }
  clipboard(text) {
    const bytes = new TextEncoder().encode(text);
    this.#display('clipboard', this.#copyIn(bytes), bytes.length);
  }
  clipboardPng(bytes) {
    const u8 = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes || 0);
    this.#display('clipboard_png', u8.length ? this.#copyIn(u8) : 0, u8.length);
  }
  imePreedit(id, text, cursorBegin = 0, cursorEnd = 0) {
    const bytes = new TextEncoder().encode(text);
    this.#display('ime_preedit', id, this.#copyIn(bytes), bytes.length, cursorBegin, cursorEnd);
  }
  imeCommit(id, text) {
    const bytes = new TextEncoder().encode(text);
    this.#display('ime_commit', id, this.#copyIn(bytes), bytes.length);
  }
  dropFiles(id, x, y, uriList) {
    const bytes = new TextEncoder().encode(uriList);
    this.#display('drop_files', id, x, y, this.#copyIn(bytes), bytes.length);
  }
  webviewEvent(json) {
    const bytes = new TextEncoder().encode(typeof json === 'string' ? json : JSON.stringify(json));
    this.#display('webview_event', this.#copyIn(bytes), bytes.length);
  }

  // Standard input for the guest; taken as the guest reads it.
  stdin(bytes) {
    if (this.#inputEnded) return;
    this.#input.push(bytes);
    this.#poke();
  }

  // Write a file directly into the guest's /tmp tmpfs (zero-copy fast path for drag-and-drop).
  writeTmpFile(name, bytes, mode = 0o755) {
    if (!this.#exports?.vmia_tmp_write) return -38; // -ENOSYS
    const raw = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
    const namePtr = this.#string(String(name));
    const dataPtr = raw.length > 0 ? this.#copyIn(raw) : 0;
    try {
      return this.#exports.vmia_tmp_write(namePtr, dataPtr, raw.length, mode >>> 0);
    } finally {
      if (dataPtr) this.#exports.vmia_free(dataPtr);
      this.#exports.vmia_free(namePtr);
    }
  }

  // Read a file directly from the guest's /tmp tmpfs (returns Uint8Array or null on error).
  readTmpFile(name) {
    if (!this.#exports?.vmia_tmp_read) return null;
    const namePtr = this.#string(String(name));
    const chunkCap = 256 * 1024;
    const bufPtr = this.#alloc(chunkCap);
    const chunks = [];
    let total = 0;
    try {
      for (let off = 0n; ; ) {
        const n = Number(this.#exports.vmia_tmp_read(namePtr, bufPtr, chunkCap, off));
        if (n < 0) return total > 0 ? null : null;
        if (n === 0) break;
        const copy = new Uint8Array(n);
        copy.set(this.#bytes().subarray(bufPtr, bufPtr + n));
        chunks.push(copy);
        total += n;
        off += BigInt(n);
      }
      const out = new Uint8Array(total);
      let pos = 0;
      for (const c of chunks) { out.set(c, pos); pos += c.length; }
      return out;
    } finally {
      this.#exports.vmia_free(bufPtr);
      this.#exports.vmia_free(namePtr);
    }
  }

  // Lists all currently listening TCP ports on the guest's loopback network.
  localPorts() {
    if (!this.#exports?.vmia_loopback_ports) return [];
    const cap = 64;
    const ptr = this.#alloc(cap * 2);
    if (!ptr) return [];
    try {
      const n = this.#exports.vmia_loopback_ports(ptr, cap) | 0;
      if (n <= 0) return [];
      const view = new DataView(this.#bytes().buffer, ptr >>> 0, n * 2);
      const out = [];
      for (let i = 0; i < n; ++i) out.push(view.getUint16(i * 2, true));
      out.sort((a, b) => a - b);
      return out;
    } finally {
      this.#exports.vmia_free(ptr);
    }
  }

  // Opens a full-duplex non-blocking stream to a guest loopback TCP listener (127.0.0.1:<port> or [::1]:<port>).
  // Returns { ref, send(bytes), recv(maxBytes), close() } or throws on connect error.
  dialLocal(port) {
    if (!this.#exports?.vmia_loopback_connect) throw new Error('vmia_loopback_connect not exported');
    const ref = Number(this.#exports.vmia_loopback_connect(port >>> 0));
    if (ref <= 0) throw new Error(`dialLocal(${port}) failed: ${ref}`);
    this.#poke();
    let closed = false;
    const bufCap = 65536;
    const ioPtr = this.#alloc(bufCap);
    const exports = this.#exports;
    const poke = () => this.#poke();
    const bytes = () => this.#bytes();
    return {
      ref,
      send(chunk) {
        if (closed || !ioPtr) return -32; // -EPIPE
        if (!chunk || !chunk.length) return 0;
        const take = Math.min(chunk.length, bufCap);
        bytes().set(chunk.subarray(0, take), ioPtr >>> 0);
        const n = Number(exports.vmia_loopback_send(ref >>> 0, ioPtr, take));
        if (n > 0) poke();
        return n;
      },
      recv(maxBytes = 32768) {
        if (closed || !ioPtr) return 0;
        const cap = Math.min(maxBytes, bufCap);
        const n = Number(exports.vmia_loopback_recv(ref >>> 0, ioPtr, cap));
        if (n > 0) {
          const copy = new Uint8Array(n);
          copy.set(bytes().subarray(ioPtr >>> 0, (ioPtr >>> 0) + n));
          return copy;
        }
        if (n === -11) return null; // EAGAIN
        return n; // 0 = EOF, <0 = errno
      },
      close() {
        if (closed) return;
        closed = true;
        exports.vmia_loopback_close(ref >>> 0);
        if (ioPtr) exports.vmia_free(ioPtr);
        poke();
      },
    };
  }

  // Send an HTTP/1.1 request to a guest loopback listener (127.0.0.1:<port>) inside the instance.
  async loopbackHttp(port, method = 'GET', path = '/', body = '', headers = {}, timeoutMs = 30000) {
    if (!this.#exports?.vmia_loopback_connect) throw new Error('vmia_loopback_connect not exported');
    const refBig = this.#exports.vmia_loopback_connect(port >>> 0);
    const ref = Number(refBig);
    if (ref <= 0) throw new Error(`loopback connect 127.0.0.1:${port} failed: ${ref}`);
    const enc = new TextEncoder();
    const bodyBytes = body instanceof Uint8Array ? body : enc.encode(typeof body === 'string' ? body : JSON.stringify(body));
    const hdrLines = [`${method} ${path} HTTP/1.1`, `Host: 127.0.0.1:${port}`, 'Connection: close'];
    let hasCT = false, hasCL = false;
    for (const [k, v] of Object.entries(headers || {})) {
      const kl = k.toLowerCase();
      if (kl === 'content-type') hasCT = true;
      if (kl === 'content-length') hasCL = true;
      hdrLines.push(`${k}: ${v}`);
    }
    if (bodyBytes.length > 0 && !hasCT) hdrLines.push('Content-Type: application/json');
    if (!hasCL) hdrLines.push(`Content-Length: ${bodyBytes.length}`);
    const headBytes = enc.encode(hdrLines.join('\r\n') + '\r\n\r\n');
    const reqBytes = new Uint8Array(headBytes.length + bodyBytes.length);
    reqBytes.set(headBytes, 0);
    reqBytes.set(bodyBytes, headBytes.length);

    const bufCap = 65536;
    const recvPtr = this.#alloc(bufCap);
    const deadline = Date.now() + timeoutMs;
    try {
      // Send full HTTP request
      let sent = 0;
      while (sent < reqBytes.length) {
        if (Date.now() > deadline) throw new Error('loopbackHttp send timeout');
        const chunk = reqBytes.subarray(sent, Math.min(reqBytes.length, sent + bufCap));
        const sendPtr = this.#copyIn(chunk);
        let n = 0;
        try {
          n = Number(this.#exports.vmia_loopback_send(ref >>> 0, sendPtr, chunk.length));
        } finally {
          this.#exports.vmia_free(sendPtr);
        }
        if (n > 0) {
          sent += n;
          this.#poke();
        } else if (n === -11) {
          this.#poke();
          await new Promise(r => setTimeout(r, 5));
        } else {
          throw new Error(`loopbackHttp send failed: ${n}`);
        }
      }

      // Receive HTTP response until EOF or full Content-Length
      const parts = [];
      let total = 0;
      let idleTicks = 0;
      let headerEnd = -1;
      let contentLength = -1;
      for (;;) {
        if (Date.now() > deadline) throw new Error('loopbackHttp recv timeout');
        const n = Number(this.#exports.vmia_loopback_recv(ref >>> 0, recvPtr, bufCap));
        if (n > 0) {
          const copy = new Uint8Array(n);
          copy.set(this.#bytes().subarray(recvPtr, recvPtr + n));
          parts.push(copy);
          total += n;
          if (headerEnd < 0) {
            const joined = new Uint8Array(total);
            let p = 0;
            for (const c of parts) { joined.set(c, p); p += c.length; }
            for (let i = 0; i + 3 < joined.length; ++i) {
              if (joined[i] === 13 && joined[i + 1] === 10 && joined[i + 2] === 13 && joined[i + 3] === 10) {
                headerEnd = i + 4;
                const htxt = new TextDecoder().decode(joined.subarray(0, i));
                const m = /^content-length:\s*(\d+)/im.exec(htxt);
                if (m) contentLength = parseInt(m[1], 10);
                break;
              }
            }
          }
          if (headerEnd >= 0 && contentLength >= 0 && total - headerEnd >= contentLength) break;
        } else if (n === 0) {
          break;
        } else if (n === -11) {
          this.#poke();
          // Nudge epoll_pwait on Boost.Asio io_thread if eventfd edge didn't wake a parked wait_native.
          if (total === 0 && ++idleTicks % 12 === 0) {
            const wref = Number(this.#exports.vmia_loopback_connect(port >>> 0));
            if (wref > 0) this.#exports.vmia_loopback_close(wref >>> 0);
            this.#poke();
          }
          await new Promise(r => setTimeout(r, 8));
        } else {
          throw new Error(`loopbackHttp recv failed: ${n}`);
        }
      }

      const raw = new Uint8Array(total);
      let pos = 0;
      for (const c of parts) { raw.set(c, pos); pos += c.length; }
      if (headerEnd < 0) return {status: 0, headers: {}, body: new TextDecoder().decode(raw), raw};
      const headText = new TextDecoder().decode(raw.subarray(0, headerEnd - 4));
      const lines = headText.split('\r\n');
      const status = parseInt((lines[0] || '').split(' ')[1] || '0', 10);
      const respHeaders = {};
      for (let i = 1; i < lines.length; ++i) {
        const idx = lines[i].indexOf(':');
        if (idx > 0) respHeaders[lines[i].slice(0, idx).trim().toLowerCase()] = lines[i].slice(idx + 1).trim();
      }
      let bodyRaw = raw.subarray(headerEnd);
      if ((respHeaders['transfer-encoding'] || '').toLowerCase().includes('chunked')) {
        // Decode HTTP/1.1 chunked body
        const decChunks = [];
        let decLen = 0, off = 0;
        while (off < bodyRaw.length) {
          let crlf = -1;
          for (let i = off; i + 1 < bodyRaw.length; ++i) {
            if (bodyRaw[i] === 13 && bodyRaw[i + 1] === 10) { crlf = i; break; }
          }
          if (crlf < 0) break;
          const sz = parseInt(new TextDecoder().decode(bodyRaw.subarray(off, crlf)).split(';')[0].trim(), 16);
          if (!Number.isFinite(sz) || sz <= 0) break;
          const start = crlf + 2;
          const end = Math.min(bodyRaw.length, start + sz);
          decChunks.push(bodyRaw.subarray(start, end));
          decLen += end - start;
          off = end + 2;
        }
        const merged = new Uint8Array(decLen);
        let mp = 0;
        for (const c of decChunks) { merged.set(c, mp); mp += c.length; }
        bodyRaw = merged;
      }
      return {status, headers: respHeaders, body: new TextDecoder().decode(bodyRaw), raw: bodyRaw};
    } finally {
      this.#exports.vmia_free(recvPtr);
      this.#exports.vmia_loopback_close(ref >>> 0);
    }
  }

  // What is typed at the terminal (run's `terminal`): taken as the guest's terminal takes it.
  input(bytes) {
    this.stdin(bytes);
  }

  // The terminal's new size, in character cells. Once the instance runs: 0, or a negative Linux
  // errno (-ENOTTY when its console is no terminal, as after restoring a program that had pipes).
  resize(cols, rows) {
    if (!(cols > 0 && rows > 0)) return;
    if (!this.#started) {
      this.#size = {cols, rows};
      return;
    }
    const result = this.#exports.vmia_resize(cols, rows);
    this.#poke();
    return result;
  }

  stdinEnd() {
    this.#inputEnded = true;
    this.#poke();
  }

  #poke() {
    const wake = this.#wake;
    this.#wake = null;
    wake?.();
  }

  // Hands the module what of standard input it takes now: whether it took anything, or heard of
  // the end.
  #feedInput() {
    let moved = false;
    while (this.#input.length) {
      const chunk = this.#input[0];
      const at = this.#copyIn(chunk);
      const taken = this.#exports.vmia_stdin(at, chunk.length);
      this.#exports.vmia_free(at);
      if (taken < 0) { // nobody reads it any more
        this.#input = [];
        this.#inputEnded = this.#inputClosed = true;
        return moved;
      }
      moved ||= taken > 0;
      if (taken < chunk.length) {
        this.#input[0] = chunk.subarray(taken);
        return moved;
      }
      this.#input.shift();
    }
    if (this.#inputEnded && !this.#inputClosed) {
      this.#exports.vmia_stdin_end();
      this.#inputClosed = true;
      moved = true;
    }
    return moved;
  }

  // Runs `vmia ARGS...` (`run IMAGE PROGRAM [ARG...]` with run's options) to its end. One instance
  // per module. `options.stdin`: the caller feeds standard input (stdin, stdinEnd); else the guest
  // reads end of file.
  async run(args, options = {}) {
    if (this.#started) throw new Error('vmia: one instance per module');
    this.#started = true;
    this.#nativeLdPaths = [];
    const optWithVal = new Set([
      '--root', '--upper', '-v', '-w', '--name', '--user', '--cpu',
      '--engine', '--egress', '-p', '--tty-size', '--debug',
    ]);
    for (let i = (args[0] === 'run' || args[0] === 'exec') ? 1 : 0; i < args.length; i++) {
      const a = args[i];
      if (a === '--') break;
      if (!a.startsWith('-')) break; // stop at guest program path
      let kv = null;
      if (a === '-e' && i + 1 < args.length) kv = args[++i];
      else if (a.startsWith('-e=')) kv = a.slice(3);
      else if (a === '--serial') { i += 2; continue; }
      else if (optWithVal.has(a)) { i += 1; continue; }
      if (kv && kv.startsWith('LD_LIBRARY_PATH=')) {
        this.#nativeLdPaths.push(...kv.slice('LD_LIBRARY_PATH='.length).split(':').filter(Boolean));
      }
    }
    let words = ['vmia', ...args];
    const size = options.terminal && (this.#size ?? options.terminal);
    if (size) {
      // The command's options, after its name: -t, and the terminal's size.
      const cols = Math.max(1, Math.floor(size.cols || 80)), rows = Math.max(1, Math.floor(size.rows || 24));
      words = ['vmia', args[0], '-t', '--tty-size', `${cols}x${rows}`, ...args.slice(1)];
    } else if (!options.stdin) {
      this.#inputEnded = true;
    }
    if (this.#asyncSnapshot) {
      if (this.#exports.vmia_snapshot_head_cap) this.#exports.vmia_snapshot_head_cap(this.#asyncSnapshot.headBytes);
      await this.#primeAsyncSnapshot();
    }
    if (args[0] === 'restore' && !args.some((a, i) => a === '--remap' && args[i + 1] === '/')) {
      const root = args.indexOf('--root');
      if (root >= 0 && args[root + 1]) await this.#prepareImageDigest(args[root + 1].replace(/:(ro|rw)$/, ''));
    }
    const argv = this.#alloc(4 * words.length + 4);
    // Each string first: its allocation may grow the memory, which detaches a view taken before it.
    words.forEach((word, i) => {
      const at = this.#string(word);
      this.#view().setUint32(argv + 4 * i, at, true);
    });
    this.#view().setUint32(argv + 4 * words.length, 0, true);
    this.#inMain = true;
    const started = this.#exports.vmia_main(words.length, argv);
    this.#inMain = false;
    if (started) return started;
    const status = this.#alloc(4);
    try {
      this.#startPaths();
      this.#startJitCache();
      for (;;) {
        while (this.#capture) await this.#capture;
        this.#feedInput();
        this.#wakeWord?.see();
        const next = this.#exports.vmia_step(SLICE_NS, status);
        this.#flushJitBroadcast();
        if (next === STEP_DONE) {
          const result = this.#view().getInt32(status, true);
          // Nothing reaps the instance's first process, so its program would keep its memory as long as this object lives.
          for (const proc of [...this.#nativeWasm.keys()]) this.#nativeWasmDrop(proc);
          if (!result) {
            this.#finishPaths();
            this.#finishJitCache();
          }
          return result;
        }
        if (options.onStep?.()) return 0;
        if (next === 0n) {
          this.#activeSteps++;
          await nextTurn();
          continue;
        }
        // A reader that drained the pipe during the step takes more now.
        if (this.#feedInput()) continue;
        // Nothing to do until standard input comes, or the deadline (on the monotonic clock) passes.
        if (this.#wakeWord) { // or a helper made a thread runnable, or left this worker something
          const ms = next === STEP_WAIT ? 5 : Math.max(0, Number(next - monotonicNs()) / 1e6);
          await this.#wakeWord.sleep(ms, resolve => { this.#wake = resolve; });
          this.#wake = null;
          continue;
        }
        await new Promise(resolve => {
          this.#wake = resolve;
          if (next !== STEP_WAIT) {
            const ms = Number(next - monotonicNs()) / 1e6;
            setTimeout(() => this.#poke(), Math.max(0, Math.ceil(ms)));
          } else if (this.#workers.length > 0) {
            // Helper workers may wake a parked thread or finish the instance.
            setTimeout(() => this.#poke(), 5);
          }
        });
      }
    } finally {
      if (this.#paths?.ptr) {
        this.#exports.vmia_jit_paths(0, 0, 0);
        this.#exports.vmia_free(this.#paths.ptr);
      }
      if (this.#jitDeferred) this.#exports.vmia_jit_plan(0, 0);
      if (this.#jitWatch) this.#exports.vmia_jit_watch(0);
      this.#jitCandidates = undefined;
      this.#jitRecording = undefined;
      this.#jitCache = undefined;
      this.#stopReadAhead();
      if (this.#workers.length > 0 || this.#guestPool.length > 0) await this.#stopMtWorkers();
    }
  }

  // The part of WASI preview 1 the module imports: its standard streams, clocks, random bytes and
  // exit. It has no files of the host's, and no environment (the GPU's code, third_party/
  // virglrenderer, looks for some: it finds none).
  #wasi() {
    const vmia = this;
    const write = (fd, iovs, count, written) => {
      iovs >>>= 0; count >>>= 0; written >>>= 0;
      const sink = fd === 1 ? vmia.#output.stdout : fd === 2 ? vmia.#output.stderr : undefined;
      if (fd !== 1 && fd !== 2) return EBADF;
      let total = 0;
      for (let i = 0; i < count; ++i) {
        const cur = vmia.#view();
        const base = cur.getUint32(iovs + 8 * i, true), length = cur.getUint32(iovs + 8 * i + 4, true);
        if (length && sink) sink(vmia.#bytes().slice(base, base + length));
        total += length;
      }
      vmia.#view().setUint32(written, total, true);
      return ESUCCESS;
    };
    return {
      fd_write: write,
      fd_close: () => ESUCCESS,
      fd_seek: () => ESPIPE,
      // Standard streams are character devices that cannot seek: wasi-libc then buffers by line.
      fd_fdstat_get(fd, out) {
        if (fd > 2) return EBADF;
        out >>>= 0;
        const view = vmia.#view();
        view.setUint8(out, 2); // __WASI_FILETYPE_CHARACTER_DEVICE
        view.setUint16(out + 2, 0, true);
        view.setBigUint64(out + 8, 0n, true);
        view.setBigUint64(out + 16, 0n, true);
        return ESUCCESS;
      },
      // No files of the host's: no directory is opened for the module (wasi-libc asks at start),
      // and every other descriptor is not one.
      fd_prestat_get: () => EBADF,
      fd_prestat_dir_name: () => EBADF,
      fd_fdstat_set_flags: () => EBADF,
      fd_read: () => EBADF,
      path_open: () => EBADF,
      poll_oneoff: (_in, _out, _nsubs, nevents) => {
        if (nevents) vmia.#view().setUint32(nevents >>> 0, 0, true);
        return ESUCCESS;
      },
      environ_sizes_get(count, size) {
        vmia.#view().setUint32(count >>> 0, 0, true);
        vmia.#view().setUint32(size >>> 0, 0, true);
        return ESUCCESS;
      },
      environ_get: () => ESUCCESS,
      // 0 realtime, 1 monotonic, 2 and 3 the process's and the thread's CPU time, which the module
      // only uses as clocks that move forward (host/wasm/host_sync.c).
      clock_time_get(id, precision, out) {
        if (id > 3) return EINVAL;
        // Read several times in every slice of a thread: no BigInt is made for it. A double holds the
        // monotonic clock to the nanosecond; the realtime clock's milliseconds and the rest are apart.
        const view = vmia.#view(), now = performance.now();
        let ms = 0, ns = Math.round(now * 1e6);
        if (id === 0) {
          const real = performance.timeOrigin + now;
          ms = Math.floor(real), ns = Math.round((real - ms) * 1e6);
        }
        if (ms) return view.setBigUint64(out >>> 0, BigInt(ms) * 1000000n + BigInt(ns), true), ESUCCESS;
        view.setUint32(out >>> 0, ns >>> 0, true);
        view.setUint32((out >>> 0) + 4, Math.floor(ns / 0x100000000), true);
        return ESUCCESS;
      },
      random_get(at, length) {
        at >>>= 0; length >>>= 0;
        // getRandomValues fills at most 64 KiB at a time.
        for (let done = 0; done < length; done += 65536) {
          const chunk = Math.min(65536, length - done);
          const tmp = new Uint8Array(chunk);
          crypto.getRandomValues(tmp);
          vmia.#bytes().set(tmp, at + done);
        }
        return ESUCCESS;
      },
      proc_exit(code) {
        throw new Exit(code);
      },
    };
  }
}

// Self-tuning Tier-2 Multi-Region Super-Module scheduler driven by actual runtime cross-module
// jump pressure (counts.crossJumps / counts.aot) and a 10% compilation amortization budget
// (elapsed >= 10 * lastBuildMs), grouped strictly per guest process (owner) so multi-process
// workloads (e.g. Wine) never mix regions from different processes, and preserving single-region
// Tier-1 images as fallback for other processes.
export class AotTier2Scheduler {
  #byOwner = new Map();       // owner -> Map(region header -> {region, profile, bytes, cpu, owner})
  #sharedByRegion = new Map(); // region header -> merged profile across all processes sharing this read-only ELF/DLL
  #superByOwner = new Map();  // owner -> {imageNumber, units}
  #unitsByOwner = new Map();  // owner -> approximate recorded units
  #t1CountByOwner = new Map(); // owner -> number of Tier-1 images recorded
  #dirtyOwners = new Set();
  #prevBlocks = 0;
  #prevCross = 0;
  #lastBuildAt = 0;
  #lastBuildMs = 0;
  #busy = false;

  recordTier1(request, imageNumber) {
    void imageNumber;
    const owner = request.owner ?? 0;
    let regs = this.#byOwner.get(owner);
    if (!regs) {
      regs = new Map();
      this.#byOwner.set(owner, regs);
    }
    const prevShared = this.#sharedByRegion.get(request.region);
    const sharedProfile = prevShared ? prevShared + request.profile : request.profile;
    this.#sharedByRegion.set(request.region, sharedProfile);
    regs.set(request.region, {...request, profile: sharedProfile, owner});
    const added = (request.profile.match(/^unit /gm) ?? []).length;
    this.#unitsByOwner.set(owner, (this.#unitsByOwner.get(owner) ?? 0) + added);
    this.#t1CountByOwner.set(owner, (this.#t1CountByOwner.get(owner) ?? 0) + 1);
    this.#dirtyOwners.add(owner);
  }

  #ownerReady(owner) {
    if (!this.#dirtyOwners.has(owner) || (this.#t1CountByOwner.get(owner) ?? 0) < 2) return false;
    const cur = this.#unitsByOwner.get(owner) ?? 0;
    const prev = this.#superByOwner.get(owner)?.units ?? 0;
    // First Super-Module builds immediately; subsequent rebuilds require >= 25% growth (min 32,
    // max 2048 blocks) so both small static binaries and 50k-block desktop apps keep consolidating.
    return prev === 0 || cur >= prev + Math.max(32, Math.min(2048, Math.floor(prev / 4)));
  }

  #pickOwner(vmia) {
    const active = vmia.aotActiveProcess();
    if (this.#ownerReady(active)) return active;
    for (const owner of this.#dirtyOwners)
      if (this.#ownerReady(owner)) return owner;
    return null;
  }

  shouldConsolidate(vmia, now = performance.now()) {
    if (this.#busy || this.#pickOwner(vmia) === null) return false;
    const c = vmia.aotCounts();
    const dBlocks = c.aot - this.#prevBlocks;
    const dCross = (c.crossJumps ?? 0) - this.#prevCross;
    if (dBlocks <= 0 || dCross <= 0) return false;
    // Only consolidate when cross-module jumps are genuinely significant (>= 0.2% of compiled fuel units)
    // and the 10% compilation amortization budget has elapsed since the previous Tier-2 build.
    if (dCross * 500 < dBlocks) return false;
    const budgetMs = Math.max(500, 4 * this.#lastBuildMs);
    return (now - this.#lastBuildAt) >= budgetMs;
  }

  async consolidate(vmia, buildFn) {
    if (this.#busy) return null;
    const owner = this.#pickOwner(vmia);
    if (owner === null) return null;
    this.#busy = true;
    const began = performance.now();
    const requests = [...this.#byOwner.get(owner).values()];
    const isActive = vmia.aotActiveProcess() === owner;
    const roRegions = isActive ? vmia.aotRoRegions() : [];
    const hotProfile = vmia.aotHotProfile(owner);
    const prevSuper = this.#superByOwner.get(owner)?.imageNumber;
    const units = this.#unitsByOwner.get(owner) ?? 0;
    try {
      const built = await buildFn(requests, roRegions, hotProfile);
      const ms = performance.now() - began;
      this.#lastBuildMs = ms;
      this.#lastBuildAt = performance.now();
      const c = vmia.aotCounts();
      this.#prevBlocks = c.aot;
      this.#prevCross = c.crossJumps ?? 0;
      if (built && built.imageNumber >= 0) {
        if (prevSuper !== undefined && prevSuper >= 0) vmia.retire(prevSuper);
        this.#superByOwner.set(owner, {imageNumber: built.imageNumber, units});
        this.#dirtyOwners.delete(owner);
      }
      return {...built, ms, owner, regions: requests.length, roRegions: roRegions.length};
    } finally {
      this.#busy = false;
    }
  }
}


// Synchronous hostfs imports for VmiaSandboxKit (/workspace & native /tmp offload).
// Defaults to disabled (hostfs_available -> 0) when the embedder does not pass `options.hostfs`.
function hostfsImports(hostfs, getMem) {
  if (!hostfs) {
    return {
      hostfs_available: () => 0,
      hostfs_stat: () => -1,
      hostfs_open: () => -1,
      hostfs_pread: () => -1,
      hostfs_pwrite: () => -1,
      hostfs_ftruncate: () => -1,
      hostfs_unlink: () => -1,
      hostfs_mkdir: () => -1,
      hostfs_readdir: () => -1,
      hostfs_symlink: () => -1,
      hostfs_readlink: () => -1,
      hostfs_rename: () => -1,
      hostfs_chmod: () => -1,
    };
  }
  const dec = new TextDecoder();
  const enc = new TextEncoder();
  const readStr = (ptr, len) => {
    const p = ptr >>> 0, n = len >>> 0;
    if (!n) return '';
    return dec.decode(new Uint8Array(getMem().buffer, p, n).slice());
  };
  return {
    hostfs_available: () => 1,
    hostfs_stat: (pathPtr, pathLen, sizeOut, isDirOut, mtimeOut) => {
      const info = hostfs.fstat(readStr(pathPtr, pathLen));
      if (!info) return -1;
      const dv = new DataView(getMem().buffer);
      if (sizeOut) dv.setBigUint64(sizeOut >>> 0, BigInt(info.size || 0), true);
      if (isDirOut) {
        const kind = info.isSymlink ? 2 : (info.isDir ? 1 : 0);
        const mode = (info.mode ? (info.mode & 0o7777) : 0);
        dv.setInt32(isDirOut >>> 0, kind | (mode << 8), true);
      }
      if (mtimeOut) dv.setBigInt64(mtimeOut >>> 0, BigInt(info.mtime || 0), true);
      return 0;
    },
    hostfs_open: (pathPtr, pathLen, create, truncate) =>
      hostfs.open(readStr(pathPtr, pathLen), !!create, !!truncate) ? 0 : -1,
    hostfs_pread: (pathPtr, pathLen, offset, dstPtr, len) => {
      const bytes = hostfs.pread(readStr(pathPtr, pathLen), Number(offset), len >>> 0);
      if (!bytes) return -1;
      const n = Math.min(bytes.byteLength, len >>> 0);
      if (n > 0) new Uint8Array(getMem().buffer, dstPtr >>> 0, n).set(bytes.subarray(0, n));
      return n;
    },
    hostfs_pwrite: (pathPtr, pathLen, offset, srcPtr, len) => {
      const n = len >>> 0;
      const slice = new Uint8Array(getMem().buffer, srcPtr >>> 0, n).slice();
      return hostfs.pwrite(readStr(pathPtr, pathLen), Number(offset), slice);
    },
    hostfs_ftruncate: (pathPtr, pathLen, size) => hostfs.ftruncate(readStr(pathPtr, pathLen), Number(size)),
    hostfs_unlink: (pathPtr, pathLen) => hostfs.unlink(readStr(pathPtr, pathLen)),
    hostfs_mkdir: (pathPtr, pathLen) => hostfs.mkdir(readStr(pathPtr, pathLen)),
    hostfs_readdir: (pathPtr, pathLen, dstPtr, cap) => {
      const entries = hostfs.readdir(readStr(pathPtr, pathLen)) || [];
      const out = new Uint8Array(getMem().buffer, dstPtr >>> 0, cap >>> 0);
      let pos = 0;
      for (const e of entries) {
        const nb = enc.encode(String(e.name || ''));
        if (pos + nb.length + 2 > out.length) break;
        out.set(nb, pos);
        pos += nb.length;
        out[pos++] = 0;
        out[pos++] = e.isDir ? 1 : 0;
      }
      return pos;
    },
    hostfs_symlink: (tPtr, tLen, pPtr, pLen) =>
      hostfs.symlink ? hostfs.symlink(readStr(tPtr, tLen), readStr(pPtr, pLen)) : -1,
    hostfs_readlink: (pPtr, pLen, outPtr, cap) => {
      if (!hostfs.readlink) return -1;
      const target = hostfs.readlink(readStr(pPtr, pLen));
      if (target == null) return -1;
      const tb = enc.encode(String(target));
      const n = Math.min(tb.length, cap >>> 0);
      if (n > 0) new Uint8Array(getMem().buffer, outPtr >>> 0, n).set(tb.subarray(0, n));
      return n;
    },
    hostfs_rename: (fPtr, fLen, tPtr, tLen) =>
      hostfs.rename ? hostfs.rename(readStr(fPtr, fLen), readStr(tPtr, tLen)) : -1,
    hostfs_chmod: (pPtr, pLen, mode) =>
      hostfs.chmod ? hostfs.chmod(readStr(pPtr, pLen), mode >>> 0) : 0,
  };
}
