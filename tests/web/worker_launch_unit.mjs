// Regression guard for runtime/embed/web/worker.mjs single launch pipeline:
// ensures desktop (?gui=), command, and shell modes share one unified initialization path
// so AOT loading (takeImages), background JIT translation (translateMore), and WebGPU
// shader compiler init (initCompiler) can never silently drift apart across modes.
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {dirname, resolve} from 'node:path';
import {fileURLToPath} from 'node:url';

const root = resolve(dirname(fileURLToPath(import.meta.url)), '../..');
const src = readFileSync(resolve(root, 'runtime/embed/web/worker.mjs'), 'utf8');

// 1. No separate startDesktop() fork that bypasses AOT/JIT or lazy rootfs.
assert.equal(/function\s+startDesktop\b/.test(src), false,
  'worker.mjs must not define a separate startDesktop() launch path');

// 2. Single Vmia.load + takeImages + translateMore scheduler shared by desktop, command, and shell.
assert.ok(src.includes('takeImages(wasm, manifest)'),
  'worker.mjs must load AOT images in the unified launch path');
assert.ok(src.includes('setInterval(() => translateMore(images), TRANSLATE_EVERY_MS)'),
  'worker.mjs must start the background JIT translator in the unified launch path');

// 3. Every normal launch branch (isDesktop, data.command, and shell) must invoke startAotSchedulers().
const schedCalls = src.match(/\bstartAotSchedulers\(\)/g) || [];
assert.ok(schedCalls.length >= 3,
  `expected startAotSchedulers() in desktop, command, and shell branches, found ${schedCalls.length}`);

// 4. Unified WebGPU init must initialize both GL and Vulkan shader compilers.
assert.ok(src.includes('await output.gl.initCompiler()'),
  'worker.mjs must await output.gl.initCompiler() in the unified GPU setup');
assert.ok(src.includes('await output.vk.initCompiler()'),
  'worker.mjs must await output.vk.initCompiler() in the unified GPU setup');

console.log('worker_launch_unit: single launch pipeline + AOT/JIT + GPU compiler init ok');
