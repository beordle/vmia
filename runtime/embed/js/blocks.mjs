// The blocks a lazy source (the root file system's pack, a snapshot) was read in, kept in case they
// are read again: one cache for the instance, whichever of its workers fetched a block. The first
// worker (vmia.mjs) and the helpers of vmia-mt.wasm (mt_worker.mjs) have it in one SharedArrayBuffer;
// without shared memory it is the only worker's (refactor/43-lazy-snapshot-cos.md, section 4.1).
// No imports: the single-file page (tools/build_html.py) takes this file as it is.

const WAIT_MS = 10000; // for another worker's fetch, before one of its own

// For each slot: the block in it, plus one (0: none); how many copy from it now, or BUSY while its
// bytes change; when it was used last; whether it was read ahead and not used yet. The words of all
// come first, after the header, which ends in the ring of the blocks used last (`used`).
const CLOCK = 0, FETCHED = 1, CLAIMING = 2, USES = 3, RING = 4, RING_SIZE = 64, HEADER = RING + RING_SIZE;
const TAG = 0, HOLDERS = 1, USED = 2, AHEAD = 3, WORDS = 4;
const BUSY = -1;

export class RangeBlocks {
  #words;
  #data;

  // `handle`: another worker's (RangeBlocks.handle), by postMessage.
  constructor(handle) {
    this.handle = handle;
    const {buffer, size, blockSize, slots} = handle;
    this.sourceSize = size;
    this.blockSize = blockSize;
    this.slots = slots;
    const words = HEADER + slots * WORDS;
    this.#words = new Int32Array(buffer, 0, words);
    this.#data = new Uint8Array(buffer, words * 4);
  }

  // A cache of at most `slots` blocks of a source of `size` bytes. The buffer is whole from the start,
  // but a page of it takes memory only once a block is written there.
  static create(size, blockSize, slots, shared = typeof SharedArrayBuffer !== 'undefined') {
    slots = Math.max(1, Math.min(slots, Math.ceil(size / blockSize)));
    const Buffer = shared ? SharedArrayBuffer : ArrayBuffer;
    for (;; slots = Math.ceil(slots / 2)) {
      try {
        const buffer = new Buffer((HEADER + slots * WORDS) * 4 + slots * blockSize);
        return new RangeBlocks({buffer, size, blockSize, slots});
      } catch (error) {
        if (slots === 1) throw error; // no room even for one
      }
    }
  }

  get shared() { return !(this.handle.buffer instanceof ArrayBuffer); }

  #at(slot, word) { return HEADER + slot * WORDS + word; }

  #busy(slot) { return Atomics.load(this.#words, this.#at(slot, HOLDERS)) === BUSY; }

