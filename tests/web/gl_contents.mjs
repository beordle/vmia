// gl_contents.mjs: what embed/web/gl_contents.mjs reads of a texture is what was uploaded, byte for
// byte: random texels in every format WebGL2 has, each kind of texture, each level and layer, in
// headless Chromium. SEED chooses the texels.
//
//   node tests/web/gl_contents.mjs PLAYWRIGHT_PACKAGE_DIRECTORY
import {createServer} from 'node:http';
import {readFileSync} from 'node:fs';

const {chromium} = await import(`${process.argv[2]}/index.mjs`);

const source = readFileSync(new URL('../../runtime/embed/web/gl_contents.mjs', import.meta.url));
const server = createServer((request, response) => {
  const module = request.url.endsWith('.mjs');
  response.writeHead(200, {'content-type': module ? 'text/javascript' : 'text/html'});
  response.end(module ? source : '<!doctype html>');
}).listen(0, '127.0.0.1');
await new Promise(resolve => server.once('listening', resolve));
const browser = await chromium.launch({args: ['--use-angle=swiftshader', '--enable-unsafe-swiftshader']});
const page = await browser.newPage();
await page.goto(`http://127.0.0.1:${server.address().port}/`);
const {bad, images, skipped} = await page.evaluate(async seed => {
  const {textureContents} = await import('/gl_contents.mjs');
  const gl = new OffscreenCanvas(16, 16).getContext('webgl2');
  gl.getExtension('EXT_color_buffer_float');
  const norm16 = gl.getExtension('EXT_texture_norm16') ?? {}, s3tc = gl.getExtension('WEBGL_compressed_texture_s3tc');
  const contents = textureContents(gl);
  const random = () => (seed = Math.imul(seed ^ (seed >>> 15), 0x2c1b3c6d) + 0x9e3779b9 | 0, (seed ^ (seed >>> 13)) >>> 0);
  const bad = [], skipped = [];
  let images = 0;

  // Formats: internal, format, type, the array uploaded, elements in a texel, and what makes an
  // element that has one way to be written (no NaN, no -128 beside -127).
  const any = () => random();
  const half = () => { let h; do h = random() & 0xffff; while ((h & 0x7c00) === 0x7c00); return h; };
  const single = () => { const kind = random() % 8; return kind ? (random() & 0x807fffff) | (100 + random() % 60) << 23 : 0; };
  const snorm = limit => () => random() % (2 * limit + 1) - limit;
  const component = [['R', 'RED', 1], ['RG', 'RG', 2], ['RGB', 'RGB', 3], ['RGBA', 'RGBA', 4]];
  const formats = [];
  for (const [name, format, count] of component) {
    const integer = `${format}_INTEGER`;
    formats.push([`${name}8`, format, 'UNSIGNED_BYTE', Uint8Array, count, any], [`${name}8_SNORM`, format, 'BYTE', Int8Array, count, snorm(127)],
                 [`${name}16F`, format, 'HALF_FLOAT', Uint16Array, count, half], [`${name}32F`, format, 'FLOAT', Uint32Array, count, single],
                 [`${name}16_EXT`, format, 'UNSIGNED_SHORT', Uint16Array, count, any], [`${name}16_SNORM_EXT`, format, 'SHORT', Int16Array, count, snorm(32767)],
                 [`${name}8I`, integer, 'BYTE', Int8Array, count, any], [`${name}8UI`, integer, 'UNSIGNED_BYTE', Uint8Array, count, any],
                 [`${name}16I`, integer, 'SHORT', Int16Array, count, any], [`${name}16UI`, integer, 'UNSIGNED_SHORT', Uint16Array, count, any],
                 [`${name}32I`, integer, 'INT', Int32Array, count, any], [`${name}32UI`, integer, 'UNSIGNED_INT', Uint32Array, count, any]);
  }
  const small = (mantissa, shift) => (random() % 31 << mantissa | random() & (1 << mantissa) - 1) << shift;
  // Shared exponents in the one form the format's encoder writes: some mantissa has its high bit, or the exponent is 0.
  const shared = () => { const e = random() % 32; return (e << 27 | (random() & 0x7ffffff) | (e ? 1 << [8, 17, 26][random() % 3] : 0)) >>> 0; };
  formats.push(['SRGB8', 'RGB', 'UNSIGNED_BYTE', Uint8Array, 3, any], ['SRGB8_ALPHA8', 'RGBA', 'UNSIGNED_BYTE', Uint8Array, 4, any],
               ['RGB565', 'RGB', 'UNSIGNED_SHORT_5_6_5', Uint16Array, 1, any], ['RGBA4', 'RGBA', 'UNSIGNED_SHORT_4_4_4_4', Uint16Array, 1, any],
               ['RGB5_A1', 'RGBA', 'UNSIGNED_SHORT_5_5_5_1', Uint16Array, 1, any], ['RGB10_A2', 'RGBA', 'UNSIGNED_INT_2_10_10_10_REV', Uint32Array, 1, any],
               ['RGB10_A2UI', 'RGBA_INTEGER', 'UNSIGNED_INT_2_10_10_10_REV', Uint32Array, 1, any],
               ['R11F_G11F_B10F', 'RGB', 'UNSIGNED_INT_10F_11F_11F_REV', Uint32Array, 1, () => small(5, 22) | small(6, 11) | small(6, 0)],
               ['RGB9_E5', 'RGB', 'UNSIGNED_INT_5_9_9_9_REV', Uint32Array, 1, shared],
               ['DEPTH_COMPONENT16', 'DEPTH_COMPONENT', 'UNSIGNED_SHORT', Uint16Array, 1, any],
               ['DEPTH_COMPONENT24', 'DEPTH_COMPONENT', 'UNSIGNED_INT', Uint32Array, 1, () => random() & 0xffffff00],
               ['DEPTH_COMPONENT32F', 'DEPTH_COMPONENT', 'FLOAT', Uint32Array, 1, () => random() % 9 ? (64 + random() % 62) << 23 | random() & 0x7fffff : [0, 0x3f800000][random() % 2]],
               ['DEPTH24_STENCIL8', 'DEPTH_STENCIL', 'UNSIGNED_INT_24_8', Uint32Array, 1, any]);

  const compare = (what, was, is) => {
    ++images;
    was = new Uint8Array(was.buffer, was.byteOffset, was.byteLength);
    if (!is) return void bad.push(`${what}: not read`);
    if (is.length !== was.length) return void bad.push(`${what}: ${is.length} bytes, not ${was.length}`);
    const at = was.findIndex((byte, i) => byte !== is[i]);
    if (at >= 0) bad.push(`${what}: byte ${at} of ${was.length}: ${is.slice(at & ~3, (at & ~3) + 8)}, was ${was.slice(at & ~3, (at & ~3) + 8)}`);
  };
  const kinds = [['2D', 21, 13, 1], ['CUBE_MAP', 16, 16, 6], ['2D_ARRAY', 9, 14, 3], ['3D', 10, 7, 5]];
  const levels = 3;
  gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
  const upload = (target, level, layer, width, height, ...rest) => {
    if (target === gl.TEXTURE_2D) gl.texSubImage2D(target, level, 0, 0, width, height, ...rest);
    else if (target === gl.TEXTURE_CUBE_MAP) gl.texSubImage2D(gl.TEXTURE_CUBE_MAP_POSITIVE_X + layer, level, 0, 0, width, height, ...rest);
    else gl.texSubImage3D(target, level, 0, 0, layer, width, height, 1, ...rest);
  };
  const make = (kind, target, internal, width, height, depth) => {
    const texture = gl.createTexture();
    gl.bindTexture(target, texture);
    if (kind === '2D' || kind === 'CUBE_MAP') gl.texStorage2D(target, levels, internal, width, height);
    else gl.texStorage3D(target, levels, internal, width, height, depth);
    contents.stored(texture, target, levels, internal, width, height, depth);
    return texture;
  };
  const layersAt = (kind, depth, level) => kind === '3D' ? Math.max(depth >> level, 1) : depth;
  const size = (n, level) => Math.max(n >> level, 1);

  for (const [name, format, type, Kind, count, element] of formats) {
    const internal = gl[name] ?? norm16[name];
    if (!internal) { skipped.push(name); continue; }
    for (const [kind, width, height, depth] of kinds) {
      if (kind === '3D' && format.startsWith('DEPTH')) continue;
      const target = gl[`TEXTURE_${kind}`], texture = make(kind, target, internal, width, height, depth), wrote = [];
      for (let level = 0; level < levels; ++level)
        for (let layer = 0; layer < layersAt(kind, depth, level); ++layer) {
          const texels = Kind.from({length: size(width, level) * size(height, level) * count}, element);
          const view = type === 'HALF_FLOAT' ? texels : type === 'FLOAT' ? new Float32Array(texels.buffer) : texels;
          upload(target, level, layer, size(width, level), size(height, level), gl[format], gl[type], view);
          wrote.push([level, layer, texels]);
        }
      // A view the renderer set: the texture keeps its range of levels.
      gl.texParameteri(target, gl.TEXTURE_BASE_LEVEL, 1);
      let error = gl.getError();
      if (error) bad.push(`${name} ${kind}: the upload: GL error ${error}`);
      for (const [level, layer, texels] of wrote) compare(`${name} ${kind} level ${level} layer ${layer}`, texels, contents.read(texture, level, layer));
      gl.bindTexture(target, texture);
      if (gl.getTexParameter(target, gl.TEXTURE_BASE_LEVEL) !== 1) bad.push(`${name} ${kind}: the texture's parameters changed`);
      error = gl.getError();
      if (error) bad.push(`${name} ${kind}: the read: GL error ${error}`);
      gl.deleteTexture(texture);
    }
  }

  // Depth and stencil of 32 + 8 bits: written here too.
  for (const [kind, width, height, depth] of kinds.slice(0, 3)) {
    const target = gl[`TEXTURE_${kind}`], texture = make(kind, target, gl.DEPTH32F_STENCIL8, width, height, depth), wrote = [];
    for (let level = 0; level < levels; ++level)
      for (let layer = 0; layer < depth; ++layer) {
        const texels = Uint32Array.from({length: size(width, level) * size(height, level) * 2}, (_, i) =>
          i % 2 ? random() & 0xff : (64 + random() % 62) << 23 | random() & 0x7fffff);
        contents.writeDepth(texture, level, layer, texels);
        wrote.push([level, layer, texels]);
      }
    for (const [level, layer, texels] of wrote) compare(`DEPTH32F_STENCIL8 ${kind} level ${level} layer ${layer}`, texels, contents.read(texture, level, layer));
    const error = gl.getError();
    if (error) bad.push(`DEPTH32F_STENCIL8 ${kind}: GL error ${error}`);
  }

  // Compressed: whole images, then a part of one.
  if (!s3tc) skipped.push('S3TC');
  else for (const [name, bytes] of [['COMPRESSED_RGB_S3TC_DXT1_EXT', 8], ['COMPRESSED_RGBA_S3TC_DXT5_EXT', 16]]) {
    const texture = make('2D', gl.TEXTURE_2D, s3tc[name], 24, 16, 1), blocks = n => Math.ceil(n / 4);
    const put = (level, x, y, width, height) => {
      const data = Uint8Array.from({length: blocks(width) * blocks(height) * bytes}, any);
      gl.compressedTexSubImage2D(gl.TEXTURE_2D, level, x, y, width, height, s3tc[name], data);
      contents.compressed(texture, level, x, y, 0, width, height, 1, data);
      return data;
    };
    const whole = put(0, 0, 0, 24, 16), part = put(0, 8, 4, 12, 8), next = put(1, 0, 0, 12, 8);
    for (let j = 0; j < 2; ++j) whole.set(part.subarray(j * 3 * bytes, (j + 1) * 3 * bytes), ((1 + j) * 6 + 2) * bytes);
    compare(`${name} level 0`, whole, contents.read(texture, 0, 0));
    compare(`${name} level 1`, next, contents.read(texture, 1, 0));
    compare(`${name} level 2`, new Uint8Array(blocks(6) * blocks(4) * bytes), contents.read(texture, 2, 0));
    const error = gl.getError();
    if (error) bad.push(`${name}: GL error ${error}`);
  }

  // Larger than what is drawn at once.
  const large = make('2D', gl.TEXTURE_2D, gl.R8UI, 1200, 1000, 1), texels = Uint8Array.from({length: 1200 * 1000}, any);
  gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, 1200, 1000, gl.RED_INTEGER, gl.UNSIGNED_BYTE, texels);
  compare('R8UI 1200x1000', texels, contents.read(large, 0, 0));
  return {bad, images, skipped};
}, Number(process.env.SEED ?? 1));
await browser.close();
server.close();
for (const line of bad.slice(0, 30)) console.log(line);
if (skipped.length) console.log(`gl_contents: skipped, not in this WebGL2: ${skipped.join(' ')}`);
console.log(`gl_contents: ${images} images, ${bad.length} differ`);
process.exit(bad.length ? 1 : 0);
