// aot_retire.mjs VMIA.WASM ROOTFS.PACK [PROGRAM ARGUMENT...]: an embedder that translates a region again each time more of
// it ran, as the page does (embed/web/worker.mjs), and retires the image before. The modules of the
// retired images give their slots back (refactor/39-aot.md, section 10.18), the guest prints what it
// prints without any image, and the number of images made of a region grows with its logarithm.
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';

const [program, ...rest] = process.argv.slice(4);
const wasm = await WebAssembly.compile(readFileSync(process.argv[2]));
const pack = readFileSync(process.argv[3]);
// Applets one after another: each runs code of busybox's that none before it ran.
const script = `cd /tmp; i=0; while [ $i -lt 3 ]; do i=$((i+1))
seq 1 400 > a; md5sum a; sha1sum a; sha256sum a; sha512sum a; cksum a; sort -r a | head -n 3
gzip -c a > a.gz; gunzip -c a.gz | tail -n 2; awk '{s+=$1*$1} END {print s}' a; sed -n 's/^3\\(.\\)7$/<\\1>/p' a
grep -c 7 a; tr 0-9 a-j < a | uniq | wc; od -An -tx1 a | md5sum; expr 17 '*' 23; printf '%05d %x\\n' 42 255
base64 a | md5sum; bzip2 -c a | bunzip2 | cmp - a && echo same; diff a a && echo none; echo '2^64 7*6' | tr ' ' '\\n' | bc
find /etc -name 'p*' | sort | head -n 4; cut -c1 a | sort | uniq -c; tar -cf - a | tar -tf -; done`;

const command = program ? [program, ...rest] : ['/bin/busybox', 'sh', '-c', script];

async function run(translate) {
  let out = '', err = '', instantiated = 0, made = 0, retired = 0, largest = 0;
  const vm = await Vmia.load(wasm, {
    stdout: b => { out += Buffer.from(b); }, stderr: b => { err += Buffer.from(b); },
    aotModule: (name, functions, state) => { if (state === 'instantiated') ++instantiated; },
  });
  vm.image('root', pack);
  const builder = translate ? await Vmia.load(wasm) : null, regions = new Map();
  if (translate) vm.aotRecord({hot: true});
  const taken = new Map(); // an image's number -> its modules the instance has taken
  const status = await vm.run(['run', '--debug', 'aot=stats', 'root', ...command], {
    onStep() {
      if (!translate) return false;
      for (let request; (request = vm.aotPending(16));) {
        const before = regions.get(request.region);
        const profile = (before?.profile ?? '') + request.profile;
        const built = builder.aotBuild({...request, profile});
        const count = {modules: 0};
        const number = vm.aot(built.index, name => {
          ++count.modules;
          return built.modules.find(m => m.name === name).bytes;
        });
        assert.ok(number >= 0);
        ++made;
        taken.set(number, count);
        if (before) {
          vm.retire(before.number);
          retired += taken.get(before.number).modules;
        }
        const images = (before?.images ?? 0) + 1;
        largest = Math.max(largest, images);
        regions.set(request.region, {number, profile, images});
      }
      return false;
    },
  });
  assert.equal(status, 0, err);
  const [, free, waiting, coming] =
    (err.match(/aot: (\d+) modules of retired images let go of, (\d+) waiting, (\d+) not in place yet/) ?? [0, 0, 0, 0]).map(Number);
  return {out, made, retired, instantiated, free, waiting, coming, largest};
}

const plain = await run(false), images = await run(true);
assert.match(plain.out, program ? /./ : /same\nnone\n/);
assert.equal(images.out, plain.out);
assert.ok(images.retired > 0, 'no image that ran was retired: the check checked nothing');
// The instance ends in a slice, which the last ones may wait for; and with several workers maybe
// before each has put a module into its table, which is retired once they all have.
assert.equal(images.free + images.waiting + images.coming, images.retired);
assert.ok(images.free > 0);
assert.ok(images.largest <= 32, `${images.largest} images of one region`);
console.log(`wasm: ${images.made} images made, ${images.instantiated} modules taken, ` +
            `${images.free} of the ${images.retired} retired ones let go of ok`);
process.exit(0); // the workers of a build with several wait for more
