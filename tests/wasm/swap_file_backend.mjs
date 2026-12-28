// A backend of /dev/vmia-swap (runtime/embed/js/swap.mjs) for the tests: each area is a file in
// config.directory. `config.counters` (SharedArrayBuffer, Int32) counts for every thread:
// [0] the last area's id, [1] areas open now, [2] operations running now, [3] the most that ran
// at once, [4] bytes written in KiB.
import fs from 'node:fs';
import path from 'node:path';

export function openSwap({directory, counters}) {
  const count = new Int32Array(counters);
  const files = new Map(); // this thread's descriptors, by area
  const at = area => path.join(directory, String(area));
  const file = area => {
    if (!files.has(area)) files.set(area, fs.openSync(at(area), 'r+'));
    return files.get(area);
  };
  const running = operation => {
    const now = Atomics.add(count, 2, 1) + 1;
    for (let most = Atomics.load(count, 3); now > most; most = Atomics.load(count, 3))
      if (Atomics.compareExchange(count, 3, most, now) === most) break;
    try {
      return operation();
    } finally {
      Atomics.sub(count, 2, 1);
    }
  };
  return {
    open() {
      const area = Atomics.add(count, 0, 1) + 1;
      fs.writeFileSync(at(area), '');
      Atomics.add(count, 1, 1);
      return area;
    },
    write: (area, bytes, offset) => running(() => {
      Atomics.add(count, 4, bytes.length >>> 10);
      return fs.writeSync(file(area), bytes, 0, bytes.length, offset);
    }),
    read: (area, bytes, offset) => running(() => fs.readSync(file(area), bytes, 0, bytes.length, offset)),
    discard(area, offset, size) {
      const end = Math.min(offset + size, fs.fstatSync(file(area)).size), zeros = new Uint8Array(65536);
      for (let from = offset; from < end; from += zeros.length)
        fs.writeSync(file(area), zeros, 0, Math.min(zeros.length, end - from), from);
      return 0;
    },
    close(area) {
      if (files.has(area)) fs.closeSync(files.get(area));
      files.delete(area);
      fs.unlinkSync(at(area));
      Atomics.sub(count, 1, 1);
    },
    end() {
      for (const area of fs.readdirSync(directory)) this.close(Number(area));
    },
  };
}
