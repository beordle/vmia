// gl.mjs: a fence (class Fences of embed/web/gl.mjs) is done when the GPU has done what came before
// it, and then says so by itself. In headless Chromium, over draws that take the GPU long.
//
//   node tests/web/gl_fences.mjs PLAYWRIGHT_PACKAGE_DIRECTORY
import {createServer} from 'node:http';
import {readFileSync} from 'node:fs';

const {chromium} = await import(`${process.argv[2]}/index.mjs`);

const server = createServer((request, response) => {
  const module = /^\/\w+\.mjs$/.test(request.url);
  response.writeHead(200, {'content-type': module ? 'text/javascript' : 'text/html'});
  response.end(module ? readFileSync(new URL(`../../runtime/embed/web${request.url}`, import.meta.url)) : '<!doctype html>');
}).listen(0, '127.0.0.1');
await new Promise(resolve => server.once('listening', resolve));
const browser = await chromium.launch({args: ['--use-angle=swiftshader', '--enable-unsafe-swiftshader']});
const page = await browser.newPage();
await page.goto(`http://127.0.0.1:${server.address().port}/`);
const failures = await page.evaluate(async () => {
  const {Fences} = await import('/gl.mjs');
  const failures = [], check = (what, ok) => { if (!ok) failures.push(what); };
  const EDGE = 512;
  const gl = new OffscreenCanvas(EDGE, EDGE).getContext('webgl2');
  const shader = (type, text) => { const s = gl.createShader(type); gl.shaderSource(s, text); gl.compileShader(s); return s; };
  const program = gl.createProgram();
  gl.attachShader(program, shader(gl.VERTEX_SHADER, `#version 300 es
    void main() { gl_Position = vec4(vec2(gl_VertexID & 1, gl_VertexID >> 1) * 4.0 - 1.0, 0, 1); }`));
  gl.attachShader(program, shader(gl.FRAGMENT_SHADER, `#version 300 es
    precision highp float; out vec4 c;
    void main() { vec4 v = gl_FragCoord; for (int i = 0; i < 400; ++i) v = fract(v * 1.7 + v.yzwx); c = v; }`));
  gl.linkProgram(program);
  gl.useProgram(program);
  const slow = () => gl.drawArrays(gl.TRIANGLES, 0, 3);
  gl.readPixels(0, 0, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array(4)); // compiled by now

  let wakes = 0, woken = () => {};
  const wake = () => new Promise(resolve => { woken = resolve; });
  const fences = new Fences(gl, () => { ++wakes; woken(); });
  const long = new Promise((_, reject) => setTimeout(() => reject(new Error('no wake in 60 s')), 60000));

  const begun = performance.now();
  for (let i = 0; i < 8; ++i) slow();
  const first = fences.make();
  for (let i = 0; i < 8; ++i) slow();
  const second = fences.make();
  gl.flush();
  check('a fence is not done as it is made', !fences.done(first) && !fences.done(second));
  check('asking does not wait for the GPU', performance.now() - begun < 100);
  await Promise.race([wake(), long]);
  check('the first is done when the page is woken', fences.done(first));
  while (!fences.done(second)) await Promise.race([wake(), long]);
  check('woken once or twice for two', wakes === 1 || wakes === 2);
  check('the GPU took its time', performance.now() - begun > 20);
  check('a fence done stays done', fences.done(first) && fences.done(second));
  check('both are counted once', fences.finished === 2);

  // One let go of before it is done holds up none after it.
  slow();
  fences.drop(fences.make());
  slow();
  const kept = fences.make();
  gl.flush();
  while (!fences.done(kept)) await Promise.race([wake(), long]);
  check('the one let go of is not counted', fences.finished === 3);
  const before = wakes;
  await new Promise(resolve => setTimeout(resolve, 50));
  check('nobody is woken when there is no fence', wakes === before);

  slow();
  const lost = fences.make();
  gl.getExtension('WEBGL_lose_context').loseContext();
  check('a lost context holds nobody up', fences.done(lost) && fences.done(fences.make()));
  check('GL refused nothing', gl.getError() === gl.CONTEXT_LOST_WEBGL && gl.getError() === gl.NO_ERROR);
  return failures;
});
await browser.close();
server.close();
for (const failure of failures) console.error(`gl_fences: FAIL: ${failure}`);
if (failures.length) process.exit(1);
console.log('gl_fences: ok');
