// The backend of /dev/vmia-swap (swap.mjs) for Node: each area is a file in a directory of the
// embedder's, which is this instance's alone: `swap: {module: <this file's URL>, config: {directory}}`.
import fs from 'node:fs';
import path from 'node:path';

const errno = error => -(Math.abs(error.errno ?? 0) || 5);
const attempt = operation => {
  try {
    return operation();
  } catch (error) {
    return errno(error);
  }
};

export function openSwap({directory}) {
  const files = new Map(); // this thread's descriptors, by area
  const at = area => path.join(directory, String(area));
  const file = area => {
    if (!files.has(area)) files.set(area, fs.openSync(at(area), 'r+'));
    return files.get(area);
  };
  return {
    // The threads share no counter: a number is taken when its file could be made.
    open: () => attempt(() => {
      for (;;) {
        const area = 1 + Math.floor(Math.random() * (Number.MAX_SAFE_INTEGER - 1));
        try {
          files.set(area, fs.openSync(at(area), 'wx+', 0o600));
          return area;
        } catch (error) {
          if (error.code !== 'EEXIST') throw error;
        }
      }
    }),
    write: (area, bytes, offset) => attempt(() => fs.writeSync(file(area), bytes, 0, bytes.length, offset)),
    read: (area, bytes, offset) => attempt(() => fs.readSync(file(area), bytes, 0, bytes.length, offset)),
    discard: (area, offset, size) => attempt(() => {
      const end = Math.min(offset + size, fs.fstatSync(file(area)).size), zeros = new Uint8Array(1 << 16);
      for (let from = offset; from < end; from += zeros.length)
        fs.writeSync(file(area), zeros, 0, Math.min(zeros.length, end - from), from);
      return 0;
    }),
    close(area) {
      if (files.has(area)) fs.closeSync(files.get(area));
      files.delete(area);
      fs.rmSync(at(area), {force: true});
    },
    end() {
      for (const area of fs.readdirSync(directory)) this.close(Number(area));
    },
  };
}
