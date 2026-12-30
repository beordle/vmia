// Runs native wasm32 programs on vmia-mt.wasm in a real WebKit (Debian's webkit2gtk-driver), whose
// workers and SharedArrayBuffer behave as in no other engine: a worker starts only while the thread
// that made it runs its event loop.
//
// Usage: node tests/wasm/webkit.mjs VMIA_MT_WASM ROOT_PACK EXPECTED PROGRAM [ARG...]
// Passes when the program exits 0 and its output contains EXPECTED. EXPECTED may be --stop: then the
// page ends the worker after a second, and the program's threads must have stopped writing to
// /dev/vmia-swap soon after. The server here keeps the device's areas (embed/js/swap_http.mjs).
// Needs xvfb-run too.
import {spawn} from 'node:child_process';
import fs from 'node:fs';
import http from 'node:http';
import os from 'node:os';
import path from 'node:path';

const [, , wasm, pack, expected, ...argv] = process.argv;
if (!argv.length) {
  console.error('usage: node tests/wasm/webkit.mjs VMIA_MT_WASM ROOT_PACK EXPECTED PROGRAM [ARG...]');
  process.exit(2);
}
const LIMIT_MS = Number(process.env.VMIA_WEBKIT_LIMIT_MS ?? 40000);
// More of Vmia.load's options, as JSON: {"nativeWasmInstrument": false} is a program that cannot yield.
const options = JSON.parse(process.env.VMIA_WEBKIT_OPTIONS ?? '{}');
const embed = process.env.VMIA_WEBKIT_EMBED ?? path.join(path.dirname(new URL(import.meta.url).pathname), '../../runtime/embed');

const PAGE = `<!doctype html><script>
const worker = new Worker('/worker.mjs', {type: 'module'});
worker.onmessage = event => { window.result = event.data; };
${expected === '--stop' ? "setTimeout(() => { worker.terminate(); window.stopped = true; }, 1500);" : ''}
worker.onerror = event => { window.result = {error: event.message || 'the worker did not load'}; };
</script>`;
const WORKER = `import {Vmia} from '/js/vmia.mjs';
let output = '';
const write = bytes => { output += new TextDecoder().decode(bytes.slice()); };
try {
  const get = async url => new Uint8Array(await (await fetch(url)).arrayBuffer());
  const vm = await Vmia.load(await get('/vmia.wasm'), {stdout: write, stderr: write, workers: 4,
    swap: {module: new URL('/js/swap_http.mjs', location.href).href, config: {baseUrl: '/swap', token: 'secret'}}, ...${JSON.stringify(options)}});
  vm.image('root', await get('/root.pack'));
  const start = performance.now();
  const status = await vm.run(['run', '--root', 'root', ...${JSON.stringify(argv)}]);
  postMessage({status, output, seconds: (performance.now() - start) / 1000});
} catch (e) {
  postMessage({error: String(e?.stack || e), output});
}`;
const TYPES = {'.mjs': 'text/javascript', '.wasm': 'application/wasm', '.html': 'text/html'};
const areas = new Map(), beats = [];
let lastArea = 0, swapped = 0;
const swap = {
  open: () => { areas.set(++lastArea, fs.openSync(path.join(os.tmpdir(), `vmia-swap-${process.pid}-${lastArea}`), 'w+')); return `${lastArea}`; },
  write: (fd, query, body) => { beats.push(Date.now()); swapped += body.length; return `${fs.writeSync(fd, body, 0, body.length, query.offset)}`; },
  read(fd, query) {
    const bytes = Buffer.alloc(query.length);
    return bytes.subarray(0, fs.readSync(fd, bytes, 0, query.length, query.offset));
  },
  discard(fd, query) {
    const size = Math.min(query.length, fs.fstatSync(fd).size - query.offset);
    if (size > 0) fs.writeSync(fd, Buffer.alloc(size), 0, size, query.offset);
    return '0';
  },
  close(fd, query) { fs.closeSync(fd); areas.delete(query.area); return '0'; },
  end() { for (const area of [...areas.keys()]) this.close(areas.get(area), {area}); return '0'; },
};
const answerSwap = async (url, request, response) => {
  const chunks = [];
  for await (const chunk of request) chunks.push(chunk);
  const query = Object.fromEntries([...url.searchParams].map(([name, value]) => [name, Number(value)]));
  const operation = url.pathname.slice('/swap/'.length);
  const known = url.searchParams.get('token') === 'secret' && (!('area' in query) || areas.has(query.area));
  response.writeHead(known ? 200 : 400, {'Cross-Origin-Resource-Policy': 'same-origin', 'Cache-Control': 'no-store'});
  response.end(known ? swap[operation](areas.get(query.area), query, Buffer.concat(chunks)) : '9');
};
const server = http.createServer((request, response) => {
  if (request.url.startsWith('/swap/')) return void answerSwap(new URL(request.url, 'http://host'), request, response);
  const url = request.url.split('?')[0];
  const file = {'/vmia.wasm': wasm, '/root.pack': pack}[url] ?? path.join(embed, path.normalize(url));
  const body = url === '/' ? PAGE : url === '/worker.mjs' ? WORKER : fs.existsSync(file) ? fs.readFileSync(file) : null;
  response.writeHead(body === null ? 404 : 200, {
    'Content-Type': url === '/' ? 'text/html' : TYPES[path.extname(url)] ?? 'application/octet-stream',
    'Cross-Origin-Opener-Policy': 'same-origin', 'Cross-Origin-Embedder-Policy': 'require-corp', 'Cache-Control': 'no-store',
  });
  response.end(body);
});
await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
const page = `http://127.0.0.1:${server.address().port}/`;

