// M:N helper worker for vmia-mt.wasm (runs in Node worker_threads or browser Web Worker).
// Shares the same WebAssembly.Module and SharedArrayBuffer-backed WebAssembly.Memory as Worker 0,
// initializes its own C stack (__stack_pointer) and TLS (__wasm_init_tls), maintains its own
// per-worker AOT WebAssembly.Table + WebAssembly.Instance(aotModule) (sharing V8/JSC compiled
// machine code while isolating per-worker G_RAS / G_STK / G_TLS globals), and pulls guest threads
// from core/sched/sched.h in parallel via vmia_mt_worker_step(workerId).

import {audioImports} from './audio.mjs';

const ESUCCESS = 0, EBADF = 8, EINVAL = 28, ESPIPE = 70;
let mainTimeOrigin = performance.timeOrigin;
const monotonicNs = () => BigInt(Math.max(0, Math.round((performance.timeOrigin - mainTimeOrigin + performance.now()) * 1e6)));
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

let nodeFs = null;
if (typeof process !== 'undefined' && process.versions?.node) {
  nodeFs = await import('node:fs');
}

function makeSyncRangeReader(url, totalSize, blockBytes = 1048576, maxBlocks = 128) {
  if (nodeFs && url.startsWith('file://')) {
    const fd = nodeFs.openSync(new URL(url), 'r');
    return (offset, length, dst) => {
      let done = 0;
      const base = Number(offset);
      while (done < length) {
        const n = nodeFs.readSync(fd, dst, done, length - done, base + done);
        if (n <= 0) return -5;
        done += n;
      }
      return 0;
    };
  }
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

function makeSyncHostFS(config, memory) {
  if (!config || !config.baseUrl || typeof XMLHttpRequest === 'undefined') {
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
  const baseUrl = String(config.baseUrl).replace(/\/+$/, '');
  const token = config.token ? String(config.token) : '';
  const dec = new TextDecoder();
  const enc = new TextEncoder();
  const readStr = (ptr, len) => {
    const p = ptr >>> 0, n = len >>> 0;
    if (!n) return '';
    // Copy out of SharedArrayBuffer before TextDecoder.decode (V8/JSC reject shared views).
    return dec.decode(new Uint8Array(memory.buffer, p, n).slice());
  };
  const syncReq = (op, queryObj, bodyBytes) => {
    const params = token ? {token, ...queryObj} : queryObj;
    const qs = new URLSearchParams(params).toString();
    const xhr = new XMLHttpRequest();
    xhr.open(bodyBytes ? 'POST' : 'GET', `${baseUrl}/${op}?${qs}`, false);
    if (op === 'pread') xhr.responseType = 'arraybuffer';
    xhr.send(bodyBytes || null);
    return xhr;
  };
  return {
    hostfs_available: () => 1,
    hostfs_stat: (pathPtr, pathLen, sizeOut, isDirOut, mtimeOut) => {
      const x = syncReq('fstat', {path: readStr(pathPtr, pathLen)});
      if (x.status !== 200) return -1;
      const info = JSON.parse(x.responseText);
      const dv = new DataView(memory.buffer);
      if (sizeOut) dv.setBigUint64(sizeOut >>> 0, BigInt(info.size || 0), true);
      if (isDirOut) {
        const kind = info.isSymlink ? 2 : (info.isDir ? 1 : 0);
        const mode = info.mode ? (info.mode & 0o7777) : 0;
        dv.setInt32(isDirOut >>> 0, kind | (mode << 8), true);
      }
      if (mtimeOut) dv.setBigInt64(mtimeOut >>> 0, BigInt(info.mtime || 0), true);
      return 0;
    },
    hostfs_open: (pathPtr, pathLen, create, truncate) =>
      syncReq('open', {
        path: readStr(pathPtr, pathLen),
        create: create ? '1' : '0',
        truncate: truncate ? '1' : '0',
      }).status === 200 ? 0 : -1,
    hostfs_pread: (pathPtr, pathLen, offset, dstPtr, len) => {
      const x = syncReq('pread', {
        path: readStr(pathPtr, pathLen),
        offset: String(Number(offset)),
        length: String(len >>> 0),
      });
      if (x.status !== 200) return -1;
      const src = new Uint8Array(x.response);
      const n = Math.min(src.byteLength, len >>> 0);
      if (n > 0) new Uint8Array(memory.buffer, dstPtr >>> 0, n).set(src.subarray(0, n));
      return n;
    },
    hostfs_pwrite: (pathPtr, pathLen, offset, srcPtr, len) => {
      const n = len >>> 0;
      const slice = new Uint8Array(memory.buffer, srcPtr >>> 0, n).slice();
      const x = syncReq('pwrite', {
        path: readStr(pathPtr, pathLen),
        offset: String(Number(offset)),
      }, slice);
      return x.status === 200 ? n : -1;
    },
    hostfs_ftruncate: (pathPtr, pathLen, size) =>
      syncReq('ftruncate', {path: readStr(pathPtr, pathLen), size: String(Number(size))}).status === 200 ? 0 : -1,
    hostfs_unlink: (pathPtr, pathLen) =>
      syncReq('unlink', {path: readStr(pathPtr, pathLen)}).status === 200 ? 0 : -1,
    hostfs_mkdir: (pathPtr, pathLen) =>
      syncReq('mkdir', {path: readStr(pathPtr, pathLen)}).status === 200 ? 0 : -1,
    hostfs_readdir: (pathPtr, pathLen, dstPtr, cap) => {
      const x = syncReq('readdir', {path: readStr(pathPtr, pathLen)});
      if (x.status !== 200) return -1;
      const entries = (JSON.parse(x.responseText).entries) || [];
      const out = new Uint8Array(memory.buffer, dstPtr >>> 0, cap >>> 0);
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
      syncReq('symlink', {target: readStr(tPtr, tLen), path: readStr(pPtr, pLen)}).status === 200 ? 0 : -1,
    hostfs_readlink: (pPtr, pLen, outPtr, cap) => {
      const x = syncReq('readlink', {path: readStr(pPtr, pLen)});
      if (x.status !== 200) return -1;
      const target = JSON.parse(x.responseText).target ?? '';
      const tb = enc.encode(String(target));
      const n = Math.min(tb.length, cap >>> 0);
      if (n > 0) new Uint8Array(memory.buffer, outPtr >>> 0, n).set(tb.subarray(0, n));
      return n;
    },
    hostfs_rename: (fPtr, fLen, tPtr, tLen) =>
      syncReq('rename', {from: readStr(fPtr, fLen), to: readStr(tPtr, tLen)}).status === 200 ? 0 : -1,
    hostfs_chmod: (pPtr, pLen, mode) =>
      syncReq('chmod', {path: readStr(pPtr, pLen), mode: String(mode >>> 0)}).status === 200 ? 0 : -1,
  };
}

function makeStubs(compiled, memory, aotCall, getImageRead, getSnapshotRead, hostfsConfig, nativeWasmHooks, audio, output) {
  const bytes = () => new Uint8Array(memory.buffer);
  const view = () => new DataView(memory.buffer);
  const wasi = {
    fd_write: (fd, iovs, count, written) => {
      if (fd !== 1 && fd !== 2) return EBADF;
      const parts = Array.from({length: count}, (_, i) => // copies: the memory is shared
        bytes().slice(view().getUint32(iovs + 8 * i, true), view().getUint32(iovs + 8 * i, true) + view().getUint32(iovs + 8 * i + 4, true)));
      const all = new Uint8Array(parts.reduce((sum, part) => sum + part.length, 0));
      let at = 0;
      for (const part of parts) all.set(part, at), at += part.length;
      if (at) output(fd, all);
      view().setUint32(written, at, true);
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
    ...audioImports(audio, bytes),
    image_read: (offset, length, dstPtr) => {
      const reader = getImageRead();
      if (!reader) return -5;
      const dst = bytes().subarray(dstPtr >>> 0, (dstPtr >>> 0) + (length >>> 0));
      return reader(offset, length >>> 0, dst) | 0;
    },
    ...makeSyncHostFS(hostfsConfig, memory),
    snapshot_read: (offset, length, dstPtr) => {
      const reader = getSnapshotRead();
      if (!reader) return -5;
      const dst = bytes().subarray(dstPtr >>> 0, (dstPtr >>> 0) + (length >>> 0));
      return reader(offset, length >>> 0, dst) | 0;
    },
    native_wasm_run: (proc, tid) => nativeWasmHooks.run(proc >>> 0, tid >>> 0),
    native_wasm_resume: (proc, tid, ret) => nativeWasmHooks.resume(proc >>> 0, tid >>> 0, ret),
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

async function runHelper({module, memory, workerId, stackTop, tlsBase, hostfsConfig, wakeBuffer, timeOrigin, audio}, postMsg, onMsg) {
  if (typeof timeOrigin === 'number') mainTimeOrigin = timeOrigin;
  const wakeWord = wakeBuffer ? new Int32Array(wakeBuffer) : null;
  const hasWaitAsync = !!(wakeWord && typeof Atomics.waitAsync === 'function');
  let imageRead = null;
  let snapshotRead = null;
  const table = new WebAssembly.Table({element: 'anyfunc', initial: 1});
  // Synchronously, as Vmia.load makes it (vmia.mjs): WebKit may never settle an asynchronous
  // instantiate of bytes made as a worker starts.
  const trampoline = {instance: new WebAssembly.Instance(new WebAssembly.Module(AOT_TRAMPOLINE), {vmia: {table}})};
  let exports = null;
  const nativeWasmProcs = new Map();
  const pendingNativeWasm = [];

  class MtThreadExit { constructor(code) { this.code = code | 0; } }

  const syncGuestRange = (proc, guestMem, addr, len, toHost) => {
    const a = addr >>> 0, n = len >>> 0;
    if (!n || !exports?.vmia_native_wasm_chunk) return;
    const gBuf = new Uint8Array(guestMem.buffer);
    if (a + n > gBuf.byteLength) return;
    const hBuf = new Uint8Array(memory.buffer);
    let pos = a, rem = n;
    while (rem > 0) {
      const cIdx = pos >>> 16;
      const cOff = pos & 0xffff;
      const take = Math.min(rem, 65536 - cOff);
      const hPtr = exports.vmia_native_wasm_chunk(proc, cIdx) >>> 0;
      if (hPtr) {
        if (toHost) hBuf.set(gBuf.subarray(pos, pos + take), hPtr + cOff);
        else gBuf.set(hBuf.subarray(hPtr + cOff, hPtr + cOff + take), pos);
      }
      pos += take;
      rem -= take;
    }
  };

  const nativeWasmHooks = {
    run(proc, tid) {
      drainNativeWasm();
      const entry = nativeWasmProcs.get(proc);
      if (!entry) return -2; // KERNEL_SLICE_YIELD until native_wasm_load arrives
      let cur = entry.threads.get(tid);
      if (!cur) {
        if (!exports?.vmia_native_wasm_get_thread_ctx) return 125;
        if (exports.vmia_native_wasm_get_thread_ctx(proc, tid, entry.ctxPtr) !== 0) return 0;
        const dv = new DataView(memory.buffer);
        cur = {
          tid,
          fn: dv.getUint32(entry.ctxPtr + 0, true),
          arg: dv.getUint32(entry.ctxPtr + 4, true),
          sp: dv.getUint32(entry.ctxPtr + 8, true),
          tp: dv.getUint32(entry.ctxPtr + 12, true),
          asyncBase: dv.getUint32(entry.ctxPtr + 16, true),
          ctid: dv.getUint32(entry.ctxPtr + 20, true),
          state: 'NEW',
          parked: false,
          yielded: false,
          exited: null,
        };
        entry.threads.set(tid, cur);
      }
      entry.curThread = cur;
      const spGlobal = entry.instance.exports.__stack_pointer instanceof WebAssembly.Global
        ? entry.instance.exports.__stack_pointer : null;
      const threadEntry = entry.instance.exports.__vmia_thread_entry || null;
      const setTp = entry.instance.exports.__vmia_set_tp || null;
      const initTls = entry.instance.exports.__wasm_init_tls || null;
      if (!threadEntry) return 125;
      if (entry.asyncGlobal) entry.asyncGlobal.value = cur.asyncBase;
      if (spGlobal && cur.sp) spGlobal.value = cur.sp;
      if (cur.state === 'NEW') {
        cur.state = 'RUNNABLE';
        if (cur.asyncBase) new DataView(entry.memory.buffer).setInt32(cur.asyncBase, 0, true);
        if (initTls && cur.tp) initTls(cur.tp);
      }
      if (setTp && cur.tp) setTp(cur.tp);
      try {
        threadEntry(cur.fn, cur.arg, cur.tp || 0);
      } catch (e) {
        if (e instanceof MtThreadExit) cur.exited = e.code & 0xff;
        else return 125;
      } finally {
        if (spGlobal) cur.sp = spGlobal.value;
      }
      if (cur.parked) { cur.parked = false; return -1; }
      if (cur.yielded) {
        // Unwound with its slice's return value saved: its next slice rewinds (as vmia.mjs's do).
        cur.yielded = false;
        const dv = new DataView(entry.memory.buffer);
        dv.setInt32(cur.asyncBase, 2, true); // REWINDING
        dv.setInt32(cur.asyncBase + 16, 0, true);
        return -2;
      }
      const code = cur.exited !== null ? cur.exited : 0;
      if (cur.ctid && cur.ctid + 4 <= entry.memory.buffer.byteLength) {
        Atomics.store(new Int32Array(entry.memory.buffer), cur.ctid >>> 2, 0);
      }
      entry.threads.delete(tid);
      return code & 0xff;
    },
    resume(proc, tid, retVal) {
      const entry = nativeWasmProcs.get(proc);
      const cur = entry?.threads.get(tid);
      if (!cur || !cur.asyncBase) return;
      const dv = new DataView(entry.memory.buffer);
      dv.setInt32(cur.asyncBase, 2, true); // REWINDING
      dv.setBigInt64(cur.asyncBase + 8, BigInt(retVal), true);
    },
  };

  const makeHelperSyscall = (proc, entry) => (nr, a0, a1, a2, a3, a4, a5) => {
    const cur = entry.curThread;
    const nrN = Number(nr);
    const b0 = BigInt(a0 ?? 0), b1 = BigInt(a1 ?? 0), b2 = BigInt(a2 ?? 0);
    const b3 = BigInt(a3 ?? 0), b4 = BigInt(a4 ?? 0), b5 = BigInt(a5 ?? 0);
    if (nrN === 93) throw new MtThreadExit(Number(b0) & 0xff); // NR_EXIT
    if (nrN === 220 && (Number(b0) & 0x00010000) !== 0 && exports.vmia_native_wasm_spawn_thread_mt) {
      const stackTop = Number(b1) >>> 0, fnPtr = Number(b2) >>> 0, argPtr = Number(b3) >>> 0;
      const tAsyncBase = Number(b4) >>> 0, newTls = Number(b5) >>> 0;
      const gdv = new DataView(entry.memory.buffer);
      const ctid = tAsyncBase + 24 <= gdv.byteLength ? gdv.getUint32(tAsyncBase + 20, true) : 0;
      return BigInt(exports.vmia_native_wasm_spawn_thread_mt(proc, ctid, fnPtr, argPtr, stackTop, newTls, tAsyncBase));
    }
    if (nrN === 64) syncGuestRange(proc, entry.memory, Number(b1), Number(b2), true); // write
    else if (nrN === 98) syncGuestRange(proc, entry.memory, Number(b0), 4, true);     // futex
    else if (nrN === 115) syncGuestRange(proc, entry.memory, Number(b0), 16, true);   // clock_nanosleep
    const ret = exports.vmia_native_wasm_syscall(proc, BigInt(nrN), b0, b1, b2, b3, b4, b5, entry.actionPtr, entry.childPtr);
    const action = new DataView(memory.buffer).getInt32(entry.actionPtr, true);
    if (nrN === 63 && ret > 0n) syncGuestRange(proc, entry.memory, Number(b1), Number(ret), false); // read
    else if (nrN === 113 && ret === 0n) syncGuestRange(proc, entry.memory, Number(b1), 16, false);  // clock_gettime
    else if (nrN === 278 && ret > 0n) syncGuestRange(proc, entry.memory, Number(b0), Number(ret), false); // getrandom
    if (action === 1 && cur && cur.asyncBase && entry.instrumented) {
      cur.parked = true;
      const gdv = new DataView(entry.memory.buffer);
      gdv.setInt32(cur.asyncBase, 1, true);
      gdv.setInt32(cur.asyncBase + 4, cur.asyncBase + 24, true);
      return 0n;
    }
    if (action === 4 && cur && cur.asyncBase && entry.instrumented) {
      cur.yielded = true;
      const gdv = new DataView(entry.memory.buffer);
      gdv.setInt32(cur.asyncBase, 1, true);
      gdv.setInt32(cur.asyncBase + 4, cur.asyncBase + 24, true);
      gdv.setBigInt64(cur.asyncBase + 8, ret, true);
      return 0n;
    }
    return ret;
  };

  const drainNativeWasm = () => {
    while (pendingNativeWasm.length) {
      const msg = pendingNativeWasm.shift();
      if (msg.type === 'native_wasm_drop') {
        const old = nativeWasmProcs.get(msg.proc);
        if (old) {
          if (old.actionPtr) exports.vmia_free(old.actionPtr);
          if (old.childPtr) exports.vmia_free(old.childPtr);
          if (old.ctxPtr) exports.vmia_free(old.ctxPtr);
          nativeWasmProcs.delete(msg.proc);
        }
        continue;
      }
      if (msg.type === 'native_wasm_load' && !nativeWasmProcs.has(msg.proc)) {
        const asyncGlobal = msg.dynamicAsyncBase
          ? new WebAssembly.Global({value: 'i32', mutable: true}, 0) : null;
        const entry = {
          proc: msg.proc, mod: msg.mod, memory: msg.memory, asyncGlobal,
          instrumented: !!msg.instrumented,
          actionPtr: exports.vmia_alloc(4),
          childPtr: exports.vmia_alloc(4),
          ctxPtr: exports.vmia_alloc(24),
          threads: new Map(), curThread: null, instance: null,
        };
        const sc = makeHelperSyscall(msg.proc, entry);
        const vmiaImp = {syscall: sc, syscall_noblock: sc};
        if (asyncGlobal) vmiaImp.__async_base = asyncGlobal;
        const imports = {vmia: vmiaImp};
        if (msg.sharedSpec) imports[msg.sharedSpec.module] = {[msg.sharedSpec.name]: msg.memory};
        try {
          entry.instance = new WebAssembly.Instance(msg.mod, imports);
          nativeWasmProcs.set(msg.proc, entry);
        } catch {
          exports.vmia_free(entry.actionPtr);
          exports.vmia_free(entry.childPtr);
          exports.vmia_free(entry.ctxPtr);
        }
      }
    }
  };

  const instance = await WebAssembly.instantiate(
    module,
    makeStubs(module, memory, trampoline.instance.exports.call, () => imageRead, () => snapshotRead, hostfsConfig, nativeWasmHooks, audio,
      (fd, bytes) => postMsg({type: 'output', fd, bytes})), // worker 0 has the streams
  );
  exports = instance.exports;
  if (exports.__stack_pointer) exports.__stack_pointer.value = stackTop;
  if (exports.__wasm_init_tls && tlsBase) exports.__wasm_init_tls(tlsBase);

  const JIT_GATE = new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    0x01, 0x0e, 0x02, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x03, 0x7f, 0x7f, 0x7f, 0x01, 0x7f,
    0x02, 0x10, 0x01, 0x04, 0x76, 0x6d, 0x69, 0x61, 0x05, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x01, 0x70, 0x00, 0x00,
    0x03, 0x03, 0x02, 0x01, 0x01,
    0x07, 0x0f, 0x02, 0x04, 0x74, 0x61, 0x69, 0x6c, 0x00, 0x00, 0x04, 0x6a, 0x75, 0x6d, 0x70, 0x00, 0x01,
    0x0a, 0x19, 0x02,
    0x0b, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0x13, 0x00, 0x00, 0x0b,
    0x0b, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0x11, 0x00, 0x00, 0x0b,
  ]);
  const jitGate = new WebAssembly.Instance(new WebAssembly.Module(JIT_GATE), {vmia: {table}}).exports;

  const pendingAot = [];
  let wake = null;
  const poke = () => { if (wake) { const r = wake; wake = null; r(); } };
  const drainAot = () => {
    while (pendingAot.length) {
      const msg = pendingAot.shift();
      if (msg.type === 'jit_free') {
        const end = Math.min(table.length, msg.base + msg.functions);
        for (let i = msg.base; i < end; ++i) table.set(i, null);
        continue;
      }
      if (msg.type === 'jit_module' || msg.type === 'jit_batch') {
        const items = msg.type === 'jit_batch' ? msg.items : [msg];
        let maxNeed = table.length;
        for (const it of items) {
          const need = it.base + it.functions;
          if (need > maxNeed) maxNeed = need;
        }
        if (table.length < maxNeed) table.grow(maxNeed - table.length);
        for (const it of items) {
          try {
            const own = new WebAssembly.Instance(it.compiled, {vmia: {
              memory,
              table,
              base: new WebAssembly.Global({value: 'i32', mutable: false}, it.base),
              helper: exports.vmia_aot_helper,
              op: exports.vmia_aot_op,
              access: exports.vmia_aot_access,
              tail: jitGate.tail,
              jump: jitGate.jump,
            }}).exports.t;
            if (own && own.length === it.functions) {
              for (let i = 0; i < it.functions; ++i) table.set(it.base + i, own.get(i));
            }
          } catch {
            // Ignore instantiation errors on helper; Worker 0 handles readiness.
          }
        }
        if (exports.vmia_mt_jit_ack) exports.vmia_mt_jit_ack(workerId, msg.gen);
        continue;
      }
      const items = msg.type === 'aot_batch' ? msg.items : [msg];
      let maxNeed = table.length;
      for (const it of items) {
        const need = it.base + it.functions;
        if (need > maxNeed) maxNeed = need;
      }
      if (table.length < maxNeed) table.grow(maxNeed - table.length);
      for (const it of items) {
        try {
          new WebAssembly.Instance(it.compiled, {vmia: {
            memory,
            table,
            base: new WebAssembly.Global({value: 'i32', mutable: false}, it.base),
            helper: exports.vmia_aot_helper,
            op: exports.vmia_aot_op,
            access: exports.vmia_aot_access,
          }});
        } catch {
          // Ignore instantiation errors on helper; Worker 0 handles readiness.
        }
      }
      if (msg.type === 'aot_batch') postMsg({type: 'aot_ack', batchId: msg.batchId, workerId});
      else postMsg({type: 'aot_ack', number: msg.number, workerId});
    }
  };

  onMsg(msg => {
    if (msg && (msg.type === 'aot_module' || msg.type === 'aot_batch' || msg.type === 'jit_module' || msg.type === 'jit_batch' || msg.type === 'jit_free')) {
      pendingAot.push(msg);
      poke();
    } else if (msg && msg.type === 'image_source' && msg.url && msg.size) {
      imageRead = makeSyncRangeReader(msg.url, msg.size);
    } else if (msg && msg.type === 'snapshot_source' && msg.url && msg.size) {
      snapshotRead = makeSyncRangeReader(msg.url, msg.size);
    } else if (msg && (msg.type === 'native_wasm_load' || msg.type === 'native_wasm_drop')) {
      pendingNativeWasm.push(msg);
      poke();
    }
  });

  if (exports.vmia_mt_worker_step) {
    for (;;) {
      drainAot();
      drainNativeWasm();
      const raw = exports.vmia_mt_worker_step(workerId);
      const st = raw & 3;
      if (raw & 4) postMsg({type: 'wake', workerId});
      drainAot();
      drainNativeWasm();
      if (st === 1) break;
      if (st === 2) {
        if (hasWaitAsync) {
          const seq = Atomics.load(wakeWord, 0);
          const waited = Atomics.waitAsync(wakeWord, 0, seq, 4);
          if (waited.async) {
            await Promise.race([
              waited.value,
              new Promise(resolve => { wake = resolve; }),
            ]);
            wake = null;
          }
        } else {
          await new Promise(resolve => {
            wake = resolve;
            setTimeout(() => { if (wake === resolve) { wake = null; resolve(); } }, 1);
          });
        }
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
