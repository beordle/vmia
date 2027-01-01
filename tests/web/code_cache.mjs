// downloads.mjs (runtime/embed/web/): what the browser keeps of a module that came from its address. The
// second visit asks the server for nothing, and runs the machine code of the first one: it compiles no
// function again. In headless Chromium, with a profile on disk (a private window keeps no code).
//
//   node tests/web/code_cache.mjs PLAYWRIGHT_PACKAGE_DIRECTORY
import {createServer} from 'node:http';
import {createHash} from 'node:crypto';
import {mkdtempSync, readFileSync, rmSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';

const {chromium} = await import(`${process.argv[2]}/index.mjs`);

// COUNT functions i32 -> i32 in the table `t`, each a loop of a long body, so that their first calls take
// long enough to see and V8 optimizes them: it is optimized code that it gives the browser to keep.
const COUNT = 600, STEPS = 60;
const unsigned = value => { const out = []; do { out.push(value & 127 | (value > 127 ? 128 : 0)); value >>>= 7; } while (value); return out; };
const signed = value => {
  for (const out = []; ; value >>= 7) {
    if (value >= -64 && value < 64) return [...out, value & 127];
    out.push(value & 127 | 128);
  }
};
const section = (id, bytes) => [id, ...unsigned(bytes.length), ...bytes];
const GET = 0x20, SET = 0x21, TEE = 0x22, CONST = 0x41, ADD = 0x6a, MUL = 0x6c, XOR = 0x73, SHIFT = 0x76;
function body(seed) { // (param n) (local i x): do { x = steps(x, i) } while (++i < n); x
  const code = [1, 2, 0x7f, 0x03, 0x40];
  for (let k = 0; k < STEPS; ++k)
    code.push(GET, 2, CONST, ...signed(seed * 7919 + k * 31 & 0xffff), XOR, CONST, ...signed(k % 13 + 3), MUL, GET, 1, ADD,
      TEE, 2, CONST, ...signed(k % 29 + 1), SHIFT, GET, 2, ADD, SET, 2);
  code.push(GET, 1, CONST, 1, ADD, TEE, 1, GET, 0, 0x48, 0x0d, 0, 0x0b, GET, 2, 0x0b);
  return [...unsigned(code.length), ...code];
}
const each = make => Array.from({length: COUNT}, (_, i) => make(i)).flat();
const wasm = Buffer.from([0, 97, 115, 109, 1, 0, 0, 0,
  ...section(1, [1, 0x60, 1, 0x7f, 1, 0x7f]), ...section(3, [...unsigned(COUNT), ...each(() => 0)]),
  ...section(4, [1, 0x70, 0, ...unsigned(COUNT)]), ...section(7, [1, 1, 116, 1, 0]),
  ...section(9, [1, 0, CONST, 0, 0x0b, ...unsigned(COUNT), ...each(unsigned)]),
  ...section(10, [...unsigned(COUNT), ...each(body)])]);
const digest = createHash('sha256').update(wasm).digest();

const WORKER = `
const {Downloads} = await import('/downloads.mjs');
onmessage = async ({data: {path, integrity}}) => {
  const module = await (await Downloads.start()).module(new URL(path, location.href), integrity);
  const table = new WebAssembly.Instance(module).exports.t;
  const began = performance.now();
  let sum = 0;
  for (let i = 0; i < table.length; ++i) sum = sum * 31 + table.get(i)(1) | 0; // each function's first call
  const first = performance.now() - began;
  for (let round = 0; round < 80; ++round) for (let i = 0; i < table.length; ++i) table.get(i)(300); // now it is hot
  postMessage({first, sum});
};
postMessage('ready');`;

let asked = 0;
const server = createServer((request, response) => {
  const send = (type, text, caching = 'no-store') => {
    response.writeHead(200, {'content-type': type, 'cache-control': caching, 'content-length': Buffer.byteLength(text)});
    response.end(text);
  };
  if (request.url === '/') return send('text/html', '<!doctype html>');
  if (request.url === '/worker.js') return send('text/javascript', WORKER);
  if (/^\/downloads\w*\.mjs$/.test(request.url)) return send('text/javascript', readFileSync(new URL(`../../runtime/embed/web${request.url}`, import.meta.url)));
  if (request.url === '/js/ranges.mjs') return send('text/javascript', readFileSync(new URL('../../runtime/embed/js/ranges.mjs', import.meta.url)));
  if (request.url.endsWith('.wasm')) return ++asked, send('application/wasm', wasm, 'public, max-age=31536000, immutable');
  response.writeHead(404).end();
}).listen(0, '127.0.0.1');
await new Promise(resolve => server.once('listening', resolve));

const profile = mkdtempSync(join(tmpdir(), 'vmia-code-cache-'));
async function visit() {
  const context = await chromium.launchPersistentContext(profile);
  const page = await context.newPage();
  await page.goto(`http://127.0.0.1:${server.address().port}/`);
  const got = await page.evaluate(message => new Promise((resolve, reject) => {
    const worker = globalThis.worker = new Worker('/worker.js', {type: 'module'});
    worker.onerror = event => reject(new Error(event.message || 'the worker failed'));
    worker.onmessage = ({data}) => data === 'ready' ? worker.postMessage(message) : resolve(data);
  }), {path: `/${digest.toString('hex')}.wasm`, integrity: `sha256-${digest.toString('base64')}`});
  await page.waitForTimeout(4000); // V8 hands its code over once it optimized nothing for 2 s
  await context.close();
  return got;
}
let ok = false, one, again;
try {
  one = await visit();
  // A busy machine is late with the code, or stops this at a bad moment: it has a few visits.
  for (let visits = 1; visits <= 4 && !ok; ++visits) {
    again = await visit();
    ok = asked === 1 && one.sum === again.sum && again.first < one.first / 3;
  }
} finally {
  server.close();
  rmSync(profile, {recursive: true, force: true, maxRetries: 5});
}
console.log(`web: code cache: ${COUNT} functions' first calls ${one.first.toFixed(1)} ms, on a later visit ${again?.first.toFixed(1)} ms, ` +
  `the module asked of the server ${asked} time(s) ${ok ? 'ok' : 'FAIL'}`);
process.exit(ok ? 0 : 1);
