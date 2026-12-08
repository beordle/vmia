#!/usr/bin/env node
// `vmia` on Node: runs vmia.wasm (runtime/tools/build_wasm.sh) through the embedder (vmia.mjs) with
// this process's standard streams. Everything Node-only is here.
//
//   node runtime/embed/js/node.mjs [--wasm FILE] --image NAME=PACK ... [--aot INDEX] [--aot-profile FILE]
//       run [OPTION...] NAME PROGRAM [ARG...]
//
// --wasm names the module (default: vmia.wasm beside this file); each --image hands it an ELFROOT
// pack (runtime/tools/pack_rootfs.py) under NAME. --aot hands it an image of code made ahead of time
// (vmia-aot-build --target wasm32 -o INDEX), whose modules are INDEX.d/NAME.wasm; --aot-profile
// writes the profile of what the interpreter ran to FILE at the end (with `run --debug
// aot-profile`). The rest is `vmia`'s command line. The guest reads this process's standard input
// when it is not a terminal, else end of file. Exits with the instance's status, as `vmia run`
// does; 125 when vmia itself fails.
import {readFileSync, writeFileSync} from 'node:fs';
import {fileURLToPath} from 'node:url';
import {Vmia} from './vmia.mjs';

const usage = 'usage: node node.mjs [--wasm FILE] --image NAME=PACK ... [--aot INDEX] [--aot-profile FILE] run [OPTION...] NAME PROGRAM [ARG...]';
let wasm = fileURLToPath(new URL('vmia.wasm', import.meta.url));
const images = [];
let aot = null, aotProfile = null;
const args = process.argv.slice(2);
while (args.length && args[0].startsWith('--')) {
  const option = args.shift();
  const value = args.shift();
  if (value === undefined) break;
  if (option === '--wasm') wasm = value;
  else if (option === '--image' && value.includes('=')) images.push(value.split(/=(.*)/s).slice(0, 2));
  else if (option === '--aot') aot = value;
  else if (option === '--aot-profile') aotProfile = value;
  else {
    process.stderr.write(`${usage}\n`);
    process.exit(2);
  }
}

// Writes go out in order, and the process exits only once they are out (a pipe may be slow).
const writer = stream => bytes => stream.write(bytes);
const finish = status => {
  let pending = 2;
  const done = () => { if (--pending === 0) process.exit(status); };
  process.stdout.write('', done);
  process.stderr.write('', done);
};

try {
  const vmia = await Vmia.load(readFileSync(wasm), {stdout: writer(process.stdout), stderr: writer(process.stderr)});
  for (const [name, file] of images) vmia.image(name, readFileSync(file));
  if (aot) vmia.aot(readFileSync(aot), name => new Uint8Array(readFileSync(`${aot}.d/${name}.wasm`)));
  const reading = !process.stdin.isTTY;
  if (reading) {
    process.stdin.on('data', chunk => vmia.stdin(new Uint8Array(chunk)));
    process.stdin.on('end', () => vmia.stdinEnd());
  }
  const status = await vmia.run(args, {stdin: reading});
  if (aotProfile) writeFileSync(aotProfile, vmia.aotProfile());
  if (reading) process.stdin.destroy();
  finish(status);
} catch (error) {
  process.stderr.write(`vmia: ${error.message}\n`);
  finish(125);
}
