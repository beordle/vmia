// runtime/embed/js/swap_file.mjs, and what the test wants to know of it: `config.counters`
// (SharedArrayBuffer, Int32) counts for every thread:
// [1] areas open now, [2] operations running now, [3] the most that ran at once, [4] KiB written.
import {openSwap as openFiles} from '../../runtime/embed/js/swap_file.mjs';

export function openSwap({directory, counters}) {
  const count = new Int32Array(counters), files = openFiles({directory});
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
      const area = files.open();
      if (area > 0) Atomics.add(count, 1, 1);
      return area;
    },
    write: (area, bytes, offset) => running(() => {
      Atomics.add(count, 4, bytes.length >>> 10);
      return files.write(area, bytes, offset);
    }),
    read: (area, bytes, offset) => running(() => files.read(area, bytes, offset)),
    discard: (area, offset, size) => files.discard(area, offset, size),
    close(area) {
      files.close(area);
      Atomics.sub(count, 1, 1);
    },
    end() {
      files.end();
      Atomics.store(count, 1, 0);
    },
  };
}
