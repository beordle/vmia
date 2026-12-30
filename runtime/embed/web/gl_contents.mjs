// What a WebGL2 texture holds, byte for byte, for a snapshot (refactor/63-gpu-snapshot.md, section 4).
//
//   const contents = textureContents(gl);
//   contents.stored(texture, target, levels, internal, width, height, depth);  // as texStorage* made it
//   contents.compressed(texture, level, x, y, z, width, height, depth, bytes); // as compressedTexSubImage* wrote it
//   const bytes = contents.read(texture, level, layer);  // one image; null: this format is not read here
//   contents.writeDepth(texture, level, layer, bytes);   // one image of DEPTH_COMPONENT24 or DEPTH32F_STENCIL8
//
// The bytes of an image are those texSubImage* takes for its format, rows from the first, with no
// padding: what was uploaded is what is read. WebGL2's readPixels gives only colours it can render to,
// so an image is drawn: each texel's bits into a target of four 32-bit integers, which every WebGL2
// has. RGBA of 8 bits, which most are, is read as it is. Stencil has no such look and is
// tested for, a bit at a time. Compressed blocks cannot be had back at all: they are kept as they are written.
//
// read and writeDepth leave the context's state changed: the caller gives a pristine one, and
// puts back its own. The texture's own parameters are as they were.

const TEXELS = 1 << 20; // drawn at once: 16 MiB of what is read back

