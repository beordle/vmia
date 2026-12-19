// Dedicated pthread worker for multithreaded wasm32-vmia-musl guests on vmia-mt.wasm.
// Supports both one-shot workers (Node fallback) and pre-spawned SharedArrayBuffer pooled
// workers (zero-latency wakeup via Atomics.wait, immune to WebKit nested-Worker fetch deadlocks).

const ESUCCESS = 0, EBADF = 8, EINVAL = 28, ESPIPE = 70;
const monotonicNs = () => BigInt(Math.round(performance.now() * 1e6));
const realtimeNs = () => BigInt(Math.round((performance.timeOrigin + performance.now()) * 1e6));
let NodeWorkerCtor = null;

// SharedArrayBuffer slot layout (16 x int32 = 64 bytes per pooled worker):
//   [0]  state: 0=IDLE, 1=CLAIMING, 2=RUN
//   [1]  proc
//   [2]  threadPtr
//   [3]  fnIdx
//   [4]  stackTop
//   [5]  arg
//   [6]  tlsTp
//   [7]  ctid
//   [8]  guestTlsBase
//   [9]  asyncBase
//   [10] guestGen
//   [11] boundGen (written by worker once bind_guest completes)
//   [12] stopGen  (written by main on process cleanup to unbind worker back to event loop)
export const POOL_STRIDE = 16;

export function poolDispatch(poolI32, poolCount, job) {
  for (let i = 0; i < poolCount; ++i) {
    const base = i * POOL_STRIDE;
    if (Atomics.compareExchange(poolI32, base, 0, 1) === 0) {
      Atomics.store(poolI32, base + 1, job.proc | 0);
      Atomics.store(poolI32, base + 2, job.threadPtr | 0);
      Atomics.store(poolI32, base + 3, job.fnIdx | 0);
      Atomics.store(poolI32, base + 4, job.stackTop | 0);
      Atomics.store(poolI32, base + 5, job.arg | 0);
      Atomics.store(poolI32, base + 6, job.tlsTp | 0);
      Atomics.store(poolI32, base + 7, job.ctid | 0);
      Atomics.store(poolI32, base + 8, job.guestTlsBase | 0);
      Atomics.store(poolI32, base + 9, job.asyncBase | 0);
      Atomics.store(poolI32, base + 10, job.guestGen | 0);
      Atomics.store(poolI32, base, 2);
      Atomics.notify(poolI32, base, 1);
      return i;
    }
  }
  return -1;
}

function makeVmiaStubs(compiled, memory) {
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
  const vk = {};
  for (const {module: from, name} of WebAssembly.Module.imports(compiled)) {
    if (from === 'wasi_snapshot_preview1' && !(name in wasi)) wasi[name] = () => 0;
    else if (from === 'vmia' && !(name in vmia)) vmia[name] = () => 0;
    else if (from === 'gl' && !(name in gl)) gl[name] = () => 0;
    else if (from === 'vk' && !(name in vk)) vk[name] = () => 0;
  }
  return {env: {memory}, wasi_snapshot_preview1: wasi, vmia, gl, vk};
}

let _futexBuf = null;
let _futexI32 = null;
let _futexDV = null;

