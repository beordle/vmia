#!/usr/bin/env node
// Offline pre-instrumenter for VMIA native WASM32 guests.
// Applies emulateFpCasts + streaming Asyncify/EH/SIMD128/loop-fuel instrumentation at build time
// and stamps the "vmia.meta" custom section with PRE_INSTRUMENTED + SINGLE_THREADED/HAS_LOOP_FUEL
// so runtime startup hits 0ms fastBypass!
//
// Usage:
//   node runtime/tools/preinstrument_wasm.mjs [--single-thread | --multi-thread] [--no-fpcast] <in.wasm> <out.wasm>

import {readFileSync, writeFileSync} from 'node:fs';
import {emulateFpCasts} from '../embed/js/wasm_fpcast_emu.mjs';
import {instrumentNativeWasm, readVmiaMeta} from '../embed/js/wasm_stream_instrument.mjs';

const args = process.argv.slice(2);
let singleThreaded = null;
let doFpCast = true;
const positional = [];
for (const a of args) {
  if (a === '--single-thread') singleThreaded = true;
  else if (a === '--multi-thread') singleThreaded = false;
  else if (a === '--no-fpcast') doFpCast = false;
  else if (a === '-h' || a === '--help') {
    console.log('usage: node runtime/tools/preinstrument_wasm.mjs [--single-thread | --multi-thread] [--no-fpcast] <in.wasm> <out.wasm>');
    process.exit(0);
  } else {
    positional.push(a);
  }
}
if (positional.length !== 2) {
  console.error('usage: node runtime/tools/preinstrument_wasm.mjs [--single-thread | --multi-thread] [--no-fpcast] <in.wasm> <out.wasm>');
  process.exit(2);
}

const [inPath, outPath] = positional;
const raw = readFileSync(inPath);
const t0 = performance.now();
const fpBytes = doFpCast ? emulateFpCasts(raw) : raw;
const fpCastEmu = fpBytes !== raw;
const res = instrumentNativeWasm(fpBytes, {extended: true, emitMeta: true, singleThreaded, fpCastEmu});
const dt = performance.now() - t0;

if (!WebAssembly.validate(res.bytes)) {
  try { new WebAssembly.Module(res.bytes); } catch (e) {
    console.error(`preinstrument_wasm: validation failed: ${e.message}`);
    process.exit(1);
  }
  console.error('preinstrument_wasm: WebAssembly.validate returned false');
  process.exit(1);
}

writeFileSync(outPath, res.bytes);
const meta = readVmiaMeta(res.bytes);
console.log(
  `preinstrument_wasm: ${inPath} (${(raw.length / 1048576).toFixed(2)} MiB) -> ` +
  `${outPath} (${(res.bytes.length / 1048576).toFixed(2)} MiB) in ${dt.toFixed(0)}ms | ` +
  `flags=0x${(meta?.flags ?? 0).toString(16)} singleThread=${res.singleThreaded} loopFuel=${res.hasLoopFuel} fpCastEmu=${res.fpCastEmu}`,
);