  // The block's slot: one with its bytes, or else one they are being brought to; -1 without any.
  #slotOf(block) {
    let coming = -1;
    for (let slot = 0; slot < this.slots; ++slot) {
      if (Atomics.load(this.#words, this.#at(slot, TAG)) !== block + 1) continue;
      if (!this.#busy(slot)) return slot;
      coming = slot;
    }
    return coming;
  }

  // The slot with the block's bytes, which stay until #release, or -1.
  #hold(block) {
    const slot = this.#slotOf(block);
    if (slot < 0) return -1;
    const holders = this.#at(slot, HOLDERS);
    for (;;) {
      const count = Atomics.load(this.#words, holders);
      if (count === BUSY) return -1;
      if (Atomics.compareExchange(this.#words, holders, count, count + 1) === count) break;
    }
    if (Atomics.load(this.#words, this.#at(slot, TAG)) === block + 1) {
      Atomics.store(this.#words, this.#at(slot, USED), Atomics.add(this.#words, CLOCK, 1));
      const ahead = this.#at(slot, AHEAD);
      if (Atomics.load(this.#words, ahead) && Atomics.exchange(this.#words, ahead, 0)) this.use(block);
      return slot;
    }
    this.#release(slot); // another block's since
    return -1;
  }

  #release(slot) { Atomics.sub(this.#words, this.#at(slot, HOLDERS), 1); }

  has(block) {
    const slot = this.#slotOf(block);
    return slot >= 0 && !this.#busy(slot);
  }

  // Whether another worker brings the block now, which is not there yet.
  coming(block) {
    const slot = this.#slotOf(block);
    return slot >= 0 && this.#busy(slot);
  }

  // How many blocks it holds, and how many were put in it so far.
  get size() {
    let count = 0;
    for (let slot = 0; slot < this.slots; ++slot) if (Atomics.load(this.#words, this.#at(slot, TAG))) ++count;
    return count;
  }
  get fetched() { return Atomics.load(this.#words, FETCHED); }

  // Copies the source's bytes from `offset` on to `dst` when it has all of them. When not, false, and
  // dst may have some.
  read(offset, dst) {
    for (let done = 0; done < dst.length;) {
      const block = Math.floor((offset + done) / this.blockSize);
      const from = offset + done - block * this.blockSize;
      const length = Math.min(dst.length - done, this.blockSize - from);
      const slot = this.#hold(block);
      if (slot < 0) return false;
      const at = slot * this.blockSize + from;
      dst.set(this.#data.subarray(at, at + length), done);
      this.#release(slot);
      done += length;
    }
    return true;
  }

  // The slot least recently used, for `block`, whose bytes the caller brings (`fill`) or not
  // (`abandon`); no other worker sees them before. -1 when every slot is being used, or the block has
  // one: also when another worker still brings it, but not for one that has the bytes in hand (`own`).
  claim(block, own = false) {
    // One worker at a time, a scan of the slots long: two that want one block do not both bring it.
    while (Atomics.compareExchange(this.#words, CLAIMING, 0, 1) !== 0);
    let victim = -1;
    while (!(own ? this.has(block) : this.#slotOf(block) >= 0)) {
      const now = Atomics.load(this.#words, CLOCK);
      let oldest = -1;
      victim = -1;
      for (let slot = 0; slot < this.slots; ++slot) {
        if (Atomics.load(this.#words, this.#at(slot, HOLDERS))) continue;
        const age = Atomics.load(this.#words, this.#at(slot, TAG))
          ? (now - Atomics.load(this.#words, this.#at(slot, USED))) >>> 0 : Infinity;
        if (age > oldest) [victim, oldest] = [slot, age];
      }
      if (victim < 0) break;
      if (Atomics.compareExchange(this.#words, this.#at(victim, HOLDERS), 0, BUSY) === 0) {
        Atomics.store(this.#words, this.#at(victim, TAG), block + 1);
        break;
      } // else one began to copy from it
      victim = -1;
    }
    Atomics.store(this.#words, CLAIMING, 0);
    return victim;
  }

  #settle(slot) {
    Atomics.store(this.#words, this.#at(slot, HOLDERS), 0);
    Atomics.notify(this.#words, this.#at(slot, HOLDERS));
  }

  // `ahead`: nobody asked for it yet.
  fill(slot, bytes, ahead = false) {
    this.#data.set(bytes, slot * this.blockSize);
    Atomics.store(this.#words, this.#at(slot, AHEAD), ahead ? 1 : 0);
    Atomics.store(this.#words, this.#at(slot, USED), Atomics.add(this.#words, CLOCK, 1));
    Atomics.add(this.#words, FETCHED, 1);
    this.#settle(slot);
  }

  abandon(slot) {
    Atomics.store(this.#words, this.#at(slot, TAG), 0);
    this.#settle(slot);
  }

  // A reader wants the block, which it has to fetch, or uses it, which was read ahead: for the worker
  // that reads ahead (read_ahead.mjs), if there is one.
  use(block) {
    const at = Atomics.add(this.#words, USES, 1);
    Atomics.store(this.#words, RING + (at >>> 0) % RING_SIZE, block);
    Atomics.notify(this.#words, USES);
  }

  get uses() { return Atomics.load(this.#words, USES); }

  // Calls `each` with the blocks used since `uses` was `seen`, once there are any, and gives the count
  // to go on from. Of more than RING_SIZE only the last; one that is being noted now may be read wrong.
  async used(seen, each) {
    for (let now; (now = this.uses) === seen;) {
      if (typeof Atomics.waitAsync === 'function') {
        const {async, value} = Atomics.waitAsync(this.#words, USES, seen);
        if (async) await value;
      } else {
        await new Promise(resolve => setTimeout(resolve, 5));
      }
    }
    const now = this.uses;
    for (let left = Math.min(now - seen >>> 0, RING_SIZE); left > 0; --left)
      each(Atomics.load(this.#words, RING + (now - left >>> 0) % RING_SIZE));
    return now;
  }

  // As a Map's: keeps the block's bytes, a copy of them, when there is a slot for them. They are there
  // at once, whatever becomes of another worker's fetch of the same block.
  set(block, bytes) {
    const slot = this.claim(block, true);
    if (slot >= 0) this.fill(slot, bytes);
  }

  // Waits while another worker brings the block, WAIT_MS at most: a helper asleep (waitFor), the first
  // worker, whose event loop others need, in a promise (arrived). The first worker never holds a slot
  // across its event loop, so nobody sleeps for that. After it the block may be there or not: the
  // other's request can have failed.
  waitFor(block) {
    const slot = this.#slotOf(block);
    if (slot >= 0) Atomics.wait(this.#words, this.#at(slot, HOLDERS), BUSY, WAIT_MS);
  }

  async arrived(block) {
    const slot = this.#slotOf(block);
    if (slot < 0) return;
    if (typeof Atomics.waitAsync === 'function') {
      await Atomics.waitAsync(this.#words, this.#at(slot, HOLDERS), BUSY, WAIT_MS).value;
      return;
    }
    for (const until = performance.now() + WAIT_MS; this.#busy(slot) && performance.now() < until;)
      await new Promise(resolve => setTimeout(resolve, 5));
  }
}

// Reads `blocks`' source, an HTTP server's `url`, synchronously, a block at a time, for a worker that
// may block: (offset, length, dst) => 0, -5 (-EIO), or -116 (-ESTALE) when the server has another
// version than `etag` by now.
export function rangeReader(url, blocks, etag = '') {
  const {blockSize, sourceSize} = blocks;
  // `fresh`: from the server itself. A request with If-Match does not get what the browser's cache has.
  const fetchBlock = (block, fresh = false) => {
    const start = block * blockSize, end = Math.min(sourceSize, start + blockSize);
    const xhr = new XMLHttpRequest();
    try {
      xhr.open('GET', url, false);
      xhr.responseType = 'arraybuffer';
      xhr.setRequestHeader('Range', `bytes=${start}-${end - 1}`);
      if (fresh) xhr.setRequestHeader('If-Match', etag);
      xhr.send(null);
    } catch {
      return -5;
    }
    if (xhr.status === 412) return -116; // another version (If-Match)
    if (xhr.status !== 206 && xhr.status !== 200) return -5;
    // Null too where the server does not let this origin see it (CORS).
    const has = etag ? xhr.getResponseHeader('etag') : null;
    if (has && has !== etag) return fresh ? -116 : fetchBlock(block, true); // an old one, kept by the browser?
    const bytes = new Uint8Array(xhr.response);
    return bytes.length === end - start ? bytes : -5; // not a server that sent the whole file
  };
  return (offset, length, dst) => {
    for (let done = 0; done < length;) {
      const at = Number(offset) + done, block = Math.floor(at / blockSize), from = at - block * blockSize;
      const part = dst.subarray(done, Math.min(length, done + blockSize - from));
      if (at + part.length > sourceSize) return -5;
      done += part.length;
      if (blocks.read(at, part)) continue;
      let slot = blocks.claim(block);
      if (slot >= 0) {
        blocks.use(block);
      } else {
        blocks.waitFor(block);
        if (blocks.read(at, part)) continue;
        slot = blocks.claim(block);
      }
      const bytes = fetchBlock(block);
      if (typeof bytes === 'number') {
        if (slot >= 0) blocks.abandon(slot);
        return bytes;
      }
      if (slot >= 0) blocks.fill(slot, bytes);
      part.set(bytes.subarray(from, from + part.length));
    }
    return 0;
  };
}
