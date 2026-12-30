// Runs a test of tests/gpu built for WebAssembly (web.sh) on the WebGL2 of headless Chromium, with the page's
// own GL (embed/web/gl.mjs). Exits with the test's status.
//
//   node tests/gpu/web.mjs PLAYWRIGHT_PACKAGE_DIRECTORY TEST.wasm [ARG...]
import {createServer} from 'node:http';
import {readFileSync} from 'node:fs';

const [, , playwright, wasm, ...args] = process.argv;
const {chromium} = await import(`${playwright}/index.mjs`);
const web = new URL('../../runtime/embed/web/', import.meta.url);
const server = createServer((request, response) => {
  const name = request.url.slice(1);
  const [type, body] = name === 'test.wasm' ? ['application/wasm', readFileSync(wasm)]
    : /^[a-z_]+\.mjs$/.test(name) ? ['text/javascript', readFileSync(new URL(name, web))] : ['text/html', '<!doctype html>'];
  response.writeHead(200, {'content-type': type});
  response.end(body);
}).listen(0, '127.0.0.1');
await new Promise(resolve => server.once('listening', resolve));
const browser = await chromium.launch({args: ['--use-angle=swiftshader', '--enable-unsafe-swiftshader']});
const page = await browser.newPage();
page.on('console', message => console.log(message.text().slice(0, 400)));
await page.goto(`http://127.0.0.1:${server.address().port}/`);
const status = await page.evaluate(async args => {
  const {WebGL2Gl} = await import('/gl.mjs');
  let memory;
  const view = () => new DataView(memory.buffer), bytes = (at, size) => new Uint8Array(memory.buffer, at >>> 0, size);
  const text = new TextDecoder(), kept = {1: '', 2: ''};
  const list = ['test', ...args].map(arg => new TextEncoder().encode(`${arg}\0`));
  class Exit { constructor(status) { this.status = status; } }
  const wasi = {
    args_sizes_get: (count, size) => { view().setUint32(count, list.length, true); view().setUint32(size, list.reduce((n, a) => n + a.length, 0), true); return 0; },
    args_get: (pointers, at) => { list.forEach((arg, i) => { view().setUint32(pointers + i * 4, at, true); bytes(at, arg.length).set(arg); at += arg.length; }); return 0; },
    fd_write: (fd, vectors, count, written) => {
      let size = 0;
      for (let i = 0; i < count; ++i) {
        const at = view().getUint32(vectors + i * 8, true), length = view().getUint32(vectors + i * 8 + 4, true);
        kept[fd] += text.decode(bytes(at, length).slice());
        size += length;
      }
      view().setUint32(written, size, true);
      const lines = kept[fd].split('\n');
      kept[fd] = lines.pop();
      // The renderer says of each format this WebGL2 has not that it cannot make it.
      for (const line of lines) if (fd === 1 || !line.startsWith('vmia: virglrenderer:')) console.log(line);
      return 0;
    },
    clock_time_get: (id, precision, at) => { view().setBigUint64(at, BigInt(Math.round(performance.now() * 1e6)), true); return 0; },
    fd_fdstat_get: (fd, at) => { bytes(at, 24).fill(0); view().setUint8(at, 2); return 0; },
    environ_sizes_get: (count, size) => { view().setUint32(count, 0, true); view().setUint32(size, 0, true); return 0; },
    environ_get: () => 0,
    fd_prestat_get: () => 8, // EBADF: no directory is open
    proc_exit: status => { throw new Exit(status); },
  };
  const gl = new WebGL2Gl();
  if (!gl.available) { console.log('no WebGL2'); return 1; }
  const module = await WebAssembly.compileStreaming(fetch('/test.wasm'));
  const others = {};
  for (const {module: from, name} of WebAssembly.Module.imports(module))
    if (from === 'wasi_snapshot_preview1' && !wasi[name]) others[name] = () => 52; // ENOSYS
  const instance = await WebAssembly.instantiate(module, {wasi_snapshot_preview1: {...others, ...wasi}, gl: gl.imports(() => memory)});
  memory = instance.exports.memory;
  try { instance.exports._start(); return 0; } catch (error) {
    if (error instanceof Exit) return error.status;
    console.log(String(error.stack));
    return 1;
  }
}, args);
await browser.close();
server.close();
process.exit(status);
