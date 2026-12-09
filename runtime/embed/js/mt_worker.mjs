// M:N helper worker for vmia-mt.wasm (runs in Node worker_threads or browser Web Worker).
// Shares the same WebAssembly.Module and SharedArrayBuffer-backed WebAssembly.Memory as Worker 0,
// initializes its own C stack (__stack_pointer) and TLS (__wasm_init_tls), and enters
// vmia_mt_worker_run(workerId) to pull guest threads from core/sched/sched.h in parallel.

const ESUCCESS = 0, EBADF = 8, EINVAL = 28, ESPIPE = 70;
const monotonicNs = () => BigInt(Math.round(performance.now() * 1e6));
const realtimeNs = () => BigInt(Math.round((performance.timeOrigin + performance.now()) * 1e6));

function makeStubs(compiled, memory) {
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
  const vmia = {};
  const gl = {};
  for (const {module: from, name} of WebAssembly.Module.imports(compiled)) {
    if (from === 'wasi_snapshot_preview1' && !(name in wasi)) wasi[name] = () => 0;
    else if (from === 'vmia' && !(name in vmia)) vmia[name] = () => 0;
    else if (from === 'gl' && !(name in gl)) gl[name] = () => 0;
  }
  return {env: {memory}, wasi_snapshot_preview1: wasi, vmia, gl};
}

async function runHelper({module, memory, workerId, stackTop, tlsBase}, postDone) {
  const instance = await WebAssembly.instantiate(module, makeStubs(module, memory));
  const exports = instance.exports;
  if (exports.__stack_pointer) exports.__stack_pointer.value = stackTop;
  if (exports.__wasm_init_tls && tlsBase) exports.__wasm_init_tls(tlsBase);
  exports.vmia_mt_worker_run(workerId);
  postDone({done: true, workerId});
}

if (typeof process !== 'undefined' && process.versions?.node) {
  const {parentPort, workerData} = await import('node:worker_threads');
  await runHelper(workerData, msg => parentPort.postMessage(msg));
} else {
  self.onmessage = async (ev) => {
    await runHelper(ev.data, msg => self.postMessage(msg));
  };
}