export function handleSharedFutex(guestMemory, a0, a1, a2, a3) {
  const buf = guestMemory.buffer;
  const addr = Number(a0) >>> 0;
  if ((addr & 3) !== 0 || addr + 4 > buf.byteLength) return -14n; // -EFAULT
  const op = Number(a1) | 0;
  const cmd = op & 0x7f;
  if (buf !== _futexBuf) {
    _futexBuf = buf;
    _futexI32 = new Int32Array(buf);
    _futexDV = new DataView(buf);
  }
  const i32 = _futexI32;
  if (cmd === 0 /* FUTEX_WAIT */ || cmd === 9 /* FUTEX_WAIT_BITSET */) {
    let timeoutMs = Infinity;
    if (a3 !== 0n) {
      const tsAddr = Number(a3) >>> 0;
      if (tsAddr + 16 > buf.byteLength) return -14n;
      const dv = _futexDV;
      const sec = Number(dv.getBigInt64(tsAddr, true));
      const nsec = Number(dv.getBigInt64(tsAddr + 8, true));
      if (sec < 0 || nsec < 0 || nsec >= 1000000000) return -22n; // -EINVAL
      if (cmd === 9) {
        const useRealtime = (op & 0x100 /* FUTEX_CLOCK_REALTIME */) !== 0;
        const nowMs = useRealtime ? (performance.timeOrigin + performance.now()) : performance.now();
        timeoutMs = Math.max(0, sec * 1000 + nsec / 1e6 - nowMs);
      } else {
        timeoutMs = sec * 1000 + nsec / 1e6;
      }
    }
    const r = Atomics.wait(i32, addr >>> 2, Number(a2) | 0, timeoutMs);
    if (r === 'not-equal') return -11n; // -EAGAIN
    if (r === 'timed-out') return -110n; // -ETIMEDOUT
    return 0n;
  }
  if (cmd === 1 /* FUTEX_WAKE */ || cmd === 10 /* FUTEX_WAKE_BITSET */) {
    const count = Math.max(0, Number(a2) | 0);
    return BigInt(Atomics.notify(i32, addr >>> 2, count));
  }
  if (cmd === 3 /* FUTEX_REQUEUE */ || cmd === 4 /* FUTEX_CMP_REQUEUE */) {
    // Wake waiters on uaddr directly (musl pthread_cond_signal/broadcast sets barrier != 2 before requeue)
    const count = Math.max(1, (Number(a2) | 0) + (Number(a3) | 0));
    return BigInt(Atomics.notify(i32, addr >>> 2, count));
  }
  return null; // fall through to kernel
}

class ThreadExit {}

