// What a WebGL2 context has been told, kept here, so that asking for it costs nothing.
//
//   const gl = trackState(canvas.getContext('webgl2', ...));
//
// The context comes back with its own methods in front of WebGL's: those that set state remember it,
// and getParameter, isEnabled, getIndexedParameter and getBufferSubData answer from there. WebGL runs
// in another process: a command is written to a queue, a question waits for the queue to run empty
// and for an answer, and virglrenderer, made for a GL that answers at once, asks at every draw
// (refactor/41-gpu.md, section 6).
//
// State is learnt, not assumed: a name WebGL has not been asked for and nothing has set is asked for
// once. What may change a value in a way not followed here forgets it, and it is asked for again.
// A command WebGL refuses changes nothing there, and is refused here where its arguments say so
// (a negative size, a name that is no capability); what only the objects say (a texture bound to a
// second target) is not looked for.

const COPY_LIMIT = 4 << 20; // the largest buffer whose contents are kept for getBufferSubData

export function trackState(gl) {
  const own = name => gl[name].bind(gl);
  const ask = own('getParameter'), askIndexed = own('getIndexedParameter');
  const values = new Map(); // parameter -> its value, as getParameter gives it
  const units = new Map(); // texture unit -> Map(binding parameter -> object)
  const elements = new WeakMap(); // vertex array -> its ELEMENT_ARRAY_BUFFER
  const defaultArray = {}; // stands for no vertex array there
  const uniformBuffers = new Map(); // index -> [buffer, start, size]
  const sizes = new WeakMap(); // buffer -> bytes
  let copies = new WeakMap(); // buffer -> its contents, for one that was read
  const known = new Set(); // the parameters followed here

  const follow = (...names) => names.forEach(name => known.add(name));
  const put = (name, value) => values.set(name, value);
  // Replaces a method: WebGL's runs, then `record` with the same arguments.
  const on = (name, record) => {
    const call = own(name);
    gl[name] = (...args) => { const result = call(...args); record(...args); return result; };
  };

  // Capabilities.
  const caps = new Set([gl.BLEND, gl.CULL_FACE, gl.DEPTH_TEST, gl.DITHER, gl.POLYGON_OFFSET_FILL, gl.RASTERIZER_DISCARD,
                        gl.SAMPLE_ALPHA_TO_COVERAGE, gl.SAMPLE_COVERAGE, gl.SCISSOR_TEST, gl.STENCIL_TEST]);
  follow(...caps);
  on('enable', cap => { if (caps.has(cap)) put(cap, true); });
  on('disable', cap => { if (caps.has(cap)) put(cap, false); });
  const isEnabled = own('isEnabled');
  gl.isEnabled = cap => caps.has(cap) ? gl.getParameter(cap) : isEnabled(cap);

  // Plain values.
  const array = Kind => (...list) => Kind.from(list);
  const floats = array(Float32Array), ints = array(Int32Array);
  follow(gl.BLEND_COLOR, gl.BLEND_EQUATION_RGB, gl.BLEND_EQUATION_ALPHA, gl.BLEND_SRC_RGB, gl.BLEND_DST_RGB,
         gl.BLEND_SRC_ALPHA, gl.BLEND_DST_ALPHA, gl.COLOR_CLEAR_VALUE, gl.COLOR_WRITEMASK, gl.CULL_FACE_MODE,
         gl.DEPTH_CLEAR_VALUE, gl.DEPTH_FUNC, gl.DEPTH_RANGE, gl.DEPTH_WRITEMASK, gl.FRONT_FACE, gl.LINE_WIDTH,
         gl.POLYGON_OFFSET_FACTOR, gl.POLYGON_OFFSET_UNITS, gl.SAMPLE_COVERAGE_VALUE, gl.SAMPLE_COVERAGE_INVERT,
         gl.SCISSOR_BOX, gl.VIEWPORT, gl.STENCIL_CLEAR_VALUE);
  const unit = x => Math.min(Math.max(x, 0), 1), single = Math.fround;
  on('blendColor', (r, g, b, a) => put(gl.BLEND_COLOR, floats(r, g, b, a)));
  const equation = (rgb, alpha) => { put(gl.BLEND_EQUATION_RGB, rgb); put(gl.BLEND_EQUATION_ALPHA, alpha); };
  on('blendEquation', mode => equation(mode, mode));
  on('blendEquationSeparate', equation);
  const factors = (srcRgb, dstRgb, srcAlpha, dstAlpha) => {
    put(gl.BLEND_SRC_RGB, srcRgb); put(gl.BLEND_DST_RGB, dstRgb);
    put(gl.BLEND_SRC_ALPHA, srcAlpha); put(gl.BLEND_DST_ALPHA, dstAlpha);
  };
  on('blendFunc', (src, dst) => factors(src, dst, src, dst));
  on('blendFuncSeparate', factors);
  on('clearColor', (r, g, b, a) => put(gl.COLOR_CLEAR_VALUE, floats(r, g, b, a)));
  on('colorMask', (r, g, b, a) => put(gl.COLOR_WRITEMASK, [!!r, !!g, !!b, !!a]));
  on('cullFace', mode => put(gl.CULL_FACE_MODE, mode));
  on('clearDepth', depth => put(gl.DEPTH_CLEAR_VALUE, unit(single(depth))));
  on('depthFunc', func => put(gl.DEPTH_FUNC, func));
  on('depthRange', (near, far) => { if (near <= far) put(gl.DEPTH_RANGE, floats(unit(near), unit(far))); });
  on('depthMask', flag => put(gl.DEPTH_WRITEMASK, !!flag));
  on('frontFace', mode => put(gl.FRONT_FACE, mode));
  // What a width reads back as is WebGL's to say (clamped, or not): asked for once for each width.
  const widths = new Map(); // width -> LINE_WIDTH after it
  let width = null; // the one set last, not asked for yet
  on('lineWidth', to => {
    if (!(to > 0)) return;
    width = to;
    if (widths.has(to)) put(gl.LINE_WIDTH, widths.get(to));
    else values.delete(gl.LINE_WIDTH);
  });
  on('polygonOffset', (factor, offset) => {
    put(gl.POLYGON_OFFSET_FACTOR, single(factor)); put(gl.POLYGON_OFFSET_UNITS, single(offset));
  });
  on('sampleCoverage', (value, invert) => {
    put(gl.SAMPLE_COVERAGE_VALUE, unit(single(value))); put(gl.SAMPLE_COVERAGE_INVERT, !!invert);
  });
  on('scissor', (x, y, width, height) => { if (width >= 0 && height >= 0) put(gl.SCISSOR_BOX, ints(x, y, width, height)); });
  on('viewport', (x, y, width, height) => { // width and height are clamped to MAX_VIEWPORT_DIMS
    if (width < 0 || height < 0) return;
    const [w, h] = gl.getParameter(gl.MAX_VIEWPORT_DIMS);
    put(gl.VIEWPORT, ints(x, y, Math.min(width, w), Math.min(height, h)));
  });
  on('clearStencil', value => put(gl.STENCIL_CLEAR_VALUE, value | 0));

  // The stencil's, of each face.
  const faces = {
    [gl.FRONT]: [gl.STENCIL_FUNC, gl.STENCIL_REF, gl.STENCIL_VALUE_MASK, gl.STENCIL_FAIL, gl.STENCIL_PASS_DEPTH_FAIL,
                 gl.STENCIL_PASS_DEPTH_PASS, gl.STENCIL_WRITEMASK],
    [gl.BACK]: [gl.STENCIL_BACK_FUNC, gl.STENCIL_BACK_REF, gl.STENCIL_BACK_VALUE_MASK, gl.STENCIL_BACK_FAIL,
                gl.STENCIL_BACK_PASS_DEPTH_FAIL, gl.STENCIL_BACK_PASS_DEPTH_PASS, gl.STENCIL_BACK_WRITEMASK],
  };
  follow(...faces[gl.FRONT], ...faces[gl.BACK]);
  const stencil = (face, first, ...list) => {
    for (const side of face === gl.FRONT_AND_BACK ? [gl.FRONT, gl.BACK] : [face]) {
      if (faces[side]) list.forEach((value, i) => put(faces[side][first + i], value));
    }
  };
  // What a reference outside 8 bits reads back as is WebGL's to say.
  const func = (face, f, ref, mask) => {
    stencil(face, 0, f, ref | 0, mask >>> 0);
    if (ref < 0 || ref > 255) values.delete(gl.STENCIL_REF), values.delete(gl.STENCIL_BACK_REF);
  };
  on('stencilFunc', (f, ref, mask) => func(gl.FRONT_AND_BACK, f, ref, mask));
  on('stencilFuncSeparate', func);
  on('stencilOp', (fail, zfail, zpass) => stencil(gl.FRONT_AND_BACK, 3, fail, zfail, zpass));
  on('stencilOpSeparate', (face, fail, zfail, zpass) => stencil(face, 3, fail, zfail, zpass));
  on('stencilMask', mask => stencil(gl.FRONT_AND_BACK, 6, mask >>> 0));
  on('stencilMaskSeparate', (face, mask) => stencil(face, 6, mask >>> 0));

  // Pixel storage: numbers of at least 0; the alignments 1, 2, 4 or 8.
  const lengths = new Set([gl.PACK_ROW_LENGTH, gl.PACK_SKIP_PIXELS, gl.PACK_SKIP_ROWS, gl.UNPACK_ROW_LENGTH,
                           gl.UNPACK_IMAGE_HEIGHT, gl.UNPACK_SKIP_PIXELS, gl.UNPACK_SKIP_ROWS, gl.UNPACK_SKIP_IMAGES]);
  const alignments = new Set([gl.PACK_ALIGNMENT, gl.UNPACK_ALIGNMENT]);
  follow(...lengths, ...alignments);
  on('pixelStorei', (name, value) => {
    if (lengths.has(name) ? value >= 0 : alignments.has(name) && [1, 2, 4, 8].includes(value)) put(name, value);
  });

  // Bindings. The textures and the sampler are the active unit's.
  const textures = new Map([[gl.TEXTURE_2D, gl.TEXTURE_BINDING_2D], [gl.TEXTURE_3D, gl.TEXTURE_BINDING_3D],
                            [gl.TEXTURE_CUBE_MAP, gl.TEXTURE_BINDING_CUBE_MAP],
                            [gl.TEXTURE_2D_ARRAY, gl.TEXTURE_BINDING_2D_ARRAY]]);
  const ofUnit = new Set([...textures.values(), gl.SAMPLER_BINDING]);
  const bindingsOf = index => {
    let bindings = units.get(index);
    if (!bindings) units.set(index, bindings = new Map());
    return bindings;
  };
  const activeUnit = () => gl.getParameter(gl.ACTIVE_TEXTURE) - gl.TEXTURE0;
  follow(gl.ACTIVE_TEXTURE, ...ofUnit);
  on('activeTexture', name => {
    const index = name - gl.TEXTURE0;
    if (index >= 0 && index < gl.getParameter(gl.MAX_COMBINED_TEXTURE_IMAGE_UNITS)) put(gl.ACTIVE_TEXTURE, name);
  });
  on('bindTexture', (target, texture) => { if (textures.has(target)) bindingsOf(activeUnit()).set(textures.get(target), texture ?? null); });
  on('bindSampler', (index, sampler) => bindingsOf(index).set(gl.SAMPLER_BINDING, sampler ?? null));

  const buffers = new Map([[gl.ARRAY_BUFFER, gl.ARRAY_BUFFER_BINDING], [gl.COPY_READ_BUFFER, gl.COPY_READ_BUFFER_BINDING],
                           [gl.COPY_WRITE_BUFFER, gl.COPY_WRITE_BUFFER_BINDING], [gl.UNIFORM_BUFFER, gl.UNIFORM_BUFFER_BINDING],
                           [gl.PIXEL_PACK_BUFFER, gl.PIXEL_PACK_BUFFER_BINDING],
                           [gl.PIXEL_UNPACK_BUFFER, gl.PIXEL_UNPACK_BUFFER_BINDING]]);
  follow(...buffers.values(), gl.ELEMENT_ARRAY_BUFFER_BINDING, gl.VERTEX_ARRAY_BINDING, gl.DRAW_FRAMEBUFFER_BINDING,
         gl.READ_FRAMEBUFFER_BINDING, gl.RENDERBUFFER_BINDING, gl.CURRENT_PROGRAM, gl.TRANSFORM_FEEDBACK_BINDING);
  const vertexArray = () => gl.getParameter(gl.VERTEX_ARRAY_BINDING) ?? defaultArray;
  // The generic binding for transform feedback goes with the bound feedback object: asked for again.
  follow(gl.TRANSFORM_FEEDBACK_BUFFER_BINDING);
  on('bindBuffer', (target, buffer) => {
    if (target === gl.TRANSFORM_FEEDBACK_BUFFER) put(gl.TRANSFORM_FEEDBACK_BUFFER_BINDING, buffer ?? null);
    if (target === gl.ELEMENT_ARRAY_BUFFER) elements.set(vertexArray(), buffer ?? null);
    else if (buffers.has(target)) put(buffers.get(target), buffer ?? null);
  });
  const bindIndexed = (target, index, buffer, start = 0, size = 0) => {
    if (target === gl.TRANSFORM_FEEDBACK_BUFFER) put(gl.TRANSFORM_FEEDBACK_BUFFER_BINDING, buffer ?? null);
    if (target !== gl.UNIFORM_BUFFER) return;
    put(gl.UNIFORM_BUFFER_BINDING, buffer ?? null);
    uniformBuffers.set(index, [buffer ?? null, start, size]);
  };
  on('bindBufferBase', (target, index, buffer) => bindIndexed(target, index, buffer));
  on('bindBufferRange', bindIndexed);
  on('bindVertexArray', array => put(gl.VERTEX_ARRAY_BINDING, array ?? null));
  on('bindFramebuffer', (target, framebuffer) => {
    if (target !== gl.READ_FRAMEBUFFER) put(gl.DRAW_FRAMEBUFFER_BINDING, framebuffer ?? null);
    if (target !== gl.DRAW_FRAMEBUFFER) put(gl.READ_FRAMEBUFFER_BINDING, framebuffer ?? null);
  });
  on('bindRenderbuffer', (target, renderbuffer) => put(gl.RENDERBUFFER_BINDING, renderbuffer ?? null));
  on('bindTransformFeedback', (target, feedback) => {
    put(gl.TRANSFORM_FEEDBACK_BINDING, feedback ?? null);
    values.delete(gl.TRANSFORM_FEEDBACK_BUFFER_BINDING);
  });

  // useProgram refuses a program that is not linked: only one known to be is taken at its word.
  const linked = new WeakSet();
  const programParameter = own('getProgramParameter');
  gl.getProgramParameter = (program, name) => {
    const value = programParameter(program, name);
    if (name === gl.LINK_STATUS && value) linked.add(program);
    return value;
  };
  on('linkProgram', program => linked.delete(program));
  on('useProgram', program => {
    if (!program || linked.has(program) || gl.getProgramParameter(program, gl.LINK_STATUS)) put(gl.CURRENT_PROGRAM, program ?? null);
  });

  // A deleted object is unbound where it was bound.
  const unbind = (object, ...names) => names.forEach(name => { if (object && values.get(name) === object) put(name, null); });
  on('deleteTexture', texture => {
    for (const bindings of units.values()) for (const [name, bound] of bindings) if (texture && bound === texture) bindings.set(name, null);
  });
  on('deleteSampler', sampler => {
    for (const bindings of units.values()) if (sampler && bindings.get(gl.SAMPLER_BINDING) === sampler) bindings.set(gl.SAMPLER_BINDING, null);
  });
  on('deleteBuffer', buffer => {
    unbind(buffer, ...buffers.values(), gl.TRANSFORM_FEEDBACK_BUFFER_BINDING);
    if (buffer && elements.get(vertexArray()) === buffer) elements.set(vertexArray(), null);
    for (const [index, [bound]] of uniformBuffers) if (buffer && bound === buffer) uniformBuffers.delete(index);
  });
  on('deleteFramebuffer', framebuffer => unbind(framebuffer, gl.DRAW_FRAMEBUFFER_BINDING, gl.READ_FRAMEBUFFER_BINDING));
  on('deleteRenderbuffer', renderbuffer => unbind(renderbuffer, gl.RENDERBUFFER_BINDING));
  on('deleteVertexArray', array => unbind(array, gl.VERTEX_ARRAY_BINDING));
  on('deleteTransformFeedback', feedback => unbind(feedback, gl.TRANSFORM_FEEDBACK_BINDING));

  // Extensions that set the same state by other commands.
  const extension = own('getExtension');
  gl.getExtension = name => {
    const object = extension(name);
    const forget = (methods, ...names) => {
      for (const method of methods) {
        if (!object?.[method] || Object.hasOwn(object, method)) continue;
        const call = object[method].bind(object);
        object[method] = (...args) => { const result = call(...args); names.forEach(x => values.delete(x)); return result; };
      }
    };
    if (name === 'EXT_polygon_offset_clamp') forget(['polygonOffsetClampEXT'], gl.POLYGON_OFFSET_FACTOR, gl.POLYGON_OFFSET_UNITS);
    if (name === 'OES_draw_buffers_indexed') {
      forget(['enableiOES', 'disableiOES'], gl.BLEND);
      forget(['blendEquationiOES', 'blendEquationSeparateiOES'], gl.BLEND_EQUATION_RGB, gl.BLEND_EQUATION_ALPHA);
      forget(['blendFunciOES', 'blendFuncSeparateiOES'], gl.BLEND_SRC_RGB, gl.BLEND_DST_RGB, gl.BLEND_SRC_ALPHA, gl.BLEND_DST_ALPHA);
      forget(['colorMaskiOES'], gl.COLOR_WRITEMASK);
    }
    if (name === 'EXT_depth_clamp' && object) caps.add(object.DEPTH_CLAMP_EXT), known.add(object.DEPTH_CLAMP_EXT);
    return object;
  };

  // The questions. What the implementation is does not change.
  const fixed = new Set([gl.VERSION, gl.VENDOR, gl.RENDERER, gl.MAX_COMBINED_TEXTURE_IMAGE_UNITS, gl.MAX_UNIFORM_BUFFER_BINDINGS,
                         gl.MAX_VIEWPORT_DIMS, gl.MAX_VERTEX_ATTRIBS, gl.MAX_DRAW_BUFFERS, gl.MAX_TEXTURE_SIZE]);
  const remember = (map, key, name) => { if (!map.has(key)) map.set(key, ask(name)); return map.get(key); };
  gl.getParameter = name => {
    if (!known.has(name)) return fixed.has(name) ? remember(values, name, name) : ask(name);
    if (ofUnit.has(name)) return remember(bindingsOf(activeUnit()), name, name);
    if (name === gl.ELEMENT_ARRAY_BUFFER_BINDING) return remember(elements, vertexArray(), name);
    if (name === gl.LINE_WIDTH && width !== null && !values.has(name)) widths.set(width, ask(name)), put(name, widths.get(width));
    return remember(values, name, name);
  };
  const indexed = [gl.UNIFORM_BUFFER_BINDING, gl.UNIFORM_BUFFER_START, gl.UNIFORM_BUFFER_SIZE];
  gl.getIndexedParameter = (name, index) => {
    const part = indexed.indexOf(name);
    if (part < 0 || !(index >= 0 && index < gl.getParameter(gl.MAX_UNIFORM_BUFFER_BINDINGS))) return askIndexed(name, index);
    if (!uniformBuffers.has(index)) uniformBuffers.set(index, indexed.map(x => askIndexed(x, index)));
    return uniformBuffers.get(index)[part];
  };

  // Buffers' contents: of one that is read, a copy is kept, which every write by the CPU goes to
  // too, and which a write by the GPU ends.
  const boundTo = target => target === gl.ELEMENT_ARRAY_BUFFER ? gl.getParameter(gl.ELEMENT_ARRAY_BUFFER_BINDING)
                          : buffers.has(target) ? gl.getParameter(buffers.get(target)) : null;
  const bytesOf = (data, offset = 0, length = 0) => {
    if (!ArrayBuffer.isView(data)) return new Uint8Array(data);
    const each = data.BYTES_PER_ELEMENT ?? 1;
    return new Uint8Array(data.buffer, data.byteOffset + offset * each, length ? length * each : data.byteLength - offset * each);
  };
  on('bufferData', (target, data, usage, offset, length) => {
    const buffer = boundTo(target);
    if (!buffer) return;
    const bytes = typeof data === 'number' ? null : data && bytesOf(data, offset, length), size = bytes ? bytes.length : data ?? 0;
    sizes.set(buffer, size);
    if (!copies.has(buffer)) return;
    if (size > COPY_LIMIT) copies.delete(buffer);
    else copies.set(buffer, bytes ? bytes.slice() : new Uint8Array(size));
  });
  on('bufferSubData', (target, at, data, offset, length) => {
    const buffer = boundTo(target), copy = buffer && copies.get(buffer);
    if (!copy) return;
    const bytes = bytesOf(data, offset, length);
    if (at >= 0 && at + bytes.length <= copy.length) copy.set(bytes, at);
  });
  on('copyBufferSubData', (from, to, fromAt, toAt, size) => {
    const source = boundTo(from), target = boundTo(to), copy = target && copies.get(target);
    if (!copy || (source === target && Math.abs(fromAt - toAt) < size)) return; // refused: it overlaps
    const read = copies.get(source);
    if (read && fromAt >= 0 && toAt >= 0 && fromAt + size <= read.length && toAt + size <= copy.length) copy.set(read.subarray(fromAt, fromAt + size), toAt);
    else copies.delete(target);
  });
  on('readPixels', () => { const buffer = gl.getParameter(gl.PIXEL_PACK_BUFFER_BINDING); if (buffer) copies.delete(buffer); });
  on('beginTransformFeedback', () => { copies = new WeakMap(); }); // into any that are bound for it
  const read = own('getBufferSubData');
  gl.getBufferSubData = (target, at, into, ...rest) => {
    const buffer = boundTo(target), size = buffer ? sizes.get(buffer) ?? Infinity : Infinity;
    if (rest.length || !(into instanceof Uint8Array) || size > COPY_LIMIT || !(at >= 0 && at + into.length <= size) ||
        gl.getParameter(gl.TRANSFORM_FEEDBACK_BINDING)) return read(target, at, into, ...rest);
    if (!copies.has(buffer)) {
      const copy = new Uint8Array(size);
      read(target, 0, copy);
      copies.set(buffer, copy);
    }
    into.set(copies.get(buffer).subarray(at, at + into.length));
  };

  // Whether getParameter(name) is answered here, so that it raises no error.
  gl.isTracked = name => known.has(name) || fixed.has(name);
  return gl;
}
