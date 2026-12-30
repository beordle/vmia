// Read-ahead of a lazy source's blocks (blocks.mjs; refactor/43-lazy-snapshot-cos.md, section 4.2): a
// reader that must have a block waits for one request, and one that reads on through the source finds
// the next blocks there, or coming, for a worker that only fetches brings several at once. It is a
// hint and nothing more: a block it did not bring, or in vain, is its reader's to fetch.

const STREAMS = 16; // of readers followed at once, each at its own place in the source

// Which blocks to bring, from the ones that are used: none for a use that follows no other (most of a
// big file system's), and twice as many each time a reader goes on, as Linux's read-ahead does.
export class ReadAhead {
  #streams = []; // {next: the block it uses next, end: the first not asked for yet, window}
  #most;
  #count;

  constructor(count, most) { [this.#count, this.#most] = [count, most]; }

  // `block` is used, the first time since it was fetched: the blocks to bring now, first [from, end).
  used(block) {
    const streams = this.#streams;
    // A block is used a little out of order when several workers read one stretch.
    let i = streams.findIndex(({next, end}) => block >= next && block <= end);
    if (i < 0) {
      if (streams.some(({next, window}) => block < next && block >= next - 1 - window)) return [0, 0];
      if (streams.length === STREAMS) streams.pop();
      streams.unshift({next: block + 1, end: block + 1, window: 0});
      return [0, 0];
    }
    const [stream] = streams.splice(i, 1);
    streams.unshift(stream); // the last to be forgotten
    stream.next = block + 1;
    stream.end = Math.max(stream.end, stream.next);
    // Half the window is still to be used: that is time enough.
    if (stream.end - stream.next > stream.window / 2) return [0, 0];
    stream.window = Math.min(this.#most, stream.window * 2 || 2);
    const from = stream.end;
    stream.end = Math.max(from, Math.min(this.#count, stream.next + stream.window));
    return [from, stream.end];
  }
}

// Brings `blocks`' blocks ahead of their readers from now on, `parallel` requests at a time.
// `fetchRange(start, end)` gives the source's bytes, a promise, and throws when it cannot: then the
// readers' own requests say what is wrong.
export async function readAhead(blocks, fetchRange, {parallel = 8, most = 16} = {}) {
  const count = Math.ceil(blocks.sourceSize / blocks.blockSize);
  // Never so much of the cache that what is read ahead drives out what is being read.
  most = Math.min(most, blocks.slots >> 2);
  if (!most) return;
  const ahead = new ReadAhead(count, most);
  const queue = [];
  let running = 0;
  const bring = async block => {
    const slot = blocks.claim(block);
    if (slot < 0) return; // it is there, or another brings it
    try {
      const start = block * blocks.blockSize, end = Math.min(blocks.sourceSize, start + blocks.blockSize);
      const bytes = await fetchRange(start, end);
      if (bytes.length !== end - start) throw new Error('not the range that was asked for');
      blocks.fill(slot, bytes, true);
    } catch {
      blocks.abandon(slot);
    }
  };
  const next = () => {
    while (running < parallel && queue.length) {
      ++running;
      bring(queue.shift()).finally(() => { --running; next(); });
    }
  };
  for (let seen = blocks.uses;;) {
    seen = await blocks.used(seen, block => {
      const [from, end] = ahead.used(block);
      for (let b = from; b < end; ++b) queue.push(b);
      // Of more than can be brought in time, the newest are the ones still wanted.
      if (queue.length > 2 * most) queue.splice(0, queue.length - 2 * most);
      next();
    });
  }
}
