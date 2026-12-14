// M:N helper worker for vmia-mt.wasm (runs in Node worker_threads or browser Web Worker).
// Shares the same WebAssembly.Module and SharedArrayBuffer-backed WebAssembly.Memory as Worker 0,
// initializes its own C stack (__stack_pointer) and TLS (__wasm_init_tls), maintains its own
// per-worker AOT WebAssembly.Table + WebAssembly.Instance(aotModule) (sharing V8/JSC compiled
// machine code while isolating per-worker G_RAS / G_STK / G_TLS globals), and pulls guest threads
// from core/sched/sched.h in parallel via vmia_mt_worker_step(workerId).

const ESUCCESS = 0, EBADF = 8, EINVAL = 28, ESPIPE = 70;
const monotonicNs = () => BigInt(Math.round(performance.now() * 1e6));
const realtimeNs = () => BigInt(Math.round((performance.timeOrigin + performance.now()) * 1e6));

const AOT_TRAMPOLINE = new Uint8Array([
  0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
  0x01, 0x0e, 0x02, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x03, 0x7f, 0x7f, 0x7f, 0x01, 0x7f,
  0x02, 0x10, 0x01, 0x04, 0x76, 0x6d, 0x69, 0x61, 0x05, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x01, 0x70, 0x00, 0x00,
  0x03, 0x02, 0x01, 0x01,
  0x07, 0x08, 0x01, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x00,
  0x0a, 0x0d, 0x01, 0x0b, 0x00, 0x20, 0x01, 0x20, 0x02, 0x20, 0x00, 0x11, 0x00, 0x00, 0x0b,
]);

const nextTurn = typeof setImmediate === 'function'
  ? () => new Promise(resolve => setImmediate(resolve))
  : () => new Promise(resolve => setTimeout(resolve, 0));

function makeSyncRangeReader(url, totalSize, blockBytes = 1048576, maxBlocks = 128) {
  const cache = new Map();
  const fetchBlock = (idx) => {
    if (cache.has(idx)) {
      const hit = cache.get(idx);
      cache.delete(idx);
      cache.set(idx, hit);
      return hit;
    }
    const start = idx * blockBytes;
    const end = Math.min(totalSize - 1, start + blockBytes - 1);
    const xhr = new XMLHttpRequest();
    xhr.open('GET', url, false);
    xhr.responseType = 'arraybuffer';
    xhr.setRequestHeader('Range', `bytes=${start}-${end}`);
    xhr.send(null);
    if (xhr.status !== 206 && xhr.status !== 200) return null;
    const buf = new Uint8Array(xhr.response);
    if (cache.size >= maxBlocks) cache.delete(cache.keys().next().value);
    cache.set(idx, buf);
    return buf;
  };
  return (offset, length, dst) => {
    let pos = Number(offset);
    let rem = length;
    let outOff = 0;
    while (rem > 0) {
      const idx = Math.floor(pos / blockBytes);
      const inBlk = pos - idx * blockBytes;
      const blk = fetchBlock(idx);
      if (!blk) return -5;
      const take = Math.min(rem, blk.length - inBlk);
      if (take <= 0) return -5;
      dst.set(blk.subarray(inBlk, inBlk + take), outOff);
      pos += take;
      outOff += take;
      rem -= take;
    }
    return 0;
  };
}

