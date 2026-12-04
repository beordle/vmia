export function runJscJit({ seed, countCompiles, jitDisabled = false, preventInlining = () => {}, clock }) {
  let random = seed;

  function next() {
    random ^= random << 13;
    random ^= random >>> 17;
    random ^= random << 5;
    return random >>> 0;
  }

  function update(value, object) {
    return (Math.imul(value ^ object.key, 0x1f123bb5) + object.bias) >>> 0;
  }

  // Warm one object shape, then mix shape and value changes against an integer reference.
  preventInlining(update);
  const start = clock?.();
  for (let i = 0; i < 200_000; ++i) update(i, { key: 17, bias: i });
  const optimized = countCompiles(update);
  if (jitDisabled ? optimized !== 1_000_000 : optimized <= 0 || optimized >= 1_000_000) {
    throw new Error(`unexpected JSC tier count ${optimized}`);
  }
  const warmed = clock?.();
  const input = [{ key: 17, bias: 2 }, { bias: -17, key: 123, tag: true }, { key: 0xffffffff, bias: 0 }];
  let actual = seed;
  let expected = BigInt(seed);
  for (let i = 0; i < 20_000; ++i) {
    const object = input[next() % input.length];
    object.bias = next() | 0;
    actual = update(actual, object);
    expected = BigInt.asUintN(32, (expected ^ BigInt(object.key)) * 0x1f123bb5n + BigInt(object.bias));
    if (actual !== Number(expected)) throw new Error(`checksum mismatch at ${i}`);
  }
  const mixed = clock?.();

  const bytes = new Uint8Array([
    0, 97, 115, 109, 1, 0, 0, 0, 1, 7, 1, 96, 2, 127, 127, 1, 127, 3, 2, 1, 0,
    7, 7, 1, 3, 97, 100, 100, 0, 0, 10, 9, 1, 7, 0, 32, 0, 32, 1, 106, 11,
  ]);
  const wasm = new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports.add(40, 2);
  if (wasm !== 42) throw new Error("Wasm result mismatch");
  const result = { seed, checksum: actual, optimized, wasm };
  if (!clock) return result;
  const wasmDone = clock();

  const rounds = 262_144;
  const object = input[0];
  object.bias = 2;
  function hotLoop(value) {
    for (let i = 0; i < rounds; ++i) value = update(value, object);
    return value;
  }
  preventInlining(hotLoop);
  hotLoop(seed);
  hotLoop(seed);
  const dfgBefore = countCompiles(hotLoop);
  const trained = clock();
  const hot = [];
  for (let i = 0; i < 3; ++i) {
    const started = clock();
    const checksum = hotLoop(seed);
    hot.push({ checksum, nanoseconds: clock() - started });
  }
  return { ...result, phasesNs: { dfgWarmup: warmed - start, mixedShapes: mixed - warmed,
    wasm: wasmDone - mixed, hotWarmup: trained - wasmDone }, rounds, hot,
    hotDfgBefore: dfgBefore, hotDfgAfter: countCompiles(hotLoop) };
}
