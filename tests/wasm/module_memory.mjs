// The module's memory as JavaScript reads it when another thread has grown it (ModuleMemory,
// runtime/embed/js/shared_memory.mjs; runtime/refactor/34-wasm.md, section 4): the buffer reaches as
// far as the pages counted, and the engine, whose answer interrupts every thread, is asked after a
// growth alone.
//
//   node tests/wasm/module_memory.mjs
//
// How long a thread keeps the shorter buffer is up to the engine, so `seen` stands for a thread that
// keeps it until it asks: it grows by nothing, and then has the buffer of the memory itself.
import {ModuleMemory} from '../../runtime/embed/js/shared_memory.mjs';

const PAGE = 65536, COUNT = 1024; // where the pages are counted
const fail = text => { console.error(`module memory: ${text}`); process.exit(1); };
const memory = new WebAssembly.Memory({initial: 2, maximum: 64, shared: true});
let asked = 0;
const seen = {buffer: memory.buffer, grow() { ++asked; this.buffer = memory.buffer; }};

const own = new ModuleMemory(seen);
own.now();
if (asked !== 1) fail(`asked ${asked} times before the pages are counted, want 1`);
own.counted(COUNT);
asked = 0;
for (let i = 0; i < 1000; ++i) own.now();
if (asked) fail(`asked ${asked} times though nothing grew`);
for (let round = 1; round <= 20; ++round) {
  const pages = memory.grow(3) + 3; // as another thread does: grown, then counted
  Atomics.store(new Int32Array(memory.buffer), COUNT / 4, pages);
  if (seen.buffer.byteLength >= pages * PAGE) fail('the stand-in does not keep the shorter buffer');
  if (own.now().buffer.byteLength < pages * PAGE) fail(`growth ${round}: ${seen.buffer.byteLength} bytes, want ${pages * PAGE}`);
  own.now();
  if (asked !== round) fail(`asked ${asked} times after ${round} growths`);
}
// A memory that is not shared is its own thread's: never asked for.
const alone = {buffer: new ArrayBuffer(PAGE), grow: () => fail('asked for a memory of one thread')};
const single = new ModuleMemory(alone);
single.counted(COUNT);
single.now();
console.log('module memory: ok');