function makeGuestSyscall({
  vx, vmiaMemory, actionPtr, proc, getThreadPtr, guestMemory, getGuestExports,
  poolI32, poolCount, guestGen, fallbackSpawn,
}) {
  const vmiaBytes = () => new Uint8Array(vmiaMemory.buffer);
  const vmiaView = () => new DataView(vmiaMemory.buffer);

  const syncRange = (addr, len, toKernel) => {
    let a = Number(addr) >>> 0;
    let rem = Number(len) >>> 0;
    const gBuf = new Uint8Array(guestMemory.buffer);
    if (a >= gBuf.byteLength || rem === 0) return;
    if (a + rem > gBuf.byteLength) rem = gBuf.byteLength - a;
    while (rem > 0) {
      const chunk = a >>> 16;
      const off = a & 0xffff;
      const take = Math.min(rem, 65536 - off);
      const dst = vx.vmia_native_wasm_chunk(proc, chunk) >>> 0;
      if (dst) {
        const vb = vmiaBytes();
        if (toKernel) vb.set(gBuf.subarray(a, a + take), dst + off);
        else gBuf.set(vb.subarray(dst + off, dst + off + take), a);
      }
      a += take;
      rem -= take;
    }
  };

  const syncCstr = (addr, limit = 4096) => {
    const a = Number(addr) >>> 0;
    const gBuf = new Uint8Array(guestMemory.buffer);
    if (!a || a >= gBuf.byteLength) return;
    const max = Math.min(limit, gBuf.byteLength - a);
    let len = 0;
    while (len < max && gBuf[a + len] !== 0) ++len;
    syncRange(a, Math.min(len + 1, max), true);
  };

  const syncSyscall = (nr, a0, a1, a2, a3, a4, a5, toKernel, retVal) => {
    switch (Number(nr)) {
      case 64: case 68: // write / pwrite64
        if (toKernel && a2 > 0n) syncRange(a1, a2, true);
        return true;
      case 63: case 67: // read / pread64
        if (!toKernel && retVal > 0n) syncRange(a1, retVal, false);
        return true;
      case 66: { // writev
        const cnt = Number(a2) | 0;
        if (toKernel && cnt > 0 && cnt <= 1024) {
          syncRange(a1, cnt * 16, true);
          const dv = new DataView(guestMemory.buffer);
          const base = Number(a1) >>> 0;
          for (let i = 0; i < cnt; ++i) {
            const p = Number(dv.getBigUint64(base + i * 16, true)) >>> 0;
            const l = Number(dv.getBigUint64(base + i * 16 + 8, true)) >>> 0;
            if (p && l) syncRange(p, l, true);
          }
        }
        return true;
      }
      case 56: // openat
        if (toKernel) syncCstr(a1);
        return true;
      case 80: // fstat
        if (!toKernel && retVal === 0n) syncRange(a1, 128, false);
        return true;
      case 113: case 114: // clock_gettime / clock_getres
        if (!toKernel && retVal === 0n && a1) syncRange(a1, 16, false);
        return true;
      case 101: // nanosleep
        if (toKernel && a0) syncRange(a0, 16, true);
        else if (retVal === -4n && a1) syncRange(a1, 16, false);
        return true;
      case 123: // sched_getaffinity
        if (!toKernel && retVal > 0n && a2) syncRange(a2, retVal, false);
        return true;
      case 278: // getrandom
        if (!toKernel && retVal > 0n) syncRange(a0, retVal, false);
        return true;
      case 57: case 62: case 172: case 173: case 174: case 175: case 176: case 177: case 178:
      case 93: case 94: case 124:
        return true;
      default:
        return false;
    }
  };

  return (nr, a0, a1, a2, a3, a4, a5) => {
    const bNr = BigInt(nr), b0 = BigInt(a0), b1 = BigInt(a1), b2 = BigInt(a2),
      b3 = BigInt(a3), b4 = BigInt(a4), b5 = BigInt(a5);
    if (bNr === 98n) {
      const fr = handleSharedFutex(guestMemory, b0, b1, b2, b3);
      if (fr !== null) return fr;
    }
    if (bNr === 101n) { // nanosleep on worker thread: sleep directly via Atomics.wait
      const tsAddr = Number(b0) >>> 0;
      if (tsAddr && tsAddr + 16 <= guestMemory.buffer.byteLength) {
        const dv = new DataView(guestMemory.buffer);
        const ms = Number(dv.getBigInt64(tsAddr, true)) * 1000 + Number(dv.getBigInt64(tsAddr + 8, true)) / 1e6;
        if (ms > 0) {
          const dummy = new Int32Array(new SharedArrayBuffer(4));
          Atomics.wait(dummy, 0, 0, ms);
        }
        return 0n;
      }
    }
    if (bNr === 93n) throw new ThreadExit();
    if (bNr === 0x564d0006n) {
      // Nested pthread spawn from a guest worker thread (e.g. oneTBB propagate_chain_reaction)
      if (typeof vx.vmia_native_wasm_thread_new !== 'function') return -38n;
      const tidPtr = vx.vmia_alloc(4);
      if (!tidPtr) return -12n;
      let childThreadPtr = 0, childTid = 0;
      try {
        childThreadPtr = vx.vmia_native_wasm_thread_new(proc, tidPtr) >>> 0;
        childTid = vmiaView().getUint32(tidPtr, true);
      } finally {
        vx.vmia_free(tidPtr);
      }
      if (!childThreadPtr || !childTid) return -12n;
      const gi32 = new Int32Array(guestMemory.buffer);
      const childPtid = Number(b4) >>> 0;
      const childCtid = Number(b5) >>> 0;
      if (childPtid && childPtid + 4 <= guestMemory.buffer.byteLength) Atomics.store(gi32, childPtid >>> 2, childTid);
      const gx = getGuestExports();
      const gTlsSz = Math.max(64, (gx?.__tls_size?.value ?? 64) >>> 0);
      const alignedTls = (gTlsSz + 15) & ~15;
      let sp = (Number(b1) >>> 0) & ~15;
      sp = (sp - 64) >>> 0;
      const childAsyncBase = sp;
      new Uint8Array(guestMemory.buffer, childAsyncBase, 64).fill(0);
      sp = (sp - alignedTls) >>> 0;
      const childGuestTlsBase = sp;
      new Uint8Array(guestMemory.buffer, childGuestTlsBase, alignedTls).fill(0);
      const job = {
        proc, threadPtr: childThreadPtr, fnIdx: Number(b0) >>> 0,
        stackTop: sp, arg: Number(b2) >>> 0, tlsTp: Number(b3) >>> 0,
        ctid: childCtid, guestTlsBase: childGuestTlsBase, asyncBase: childAsyncBase,
        guestGen,
      };
      if (poolI32 && poolCount > 0) {
        const slotIdx = poolDispatch(poolI32, poolCount, job);
        if (slotIdx >= 0) return BigInt(childTid);
      }
      if (fallbackSpawn) {
        return fallbackSpawn(job, childTid);
      }
      vx.vmia_native_wasm_thread_exit(proc, childThreadPtr);
      return -11n; // -EAGAIN
    }
    syncSyscall(bNr, b0, b1, b2, b3, b4, b5, true, 0n);
    const ret = vx.vmia_native_wasm_syscall_on(proc, getThreadPtr(), bNr, b0, b1, b2, b3, b4, b5, actionPtr);
    const act = vmiaView().getInt32(actionPtr, true);
    if (act === 1) throw new ThreadExit();
    syncSyscall(bNr, b0, b1, b2, b3, b4, b5, false, ret);
    return ret;
  };
}

