// The WASI calls of vmia-mt.wasm's workers but the first (mt_worker.mjs, kernel_stubs.mjs):
// what wasi-libc asks of its host for a clock, random bytes and the standard streams. The first
// worker's are vmia.mjs's own, whose streams are the embedder's.
//
// A pointer or a size comes from WebAssembly as a signed number: of memory from 2 GiB up it is
// negative, so each is made unsigned here before anything is read or written through it.

import {refreshed} from './shared_memory.mjs';

const ESUCCESS = 0, EBADF = 8, EINVAL = 28, ESPIPE = 70;
const RANDOM_MOST = 65536; // what one getRandomValues fills

// `memory`: the module's, which grows: no view of it is kept. `clock(id)`: nanoseconds, a BigInt, of
// the realtime clock (0) or the monotonic one (1). `output(fd, bytes)`: what is written to standard
// output or error, a copy; without it what is written is let go.
export function workerWasi(memory, clock, output) {
  const view = end => new DataView(refreshed(memory, end).buffer);
  const bytes = (at, size) => new Uint8Array(refreshed(memory, at + size).buffer, at, size);
  return {
    fd_write(fd, iovs, count, written) {
      if (fd !== 1 && fd !== 2) return EBADF;
      iovs >>>= 0; count >>>= 0; written >>>= 0;
      const now = view(), parts = [];
      let total = 0;
      for (let i = 0; i < count; ++i) {
        const at = now.getUint32(iovs + 8 * i, true), size = now.getUint32(iovs + 8 * i + 4, true);
        if (output && size) parts.push(bytes(at, size));
        total += size;
      }
      if (parts.length) { // one message for one write; a copy, as the memory is shared
        const all = new Uint8Array(total);
        let at = 0;
        for (const part of parts) all.set(part, at), at += part.length;
        output(fd, all);
      }
      now.setUint32(written, total, true);
      return ESUCCESS;
    },
    fd_close: () => ESUCCESS,
    fd_seek: () => ESPIPE,
    fd_fdstat_get(fd, out) {
      if (fd < 0 || fd > 2) return EBADF;
      const stat = bytes(out >>> 0, 24);
      stat.fill(0);
      stat[0] = 2; // __WASI_FILETYPE_CHARACTER_DEVICE
      return ESUCCESS;
    },
    clock_time_get(id, _precision, out) {
      if (id !== 0 && id !== 1) return EINVAL;
      view((out >>> 0) + 8).setBigUint64(out >>> 0, clock(id), true);
      return ESUCCESS;
    },
    random_get(at, length) {
      at >>>= 0; length >>>= 0;
      for (let done = 0; done < length; done += RANDOM_MOST) {
        // Not into the memory itself: getRandomValues takes no view of a shared buffer.
        const some = crypto.getRandomValues(new Uint8Array(Math.min(RANDOM_MOST, length - done)));
        bytes(at + done, some.length).set(some);
      }
      return ESUCCESS;
    },
    environ_sizes_get(count, size) {
      view().setUint32(count >>> 0, 0, true);
      view().setUint32(size >>> 0, 0, true);
      return ESUCCESS;
    },
    environ_get: () => ESUCCESS,
    proc_exit: () => {},
  };
}
