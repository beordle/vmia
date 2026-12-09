// The tests of probe.html: run on the page and in a worker.
const u = n => { const b = []; do { let x = n & 0x7f; n >>>= 7; if (n) x |= 0x80; b.push(x); } while (n); return b; };
const s = n => { const b = []; for (;;) { let x = n & 0x7f; n >>= 7; if ((n === 0 && !(x & 0x40)) || (n === -1 && (x & 0x40))) { b.push(x); return b; } b.push(x | 0x80); } };
const str = t => [...u(t.length), ...new TextEncoder().encode(t)];
const vec = items => [...u(items.length), ...items.flat()];
const sec = (id, body) => [id, ...u(body.length), ...body];
const I32 = 0x7f, V128 = 0x7b;
const func = (params, results) => [0x60, ...vec(params.map(p => [p])), ...vec(results.map(r => [r]))];
const body = (code, locals = []) => { const b = [...vec(locals), ...code, 0x0b]; return [...u(b.length), ...b]; };
const module = ({types, imports = [], funcs, memory, exports = [], codes}) => new Uint8Array([
  0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
  ...sec(1, vec(types)),
  ...(imports.length ? sec(2, vec(imports)) : []),
  ...sec(3, vec(funcs.map(f => u(f)))),
  ...(memory ? sec(5, vec([memory])) : []),
  ...(exports.length ? sec(7, vec(exports)) : []),
  ...sec(10, vec(codes)),
]);
const imp = (m, n, kind) => [...str(m), ...str(n), ...kind];
const TABLE = [0x01, 0x70, 0x00, 0x00]; // table funcref min 0
const exp = (n, idx) => [...str(n), 0x00, ...u(idx)];

// type0 (i32)->i32, type1 (i32 i32)->i32
const T0 = func([I32], [I32]), T1 = func([I32, I32], [I32]);
// The trampoline: call(fn, n) = call_indirect type0 (n) table[fn]  (as vmia.mjs's)
const trampoline = module({types: [T0, T1], imports: [imp('m', 'table', TABLE)], funcs: [1],
  exports: [exp('call', 0)], codes: [body([0x20, 1, 0x20, 0, 0x11, 0, 0])]});

// f(n): n == 0 ? 42 : <pre> tail-call f(n - 1) in the instance at table[1 + (n & 1)] (or itself)
const chain = ({self = false, same = false, cross = false, indirect = true, pre = [], memory = false, simd = false}) => {
  const imports = [imp('m', 'table', TABLE), imp('m', 'h', [0x00, 0])];
  if (memory) imports.push(imp('m', 'memory', [0x02, 0x00, ...u(memory)]));
  const next = [0x20, 0, 0x41, 1, 0x6b]; // n - 1
  const tail = self ? [...next, 0x12, 1] // return_call f
    : same ? [...next, 0x41, 1, 0x13, 0, 0] // return_call_indirect table[1]: this instance
    : indirect ? [...next, 0x41, 1, 0x20, 0, 0x41, 1, 0x71, 0x6a, 0x13, 0, 0] // return_call_indirect
    : cross ? [...next, 0x41, 1, 0x20, 0, 0x41, 1, 0x71, 0x6a, 0x11, 0, 0, 0x0f] // call_indirect, return
    : [...next, 0x10, 1, 0x0f]; // call f, return (no tail call)
  const mem = memory ? [0x20, 0, 0x41, ...s(12), 0x74, 0x41, ...s(0xfff000), 0x71, 0x20, 0, 0x36, 2, 0x80, 0x20] : [];
  const vec128 = simd ? [0xfd, 0x0c, ...new Array(16).fill(7), 0x21, 1, 0x20, 0, 0xfd, 0x11, 0x20, 1, 0xfd, 0x6e, 0x21, 1] : [];
  return module({types: [T0, T1], imports, funcs: [0], exports: [exp('f', 1)],
    codes: [body([...vec128, ...mem, 0x20, 0, 0x45, 0x04, I32, 0x41, 42, 0x05, ...pre, ...tail, 0x0b], simd ? [[1, V128]] : [])]});
};

const IMPORT = [0x20, 0, 0x10, 0, 0x1a];
export const tests = [
  ['return_call to itself', {self: true}, 4096],
  ['return_call_indirect, same instance', {same: true}, 4096],
  ['call_indirect (no tail), two instances, 8 deep', {indirect: false, cross: true}, 8],
  ['return_call_indirect, two instances, 2 deep', {}, 2],
  ['return_call_indirect, two instances, 8 deep', {}, 8],
  ['return_call_indirect, two instances, 64 deep', {}, 64],
  ['return_call_indirect, two instances, 4096 deep', {}, 4096],
  ['  ... with an import call, memory, SIMD', {pre: IMPORT, memory: 1024, simd: true}, 4096],
];

export async function run(report, skip = () => false) {
  for (const [name, options, depth] of tests) {
    if (skip(name)) continue;
    report({running: name});
    await new Promise(r => setTimeout(r, 50));
    try {
      const table = new WebAssembly.Table({element: 'anyfunc', initial: 1});
      const helper = new WebAssembly.Instance(new WebAssembly.Module(module({types: [T0], funcs: [0], exports: [exp('h', 0)], codes: [body([0x20, 0])]})));
      const memory = options.memory ? new WebAssembly.Memory({initial: options.memory}) : undefined;
      const compiled = new WebAssembly.Module(chain(options));
      const call = new WebAssembly.Instance(new WebAssembly.Module(trampoline), {m: {table}}).exports.call;
      for (let k = 0; k < 2; ++k) {
        const base = table.grow(1);
        const instance = new WebAssembly.Instance(compiled, {m: {table, h: helper.exports.h, ...(memory ? {memory} : {})}});
        table.set(base, instance.exports.f);
      }
      let result = 0, began = performance.now(), rounds = 0;
      while (performance.now() - began < 1500) { result = call(1, depth); ++rounds; }
      if (result !== 42) throw new Error(`got ${result}`);
      report({ok: name, rounds});
    } catch (error) {
      report({threw: name, error: String(error)});
    }
  }
}
