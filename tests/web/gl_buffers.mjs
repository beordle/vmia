// gl_buffers.mjs: a buffer backed by memory (embed/web/gl_buffers.mjs) is that memory to every
// command. Two WebGL2 contexts in headless Chromium are given the same random commands: one's
// buffers are backed and written in memory alone, the other's are plain and are given the whole
// memory before each command. What each draw paints and each command writes back is compared.
// SEED and ROUNDS choose the sequence.
//
//   node tests/web/gl_buffers.mjs PLAYWRIGHT_PACKAGE_DIRECTORY
import {createServer} from 'node:http';
import {readFileSync} from 'node:fs';

const {chromium} = await import(`${process.argv[2]}/index.mjs`);

const server = createServer((request, response) => {
  const module = /^\/gl_(state|buffers)\.mjs$/.test(request.url);
  response.writeHead(200, {'content-type': module ? 'text/javascript' : 'text/html'});
  response.end(module ? readFileSync(new URL(`../../runtime/embed/web${request.url}`, import.meta.url)) : '<!doctype html>');
}).listen(0, '127.0.0.1');
await new Promise(resolve => server.once('listening', resolve));
const browser = await chromium.launch({args: ['--use-angle=swiftshader', '--enable-unsafe-swiftshader']});
const page = await browser.newPage();
await page.goto(`http://127.0.0.1:${server.address().port}/`);
const result = await page.evaluate(async ([seed, rounds]) => {
  const {trackState} = await import('/gl_state.mjs');
  const {backBuffers} = await import('/gl_buffers.mjs');
  const random = n => (seed = Math.imul(seed ^ (seed >>> 15), 0x2c1b3c6d) + 0x9e3779b9 | 0, ((seed ^ (seed >>> 13)) >>> 0) % n);
  const SIZE = 3 << 16, EDGE = 32, COUNT = 2; // two buffers, each used for everything
  const memory = new WebAssembly.Memory({initial: 16, maximum: 64});
  const places = [1 << 16, 5 << 16]; // of the backed ones
  const contexts = [0, 1].map(plain => {
    const gl = new OffscreenCanvas(EDGE, EDGE).getContext('webgl2');
    trackState(gl);
    const back = backBuffers(gl, () => memory);
    const shader = (type, text) => { const s = gl.createShader(type); gl.shaderSource(s, text); gl.compileShader(s); return s; };
    const make = (vertex, varyings) => {
      const p = gl.createProgram();
      gl.attachShader(p, shader(gl.VERTEX_SHADER, vertex));
      gl.attachShader(p, shader(gl.FRAGMENT_SHADER, `#version 300 es
        precision highp float; precision highp int; flat in uvec4 v; out uvec4 c; void main() { c = v; }`));
      if (varyings) gl.transformFeedbackVaryings(p, varyings, gl.INTERLEAVED_ATTRIBS);
      gl.linkProgram(p);
      if (!gl.getProgramParameter(p, gl.LINK_STATUS)) throw new Error(gl.getProgramInfoLog(p));
      return p;
    };
    // A vertex is a point: where it is and what it writes come from its bytes and the block's.
    const program = make(`#version 300 es
      layout(location = 0) in uint a; layout(location = 1) in uvec4 b; layout(std140) uniform U { uvec4 u; }; flat out uvec4 v;
      void main() { uint h = a * 2654435761u + b.x * 7u + b.w + u.x; v = uvec4(a ^ u.y, b.xy, h);
        gl_PointSize = 1.0; gl_Position = vec4((vec2(h >> 20 & 31u, h >> 25 & 31u) + 0.5) / 16.0 - 1.0, 0, 1); }`, ['v']);
    gl.useProgram(program);
    const texture = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, texture);
    gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA32UI, EDGE, EDGE);
    gl.bindFramebuffer(gl.FRAMEBUFFER, gl.createFramebuffer());
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, texture, 0);
    gl.viewport(0, 0, EDGE, EDGE);
    // Plain ones: WebGL's rule about indices makes each two.
    const buffers = [0, 1].map(which => {
      const data = gl.createBuffer(), indices = plain ? gl.createBuffer() : data;
      gl.bindBuffer(gl.ARRAY_BUFFER, data);
      gl.bufferData(gl.ARRAY_BUFFER, SIZE, gl.DYNAMIC_DRAW);
      if (plain) {
        gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, indices);
        gl.bufferData(gl.ELEMENT_ARRAY_BUFFER, SIZE, gl.DYNAMIC_DRAW);
      } else {
        back(data, places[which], SIZE);
      }
      return {data, indices};
    });
    const own = gl.createBuffer(), feedback = gl.createTransformFeedback(), arrays = [null, gl.createVertexArray(), gl.createVertexArray()];
    gl.bindBuffer(gl.COPY_WRITE_BUFFER, own);
    gl.bufferData(gl.COPY_WRITE_BUFFER, 4096, gl.DYNAMIC_DRAW);
    return {gl, plain, buffers, own, feedback, arrays, program};
  });
  const bytes = which => new Uint8Array(memory.buffer, places[which], SIZE);
  const [mine, plain] = contexts;
  // The memory, whole, into the plain ones; and what one was given by GL, out of it.
  const refresh = () => {
    const {gl, buffers} = plain;
    for (let which = 0; which < COUNT; ++which) {
      for (const buffer of [buffers[which].data, buffers[which].indices]) {
        gl.bindBuffer(gl.COPY_WRITE_BUFFER, buffer);
        gl.bufferSubData(gl.COPY_WRITE_BUFFER, 0, bytes(which));
      }
    }
  };
  const written = which => {
    const {gl, buffers} = plain, out = new Uint8Array(SIZE);
    gl.bindBuffer(gl.COPY_READ_BUFFER, buffers[which].data);
    gl.getBufferSubData(gl.COPY_READ_BUFFER, 0, out);
    return out;
  };
  const both = run => contexts.map(run);
  const same = (a, b) => a.length === b.length && a.every((value, i) => value === b[i]);
  const place = (size, align) => random(4) ? random(300) * align : Math.max(0, Math.floor((SIZE - size) / align) - random(40)) * align;
  const painted = ({gl}) => { const out = new Uint32Array(EDGE * EDGE * 4); gl.readPixels(0, 0, EDGE, EDGE, gl.RGBA_INTEGER, gl.UNSIGNED_INT, out); return out; };
  const log = [];
  let draws = 0;
  for (let round = 0; round < rounds; ++round) {
    for (let n = random(6); n > 0; --n) { // the program writes
      const which = random(COUNT), length = 1 + random(random(5) ? 200 : 40000), start = random(SIZE - length);
      const into = bytes(which).subarray(start, start + length);
      for (let i = 0; i < length; ++i) into[i] = random(256);
    }
    const kind = random(9);
    let text = '';
    refresh();
    if (kind < 6) { // draw, some with their vertices recorded
      const array = random(3), divisor = random(3), instances = 1 + random(4), count = 1 + random(60), low = random(20);
      const from = [random(COUNT), random(COUNT)], stride = [4 * random(6), 4 * random(6)], offset = [place(2000, 4), place(2000, 4)];
      const block = random(COUNT), at = random(20) * 256, indexed = kind < 4, over = random(COUNT);
      const type = random(3), wide = [1, 2, 4][type], start = place(count * wide, wide), record = kind === 5;
      if (indexed) { // indices that name few vertices, with restarts
        const list = bytes(over);
        for (let i = 0; i < count; ++i) for (let b = 0; b < wide; ++b) list[start + i * wide + b] = random(15) ? (b ? 0 : random(80)) : 255;
        for (let i = 0; i < count; ++i) { // all of it or none
          const one = list.subarray(start + i * wide, start + (i + 1) * wide);
          if (!one.every(x => x === 255)) one.fill(0, 1), one[0] %= 80;
        }
        refresh();
      }
      const to = (block + 1) % COUNT;
      text = JSON.stringify({kind, array, divisor, instances, count, low, from, stride, offset, block, at, over, type, start, record});
      const recording = record && from.every(which => which !== to) && block !== to;
      both(context => {
        const {gl, buffers, arrays, feedback} = context;
        gl.bindVertexArray(arrays[array]);
        for (const a of [0, 1]) {
          gl.bindBuffer(gl.ARRAY_BUFFER, buffers[from[a]].data);
          gl.enableVertexAttribArray(a);
          if (a) gl.vertexAttribIPointer(1, 4, gl.UNSIGNED_BYTE, stride[1], offset[1]);
          else gl.vertexAttribIPointer(0, 1, gl.UNSIGNED_INT, stride[0], offset[0]);
          gl.vertexAttribDivisor(a, a ? divisor : 0);
        }
        gl.bindBufferRange(gl.UNIFORM_BUFFER, 0, buffers[block].data, at, 16);
        gl.clearBufferuiv(gl.COLOR, 0, [0, 0, 0, 0]);
        if (indexed) {
          gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, buffers[over].indices);
          const name = [gl.UNSIGNED_BYTE, gl.UNSIGNED_SHORT, gl.UNSIGNED_INT][type];
          if (kind === 0) gl.drawElements(gl.POINTS, count, name, start);
          else if (kind === 1) gl.drawRangeElements(gl.POINTS, 0, 80, count, name, start);
          else gl.drawElementsInstanced(gl.POINTS, count, name, start, instances);
        } else if (recording) {
          // WebGL records into no buffer that is bound for anything else.
          for (const target of [gl.ARRAY_BUFFER, gl.COPY_READ_BUFFER, gl.COPY_WRITE_BUFFER]) gl.bindBuffer(target, null);
          gl.bindTransformFeedback(gl.TRANSFORM_FEEDBACK, feedback);
          gl.bindBufferRange(gl.TRANSFORM_FEEDBACK_BUFFER, 0, buffers[to].data, 4096, 16 * count);
          gl.beginTransformFeedback(gl.POINTS);
          gl.drawArrays(gl.POINTS, low, count);
          gl.endTransformFeedback();
          gl.bindBufferBase(gl.TRANSFORM_FEEDBACK_BUFFER, 0, null);
          gl.bindTransformFeedback(gl.TRANSFORM_FEEDBACK, null);
        } else {
          gl.drawArraysInstanced(gl.POINTS, low, count, instances);
        }
      });
      if (recording && !same(bytes(to), written(to))) return `round ${round}: feedback ${text}`;
      const [a, b] = contexts.map(painted);
      if (!same(a, b)) return `round ${round}: painted ${text}`;
      if (a.some(x => x)) ++draws;
    } else { // bytes moved by GL
      const from = random(COUNT), to = random(COUNT), size = 1 + random(3000), source = random(20000), target = 100000 + random(20000), way = random(4);
      text = JSON.stringify({kind, way, from, to, size, source, target});
      const data = Uint8Array.from({length: size}, () => random(256)), got = [];
      both(({gl, buffers, own}) => {
        gl.bindBuffer(gl.COPY_READ_BUFFER, buffers[from].data);
        gl.bindBuffer(gl.COPY_WRITE_BUFFER, buffers[to].data);
        if (way === 0) gl.copyBufferSubData(gl.COPY_READ_BUFFER, gl.COPY_WRITE_BUFFER, source, target, size);
        else if (way === 1) gl.bufferSubData(gl.COPY_WRITE_BUFFER, target, data);
        else if (way === 2) { // through a plain buffer and back
          gl.bindBuffer(gl.COPY_WRITE_BUFFER, own);
          gl.copyBufferSubData(gl.COPY_READ_BUFFER, gl.COPY_WRITE_BUFFER, source, 5, size);
          gl.bindBuffer(gl.COPY_READ_BUFFER, own);
          gl.bindBuffer(gl.COPY_WRITE_BUFFER, buffers[to].data);
          gl.copyBufferSubData(gl.COPY_READ_BUFFER, gl.COPY_WRITE_BUFFER, 5, target, size);
        } else {
          gl.bindBuffer(gl.PIXEL_PACK_BUFFER, buffers[to].data);
          gl.readPixels(0, 0, EDGE, EDGE, gl.RGBA_INTEGER, gl.UNSIGNED_INT, target & ~3);
          gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
        }
        const out = new Uint8Array(size);
        gl.bindBuffer(gl.COPY_READ_BUFFER, buffers[to].data);
        gl.getBufferSubData(gl.COPY_READ_BUFFER, target, out);
        got.push(out);
      });
      if (!same(...got) || !same(bytes(to), written(to))) return `round ${round}: moved ${text}`;
    }
    const errors = contexts.map(({gl}) => gl.getError());
    if (errors.some(e => e)) return `round ${round}: errors ${errors} ${text}`;
  }
  if (draws < rounds / 4) return `only ${draws} draws painted anything`;
  return {draws};
}, [Number(process.env.SEED ?? 1), Number(process.env.ROUNDS ?? 1500)]);
await browser.close();
server.close();
if (typeof result === 'string') { console.log(`FAIL gl_buffers: ${result}`); process.exit(1); }
console.log(`ok gl_buffers: ${result.draws} draws painted the same`);
