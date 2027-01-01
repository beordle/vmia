// Read-ahead of a lazy source's blocks (blocks.mjs; refactor/43-lazy-snapshot-cos.md, section 4.2): a
// reader that must have a block waits for one request, and one that reads on through the source finds
// the next blocks there, or coming, for a worker that only fetches brings several at once. It is a
// hint and nothing more: a block it did not bring, or in vain, is its reader's to fetch.

const FAILURES = 34; // of the whole source's requests one after another, a longer pause after each: five minutes, as ranges.mjs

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

const later = ms => new Promise(resolve => setTimeout(resolve, ms));

// Brings `blocks`' blocks ahead of their readers from now on, `parallel` requests at a time.
// `fetchRange(start, end)` gives the source's bytes, a promise, and throws when it cannot: then the
// readers' own requests say what is wrong.
//
// `whole`: all of the source, in its order, for a cache that has room for all of it. It gives way: to
// what a reader comes to sooner, and it asks for nothing more while a reader waits for a block it
// fetches itself; of the requests it takes half at most. What fails is asked for again after a pause
// (`sleep`).
export async function readAhead(blocks, fetchRange, {parallel = 8, most = 16, whole = false, sleep = later} = {}) {
  const count = Math.ceil(blocks.sourceSize / blocks.blockSize);
  whole &&= blocks.slots >= count;
  let rest = whole ? 0 : count; // the first block of the whole not asked for yet
  let failures = 0, pausing = false, waiting = 0; // waiting: readers, for blocks they fetch themselves
  // Never so much of the cache that what is read ahead drives out what is being read.
  most = Math.min(most, blocks.slots >> 2);
  if (!most && !whole) return;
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
      failures = 0;
    } catch {
      blocks.abandon(slot);
      if (whole) rest = Math.min(rest, block);
      if (pausing) return;
      pausing = true;
      void sleep(Math.min(10000, 250 * 2 ** failures++)).then(() => { pausing = false; next(); });
    }
  };
  const following = () => {
    if (queue.length) return queue.shift();
    if (pausing || waiting || failures >= FAILURES || running >= Math.ceil(parallel / 2)) return -1;
    while (rest < count && blocks.has(rest)) ++rest;
    return rest < count ? rest++ : -1;
  };
  const next = () => {
    for (let block; running < parallel && (block = following()) >= 0;) {
      ++running;
      bring(block).finally(() => { --running; next(); });
    }
  };
  const giveWay = async block => {
    ++waiting;
    await blocks.arrived(block);
    --waiting;
    if (blocks.has(block)) failures = 0; // the server answers
    else rest = Math.min(rest, block);
    next();
  };
  next();
  for (let seen = blocks.uses;;) {
    seen = await blocks.used(seen, block => {
      if (whole && blocks.coming(block)) void giveWay(block);
      const [from, end] = ahead.used(block);
      for (let b = from; b < end; ++b) queue.push(b);
      // Of more than can be brought in time, the newest are the ones still wanted.
      if (queue.length > 2 * most) queue.splice(0, queue.length - 2 * most);
      next();
    });
  }
}
