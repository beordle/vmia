// The imports of vmia-mt.wasm for a worker that runs no part of the kernel's scheduler: its instance
// answers the system calls of one guest thread (native_wasm_mt_worker.mjs), or looks after the
// memory of those threads (thread_spawner.mjs). What it does not need, answers 0.

import {httpHostfsImports} from './hostfs_http.mjs';
import {refreshed} from './shared_memory.mjs';
import {swapImports} from './swap.mjs';
import {workerWasi} from './wasi.mjs';

const monotonicNs = () => BigInt(Math.round(performance.now() * 1e6));
const realtimeNs = () => BigInt(Math.round((performance.timeOrigin + performance.now()) * 1e6));

export function kernelStubs(compiled, memory, swap = null, hostfs = null) {
  const wasi = workerWasi(memory, id => id === 0 ? realtimeNs() : monotonicNs());
  const vmia = {...httpHostfsImports(hostfs, () => refreshed(memory)), ...swapImports(swap, () => refreshed(memory))};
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
