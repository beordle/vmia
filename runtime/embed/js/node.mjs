#!/usr/bin/env node
// `vmia` on Node: runs vmia.wasm (runtime/tools/build_wasm.sh) through the embedder (vmia.mjs) with
// this process's standard streams. Everything Node-only is here.
//
//   node runtime/embed/js/node.mjs [--wasm FILE] --image NAME=PACK ... [--aot INDEX] [--aot-profile FILE] [--aot-regions DIR]
//       run [OPTION...] NAME PROGRAM [ARG...]
//
// --wasm names the module (default: vmia.wasm beside this file). --sdk uses the installed
// @vmia/runtime instead. --image loads an ELFROOT pack, and --image-file reads one pack on demand.
// --aot hands it an image of code made ahead of time
// (vmia-aot-build --target wasm32 -o INDEX), whose modules are INDEX.d/NAME.wasm; --aot-profile
// writes the profile of what the interpreter ran to FILE at the end (with `run --debug
// aot-profile` or `--debug aot-profile-hot`). For restored executable mappings,
// --aot-regions exports the matching content files for vmia-aot-build --root.
// The rest is `vmia`'s command line. The guest reads this process's standard input
// when it is not a terminal, else end of file. With -t its standard streams are a terminal of the
// module's (refactor/39-terminals.md, section 4): this process's terminal, in raw mode, types at it
// and gives it its size; or, when standard input is not a terminal, what it reads is typed at it.
// Exits with the instance's status, as `vmia run` does; 125 when vmia itself fails. `run --egress
// ws://RELAY/` (or wss://) sends the guest's TCP connections through that Wisp relay, over Node's
// WebSocket (refactor/40-wisp.md; runtime/embed/wisp/server.mjs is one).
import {createHash} from 'node:crypto';
import {createRequire} from 'node:module';
import {join} from 'node:path';
import {closeSync, fstatSync, mkdirSync, openSync, readFileSync, readSync, writeFileSync} from 'node:fs';
import {fileURLToPath, pathToFileURL} from 'node:url';
import {Vmia, WispNetwork} from '../sdk.mjs';

// One scratch buffer for large packs. imageFrom copies each chunk into the
// worker before requesting the next, so nothing keeps a whole second image.
async function loadPack(vm, name, file) {
  const fd = openSync(file, 'r');
  try {
    const stat = fstatSync(fd);
    if (!stat.isFile() || !stat.size) return vm.image(name, readFileSync(fd));
    function* chunks() {
      const block = Buffer.allocUnsafe(Math.min(stat.size, 1024 * 1024));
      for (;;) {
        const n = readSync(fd, block, 0, block.length, null);
        if (!n) break;
        yield block.subarray(0, n);
      }
    }
    await vm.imageFrom(name, chunks(), stat.size);
  } finally {
    closeSync(fd);
  }
}