function makeStubs(compiled, memory, aotCall, getImageRead) {
  const bytes = () => new Uint8Array(memory.buffer);
  const view = () => new DataView(memory.buffer);
  const wasi = {
    fd_write: (fd, iovs, count, written) => {
      if (fd !== 1 && fd !== 2) return EBADF;
      let total = 0;
      for (let i = 0; i < count; ++i) total += view().getUint32(iovs + 8 * i + 4, true);
      view().setUint32(written, total, true);
      return ESUCCESS;
    },
    fd_close: () => ESUCCESS,
    fd_seek: () => ESPIPE,
    fd_fdstat_get: (fd, out) => {
      if (fd < 0 || fd > 2) return EBADF;
      bytes().fill(0, out, out + 24);
      bytes()[out] = 2;
      return ESUCCESS;
    },
    clock_time_get: (id, _prec, out) => {
      if (id !== 0 && id !== 1) return EINVAL;
      view().setBigUint64(out, id === 0 ? realtimeNs() : monotonicNs(), true);
      return ESUCCESS;
    },
    random_get: (at, length) => {
      const tmp = new Uint8Array(length);
      crypto.getRandomValues(tmp);
      bytes().set(tmp, at);
      return ESUCCESS;
    },
    environ_sizes_get: (c, s) => { view().setUint32(c, 0, true); view().setUint32(s, 0, true); return ESUCCESS; },
    environ_get: () => ESUCCESS,
    proc_exit: () => {},
  };
  const vmia = {
    aot_call: aotCall,
    image_read: (offset, length, dstPtr) => {
      const reader = getImageRead();
      if (!reader) return -5;
      const dst = bytes().subarray(dstPtr >>> 0, (dstPtr >>> 0) + (length >>> 0));
      return reader(offset, length >>> 0, dst) | 0;
    },
  };
  const gl = {};
  const vk = {};
  for (const {module: from, name} of WebAssembly.Module.imports(compiled)) {
    if (from === 'wasi_snapshot_preview1' && !(name in wasi)) wasi[name] = () => 0;
    else if (from === 'vmia' && !(name in vmia)) vmia[name] = () => 0;
    else if (from === 'gl' && !(name in gl)) gl[name] = () => 0;
    else if (from === 'vk' && !(name in vk)) vk[name] = () => 0;
  }
  return {env: {memory}, wasi_snapshot_preview1: wasi, vmia, gl, vk};
}

async function runHelper({module, memory, workerId, stackTop, tlsBase}, postMsg, onMsg) {
  let imageRead = null;
  const table = new WebAssembly.Table({element: 'anyfunc', initial: 1});
  // Synchronously, as Vmia.load makes it (vmia.mjs): WebKit may never settle an asynchronous
  // instantiate of bytes made as a worker starts.
  const trampoline = {instance: new WebAssembly.Instance(new WebAssembly.Module(AOT_TRAMPOLINE), {vmia: {table}})};
  const instance = await WebAssembly.instantiate(module, makeStubs(module, memory, trampoline.instance.exports.call, () => imageRead));
  const exports = instance.exports;
  if (exports.__stack_pointer) exports.__stack_pointer.value = stackTop;
  if (exports.__wasm_init_tls && tlsBase) exports.__wasm_init_tls(tlsBase);

  const pendingAot = [];
  let wake = null;
  const poke = () => { if (wake) { const r = wake; wake = null; r(); } };
  const drainAot = () => {
    while (pendingAot.length) {
      const msg = pendingAot.shift();
      const need = msg.base + msg.functions;
      if (table.length < need) table.grow(need - table.length);
      try {
        new WebAssembly.Instance(msg.compiled, {vmia: {
          memory,
          table,
          base: new WebAssembly.Global({value: 'i32', mutable: false}, msg.base),
          helper: exports.vmia_aot_helper,
          op: exports.vmia_aot_op,
          access: exports.vmia_aot_access,
        }});
      } catch {
        // Ignore instantiation errors on helper; Worker 0 handles readiness.
      }
      postMsg({type: 'aot_ack', number: msg.number, workerId});
    }
  };

  onMsg(msg => {
    if (msg && msg.type === 'aot_module') {
      pendingAot.push(msg);
      poke();
    } else if (msg && msg.type === 'image_source' && msg.url && msg.size) {
      imageRead = makeSyncRangeReader(msg.url, msg.size);
    }
  });

  if (exports.vmia_mt_worker_step) {
    for (;;) {
      drainAot();
      const st = exports.vmia_mt_worker_step(workerId);
      drainAot();
      if (st === 1) break;
      if (st === 2) {
        await new Promise(resolve => {
          wake = resolve;
          setTimeout(() => { if (wake === resolve) { wake = null; resolve(); } }, 1);
        });
      } else {
        await nextTurn();
      }
    }
  } else {
    exports.vmia_mt_worker_run(workerId);
  }
  postMsg({done: true, workerId});
}

if (typeof process !== 'undefined' && process.versions?.node) {
  const {parentPort, workerData} = await import('node:worker_threads');
  await runHelper(workerData, msg => parentPort.postMessage(msg), fn => parentPort.on('message', fn));
} else {
  let msgHandler = null;
  let started = false;
  const early = [];
  self.onmessage = async (ev) => {
    if (!started) {
      started = true;
      await runHelper(ev.data, msg => self.postMessage(msg), fn => {
        msgHandler = fn;
        while (early.length) fn(early.shift());
      });
    } else if (msgHandler) {
      msgHandler(ev.data);
    } else {
      early.push(ev.data);
    }
  };
}
