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