const probe = http.createServer();
await new Promise(resolve => probe.listen(0, '127.0.0.1', resolve));
const port = probe.address().port;
await new Promise(resolve => probe.close(resolve));
const environment = Object.fromEntries(Object.entries(process.env).filter(([name]) => !/proxy$/i.test(name)));
// WebKitGTK leaves SharedArrayBuffer off unless asked, also on an isolated page.
const driver = spawn('xvfb-run', ['-a', 'WebKitWebDriver', `--port=${port}`], {
  stdio: 'ignore', detached: true, env: {...environment, JSC_useSharedArrayBuffer: '1'},
});
driver.on('error', () => {});
const call = async (method, url, body) => {
  const response = await fetch(`http://127.0.0.1:${port}/session${url}`, {method, body: body && JSON.stringify(body)});
  const {value} = await response.json();
  if (!response.ok) throw new Error(value?.message ?? response.statusText);
  return value;
};
const pause = ms => new Promise(resolve => setTimeout(resolve, ms));
let result = null, session = null, trouble = null;
try {
  const browser = fs.globSync?.('/usr/lib/*/webkit2gtk-4.1/MiniBrowser')[0] ?? '/usr/lib/x86_64-linux-gnu/webkit2gtk-4.1/MiniBrowser';
  const wanted = {capabilities: {alwaysMatch: {'webkitgtk:browserOptions': {binary: browser, args: ['--automation']}}}};
  for (let tries = 50; !session; --tries) {
    try { session = (await call('POST', '', wanted)).sessionId; } catch (e) { if (!tries) throw e; await pause(200); }
  }
  await call('POST', `/${session}/url`, {url: page});
  if (expected === '--stop') {
    while (!await call('POST', `/${session}/execute/sync`, {script: 'return window.stopped ?? null', args: []})) await pause(100);
    const before = beats.length;
    await pause(1500);
    const later = beats.length;
    await pause(1000);
    result = {status: before > 10 && beats.length === later ? 0 : 1, output: '--stop', seconds: 0, before, later, end: beats.length};
  }
  for (const deadline = Date.now() + LIMIT_MS; !result && Date.now() < deadline; await pause(100))
    result = await call('POST', `/${session}/execute/sync`, {script: 'return window.result ?? null', args: []});
} catch (e) {
  trouble = e;
}
if (session) await call('DELETE', `/${session}`).catch(() => {});
try { process.kill(-driver.pid); } catch {}
swap.end();
for (let area = 1; area <= lastArea; ++area) fs.rmSync(path.join(os.tmpdir(), `vmia-swap-${process.pid}-${area}`));
const passed = result?.status === 0 && result.output.includes(expected);
console.log(passed ? `PASS webkit ${argv.join(' ')}: ${result.seconds.toFixed(2)} s, ${swapped >> 20} MiB swapped out`
  : `FAIL webkit ${argv.join(' ')}: ${trouble ?? (result ? JSON.stringify(result) : `nothing after ${LIMIT_MS} ms`)}`);
process.exit(passed ? 0 : 1);
