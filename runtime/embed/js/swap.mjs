// Where /dev/vmia-swap (runtime/refactor/62-swap-device.md) keeps the guest's bytes: outside every
// WebAssembly memory, in what the embedder's backend module says.
//
// The embedder gives `swap: {module, config}` to Vmia.load: the URL of a module whose
// `openSwap(config)` returns the backend (or a promise of it), and a value a worker can be posted.
// Each thread that runs guest or kernel code imports the module for itself, so what the backends of
// one instance share (which areas there are) is behind `config`: a server, a directory, a
// SharedArrayBuffer. Every method is synchronous and returns a negative Linux errno for a failure:
//
//   open() -> area               a new, empty area; a Number > 0 that is not given out again
//   write(area, bytes, offset)   `bytes` is a Uint8Array over live, perhaps shared memory: it is
//                                read before the call returns and not kept. Returns bytes written.
//   read(area, bytes, offset)    fills `bytes` as pread(2) of a file would. Returns bytes read.
//   discard(area, offset, size)  the range reads as zeros from now on. Returns 0.
//   close(area)                  the area is gone.
//   end()                        the instance is over: every area left is gone. Called once, by the
//                                thread that ran it; one that dies without it (a page the browser
//                                ends) leaves its areas for the embedder to clear.

const EIO = 5, EFAULT = 14, EINVAL = 22;
const NR_IOCTL = 29, NR_PREAD64 = 67, NR_PWRITE64 = 68, NR_PREADV = 69, NR_PWRITEV = 70;
const SWAP_DISCARD = 0x4010b800; // core/fs/swap_abi.h
const MAX_TRANSFER = 0x7ffff000; // Linux's MAX_RW_COUNT
const MAX_VECTORS = 1024;

export async function openSwapBackend(swap) {
  if (!swap) return null;
  const {openSwap} = await import(swap.module);
  return openSwap(swap.config);
}

// A backend that throws fails the guest's call, not the thread it runs on.
const answer = operation => {
  try {
    return operation();
  } catch {
    return -EIO;
  }
};

// The kernel's own way to the areas (host/wasm/swap.c), over its memory.
export function swapImports(backend, getMemory) {
  if (!backend) {
    return {
      swap_available: () => 0, swap_open: () => BigInt(-EIO), swap_write: () => -EIO, swap_read: () => -EIO,
      swap_discard: () => -EIO, swap_close: () => {},
    };
  }
  const bytes = (ptr, size) => new Uint8Array(getMemory().buffer, ptr >>> 0, size >>> 0);
  return {
    swap_available: () => 1,
    swap_open: () => BigInt(answer(() => backend.open())),
    swap_write: (area, ptr, size, offset) => answer(() => backend.write(Number(area), bytes(ptr, size), Number(offset))),
    swap_read: (area, ptr, size, offset) => answer(() => backend.read(Number(area), bytes(ptr, size), Number(offset))),
    swap_discard: (area, offset, size) => answer(() => backend.discard(Number(area), Number(offset), Number(size))),
    swap_close: area => { answer(() => backend.close(Number(area))); },
  };
}

// One system call of a native wasm32 guest, answered between the guest's memory and the backend: the
// kernel only says which area the descriptor is (vmia_native_wasm_swap_area), under its locks, and
// lets go of them before the bytes move, so threads swap at once and nothing is copied into the
// kernel's memory. Returns the result, or null for a call that is the kernel's.
export function nativeWasmSwapSyscall(exports, backend, proc, guestMemory, nr, a0, a1, a2, a3) {
  if (!backend) return null;
  const number = Number(nr);
  const discards = number === NR_IOCTL && (Number(a1) >>> 0) === SWAP_DISCARD;
  if (!discards && (number < NR_PREAD64 || number > NR_PWRITEV)) return null;
  const writing = discards || number === NR_PWRITE64 || number === NR_PWRITEV;
  const area = Number(exports.vmia_native_wasm_swap_area(proc, Number(a0) | 0, writing ? 1 : 0));
  if (area === 0) return null;
  if (area < 0) return BigInt(area);
  const memory = guestMemory.buffer, limit = memory.byteLength;
  if (discards) {
    const at = Number(a2) >>> 0;
    if (at + 16 > limit) return BigInt(-EFAULT);
    const view = new DataView(memory);
    const offset = view.getBigUint64(at, true), size = view.getBigUint64(at + 8, true);
    if (offset + size > BigInt(Number.MAX_SAFE_INTEGER)) return BigInt(-EINVAL);
    return size ? BigInt(answer(() => backend.discard(area, Number(offset), Number(size)))) : 0n;
  }
  const start = Number(BigInt.asIntN(64, a3));
  if (start < 0 || start > Number.MAX_SAFE_INTEGER) return BigInt(-EINVAL);
  const vectors = [];
  if (number === NR_PREAD64 || number === NR_PWRITE64) {
    vectors.push([Number(a1) >>> 0, Number(BigInt.asUintN(64, a2))]);
  } else {
    const at = Number(a1) >>> 0, count = Number(a2);
    if (count < 0 || count > MAX_VECTORS) return BigInt(-EINVAL);
    if (at + count * 16 > limit) return BigInt(-EFAULT);
    const view = new DataView(memory);
    for (let i = 0; i < count; ++i)
      vectors.push([Number(view.getBigUint64(at + i * 16, true)), Number(view.getBigUint64(at + i * 16 + 8, true))]);
  }
  let done = 0;
  for (const [at, length] of vectors) {
    const size = Math.min(length, MAX_TRANSFER - done);
    if (!size) continue;
    if (at >= limit) return BigInt(done || -EFAULT);
    const part = new Uint8Array(memory, at, Math.min(size, limit - at));
    const moved = answer(() => (writing ? backend.write(area, part, start + done) : backend.read(area, part, start + done)));
    if (moved < 0) return BigInt(done || moved);
    done += moved;
    if (moved < size) break;
  }
  return BigInt(done);
}
