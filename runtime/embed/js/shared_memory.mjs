// A WebAssembly memory that several threads share, as JavaScript sees it on this one. Where another
// thread grew it, `memory.buffer` may still be the shorter buffer from before for a while (V8 tells
// each thread at its next interrupt), and an address in the new part is out of its bounds. Growing
// by nothing asks for the buffer as it is now, in a fraction of a microsecond.

export function refreshed(memory) {
  if (typeof SharedArrayBuffer !== 'undefined' && memory.buffer instanceof SharedArrayBuffer) memory.grow(0);
  return memory;
}