export function textureContents(gl) {
  const made = new WeakMap(); // texture -> {target, levels, internal, width, height, depth, blocks}
  const programs = new Map();
  let tools = null; // framebuffers, a sampler and a vertex array, made at the first read

  // ---- Formats -----------------------------------------------------------------------------------

  const float = new Float32Array(1), bits = new Uint32Array(float.buffer);
  const asFloat = word => (bits[0] = word, float[0]);
  // The nearest float of `mantissa` bits and 5 of exponent, which `word` (a float's bits) was made from.
  const small = (word, mantissa, signed) => {
    const sign = signed ? (word >>> 31) << (mantissa + 5) : 0, value = Math.abs(asFloat(word));
    if (Number.isNaN(value)) return sign | 0x1f << mantissa | 1 << (mantissa - 1);
    if (value === Infinity) return sign | 0x1f << mantissa;
    if (value < 2 ** -14) return sign | Math.round(value * 2 ** (14 + mantissa));
    const exponent = ((word >>> 23) & 0xff) - 127;
    return sign | ((exponent + 15) << mantissa) + Math.round((value / 2 ** exponent - 1) * 2 ** mantissa);
  };
  const unorm = (word, max) => Math.round(Math.min(Math.max(asFloat(word), 0), 1) * max);
  const snorm = (word, max) => Math.round(Math.min(Math.max(asFloat(word), -1), 1) * max);
  const srgb = word => {
    const linear = Math.min(Math.max(asFloat(word), 0), 1);
    return Math.round((linear <= 0.0031308 ? linear * 12.92 : 1.055 * linear ** (1 / 2.4) - 0.055) * 255);
  };
  const shared = (r, g, b) => { // RGB9_E5
    const [x, y, z] = [r, g, b].map(asFloat), most = Math.max(x, y, z);
    let exponent = Math.max(-16, most > 0 ? Math.floor(Math.log2(most)) : -16) + 16;
    if (Math.round(most / 2 ** (exponent - 24)) === 512) ++exponent;
    const of = value => Math.round(value / 2 ** (exponent - 24));
    return (exponent << 27 | of(z) << 18 | of(y) << 9 | of(x)) >>> 0;
  };

  // A format: how its texels are looked at ('float', 'int' or 'uint'), the array its bytes are of, how
  // many elements a texel has, and what puts a texel's words `w[i...]` at `out[o...]`.
  const formats = new Map();
  const each = (look, Kind, count, convert) => ({look, Kind, count, pack: (w, i, out, o) => {
    for (let c = 0; c < count; ++c) out[o + c] = convert(w[i + c]);
  }});
  const packed = (Kind, look, convert) => ({look, Kind, count: 1, pack: (w, i, out, o) => { out[o] = convert(w[i], w[i + 1], w[i + 2], w[i + 3]); }});
  const norm16 = gl.getExtension('EXT_texture_norm16') ?? {};
  const same = word => word;
  ['R', 'RG', 'RGB', 'RGBA'].forEach((name, i) => {
    const count = i + 1, add = (format, value) => { if (format) formats.set(format, value); };
    add(gl[`${name}8`], each('float', Uint8Array, count, w => unorm(w, 255)));
    add(gl[`${name}8_SNORM`], each('float', Int8Array, count, w => snorm(w, 127)));
    add(norm16[`${name}16_EXT`], each('float', Uint16Array, count, w => unorm(w, 65535)));
    add(norm16[`${name}16_SNORM_EXT`], each('float', Int16Array, count, w => snorm(w, 32767)));
    add(gl[`${name}16F`], each('float', Uint16Array, count, w => small(w, 10, true)));
    add(gl[`${name}32F`], each('float', Uint32Array, count, same));
    for (const [size, Signed, Unsigned] of [[8, Int8Array, Uint8Array], [16, Int16Array, Uint16Array], [32, Int32Array, Uint32Array]]) {
      add(gl[`${name}${size}I`], each('int', Signed, count, same));
      add(gl[`${name}${size}UI`], each('uint', Unsigned, count, same));
    }
  });
  formats.set(gl.SRGB8, each('float', Uint8Array, 3, srgb));
  formats.set(gl.RGB565, packed(Uint16Array, 'float', (r, g, b) => unorm(r, 31) << 11 | unorm(g, 63) << 5 | unorm(b, 31)));
  formats.set(gl.RGBA4, packed(Uint16Array, 'float', (r, g, b, a) => unorm(r, 15) << 12 | unorm(g, 15) << 8 | unorm(b, 15) << 4 | unorm(a, 15)));
  formats.set(gl.RGB5_A1, packed(Uint16Array, 'float', (r, g, b, a) => unorm(r, 31) << 11 | unorm(g, 31) << 6 | unorm(b, 31) << 1 | unorm(a, 1)));
  formats.set(gl.RGB10_A2, packed(Uint32Array, 'float', (r, g, b, a) => unorm(a, 3) << 30 | unorm(b, 1023) << 20 | unorm(g, 1023) << 10 | unorm(r, 1023)));
  formats.set(gl.RGB10_A2UI, packed(Uint32Array, 'uint', (r, g, b, a) => a << 30 | b << 20 | g << 10 | r));
  formats.set(gl.R11F_G11F_B10F, packed(Uint32Array, 'float', (r, g, b) => small(b, 5) << 22 | small(g, 6) << 11 | small(r, 6)));
  formats.set(gl.RGB9_E5, packed(Uint32Array, 'float', shared));
  formats.set(gl.DEPTH_COMPONENT16, packed(Uint16Array, 'float', d => unorm(d, 0xffff)));
  // 24 bits as the high ones of 32, the low ones 0. A GPU that keeps them as 24 bits gives n of them as
  // n / (2^24 - 1); one that keeps a float of what was uploaded, n * 2^8 / 2^32, as n / 2^24. The two
  // are a bit apart in the upper half, and only a depth that is known tells which it is.
  let ones = 0;
  formats.set(gl.DEPTH_COMPONENT24, packed(Uint32Array, 'float', d => Math.min(unorm(d, ones), 0xffffff) << 8));
  const known = 0xc00001;
  const learnDepth24 = () => {
    const texture = gl.createTexture(), of = {target: gl.TEXTURE_2D, internal: gl.DEPTH_COMPONENT24};
    gl.bindTexture(gl.TEXTURE_2D, texture);
    gl.texStorage2D(gl.TEXTURE_2D, 1, of.internal, 1, 1);
    gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, 1, 1, gl.DEPTH_COMPONENT, gl.UNSIGNED_INT, Uint32Array.of(known << 8));
    ones = 0x1000000;
    if (readDrawn(of, texture, 0, 0, 1, 1, formats.get(of.internal))[0] !== known << 8 >>> 0) ones = 0xffffff;
    gl.deleteTexture(texture);
  };
  formats.set(gl.DEPTH_COMPONENT32F, packed(Uint32Array, 'float', same));
  formats.set(gl.DEPTH24_STENCIL8, {...packed(Uint32Array, 'float', d => unorm(d, 0xffffff) << 8), stencil: 0});
  formats.set(gl.DEPTH32F_STENCIL8, {look: 'float', Kind: Uint32Array, count: 2, stencil: 1,
                                     pack: (w, i, out, o) => { out[o] = w[i]; out[o + 1] = 0; }});
  const direct = new Set([gl.RGBA8, gl.SRGB8_ALPHA8]); // read as they are

  // The blocks of a compressed format: [width, height, bytes], or null.
  const blocks = new Map();
  for (const [name, table] of [
    ['WEBGL_compressed_texture_s3tc', {COMPRESSED_RGB_S3TC_DXT1_EXT: 8, COMPRESSED_RGBA_S3TC_DXT1_EXT: 8,
                                       COMPRESSED_RGBA_S3TC_DXT3_EXT: 16, COMPRESSED_RGBA_S3TC_DXT5_EXT: 16}],
    ['WEBGL_compressed_texture_s3tc_srgb', {COMPRESSED_SRGB_S3TC_DXT1_EXT: 8, COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT: 8,
                                            COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT: 16, COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT: 16}],
    ['EXT_texture_compression_rgtc', {COMPRESSED_RED_RGTC1_EXT: 8, COMPRESSED_SIGNED_RED_RGTC1_EXT: 8,
                                      COMPRESSED_RED_GREEN_RGTC2_EXT: 16, COMPRESSED_SIGNED_RED_GREEN_RGTC2_EXT: 16}],
    ['EXT_texture_compression_bptc', {COMPRESSED_RGBA_BPTC_UNORM_EXT: 16, COMPRESSED_SRGB_ALPHA_BPTC_UNORM_EXT: 16,
                                      COMPRESSED_RGB_BPTC_SIGNED_FLOAT_EXT: 16, COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT_EXT: 16}],
    ['WEBGL_compressed_texture_etc', {COMPRESSED_R11_EAC: 8, COMPRESSED_SIGNED_R11_EAC: 8, COMPRESSED_RG11_EAC: 16,
                                      COMPRESSED_SIGNED_RG11_EAC: 16, COMPRESSED_RGB8_ETC2: 8, COMPRESSED_SRGB8_ETC2: 8,
                                      COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2: 8, COMPRESSED_SRGB8_PUNCHTHROUGH_ALPHA1_ETC2: 8,
                                      COMPRESSED_RGBA8_ETC2_EAC: 16, COMPRESSED_SRGB8_ALPHA8_ETC2_EAC: 16}],
  ]) {
    const extension = gl.getExtension(name);
    if (extension) for (const [format, bytes] of Object.entries(table)) blocks.set(extension[format], [4, 4, bytes]);
  }
  const astc = gl.getExtension('WEBGL_compressed_texture_astc');
  for (const name in astc) {
    const size = /_(\d+)x(\d+)_KHR$/.exec(name);
    if (size) blocks.set(astc[name], [Number(size[1]), Number(size[2]), 16]);
  }

  const down = (size, level) => Math.max(size >> level, 1);
  const layersOf = (of, level) => of.target === gl.TEXTURE_CUBE_MAP ? 6 : of.target === gl.TEXTURE_3D ? down(of.depth, level)
    : of.target === gl.TEXTURE_2D_ARRAY ? of.depth : 1;

  // ---- Drawing -----------------------------------------------------------------------------------

  const program = (key, fragment) => {
    if (programs.has(key)) return programs.get(key);
    const linked = gl.createProgram();
    for (const [type, text] of [[gl.VERTEX_SHADER, 'void main() { gl_Position = vec4(gl_VertexID == 1 ? 3 : -1, gl_VertexID == 2 ? 3 : -1, 0, 1); }'],
                                [gl.FRAGMENT_SHADER, fragment]]) {
      const shader = gl.createShader(type);
      gl.shaderSource(shader, `#version 300 es\nprecision highp float; precision highp int;\n${text}`);
      gl.compileShader(shader);
      gl.attachShader(linked, shader);
      gl.deleteShader(shader);
    }
    gl.linkProgram(linked);
    if (!gl.getProgramParameter(linked, gl.LINK_STATUS)) throw new Error(`gl_contents: ${key}: ${gl.getProgramInfoLog(linked)}`);
    programs.set(key, linked);
    return linked;
  };

  // Puts a texel's bits where it is, moved down by `first` rows.
  const looker = (look, target) => {
    const kind = {float: '', int: 'i', uint: 'u'}[look];
    const [sampler, fetch] = {
      [gl.TEXTURE_2D]: ['2D', 'texelFetch(image, at, 0)'],
      [gl.TEXTURE_2D_ARRAY]: ['2DArray', 'texelFetch(image, ivec3(at, layer), 0)'],
      [gl.TEXTURE_3D]: ['3D', 'texelFetch(image, ivec3(at, layer), 0)'],
      // The middle of a texel of face `layer`, as GL lays the faces out.
      [gl.TEXTURE_CUBE_MAP]: ['Cube', 'texture(image, face())'],
    }[target];
    const face = target !== gl.TEXTURE_CUBE_MAP ? '' : `vec3 face() {
      vec2 p = (vec2(at) + 0.5) * 2.0 / float(textureSize(image, 0).x) - 1.0;
      if (layer == 0) return vec3(1, -p.y, -p.x);
      if (layer == 1) return vec3(-1, -p.y, p.x);
      if (layer == 2) return vec3(p.x, 1, p.y);
      if (layer == 3) return vec3(p.x, -1, -p.y);
      return layer == 4 ? vec3(p.x, -p.y, 1) : vec3(-p.x, -p.y, -1);
    }`;
    const words = look === 'float' ? `floatBitsToUint(${fetch})` : `uvec4(${fetch})`;
    return program(`${look} ${sampler}`, `uniform highp ${kind}sampler${sampler} image; uniform int layer, first; ivec2 at; ${face}
      out uvec4 word; void main() { at = ivec2(gl_FragCoord.xy) + ivec2(0, first); word = ${words}; }`);
  };

  const attach = (framebuffer, point, of, texture, level, layer) => {
    if (of.target === gl.TEXTURE_2D) gl.framebufferTexture2D(framebuffer, point, gl.TEXTURE_2D, texture, level);
    else if (of.target === gl.TEXTURE_CUBE_MAP) gl.framebufferTexture2D(framebuffer, point, gl.TEXTURE_CUBE_MAP_POSITIVE_X + layer, texture, level);
    else gl.framebufferTextureLayer(framebuffer, point, texture, level, layer);
  };
  const complete = framebuffer => {
    if (gl.checkFramebufferStatus(framebuffer) !== gl.FRAMEBUFFER_COMPLETE) throw new Error('gl_contents: an image cannot be attached');
  };

  const use = () => {
    if (!tools) {
      tools = {words: gl.createFramebuffer(), image: gl.createFramebuffer(), target: gl.createRenderbuffer(),
               sampler: gl.createSampler(), array: gl.createVertexArray()};
      for (const name of [gl.TEXTURE_MIN_FILTER, gl.TEXTURE_MAG_FILTER]) gl.samplerParameteri(tools.sampler, name, gl.NEAREST);
      for (const name of [gl.TEXTURE_WRAP_S, gl.TEXTURE_WRAP_T, gl.TEXTURE_WRAP_R]) gl.samplerParameteri(tools.sampler, name, gl.CLAMP_TO_EDGE);
    }
    gl.disable(gl.DITHER);
    gl.bindVertexArray(tools.array);
    return tools;
  };

  const readDirect = (of, texture, level, layer, width, height) => {
    const out = new Uint8Array(width * height * 4);
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, use().image);
    attach(gl.READ_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, of, texture, level, layer);
    complete(gl.READ_FRAMEBUFFER);
    gl.readPixels(0, 0, width, height, gl.RGBA, gl.UNSIGNED_BYTE, out);
    attach(gl.READ_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, of, null, 0, 0);
    return out;
  };

  const readDrawn = (of, texture, level, layer, width, height, format) => {
    const out = new format.Kind(width * height * format.count), {words, target, sampler} = use();
    const rows = Math.min(height, Math.max(Math.floor(TEXELS / width), 1)), read = new Uint32Array(width * rows * 4);
    gl.bindFramebuffer(gl.FRAMEBUFFER, words);
    gl.bindRenderbuffer(gl.RENDERBUFFER, target);
    gl.renderbufferStorage(gl.RENDERBUFFER, gl.RGBA32UI, width, rows);
    gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.RENDERBUFFER, target);
    complete(gl.FRAMEBUFFER);
    gl.viewport(0, 0, width, rows);
    const looks = looker(format.look, of.target);
    gl.useProgram(looks);
    gl.uniform1i(gl.getUniformLocation(looks, 'layer'), layer);
    gl.bindSampler(0, sampler);
    gl.bindTexture(of.target, texture);
    const range = [gl.TEXTURE_BASE_LEVEL, gl.TEXTURE_MAX_LEVEL], was = range.map(name => gl.getTexParameter(of.target, name));
    range.forEach(name => gl.texParameteri(of.target, name, level));
    for (let first = 0; first < height; first += rows) {
      const count = Math.min(rows, height - first);
      gl.uniform1i(gl.getUniformLocation(looks, 'first'), first);
      gl.drawArrays(gl.TRIANGLES, 0, 3);
      gl.readPixels(0, 0, width, count, gl.RGBA_INTEGER, gl.UNSIGNED_INT, read);
      for (let i = 0, o = first * width * format.count; i < width * count * 4; i += 4, o += format.count) format.pack(read, i, out, o);
    }
    range.forEach((name, i) => gl.texParameteri(of.target, name, was[i]));
    gl.bindTexture(of.target, null);
    gl.bindSampler(0, null);
    gl.renderbufferStorage(gl.RENDERBUFFER, gl.RGBA32UI, 1, 1);
    return out;
  };

  // Its stencil: where bit b is set, 1 << b is added to a colour.
  const readStencil = (of, texture, level, layer, width, height, out, format) => {
    const {image, target} = use(), read = new Uint8Array(width * height * 4);
    gl.bindFramebuffer(gl.FRAMEBUFFER, image);
    gl.bindRenderbuffer(gl.RENDERBUFFER, target);
    gl.renderbufferStorage(gl.RENDERBUFFER, gl.RGBA8, width, height);
    gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.RENDERBUFFER, target);
    attach(gl.FRAMEBUFFER, gl.DEPTH_STENCIL_ATTACHMENT, of, texture, level, layer);
    complete(gl.FRAMEBUFFER);
    gl.viewport(0, 0, width, height);
    gl.clearColor(0, 0, 0, 0);
    gl.clear(gl.COLOR_BUFFER_BIT);
    const adds = program('stencil', 'uniform float value; out vec4 color; void main() { color = vec4(value); }');
    gl.useProgram(adds);
    gl.enable(gl.BLEND);
    gl.blendFunc(gl.ONE, gl.ONE);
    gl.enable(gl.STENCIL_TEST);
    gl.stencilOp(gl.KEEP, gl.KEEP, gl.KEEP);
    for (let bit = 1; bit < 256; bit <<= 1) {
      gl.stencilFunc(gl.EQUAL, bit, bit);
      gl.uniform1f(gl.getUniformLocation(adds, 'value'), bit / 255);
      gl.drawArrays(gl.TRIANGLES, 0, 3);
    }
    gl.disable(gl.BLEND);
    gl.disable(gl.STENCIL_TEST);
    gl.readPixels(0, 0, width, height, gl.RGBA, gl.UNSIGNED_BYTE, read);
    attach(gl.FRAMEBUFFER, gl.DEPTH_STENCIL_ATTACHMENT, of, null, 0, 0);
    gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.RENDERBUFFER, null);
    gl.renderbufferStorage(gl.RENDERBUFFER, gl.RGBA8, 1, 1);
    for (let i = 0; i < width * height; ++i) out[i * format.count + format.stencil] |= read[i * 4];
  };

  return {
    stored(texture, target, levels, internal, width, height, depth) {
      made.set(texture, {target, levels, internal, width, height, depth, blocks: blocks.has(internal) ? new Map() : null});
    },

    // `bytes` null: they were not seen, and the image cannot be read any more.
    compressed(texture, level, x, y, z, width, height, depth, bytes) {
      const of = made.get(texture);
      if (!of?.blocks) return;
      const [bw, bh, size] = blocks.get(of.internal), columns = Math.ceil(down(of.width, level) / bw);
      const layer = columns * Math.ceil(down(of.height, level) / bh) * size;
      if (!bytes) return void of.blocks.set(level, null);
      if (of.blocks.get(level) === null) return;
      if (!of.blocks.has(level)) of.blocks.set(level, new Uint8Array(layer * layersOf(of, level)));
      const kept = of.blocks.get(level), row = Math.ceil(width / bw) * size, rows = Math.ceil(height / bh);
      if (bytes.length < row * rows * depth || (z + depth) * layer > kept.length) return; // WebGL refused it
      for (let i = 0; i < depth; ++i)
        for (let j = 0; j < rows; ++j)
          kept.set(bytes.subarray((i * rows + j) * row, (i * rows + j + 1) * row), (z + i) * layer + (y / bh + j) * columns * size + x / bw * size);
    },

    layers(texture, level) { const of = made.get(texture); return of ? layersOf(of, level) : 0; },

    read(texture, level, layer) {
      const of = made.get(texture);
      if (!of || level >= of.levels || layer >= layersOf(of, level)) return null;
      const width = down(of.width, level), height = down(of.height, level);
      if (of.blocks) {
        const [bw, bh, size] = blocks.get(of.internal), bytes = Math.ceil(width / bw) * Math.ceil(height / bh) * size;
        const kept = of.blocks.get(level);
        if (kept === null) return null;
        return kept ? kept.slice(layer * bytes, (layer + 1) * bytes) : new Uint8Array(bytes); // never written: zeros
      }
      if (direct.has(of.internal)) return readDirect(of, texture, level, layer, width, height);
      const format = formats.get(of.internal);
      if (!format) return null;
      if (of.internal === gl.DEPTH_COMPONENT24 && !ones) learnDepth24();
      const out = readDrawn(of, texture, level, layer, width, height, format);
      if (format.stencil !== undefined) readStencil(of, texture, level, layer, width, height, out, format);
      return new Uint8Array(out.buffer);
    },

    // What the renderer above cannot give whole. WebGL2 takes no bytes of DEPTH32F_STENCIL8: they are
    // drawn, the depths and then each bit of the stencil.
    writeDepth(texture, level, layer, bytes) {
      const of = made.get(texture), width = down(of.width, level), height = down(of.height, level);
      if (of.internal === gl.DEPTH_COMPONENT24) {
        const words = new Uint32Array(bytes.buffer, bytes.byteOffset, width * height), face = gl.TEXTURE_CUBE_MAP_POSITIVE_X + layer;
        gl.bindTexture(of.target, texture);
        if (of.target === gl.TEXTURE_2D_ARRAY) gl.texSubImage3D(of.target, level, 0, 0, layer, width, height, 1, gl.DEPTH_COMPONENT, gl.UNSIGNED_INT, words);
        else gl.texSubImage2D(of.target === gl.TEXTURE_CUBE_MAP ? face : of.target, level, 0, 0, width, height, gl.DEPTH_COMPONENT, gl.UNSIGNED_INT, words);
        gl.bindTexture(of.target, null);
        return;
      }
      const source = gl.createTexture(), {image} = use();
      gl.bindTexture(gl.TEXTURE_2D, source);
      gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RG32UI, width, height);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
      gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, width, height, gl.RG_INTEGER, gl.UNSIGNED_INT,
                       new Uint32Array(bytes.buffer, bytes.byteOffset, width * height * 2));
      gl.bindFramebuffer(gl.FRAMEBUFFER, image);
      attach(gl.FRAMEBUFFER, gl.DEPTH_STENCIL_ATTACHMENT, of, texture, level, layer);
      complete(gl.FRAMEBUFFER);
      gl.viewport(0, 0, width, height);
      const puts = program('put depth and stencil', `uniform highp usampler2D image; uniform uint bit;
        void main() { uvec2 t = texelFetch(image, ivec2(gl_FragCoord.xy), 0).xy; if (bit != 0u && (t.y & bit) == 0u) discard; gl_FragDepth = uintBitsToFloat(t.x); }`);
      gl.useProgram(puts);
      const bit = gl.getUniformLocation(puts, 'bit');
      gl.clearStencil(0);
      gl.clear(gl.STENCIL_BUFFER_BIT);
      gl.enable(gl.DEPTH_TEST);
      gl.depthFunc(gl.ALWAYS);
      gl.enable(gl.STENCIL_TEST);
      gl.stencilOp(gl.KEEP, gl.KEEP, gl.REPLACE);
      for (let value = 0; value < 256; value = value ? value << 1 : 1) { // 0: every depth
        gl.uniform1ui(bit, value);
        gl.stencilFunc(gl.ALWAYS, 0xff, 0xff);
        gl.stencilMask(value);
        gl.drawArrays(gl.TRIANGLES, 0, 3);
      }
      gl.stencilMask(0xff);
      gl.disable(gl.STENCIL_TEST);
      gl.disable(gl.DEPTH_TEST);
      attach(gl.FRAMEBUFFER, gl.DEPTH_STENCIL_ATTACHMENT, of, null, 0, 0);
      gl.deleteTexture(source);
    },
  };
}
