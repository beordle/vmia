// The threads of a native wasm32 guest that run in workers of their own: what the thread that asks
// for one (vmia.mjs, native_wasm_mt_worker.mjs) prepares before thread_spawner.mjs starts it.

const ENOMEM = 12, EFAULT = 14, ENOSYS = 38;
const ASYNC_SAVE_BYTES = 4096; // The Asyncify state at the top of the stack, as wasm32_vm.c has it.

// A thread of the kernel's for the guest's: a description that can be posted to a worker, or a
// negative errno. `guest` is {exports, kernelMemory, proc, program, stwSab}: the caller's instance of
// the kernel, its memory, the process, the number of the program it runs (vmia.mjs) and what stops its threads for a snapshot ([0] the state, [1] threads
// that parked, [2] threads that run).
export function describeGuestThread({exports, kernelMemory, proc, program, stwSab}, fields) {
  if (typeof exports.vmia_native_wasm_thread_new !== 'function') return -ENOSYS;
  const at = exports.vmia_alloc(4) >>> 0;
  if (!at) return -ENOMEM;
  const threadPtr = exports.vmia_native_wasm_thread_new(proc, at) >>> 0;
  const tid = new DataView(kernelMemory.buffer).getUint32(at, true);
  exports.vmia_free(at);
  if (!threadPtr) return -ENOMEM;
  const workerStateSab = new SharedArrayBuffer(16); // [0] the stack pointer it parked with, [1] parked
  Atomics.store(new Int32Array(workerStateSab), 0, fields.stackTop | 0);
  Atomics.add(new Int32Array(stwSab), 2, 1);
  return {proc, program, threadPtr, tid, stwSab, workerStateSab, restoring: false, ...fields};
}

// VNR_VMIA_THREAD_SPAWN(function, stack, argument, tls, ptid, ctid): its Asyncify state and TLS block
// come off the top of the stack the guest gave.
export function newGuestThread(guest, a0, a1, a2, a3, a4, a5) {
  const word = value => Number(value) >>> 0;
  const {guestMemory} = guest;
  const tlsSize = (Math.max(64, guest.tlsSize >>> 0) + 15) & ~15;
  const asyncBase = (word(a1) & ~15) - ASYNC_SAVE_BYTES;
  const guestTlsBase = asyncBase - tlsSize;
  if (guestTlsBase <= 0 || word(a1) > guestMemory.buffer.byteLength) return -EFAULT;
  new Uint8Array(guestMemory.buffer, guestTlsBase, tlsSize + ASYNC_SAVE_BYTES).fill(0);
  const thread = describeGuestThread(guest, {
    fnIdx: word(a0), stackTop: guestTlsBase, arg: word(a2), tlsTp: word(a3), ctid: word(a5), guestTlsBase, asyncBase,
  });
  const ptid = word(a4);
  if (typeof thread === 'object' && ptid && ptid + 4 <= guestMemory.buffer.byteLength)
    Atomics.store(new Int32Array(guestMemory.buffer), ptid >>> 2, thread.tid);
  return thread;
}

// This worker's end of the channel to who made it, in Node or a browser. Call it before anything the
// module waits for: a browser drops what arrives before there is a listener.
export function workerPort() {
  if (typeof process !== 'undefined' && process.versions?.node) {
    return import('node:worker_threads').then(({parentPort}) => ({
      post: message => parentPort.postMessage(message),
      listen: listener => parentPort.on('message', listener),
    }));
  }
  const early = [];
  let listener = null;
  self.onmessage = event => { if (listener) listener(event.data); else early.push(event.data); };
  return {
    post: message => self.postMessage(message),
    listen(next) {
      listener = next;
      for (const message of early.splice(0)) next(message);
    },
  };
}

// A module worker, in Node or a browser: {post, terminate}. `onError` is told why one could not start.
export async function workerFactory() {
  const node = typeof process !== 'undefined' && process.versions?.node ? await import('node:worker_threads') : null;
  if (!node && typeof Worker !== 'function') return null;
  return (url, onMessage, onError) => {
    if (node) {
      const worker = new node.Worker(url, {execArgv: []});
      worker.on('message', onMessage);
      worker.on('error', onError);
      return {post: message => worker.postMessage(message), terminate: () => worker.terminate()};
    }
    const worker = new Worker(url, {type: 'module'});
    worker.onmessage = event => onMessage(event.data);
    worker.onerror = event => onError(new Error(event.message || `${url} did not load`));
    return {post: message => worker.postMessage(message), terminate: () => worker.terminate()};
  };
}
