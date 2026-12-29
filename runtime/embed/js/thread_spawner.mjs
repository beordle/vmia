// The worker that starts and ends the threads of native wasm32 guests (native_wasm_mt_worker.mjs).
//
// A browser starts a worker from the event loop of the thread that made it. A guest's thread that
// makes another and then waits for it sleeps in Atomics.wait with its event loop stopped, so in
// WebKit the new worker would never start and both would wait for good. This worker runs no guest
// code and never waits: whoever wants a thread posts a message here, which needs no event loop, and
// may sleep at once. So there is no limit to the threads and no need to make them ahead.
//
// It owns the workers and the kernel stack and TLS of each. A thread that ends leaves both to the next.
//
//   in   {init: {module, memory, stackTop, tlsBase, idle, hostfs, swap}}
//        {type: 'spawn', thread, guestModule, guestMemory}   from vmia.mjs, or from a guest's thread
//        {type: 'drop', program}                             it is gone, and its threads are to go
//        {type: 'end'}
//   out  {type: 'ready'}, {type: 'ended'}
//        {type: 'started', thread}   a guest's thread asked for it
//        {type: 'gone', tid}, {type: 'error', tid, message}

import {workerFactory, workerPort} from './guest_thread.mjs';
import {kernelStubs} from './kernel_stubs.mjs';

const STACK_BYTES = 256 * 1024;

const port = await workerPort();
const newWorker = await workerFactory();
let kernel = null, setup = null, tlsBytes = 0;
const running = new Set(), idle = [];

function start({init}) {
  setup = init;
  kernel = new WebAssembly.Instance(init.module, kernelStubs(init.module, init.memory)).exports;
  kernel.__stack_pointer.value = init.stackTop;
  kernel.__wasm_init_tls?.(init.tlsBase);
  tlsBytes = Math.max(64, kernel.__tls_size?.value ?? 1024);
  port.post({type: 'ready'});
}

// The end of a thread whose worker did not get to run it: what runGuestThread does after one that ran.
function abandon({thread, guestMemory}) {
  const words = new Int32Array(guestMemory.buffer), stw = new Int32Array(thread.stwSab);
  if (thread.ctid && thread.ctid + 4 <= guestMemory.buffer.byteLength) {
    Atomics.store(words, thread.ctid >>> 2, 0);
    Atomics.notify(words, thread.ctid >>> 2, 1);
  }
  Atomics.sub(stw, 2, 1);
  Atomics.notify(stw, 1, 1);
  kernel.vmia_native_wasm_thread_exit(thread.proc, thread.threadPtr);
}

function discard(slot) {
  slot.worker.terminate();
  kernel.vmia_free(slot.stack);
  kernel.vmia_free(slot.tls);
}

function newSlot() {
  const stack = kernel.vmia_mt_alloc(STACK_BYTES) >>> 0, tls = kernel.vmia_mt_alloc(tlsBytes) >>> 0;
  const slot = {worker: null, stack, tls, job: null};
  const over = (failure, reusable) => {
    const {job} = slot;
    if (!job) return;
    slot.job = null;
    running.delete(slot);
    if (failure) {
      port.post({type: 'error', tid: job.thread.tid, message: failure});
      abandon(job);
    }
    port.post({type: 'gone', tid: job.thread.tid});
    if (reusable && idle.length < setup.idle) idle.push(slot);
    else discard(slot);
  };
  slot.worker = newWorker(new URL('./native_wasm_mt_worker.mjs', import.meta.url), message => {
    if (!slot.job) return; // It was dropped.
    if (message.type === 'done') over(null, true);
    else if (message.type === 'failed') over(message.message, false);
    else if (message.type === 'error') port.post({type: 'error', tid: slot.job.thread.tid, message: message.message});
    else if (message.type === 'spawn') {
      port.post({type: 'started', thread: message.thread});
      spawn(message);
    }
  }, error => over(String(error?.stack || error), false));
  return slot;
}

function spawn({thread, guestModule, guestMemory}) {
  const slot = idle.pop() ?? newSlot();
  slot.job = {thread, guestMemory};
  running.add(slot);
  slot.worker.post({
    ...thread, guestModule, guestMemory, vmiaModule: setup.module, vmiaMemory: setup.memory,
    vmiaStackTop: (slot.stack + STACK_BYTES) & ~15, vmiaTlsBase: slot.tls, hostfs: setup.hostfs, swap: setup.swap,
  });
}

// The worker may still be in the kernel's code while it is being stopped, so its stack is not given back.
const stop = slot => {
  slot.job = null;
  running.delete(slot);
  return slot.worker.terminate();
};

port.listen(async message => {
  if (message.init) start(message);
  else if (message.type === 'spawn') spawn(message);
  else if (message.type === 'drop') {
    for (const slot of [...running]) if (slot.job.thread.program === message.program) stop(slot);
  } else if (message.type === 'end') {
    await Promise.all([...running, ...idle].map(stop));
    port.post({type: 'ended'});
  }
});