// Persistent pre-spawned pool worker state (one per Web Worker / Node worker_thread)
let poolCtx = null;

function initPoolWorker(msg, postMsg) {
  const {slot, poolBuf, poolCount, vmiaModule, vmiaMemory, vmiaStackTop, vmiaTlsBase} = msg;
  const vmiaInst = new WebAssembly.Instance(vmiaModule, makeVmiaStubs(vmiaModule, vmiaMemory));
  const vx = vmiaInst.exports;
  if (vx.__stack_pointer) vx.__stack_pointer.value = vmiaStackTop;
  if (vx.__wasm_init_tls && vmiaTlsBase) vx.__wasm_init_tls(vmiaTlsBase);
  const actionPtr = vx.vmia_alloc(4);
  poolCtx = {
    slot,
    poolI32: new Int32Array(poolBuf),
    poolCount,
    vmiaModule,
    vmiaMemory,
    vx,
    actionPtr,
  };
  postMsg({type: 'pool_ready', slot});
}

function bindAndLoopPoolWorker(msg, postMsg) {
  if (!poolCtx) return;
  const {slot, poolI32, poolCount, vmiaMemory, vx, actionPtr} = poolCtx;
  const {guestGen, proc, guestModule, guestMemory} = msg;
  const base = slot * POOL_STRIDE;

  let curThreadPtr = 0;
  let gx = null;
  let asyncGlobal = null;
  const guestSyscall = makeGuestSyscall({
    vx, vmiaMemory, actionPtr, proc,
    getThreadPtr: () => curThreadPtr,
    guestMemory,
    getGuestExports: () => gx,
    poolI32, poolCount, guestGen,
    fallbackSpawn: null,
  });

  const vmiaImports = {syscall: guestSyscall};
  const needsAsyncBase = WebAssembly.Module.imports(guestModule)
    .some(i => i.module === 'vmia' && i.name === '__async_base');
  if (needsAsyncBase) {
    asyncGlobal = new WebAssembly.Global({value: 'i32', mutable: true}, 0);
    vmiaImports.__async_base = asyncGlobal;
  }
  const guestInst = new WebAssembly.Instance(guestModule, {
    env: {memory: guestMemory},
    vmia: vmiaImports,
  });
  gx = guestInst.exports;
  Atomics.store(poolI32, base + 11, guestGen | 0);

  // Synchronous dispatch loop: wakes in microseconds via Atomics.wait until stopGen >= guestGen
  while (Atomics.load(poolI32, base + 12) < guestGen) {
    const st = Atomics.load(poolI32, base);
    if (st === 2) {
      const jobGen = Atomics.load(poolI32, base + 10);
      if (jobGen !== guestGen) {
        Atomics.store(poolI32, base, 0);
        continue;
      }
      curThreadPtr = Atomics.load(poolI32, base + 2) >>> 0;
      const fnIdx = Atomics.load(poolI32, base + 3) >>> 0;
      const stackTop = Atomics.load(poolI32, base + 4) >>> 0;
      const arg = Atomics.load(poolI32, base + 5) >>> 0;
      const tlsTp = Atomics.load(poolI32, base + 6) >>> 0;
      const ctid = Atomics.load(poolI32, base + 7) >>> 0;
      const guestTlsBase = Atomics.load(poolI32, base + 8) >>> 0;
      const asyncBase = Atomics.load(poolI32, base + 9) >>> 0;
      if (gx.__stack_pointer) gx.__stack_pointer.value = stackTop;
      if (gx.__wasm_init_tls && guestTlsBase) gx.__wasm_init_tls(guestTlsBase);
      if (asyncGlobal) asyncGlobal.value = asyncBase;
      try {
        gx.__vmia_thread_entry(fnIdx, arg, tlsTp, ctid);
      } catch (e) {
        const msgStr = String(e?.stack || e);
        if (!(e instanceof ThreadExit) && !msgStr.includes('__unmapself')) {
          postMsg({type: 'error', threadPtr: curThreadPtr, message: msgStr});
        }
      } finally {
        if (ctid && ctid + 4 <= guestMemory.buffer.byteLength) {
          const gi32 = new Int32Array(guestMemory.buffer);
          Atomics.store(gi32, ctid >>> 2, 0);
          Atomics.notify(gi32, ctid >>> 2, 1);
        }
        vx.vmia_native_wasm_thread_exit(proc, curThreadPtr);
        curThreadPtr = 0;
        Atomics.store(poolI32, base, 0);
      }
    } else if (st === 0) {
      Atomics.wait(poolI32, base, 0, 50);
    } else {
      Atomics.wait(poolI32, base, st, 1);
    }
  }
}

