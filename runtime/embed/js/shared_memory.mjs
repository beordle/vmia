// A WebAssembly memory that several threads share, as JavaScript sees it on this one. Where another
// thread grew it, `memory.buffer` may still be the shorter buffer from before for a while (V8 tells
// each thread at its next interrupt), and an address in the new part is out of its bounds. Growing
// by nothing asks for the buffer as it is now.
//
// V8 does that under one lock for the whole process and interrupts every thread: 0.4 us alone, 4 us
// each when four threads ask at once. So whoever knows how far it will read or write says so in
// `end`, and memory that is known to reach there is left alone.

export function refreshed(memory, end = Infinity) {
  if (end > memory.buffer.byteLength && typeof SharedArrayBuffer !== 'undefined' &&
      memory.buffer instanceof SharedArrayBuffer) memory.grow(0);
  return memory;
}

// The module's own memory. It counts its pages as they come (host/nommu/linear_memory.h), so once
// counted(address) has said where, now() asks the engine only after the memory has grown; until then
// it asks every time.
export class ModuleMemory {
  #memory;
  #pages = null;

  constructor(memory) { this.#memory = memory; }

  counted(address) {
    if (address && typeof SharedArrayBuffer !== 'undefined' && this.#memory.buffer instanceof SharedArrayBuffer)
      this.#pages = new Int32Array(this.#memory.buffer, address >>> 0, 1);
  }

  // The memory, its buffer as long as what any thread has made of it by now.
  now() { return refreshed(this.#memory, this.#pages ? (Atomics.load(this.#pages, 0) >>> 0) * 65536 : Infinity); }
}

// A memory that may grow to `maximum` pages, or as near to it as this host allows: an engine without
// wasm guard pages sets the whole maximum aside at once, and a phone refuses what a desktop gives. A
// module takes a memory with a smaller maximum than its own. {memory, maximum: what it got}.
export function sharedMemoryUpTo(initial, maximum) {
  for (;;) {
    try {
      return {memory: new WebAssembly.Memory({initial, maximum, shared: true}), maximum};
    } catch (error) {
      if (maximum <= initial) throw error;
      maximum = Math.max(initial, maximum - (maximum >>> 2));
    }
  }
}

// Lets go of a copy that a request moved, now and not when the engine next collects its garbage. A
// shared memory of 1 GB counts as each thread's own heap, so a collection waits until a thread has
// left hundreds of MB of such copies (4 threads and 1 GB in WebKitGTK 2.52.6: 4.4 GB at the peak, 0.3 GB
// with this), and a phone ends the page before that.
export function release(buffer) {
  buffer.transfer?.(0);
}
