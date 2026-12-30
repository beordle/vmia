// How a worker of vmia's gives the event loop its turn, and how it sleeps when no guest thread can
// run. Used by the first worker (vmia.mjs) and the helpers of vmia-mt.wasm (mt_worker.mjs).

// One turn of the event loop. Not setTimeout, which a browser holds back 4 ms once it is nested.
export const nextTurn = (() => {
  if (typeof setImmediate === 'function') return () => new Promise(resolve => setImmediate(resolve));
  if (typeof MessageChannel === 'function') {
    const channel = new MessageChannel();
    const waiting = [];
    channel.port1.onmessage = () => waiting.shift()?.();
    return () => new Promise(resolve => { waiting.push(resolve); channel.port2.postMessage(0); });
  }
  return () => new Promise(resolve => setTimeout(resolve, 0));
})();

// Safari, and every browser on iOS, whatever its name.
export const WEBKIT = (() => {
  const agent = globalThis.navigator?.userAgent ?? '';
  return /AppleWebKit\//.test(agent) && !/Chrome\/|Chromium\/|Edg\/|OPR\//.test(agent);
})();

const POLL_MS = 5;

// Until words[index], in shared memory, is no longer `seen`, `ms` pass, or stop() says so. WebKit (26.6)
// settles Atomics.waitAsync's promise, notified or timed out, only once something else wakes the
// worker's event loop: a worker with nothing else to do would sleep for good, so there it looks.
export async function changed(words, index, seen, ms = Infinity, stop = () => false) {
  if (!WEBKIT && typeof Atomics.waitAsync === 'function') {
    await Atomics.waitAsync(words, index, seen, ms).value;
    return;
  }
  const until = performance.now() + ms;
  while (Atomics.load(words, index) === seen && !stop()) {
    const left = until - performance.now();
    if (left <= 0) return;
    await new Promise(resolve => setTimeout(resolve, Math.min(left, POLL_MS)));
  }
}

// The scheduler's wake word in the module's shared memory (vmia_mt_wake_word): `seen` before a
// step that may find nothing to run, then sleep(ms, poke) after it.
export class WakeWord {
  #word;
  #seen = 0;

  constructor(memory, address) { this.#word = new Int32Array(memory.buffer, address >>> 0, 1); }

  static usable(memory, address) {
    return address && typeof SharedArrayBuffer === 'function' && memory.buffer instanceof SharedArrayBuffer;
  }

  see() { this.#seen = Atomics.load(this.#word, 0); }

  // The same, blocking the worker, for one that has nothing else to serve meanwhile: the wake is the
  // host's futex, not a promise and a turn of the event loop after it. Whether the word moved; not so
  // after `ms` or a nudge(), when messages may wait for a turn.
  block(ms) {
    Atomics.wait(this.#word, 0, this.#seen, ms);
    return Atomics.load(this.#word, 0) !== this.#seen;
  }

  // Ends the block() of every worker: messages were sent to them.
  nudge() { Atomics.notify(this.#word, 0); }

  // Until the word moves past what see() saw, `ms` pass, or the function given to `poke` is called.
  async sleep(ms, poke) {
    if (Atomics.load(this.#word, 0) !== this.#seen) return nextTurn();
    let over = false;
    await Promise.race([changed(this.#word, 0, this.#seen, ms, () => over), new Promise(poke)]);
    over = true;
  }
}
