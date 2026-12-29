// gl_state.mjs: what embed/web/gl_state.mjs keeps of a WebGL2 context is what the context has.
// Random commands, some of which WebGL refuses, on a tracked context in headless Chromium; after
// each few, every tracked parameter is asked of both. SEED and ROUNDS choose the sequence.
//
//   node tests/web/gl_state.mjs PLAYWRIGHT_PACKAGE_DIRECTORY
import {createServer} from 'node:http';
import {readFileSync} from 'node:fs';

const {chromium} = await import(`${process.argv[2]}/index.mjs`);

const source = readFileSync(new URL('../../runtime/embed/web/gl_state.mjs', import.meta.url));
const server = createServer((request, response) => {
  const module = request.url.endsWith('.mjs');
  response.writeHead(200, {'content-type': module ? 'text/javascript' : 'text/html'});
  response.end(module ? source : '<!doctype html>');
}).listen(0, '127.0.0.1');
await new Promise(resolve => server.once('listening', resolve));
const browser = await chromium.launch({args: ['--use-angle=swiftshader', '--enable-unsafe-swiftshader']});
const page = await browser.newPage();
await page.goto(`http://127.0.0.1:${server.address().port}/`);
const bad = await page.evaluate(async ([seed, rounds]) => {
  const {trackState} = await import('/gl_state.mjs');
  const gl = trackState(new OffscreenCanvas(16, 16).getContext('webgl2'));
  const real = (name, ...args) => WebGL2RenderingContext.prototype[name].apply(gl, args);
  const random = n => (seed = Math.imul(seed ^ (seed >>> 15), 0x2c1b3c6d) + 0x9e3779b9 | 0, ((seed ^ (seed >>> 13)) >>> 0) % n);
  const pick = list => list[random(list.length)];
  const number = () => pick([0, 1, 0.5, -1, 2, 7, 255, 256, 0.1, 1e6, 20000]);
  for (const name of ['EXT_depth_clamp', 'EXT_polygon_offset_clamp', 'OES_draw_buffers_indexed']) gl.getExtension(name);
  const indexed = gl.getExtension('OES_draw_buffers_indexed');

  const shader = (type, text) => { const s = gl.createShader(type); gl.shaderSource(s, text); gl.compileShader(s); return s; };
  const program = good => {
    const p = gl.createProgram();
    gl.attachShader(p, shader(gl.VERTEX_SHADER, '#version 300 es\nvoid main() { gl_Position = vec4(0); }'));
    if (good) gl.attachShader(p, shader(gl.FRAGMENT_SHADER, '#version 300 es\nprecision highp float; out vec4 c; void main() { c = vec4(1); }'));
    gl.linkProgram(p);
    return p;
  };
  const make = kind => [null, ...Array.from({length: 4}, () => gl[`create${kind}`]())];
  const T = {'2D': gl.TEXTURE_2D, '3D': gl.TEXTURE_3D, cube: gl.TEXTURE_CUBE_MAP, array: gl.TEXTURE_2D_ARRAY};
  const textures = Object.fromEntries(Object.keys(T).map(k => [k, make('Texture')])); // each of one target
  const kinds = ['Buffer', 'Framebuffer', 'Renderbuffer', 'VertexArray', 'Sampler', 'TransformFeedback'];
  const o = Object.fromEntries(kinds.map(k => [k, make(k)]));
  const elements = make('Buffer'); // a buffer bound as elements may be bound as nothing else
  const programs = [null, program(true), program(true), program(false)];
  const targets = [gl.ARRAY_BUFFER, gl.COPY_READ_BUFFER, gl.COPY_WRITE_BUFFER, gl.UNIFORM_BUFFER, gl.PIXEL_PACK_BUFFER, gl.PIXEL_UNPACK_BUFFER];
  const caps = [gl.BLEND, gl.CULL_FACE, gl.DEPTH_TEST, gl.DITHER, gl.POLYGON_OFFSET_FILL, gl.RASTERIZER_DISCARD,
    gl.SAMPLE_ALPHA_TO_COVERAGE, gl.SAMPLE_COVERAGE, gl.SCISSOR_TEST, gl.STENCIL_TEST];
  const faces = [gl.FRONT, gl.BACK, gl.FRONT_AND_BACK], funcs = [gl.NEVER, gl.LESS, gl.ALWAYS, gl.GEQUAL], ops = [gl.KEEP, gl.ZERO, gl.INVERT, gl.INCR_WRAP];
  const factors = [gl.ZERO, gl.ONE, gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA, gl.DST_COLOR], equations = [gl.FUNC_ADD, gl.MIN, gl.MAX];
  const bytes = () => Uint8Array.from({length: 1 + random(40)}, () => random(256));
  const commands = [
    () => gl.enable(pick(caps)), () => gl.disable(pick(caps)),
    () => gl.blendColor(number(), number(), number(), number()),
    () => gl.blendEquation(pick(equations)), () => gl.blendEquationSeparate(pick(equations), pick(equations)),
    () => gl.blendFunc(pick(factors), pick(factors)), () => gl.blendFuncSeparate(pick(factors), pick(factors), pick(factors), pick(factors)),
    () => gl.clearColor(number(), number(), number(), number()), () => gl.colorMask(random(2), random(2), random(2), random(2)),
    () => gl.cullFace(pick(faces)), () => gl.clearDepth(number()), () => gl.depthFunc(pick(funcs)),
    () => gl.depthRange(number(), number()), () => gl.depthMask(random(2)), () => gl.frontFace(pick([gl.CW, gl.CCW])),
    () => gl.lineWidth(number()), () => gl.polygonOffset(number(), number()), () => gl.sampleCoverage(number(), random(2)),
    () => gl.scissor(number(), number(), number(), number()), () => gl.viewport(number(), number(), number(), number()),
    () => gl.clearStencil(number()), () => gl.stencilFunc(pick(funcs), number(), number()),
    () => gl.stencilFuncSeparate(pick(faces), pick(funcs), number(), number()),
    () => gl.stencilOp(pick(ops), pick(ops), pick(ops)), () => gl.stencilOpSeparate(pick(faces), pick(ops), pick(ops), pick(ops)),
    () => gl.stencilMask(number()), () => gl.stencilMaskSeparate(pick(faces), number()),
    () => gl.pixelStorei(pick([gl.PACK_ALIGNMENT, gl.UNPACK_ALIGNMENT]), pick([1, 2, 3, 4, 8])),
    () => gl.pixelStorei(pick([gl.UNPACK_ROW_LENGTH, gl.PACK_ROW_LENGTH, gl.UNPACK_SKIP_ROWS, gl.PACK_SKIP_PIXELS]), pick([-1, 0, 5, 64])),
    () => gl.activeTexture(gl.TEXTURE0 + pick([0, 1, 2, 31, 100])),
    () => { const k = pick(Object.keys(T)); gl.bindTexture(T[k], pick(textures[k])); }, () => gl.bindSampler(random(4), pick(o.Sampler)),
    () => gl.bindBuffer(pick(targets), pick(o.Buffer)), () => gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, pick(elements)),
    () => gl.bindBufferBase(gl.UNIFORM_BUFFER, random(6), pick(o.Buffer)),
    () => gl.bindVertexArray(pick(o.VertexArray)), () => gl.bindRenderbuffer(gl.RENDERBUFFER, pick(o.Renderbuffer)),
    () => gl.bindFramebuffer(pick([gl.FRAMEBUFFER, gl.READ_FRAMEBUFFER, gl.DRAW_FRAMEBUFFER]), pick(o.Framebuffer)),
    () => gl.useProgram(pick(programs)), () => gl.linkProgram(programs[1 + random(3)]),
    () => gl.bindTransformFeedback(gl.TRANSFORM_FEEDBACK, pick(o.TransformFeedback)),
    () => gl.bufferData(pick(targets), pick([64, 100, bytes()]), gl.STATIC_DRAW),
    () => gl.bufferSubData(pick(targets), random(60), bytes()),
    () => gl.copyBufferSubData(pick(targets), pick(targets), random(30), random(30), random(30)),
    () => indexed?.enableiOES(gl.BLEND, 0), () => indexed?.colorMaskiOES(0, random(2), true, random(2), true),
    () => { // a new object in the place of a deleted one
      const kind = pick(kinds), at = 1 + random(4);
      if (random(4)) return;
      gl[`delete${kind}`](o[kind][at]), o[kind][at] = gl[`create${kind}`]();
    },
    () => { const k = pick(Object.keys(T)), at = 1 + random(4); if (!random(4)) gl.deleteTexture(textures[k][at]), textures[k][at] = gl.createTexture(); },
    () => { const at = 1 + random(4); if (!random(4)) gl.deleteBuffer(elements[at]), elements[at] = gl.createBuffer(); },
  ];
  const bindings = new Map(targets.map((target, i) => [target, [gl.ARRAY_BUFFER_BINDING, gl.COPY_READ_BUFFER_BINDING,
    gl.COPY_WRITE_BUFFER_BINDING, gl.UNIFORM_BUFFER_BINDING, gl.PIXEL_PACK_BUFFER_BINDING, gl.PIXEL_UNPACK_BUFFER_BINDING][i]]));
  const names = Object.keys(WebGL2RenderingContext).filter(k => typeof gl[k] === 'number' && gl.isTracked(gl[k]));
  const text = value => value?.length !== undefined ? JSON.stringify(Array.from(value)) : value;
  const bad = [];
  let deleted = 0;
  const same = (what, mine, theirs, last) => {
    // Chromium may go on naming a texture that is deleted, and so unbound, on another unit.
    if (mine === null && theirs instanceof WebGLTexture && !gl.isTexture(theirs)) return void ++deleted;
    if (text(mine) !== text(theirs)) bad.push(`${what}: ${String(text(mine))} here, ${String(text(theirs))} in WebGL, after ${last}`);
  };
  let compared = 0;
  for (let round = 0; round < rounds && bad.length < 10; ++round) {
    let last = '';
    for (let i = 1 + random(4); i; --i) { const c = pick(commands); last += `${c}; `; c(); }
    for (const k of names) same(k, gl.getParameter(gl[k]), real('getParameter', gl[k]), last), ++compared;
    for (let i = 0; i < 6; ++i) for (const k of ['UNIFORM_BUFFER_BINDING', 'UNIFORM_BUFFER_START', 'UNIFORM_BUFFER_SIZE'])
      same(`${k}[${i}]`, gl.getIndexedParameter(gl[k], i), real('getIndexedParameter', gl[k], i), last);
    for (const target of targets) {
      const buffer = real('getParameter', bindings.get(target));
      const size = buffer ? real('getBufferParameter', target, gl.BUFFER_SIZE) : 0;
      if (!size) continue;
      const mine = new Uint8Array(size), theirs = new Uint8Array(size);
      gl.getBufferSubData(target, 0, mine), real('getBufferSubData', target, 0, theirs);
      same('contents', mine, theirs, last);
    }
    while (real('getError'));
  }
  return {bad, compared, tracked: names.length, deleted};
}, [Number(process.env.SEED ?? 1), Number(process.env.ROUNDS ?? 3000)]);
await browser.close();
server.close();
bad.bad.forEach(line => console.log(line));
console.log(`gl_state: ${bad.tracked} parameters, ${bad.compared} compared, ${bad.bad.length} differ, ${bad.deleted} deleted`);
process.exit(bad.bad.length || !bad.compared ? 1 : 0);
