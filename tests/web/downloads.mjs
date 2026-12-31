// downloads.mjs (runtime/embed/web/): modules that a worker asked for arrive while it sleeps, so that
// they do not hold the site's one connection when what would wake it has to come through the same. In
// headless Chromium: a worker asks for modules, sleeps, and asks the server how many it has sent whole.
//
//   node tests/web/downloads.mjs PLAYWRIGHT_PACKAGE_DIRECTORY
import {createServer} from 'node:http';
import {createHash} from 'node:crypto';
import {readFileSync} from 'node:fs';

const {chromium} = await import(`${process.argv[2]}/index.mjs`);

// A module of a custom section only: `size` bytes that need no compiling, more than a browser keeps
// of an answer nobody reads.
const SIZE = 12 << 20, COUNT = 4;
const leb = value => { const out = []; do { out.push(value & 127 | (value > 127 ? 128 : 0)); value >>>= 7; } while (value); return out; };
const wasm = Buffer.concat([Buffer.from([0, 97, 115, 109, 1, 0, 0, 0, 0, ...leb(SIZE + 1), 0]), Buffer.alloc(SIZE, 7)]);
const integrity = `sha256-${createHash('sha256').update(wasm).digest('base64')}`;

const WORKER = `
const {Downloads, fetchModule} = await import('/downloads.mjs');
onmessage = async ({data: {integrity, count, here}}) => {
  const downloads = await Downloads.start();
  const url = i => new URL('/' + (here ? 'here' : 'there') + i + '.wasm', location.href);
  const all = Array.from({length: count}, (_, i) => here ? fetchModule(url(i), integrity) : downloads.module(url(i), integrity));
  await new Promise(resolve => setTimeout(resolve, 300)); // the requests are out
  Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, 3000);
  const ask = new XMLHttpRequest();
  ask.open('GET', '/sent', false);
  ask.send();
  const made = await Promise.all(all);
  const wrong = await downloads.module(url(0), 'sha256-' + btoa('0'.repeat(32))).then(() => 'taken', () => 'refused');
  const gone = await downloads.module(new URL('/gone', location.href)).catch(error => error.message);
  postMessage({sent: +ask.responseText, wrong, gone, modules: made.every(({module, blob}) => module instanceof WebAssembly.Module && blob.size === ${wasm.length})});
};
postMessage('ready');`;

let sent = 0;
// Its worker cannot load what it needs: no worker then, and the module comes all the same.
let broken = false;
const server = createServer((request, response) => {
  const head = {'cross-origin-opener-policy': 'same-origin', 'cross-origin-embedder-policy': 'require-corp', 'cache-control': 'no-store'};
  const send = (type, body) => { response.writeHead(200, {...head, 'content-type': type}); response.end(body); };
  if (request.url === '/') send('text/html', '<!doctype html>');
  else if (request.url === '/worker.js') send('text/javascript', WORKER);
  else if (request.url === '/sent') send('text/plain', String(sent));
  else if (broken && request.url === '/downloads.mjs' && /downloads_worker/.test(request.headers.referer ?? '')) send('text/javascript', '}');
  else if (/^\/downloads\w*\.mjs$/.test(request.url)) send('text/javascript', readFileSync(new URL(`../../runtime/embed/web${request.url}`, import.meta.url)));
  else if (request.url.endsWith('.wasm')) {
    response.on('finish', () => ++sent);
    response.writeHead(200, {...head, 'content-type': 'application/wasm'});
    response.write(wasm.subarray(0, 16));
    setTimeout(() => response.end(wasm.subarray(16)), 1000); // it sleeps by now
  } else {
    response.writeHead(404, head);
    response.end();
  }
}).listen(0, '127.0.0.1');
await new Promise(resolve => server.once('listening', resolve));
const browser = await chromium.launch();
const page = await browser.newPage();
await page.goto(`http://127.0.0.1:${server.address().port}/`);
const visit = here => page.evaluate(message => new Promise((resolve, reject) => {
  const worker = new Worker('/worker.js', {type: 'module'});
  worker.onerror = event => reject(new Error(event.message || 'the worker failed'));
  worker.onmessage = ({data}) => data === 'ready' ? worker.postMessage(message) : (worker.terminate(), resolve(data));
}), {integrity, count: COUNT, here});
// The worker's own fetches stop while it sleeps: else the test says nothing.
const own = await visit(true);
sent = 0;
const got = await visit(false);
sent = 0;
broken = true;
const alone = await visit(false);
await browser.close();
server.close();
const ok = own.sent < COUNT && got.sent === COUNT && got.modules && got.wrong === 'refused' && /404/.test(got.gone) && alone.modules && alone.sent < COUNT;
console.log(`web: downloads: ${got.sent} of ${COUNT} modules arrived while the worker slept, ${own.sent} of its own ${ok ? 'ok' : `FAIL ${JSON.stringify({own, got, alone})}`}`);
process.exit(ok ? 0 : 1);