const usage = 'usage: node node.mjs [--wasm FILE | --sdk] [--image NAME=PACK]... [--image-file NAME=PACK] [--aot INDEX] [--aot-profile FILE] [--aot-regions DIR] [--snapshot FILE] [--snapshot-out FILE] [--snapshot-on-output TEXT] run|restore [OPTION...] ...';
let wasm = fileURLToPath(new URL('vmia.wasm', import.meta.url));
const images = [];
let imageFile = null, useSdk = false;
let aot = null, aotProfile = null, aotRegions = null;
let snapshotIn = null, snapshotOut = null, snapshotTrigger = null;
const args = process.argv.slice(2);
while (args.length && args[0].startsWith('--')) {
  const option = args.shift();
  if (option === '--sdk') {
    useSdk = true;
    continue;
  }
  const value = args.shift();
  if (value === undefined) break;
  if (option === '--wasm') wasm = value;
  else if (option === '--image' && value.includes('=')) images.push(value.split(/=(.*)/s).slice(0, 2));
  else if (option === '--image-file' && !imageFile && /^[^=]+=.+/s.test(value)) imageFile = value.split(/=(.*)/s).slice(0, 2);
  else if (option === '--aot') aot = value;
  else if (option === '--aot-profile') aotProfile = value;
  else if (option === '--aot-regions') aotRegions = value;
  else if (option === '--snapshot') snapshotIn = value;
  else if (option === '--snapshot-out') snapshotOut = value;
  else if (option === '--snapshot-on-output') snapshotTrigger = value;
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

// Whether the command's options (before the image) ask for a terminal: -t, alone or in a group.
const withValue = new Set(['--name', '--root', '--upper', '-v', '-w', '-e', '--user', '--platform', '--cpu',
  '--insn-policy', '--egress', '--dns', '-p', '--sandbox', '--debug', '--tty-size', '--remap']);
const wantsTerminal = words => {
  for (let i = 1; i < words.length; ++i) {
    const word = words[i];
    if (word === '--') return false;
    if (!word.startsWith('-')) return false;
    if (/^-[a-z]*t[a-z]*$/.test(word)) return true;
    if (word === '--serial') i += 2;
    else if (withValue.has(word)) ++i;
  }
  return false;
};

function readRange(fd, offset, length, dst) {
  let done = 0;
  while (done < length) {
    const count = readSync(fd, dst, done, length - done, offset + done);
    if (count <= 0) return -5; // EIO
    done += count;
  }
  return 0;
}

let snapFd = -1, imageFd = -1;
try {
  let sdk = null;
  if (useSdk) {
    // Resolve from outside runtime/embed, where @vmia/runtime is the checkout's own package name.
    const resolve = createRequire(new URL('../../../package.json', import.meta.url)).resolve;
    let installed;
    try {
      installed = resolve('@vmia/runtime');
    } catch (error) {
      if (error.code !== 'MODULE_NOT_FOUND') throw error;
      throw new Error('from the repository root, run npm install --prefix . @vmia/runtime@alpha, or pass --wasm FILE', {cause: error});
    }
    sdk = await import(pathToFileURL(installed));
  }
  const network = sdk ? new sdk.WispNetwork() : new WispNetwork();
  let wantSnapshot = Boolean(snapshotOut && !snapshotTrigger);
  let snapshotTaken = false;
  let captured = '';
  const decoder = new TextDecoder();
  const onStdout = bytes => {
    process.stdout.write(bytes);
    if (snapshotOut && snapshotTrigger && !wantSnapshot) {
      captured += decoder.decode(bytes, {stream: true});
      if (captured.includes(snapshotTrigger)) wantSnapshot = true;
      else if (captured.length > Math.max(4096, snapshotTrigger.length * 4))
        captured = captured.slice(-snapshotTrigger.length * 2);
    }
  };
  const output = {stdout: onStdout, stderr: writer(process.stderr), network};
  const vmia = sdk ? await sdk.createRuntime(output) : await Vmia.load(readFileSync(wasm), output);
  for (const [name, file] of images) await loadPack(vmia, name, file);
  if (imageFile) {
    const [name, file] = imageFile;
    imageFd = openSync(file, 'r');
    const stat = fstatSync(imageFd);
    if (!stat.isFile() || !stat.size) throw new Error(`expected a nonempty rootfs pack: ${file}`);
    // The other workers of vmia-mt.wasm open the file themselves.
    vmia.imageSource(name, stat.size, (offset, length, dst) => readRange(imageFd, Number(offset), length, dst), pathToFileURL(file).href);
  }
  if (aot) vmia.aot(readFileSync(aot), name => new Uint8Array(readFileSync(`${aot}.d/${name}.wasm`)));
  if (snapshotIn) {
    snapFd = openSync(snapshotIn, 'r');
    const size = fstatSync(snapFd).size;
    vmia.snapshotSource(size, (offset, length, dst) => readRange(snapFd, Number(offset), length, dst),
                        {readUrl: pathToFileURL(snapshotIn).href});
  }
  const terminal = wantsTerminal(args);
  const raw = terminal && process.stdin.isTTY;
  const reading = !process.stdin.isTTY || raw;
  if (reading) {
    process.stdin.on('data', chunk => vmia.stdin(new Uint8Array(chunk)));
    // A terminal's end of file is typed (^D), not the end of what types at it.
    if (!terminal) process.stdin.on('end', () => vmia.stdinEnd());
  }
  let options = {stdin: reading};
  if (terminal) {
    const size = () => ({cols: process.stdout.columns || 80, rows: process.stdout.rows || 24});
    // An explicit --tty-size holds; else this process's terminal's size, and its changes.
    if (!args.includes('--tty-size')) {
      options = {terminal: size()};
      if (process.stdout.isTTY) process.stdout.on('resize', () => { const {cols, rows} = size(); vmia.resize(cols, rows); });
    }
    if (raw) process.stdin.setRawMode(true);
  }
  if (snapshotOut) {
    options.onStep = () => {
      if (!wantSnapshot || snapshotTaken) return false;
      const bytes = vmia.snapshot();
      if (!bytes) throw new Error(`no snapshot: ${vmia.snapshotError}`);
      writeFileSync(snapshotOut, bytes);
      snapshotTaken = true;
      return true;
    };
  }
  const status = await vmia.run(args, options);
  if (raw) process.stdin.setRawMode(false);
  if (aotRegions) {
    // File-backed entries may describe a segment of a larger executable.
    // Only a complete content match can serve as input to the offline builder.
    mkdirSync(aotRegions, {recursive: true, mode: 0o700});
    const seen = new Set();
    for (let req; (req = vmia.aotPending(1));) {
      const digest = createHash('sha256').update(req.bytes).digest('hex');
      if (digest !== req.region.split(' ')[1] || seen.has(digest)) continue;
      seen.add(digest);
      const file = join(aotRegions, digest);
      try {
        writeFileSync(file, req.bytes, {flag: 'wx', mode: 0o600});
      } catch (error) {
        if (error.code !== 'EEXIST' || !readFileSync(file).equals(req.bytes)) throw error;
      }
    }
  }
  if (aotProfile) writeFileSync(aotProfile, vmia.aotProfile());
  if (reading) process.stdin.destroy();
  if (snapFd >= 0) closeSync(snapFd);
  if (imageFd >= 0) closeSync(imageFd);
  if (snapshotOut && !snapshotTaken) {
    process.stderr.write(`vmia: guest exited (${status}) before snapshot trigger\n`);
    finish(1);
  } else {
    finish(status);
  }
} catch (error) {
  if (snapFd >= 0) closeSync(snapFd);
  if (imageFd >= 0) closeSync(imageFd);
  process.stderr.write(`vmia: ${error.message}\n`);
  finish(125);
}
