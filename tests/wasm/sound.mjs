// The guest's sound out of vmia.wasm (runtime/embed/js/audio.mjs), heard as the browser page's mixer
// (runtime/embed/web/mixer.mjs) plays it: the messages are kept with their times, and played afterwards on
// a clock that goes through those times.
//
//   node tests/wasm/sound.mjs [--mt] [--expect RAW] [--breaks MAX] [--env 'NAME=VALUE ...']
//       [--snapshot LINE] WASM PACK PROGRAM [ARG...]
//
// RAW: the S16LE samples some stream has to have been given, silence after them aside. MAX: how
// often the sound may break off (default: only says). Prints what each stream did.
// LINE: where the program prints it, the instance is snapshotted, and the restored one goes on.
import {fstatSync, openSync, readFileSync, readSync} from 'node:fs';
import {pathToFileURL} from 'node:url';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';
import {Mixer} from '../../runtime/embed/web/mixer.mjs';

const args = process.argv.slice(2), options = {};
while (args[0]?.startsWith('--')) {
  const name = args.shift().slice(2);
  options[name] = name === 'mt' ? true : args.shift();
}
const [wasm, pack, ...program] = args;

const environment = options.env ? options.env.split(' ').flatMap(pair => ['-e', pair]) : [];

const messages = [];
const listen = message => {
  if (message.what === 'port') message.port.on('message', listen).unref();
  else messages.push(message);
};
const module = readFileSync(wasm), fd = openSync(pack, 'r');
let printed = '';
async function load() {
  const vmia = await Vmia.load(module, {
    stdout: bytes => {
      printed += new TextDecoder().decode(bytes);
      process.stdout.write(bytes);
    },
    stderr: bytes => process.stderr.write(bytes),
    audio: {postMessage: listen},
    workers: options.mt ? 4 : undefined,
  });
  vmia.imageSource('root', fstatSync(fd).size, (offset, length, into) => {
    for (let done = 0, count; done < length; done += count)
      if (!(count = readSync(fd, into, done, length - done, Number(offset) + done))) return -5;
    return 0;
  }, pathToFileURL(pack).href);
  return vmia;
}
let vmia = await load(), snapshot = null;
let status = await vmia.run(['run', '--audio', ...environment, 'root', ...program], options.snapshot ? {
  onStep() {
    if (!printed.includes(options.snapshot)) return false;
    snapshot = vmia.snapshot();
    return true;
  },
} : {});
if (options.snapshot) {
  if (!snapshot) throw new Error('sound: no snapshot was taken');
  const saved = messages.length;
  vmia = await load();
  vmia.snapshotSource(snapshot.length, (offset, length, into) => {
    into.set(snapshot.subarray(Number(offset), Number(offset) + length));
    return 0;
  });
  messages.length = 0; // the restored instance's order begins anew, and its page is another
  status = await vmia.run(['restore', '--audio', '--root', 'root', 'mem://snap']);
  console.log(`restored: ${saved} messages before, ${messages.length} after`);
}
await new Promise(resolve => setTimeout(resolve, 50));
if (status) {
  console.error(`sound: the program ended with ${status}`);
  process.exit(1);
}
messages.sort((a, b) => a.order - b.order);
if (messages.some((message, i) => message.order !== i)) throw new Error('sound: a message is missing');

const streams = new Map();
for (const {what, stream, rate, channels, pcm} of messages) {
  if (what === 'open') streams.set(stream, {rate, channels, parts: []});
  else if (what === 'write') streams.get(stream).parts.push(Buffer.from(pcm));
}
for (const [id, {rate, channels, parts}] of streams) {
  const bytes = parts.reduce((sum, part) => sum + part.length, 0);
  console.log(`stream ${id}: ${rate} Hz, ${channels} channels, ${(bytes / 2 / channels / rate).toFixed(3)} s in ${parts.length} writes`);
}

// The device renders 128 frames at a time; a message is there from its time on.
const RATE = 48000, BLOCK = 128;
if (messages.length) {
  let now = messages[0].at / 1000, next = 0;
  const mixer = new Mixer(() => now), out = [new Float32Array(BLOCK), new Float32Array(BLOCK)];
  const end = messages.at(-1).at / 1000 + 2;
  for (; now < end; now += BLOCK / RATE) {
    while (next < messages.length && messages[next].at / 1000 <= now) mixer.take(messages[next++]);
    mixer.render(out, RATE);
  }
  const {breaks, lead, skipped, peak} = mixer.stats;
  console.log(`heard: broke off ${breaks} times, lead ${Math.round(lead * 1000)} ms, ${Math.round(skipped)} frames skipped, peak ${peak.toFixed(3)}`);
  if (options.breaks !== undefined && breaks > Number(options.breaks)) process.exit(1);
}
if (options.expect) {
  const want = readFileSync(options.expect);
  const has = [...streams.values()].some(({parts}) => {
    const got = Buffer.concat(parts);
    return got.subarray(0, want.length).equals(want) && got.subarray(want.length).every(byte => !byte);
  });
  if (!has) {
    console.error(`sound: no stream was given the samples of ${options.expect}`);
    process.exit(1);
  }
}
process.exit(0);
