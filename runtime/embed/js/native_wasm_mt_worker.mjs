// Dedicated pthread worker for multithreaded wasm32-vmia-musl guests on vmia-mt.wasm.
// Runs in Node worker_threads or browser Web Worker, sharing both vmia-mt.wasm's
// SharedArrayBuffer memory and the guest's SharedArrayBuffer memory.

const ESUCCESS = 0, EBADF = 8, EINVAL = 28, ESPIPE = 70;
const monotonicNs = () => BigInt(Math.round(performance.now() * 1e6));
const realtimeNs = () => BigInt(Math.round((performance.timeOrigin + performance.now()) * 1e6));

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

export function handleSharedFutex(guestMemory, a0, a1, a2, a3, stw = null) {
  const addr = Number(a0) >>> 0;
  if ((addr & 3) !== 0 || addr + 4 > guestMemory.buffer.byteLength) return -14n; // -EFAULT
  const op = Number(a1) | 0;
  const cmd = op & 0x7f;
  const i32 = new Int32Array(guestMemory.buffer);
  if (cmd === 0 /* FUTEX_WAIT */ || cmd === 9 /* FUTEX_WAIT_BITSET */) {
    let timeoutMs = Infinity;
    if (a3 !== 0n) {
      const tsAddr = Number(a3) >>> 0;
      if (tsAddr + 16 > guestMemory.buffer.byteLength) return -14n;
      const dv = new DataView(guestMemory.buffer);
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
    if (stw) {
      const deadline = Number.isFinite(timeoutMs) ? performance.now() + timeoutMs : Infinity;
      while (true) {
        if (Atomics.load(stw, 0) === 1) return 'stw';
        const rem = Number.isFinite(deadline) ? Math.max(0, deadline - performance.now()) : 20;
        const r = Atomics.wait(i32, addr >>> 2, Number(a2) | 0, Math.min(rem, 20));
        if (r === 'not-equal') return -11n; // -EAGAIN
        if (r === 'ok') return 0n;
        if (Atomics.load(stw, 0) === 1) return 'stw';
        if (Number.isFinite(deadline) && performance.now() >= deadline) return -110n; // -ETIMEDOUT
      }
    }
    const r = Atomics.wait(i32, addr >>> 2, Number(a2) | 0, timeoutMs);
    if (r === 'not-equal') return -11n; // -EAGAIN
    if (r === 'timed-out') return -110n; // -ETIMEDOUT
    return 0n;
  }
  if (cmd === 1 /* FUTEX_WAKE */ || cmd === 3 /* FUTEX_REQUEUE */ || cmd === 10 /* FUTEX_WAKE_BITSET */) {
    const count = cmd === 3 ? Infinity : Math.max(0, Number(a2) | 0);
    return BigInt(Atomics.notify(i32, addr >>> 2, count));
  }
  return null; // fall through to kernel
}

async function runGuestThread(msg, postMsg) {
  const {
    vmiaModule, vmiaMemory, vmiaStackTop, vmiaTlsBase,
    proc, threadPtr, guestModule, guestMemory,
    fnIdx, stackTop, arg, tlsTp, ctid, guestTlsBase, asyncBase,
    stwSab, workerStateSab, restoring,
  } = msg;
  const stw = stwSab ? new Int32Array(stwSab) : null;
  const ws = workerStateSab ? new Int32Array(workerStateSab) : null;

  const vmiaInst = new WebAssembly.Instance(vmiaModule, makeVmiaStubs(vmiaModule, vmiaMemory));
  const vx = vmiaInst.exports;
  if (vx.__stack_pointer) vx.__stack_pointer.value = vmiaStackTop;
  if (vx.__wasm_init_tls && vmiaTlsBase) vx.__wasm_init_tls(vmiaTlsBase);

  const actionPtr = vx.vmia_alloc(4);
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

  class ThreadExit {}
  let parkAfterUnwind = false;
  let exitedViaStw = false;
  const triggerStwUnwind = (retVal) => {
    parkAfterUnwind = true;
    const dv = new DataView(guestMemory.buffer);
    dv.setInt32(asyncBase, 1, true); // UNWINDING
    dv.setInt32(asyncBase + 4, asyncBase + 24, true);
    dv.setBigInt64(asyncBase + 8, BigInt(retVal), true);
    dv.setInt32(asyncBase + 16, 0, true);
  };

  const guestSyscall = (nr, a0, a1, a2, a3, a4, a5) => {
    const bNr = BigInt(nr), b0 = BigInt(a0), b1 = BigInt(a1), b2 = BigInt(a2),
      b3 = BigInt(a3), b4 = BigInt(a4), b5 = BigInt(a5);
    // Loop-fuel preemption hook: park cleanly if STW snapshot requested!
    if (Number(bNr) === 0x564d0005 && b1 === 0n && b2 === 0n) {
      if (stw && asyncBase && Atomics.load(stw, 0) === 1) triggerStwUnwind(0n);
      return 0n;
    }
    if (bNr === 98n) {
      const fr = handleSharedFutex(guestMemory, b0, b1, b2, b3, stw);
      if (fr === 'stw') {
        if (asyncBase) triggerStwUnwind(0n);
        return 0n;
      }
      if (fr !== null) {
        if (stw && asyncBase && Atomics.load(stw, 0) === 1) triggerStwUnwind(fr);
        return fr;
      }
    }
    if (bNr === 101n) { // nanosleep on worker thread: sleep in 20ms slices so STW parks promptly
      const tsAddr = Number(b0) >>> 0;
      if (tsAddr && tsAddr + 16 <= guestMemory.buffer.byteLength) {
        const dv = new DataView(guestMemory.buffer);
        const ms = Number(dv.getBigInt64(tsAddr, true)) * 1000 + Number(dv.getBigInt64(tsAddr + 8, true)) / 1e6;
        if (ms > 0) {
          const dummy = new Int32Array(new SharedArrayBuffer(4));
          const deadline = performance.now() + ms;
          while (true) {
            if (stw && asyncBase && Atomics.load(stw, 0) === 1) {
              triggerStwUnwind(0n);
              return 0n;
            }
            const rem = deadline - performance.now();
            if (rem <= 0) break;
            Atomics.wait(dummy, 0, 0, stw ? Math.min(rem, 20) : rem);
          }
        }
        return 0n;
      }
    }
    if (bNr === 93n) throw new ThreadExit();
    if (bNr === 0x564d0006n) return -38n; // nested thread spawn not yet supported from helper thread
    syncSyscall(bNr, b0, b1, b2, b3, b4, b5, true, 0n);
    const ret = vx.vmia_native_wasm_syscall_on(proc, threadPtr, bNr, b0, b1, b2, b3, b4, b5, actionPtr);
    const act = vmiaView().getInt32(actionPtr, true);
    if (act === 1) throw new ThreadExit();
    syncSyscall(bNr, b0, b1, b2, b3, b4, b5, false, ret);
    if (stw && asyncBase && Atomics.load(stw, 0) === 1) {
      triggerStwUnwind(ret);
      return 0n;
    }
    return ret;
  };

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
  const gx = guestInst.exports;
  if (gx.__stack_pointer) gx.__stack_pointer.value = stackTop >>> 0;
  if (restoring) {
    if (gx.__tls_base instanceof WebAssembly.Global && guestTlsBase) {
      try { gx.__tls_base.value = guestTlsBase >>> 0; } catch {}
    }
  } else if (gx.__wasm_init_tls && guestTlsBase) {
    gx.__wasm_init_tls(guestTlsBase >>> 0);
  }

  try {
    let rewinding = !!restoring;
    while (true) {
      if (rewinding && asyncBase) {
        const dv = new DataView(guestMemory.buffer);
        dv.setInt32(asyncBase, 2, true); // REWINDING (keep saved async_sp at asyncBase + 4!)
        rewinding = false;
      }
      gx.__vmia_thread_entry(fnIdx >>> 0, arg >>> 0, tlsTp >>> 0, ctid >>> 0);
      if (parkAfterUnwind && stw) {
        parkAfterUnwind = false;
        if (gx.__stack_pointer && ws) Atomics.store(ws, 0, gx.__stack_pointer.value >>> 0);
        if (ws) Atomics.store(ws, 1, 1);
        Atomics.add(stw, 1, 1);
        Atomics.notify(stw, 1, 1);
        while (Atomics.load(stw, 0) === 1) {
          Atomics.wait(stw, 0, 1, 50);
        }
        const nextState = Atomics.load(stw, 0);
        if (ws) Atomics.store(ws, 1, 0);
        Atomics.sub(stw, 1, 1);
        Atomics.notify(stw, 1, 1);
        if (nextState === 3 /* STW_EXIT */) {
          exitedViaStw = true;
          break;
        }
        rewinding = true;
        continue;
      }
      break;
    }
  } catch (e) {
    if (!(e instanceof ThreadExit)) {
      postMsg({type: 'error', threadPtr, message: String(e?.stack || e)});
    }
  } finally {
    // Linux CLONE_CHILD_CLEARTID: clear *ctid = 0 and futex-wake (NOT on STW snapshot exit!)
    if (!exitedViaStw && ctid && ctid + 4 <= guestMemory.buffer.byteLength) {
      const gi32 = new Int32Array(guestMemory.buffer);
      Atomics.store(gi32, ctid >>> 2, 0);
      Atomics.notify(gi32, ctid >>> 2, 1);
    }
    if (stw) {
      Atomics.sub(stw, 2, 1); // activeWorkers--
      Atomics.notify(stw, 1, 1);
    }
    vx.vmia_free(actionPtr);
    vx.vmia_native_wasm_thread_exit(proc, threadPtr);
    postMsg({type: 'done', threadPtr});
  }
}

if (typeof self !== 'undefined' && typeof self.postMessage === 'function') {
  self.onmessage = ev => { runGuestThread(ev.data, m => self.postMessage(m)); };
} else if (typeof process !== 'undefined' && process.versions?.node) {
  import('node:worker_threads').then(({parentPort, workerData}) => {
    if (workerData && workerData.guestModule) {
      runGuestThread(workerData, m => parentPort.postMessage(m));
    } else if (parentPort) {
      parentPort.on('message', msg => { runGuestThread(msg, m => parentPort.postMessage(m)); });
    }
  });
}