async function runGuestThread(msg, postMsg) {
  try {
    const {
      vmiaModule, vmiaMemory, vmiaStackTop, vmiaTlsBase,
      proc, threadPtr, guestModule, guestMemory,
      fnIdx, stackTop, arg, tlsTp, ctid, guestTlsBase, asyncBase,
    } = msg;

    const vmiaInst = new WebAssembly.Instance(vmiaModule, makeVmiaStubs(vmiaModule, vmiaMemory));
    const vx = vmiaInst.exports;
    if (vx.__stack_pointer) vx.__stack_pointer.value = vmiaStackTop;
    if (vx.__wasm_init_tls && vmiaTlsBase) vx.__wasm_init_tls(vmiaTlsBase);
    const actionPtr = vx.vmia_alloc(4);
    let gx = null;

    const fallbackSpawn = (job, childTid) => {
      const vStackSz = 256 * 1024;
      const vTlsSz = Math.max(64, vx.__tls_size?.value ?? 1024);
      const vStackBase = vx.vmia_mt_alloc(vStackSz);
      const vStackTop = (vStackBase + vStackSz) & ~15;
      const vTlsBase = vx.vmia_mt_alloc(vTlsSz);
      const childPayload = {
        vmiaModule, vmiaMemory, vmiaStackTop: vStackTop, vmiaTlsBase: vTlsBase,
        proc: job.proc, threadPtr: job.threadPtr, guestModule, guestMemory,
        fnIdx: job.fnIdx, stackTop: job.stackTop, arg: job.arg,
        tlsTp: job.tlsTp, ctid: job.ctid,
        guestTlsBase: job.guestTlsBase, asyncBase: job.asyncBase,
      };
      let cw = null;
      const onChildMsg = m => { if (m && m.type === 'done') cw?.terminate?.(); };
      if (NodeWorkerCtor) {
        cw = new NodeWorkerCtor(new URL(import.meta.url), {workerData: childPayload, execArgv: []});
        cw.on('message', onChildMsg);
        return BigInt(childTid);
      } else if (typeof Worker === 'function') {
        cw = new Worker(import.meta.url, {type: 'module'});
        cw.onmessage = ev => onChildMsg(ev.data);
        cw.postMessage(childPayload);
        return BigInt(childTid);
      }
      vx.vmia_native_wasm_thread_exit(proc, job.threadPtr);
      return -38n;
    };

    const guestSyscall = makeGuestSyscall({
      vx, vmiaMemory, actionPtr, proc,
      getThreadPtr: () => threadPtr,
      guestMemory,
      getGuestExports: () => gx,
      poolI32: null, poolCount: 0, guestGen: 0,
      fallbackSpawn,
    });

    const vmiaImports = {syscall: guestSyscall};
    const needsAsyncBase = WebAssembly.Module.imports(guestModule)
      .some(i => i.module === 'vmia' && i.name === '__async_base');
    if (needsAsyncBase) {
      vmiaImports.__async_base = new WebAssembly.Global({value: 'i32', mutable: true}, asyncBase || 0);
    }
    const guestInst = new WebAssembly.Instance(guestModule, {
      env: {memory: guestMemory},
      vmia: vmiaImports,
    });
    gx = guestInst.exports;
    if (gx.__stack_pointer) gx.__stack_pointer.value = stackTop >>> 0;
    if (gx.__wasm_init_tls && guestTlsBase) gx.__wasm_init_tls(guestTlsBase >>> 0);

    try {
      gx.__vmia_thread_entry(fnIdx >>> 0, arg >>> 0, tlsTp >>> 0, ctid >>> 0);
    } catch (e) {
      const msgStr = String(e?.stack || e);
      if (!(e instanceof ThreadExit) && !msgStr.includes('__unmapself')) {
        postMsg({type: 'error', threadPtr, message: msgStr});
      }
    } finally {
      if (ctid && ctid + 4 <= guestMemory.buffer.byteLength) {
        const gi32 = new Int32Array(guestMemory.buffer);
        Atomics.store(gi32, ctid >>> 2, 0);
        Atomics.notify(gi32, ctid >>> 2, 1);
      }
      vx.vmia_free(actionPtr);
      vx.vmia_native_wasm_thread_exit(proc, threadPtr);
      postMsg({type: 'done', threadPtr});
    }
  } catch (e) {
    postMsg({type: 'error', threadPtr: msg?.threadPtr, message: String(e?.stack || e)});
  }
}

