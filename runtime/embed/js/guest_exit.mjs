// Ends what a native wasm program runs, from inside one of its calls to us. An exception of ours would
// not do: C++'s `catch (...)` takes it, and std::terminate, which has one, then never ends. A trap is
// not caught by WebAssembly, also when JavaScript throws the same object on.
const trap = new WebAssembly.Instance(new WebAssembly.Module(new Uint8Array([
  0, 97, 115, 109, 1, 0, 0, 0, 1, 4, 1, 96, 0, 0, 3, 2, 1, 0, 7, 8, 1, 4, 116, 114, 97, 112, 0, 0,
  10, 5, 1, 3, 0, 0, 11, // (func (export "trap") unreachable)
]))).exports.trap;

const reasons = new WeakMap();

export function endGuest(reason) {
  try {
    trap();
  } catch (error) {
    reasons.set(error, reason);
    throw error;
  }
}

// Whether it is on its way out of the guest, and not to be answered.
export const isEnd = error => reasons.has(error);

// What endGuest was called with, or `error` itself if it is another one.
export const reasonOf = error => reasons.get(error) ?? error;