function handleMessage(msg, postMsg) {
  if (!msg) return;
  if (msg.mode === 'pool') {
    initPoolWorker(msg, postMsg);
  } else if (msg.type === 'bind_guest') {
    bindAndLoopPoolWorker(msg, postMsg);
  } else if (msg.guestModule) {
    runGuestThread(msg, postMsg);
  }
}

// Only claim self.onmessage when this module is the Web Worker entry script itself —
// NOT when vmia.mjs statically imports { handleSharedFutex, poolDispatch, POOL_STRIDE }
// inside another Web Worker (such as exec_worker.js, desktop_worker.js, or embed/web/worker.mjs).
if (typeof self !== 'undefined' && typeof self.postMessage === 'function' &&
    typeof self.location?.href === 'string' && self.location.href === import.meta.url) {
  self.onmessage = ev => { handleMessage(ev.data, m => self.postMessage(m)); };
} else if (typeof process !== 'undefined' && process.versions?.node) {
  import('node:worker_threads').then(({parentPort, workerData, Worker}) => {
    NodeWorkerCtor = Worker;
    if (workerData && (workerData.mode === 'pool' || workerData.guestModule)) {
      handleMessage(workerData, m => parentPort.postMessage(m));
    }
    if (parentPort) {
      parentPort.on('message', msg => { handleMessage(msg, m => parentPort.postMessage(m)); });
    }
  });
}
