// The GLES of vmia.wasm on WebGL2 (refactor/41-gpu.md, sections 3 and 5): the module "gl" that
// virglrenderer's GL calls import (third_party/virglrenderer/vmia/epoxy/gl.h), and the contexts it
// renders on (host/wasm/gl.c). Made in the Web Worker vmia runs in:
//
//   const gl = new WebGL2Gl();                        // its own OffscreenCanvas
//   const vmia = await Vmia.load(wasm, {gl, ...});    // then vmia run --gpu ...
//
// One WebGL2 context is every GL context virglrenderer asks for. GL shares buffers, textures,
// renderbuffers, samplers, programs and shaders between them, and these are its objects; each
// context's state (what is bound, enabled and set) is saved when another becomes current and put
// back when it is current again, as ANGLE's virtual contexts do. GL's names are numbers the
// module keeps; here a table per kind of object holds the WebGL object of each.
//
// What WebGL2 lacks is made of what it has where it can be: a mapped buffer is a copy in the
// module (host/wasm/gl.c), a fence is signalled at once (WebGL's commands are ordered, and what
// reads their results waits for them). A command WebGL2 does not have records GL_INVALID_OPERATION
// and is reported once on the console.

// GL's enums that WebGL2RenderingContext does not name.
import {backBuffers} from './gl_buffers.mjs';
import {textureContents} from './gl_contents.mjs';
import {trackState} from './gl_state.mjs';

const GL = {
  INVALID_ENUM: 0x0500, INVALID_OPERATION: 0x0502, NO_ERROR: 0,
  VENDOR: 0x1f00, RENDERER: 0x1f01, VERSION: 0x1f02, EXTENSIONS: 0x1f03, SHADING_LANGUAGE_VERSION: 0x8b8c,
  NUM_EXTENSIONS: 0x821d, MAJOR_VERSION: 0x821b, MINOR_VERSION: 0x821c, CONTEXT_FLAGS: 0x821e,
  ALREADY_SIGNALED: 0x911a, TIMEOUT_EXPIRED: 0x911b,
  ACTIVE_UNIFORM_BLOCKS: 0x8a36,
  INFO_LOG_LENGTH: 0x8b84, SHADER_SOURCE_LENGTH: 0x8b88,
  DEPTH_CLAMP: 0x864f, MAX_DUAL_SOURCE_DRAW_BUFFERS: 0x88fc,
  // Capabilities of desktop GL and GLES 3.1+ that WebGL2 has not: enabling them does nothing here.
  IGNORED_CAPS: new Set([0x8642 /* PROGRAM_POINT_SIZE */, 0x8d69 /* PRIMITIVE_RESTART_FIXED_INDEX: always on */,
    0x8e51 /* SAMPLE_MASK */, 0x92e0 /* DEBUG_OUTPUT */, 0x8242 /* DEBUG_OUTPUT_SYNCHRONOUS */,
    0x884f /* TEXTURE_CUBE_MAP_SEAMLESS: always on */, 0x809d /* MULTISAMPLE */, 0x8c36 /* SAMPLE_SHADING */,
    0x8db9 /* FRAMEBUFFER_SRGB */]),
};

// The size of a buffer backed by memory: whole words, which its changes are looked for in.
const WORDS = size => (size + 3) & ~3;

// WebGL's extensions that are a GL extension of the same use: their GL name, and what has to be
// called for them.
const EXTENSIONS = {
  EXT_color_buffer_float: 'GL_EXT_color_buffer_float',
  EXT_color_buffer_half_float: 'GL_EXT_color_buffer_half_float',
  EXT_float_blend: 'GL_EXT_float_blend',
  EXT_texture_filter_anisotropic: 'GL_EXT_texture_filter_anisotropic',
  EXT_texture_norm16: 'GL_EXT_texture_norm16',
  OES_texture_float_linear: 'GL_OES_texture_float_linear',
  WEBGL_compressed_texture_s3tc: 'GL_EXT_texture_compression_s3tc',
  EXT_texture_compression_rgtc: 'GL_EXT_texture_compression_rgtc',
  EXT_texture_compression_bptc: 'GL_EXT_texture_compression_bptc',
  EXT_clip_control: 'GL_EXT_clip_control',
  EXT_depth_clamp: 'GL_EXT_depth_clamp',
  EXT_polygon_offset_clamp: 'GL_EXT_polygon_offset_clamp',
  OES_draw_buffers_indexed: 'GL_OES_draw_buffers_indexed',
};

// WebGL's fences. The GPU's process says that one is done, and the page sees it when its event loop
// turns; so while any is not, a timer looks, and calls `wake` when the first of them is. In the order made,
// as GL does its commands: one done, all before it are.
export class Fences {
  #gl; #wake; #waiting = []; #timer = null;
  constructor(gl, wake) { this.#gl = gl; this.#wake = wake; }
  finished = 0; // how many are done, let go of or not

  make() {
    const gl = this.#gl, fence = {sync: gl.fenceSync(gl.SYNC_GPU_COMMANDS_COMPLETE, 0), done: false};
    this.#waiting.push(fence);
    this.#look();
    return fence;
  }

  // A lost context does nothing more, and makes no fence: there is nothing to wait for.
  done(fence) {
    const gl = this.#gl;
    if (!fence || fence.done) return true;
    if (fence.sync && !gl.isContextLost() && gl.getSyncParameter(fence.sync, gl.SYNC_STATUS) === gl.UNSIGNALED) return false;
    ++this.finished;
    this.drop(fence);
    return true;
  }

  drop(fence) {
    if (!fence) return;
    fence.done = true;
    if (fence.sync) this.#gl.deleteSync(fence.sync);
    fence.sync = null;
  }

  #look() {
    this.#timer ??= setTimeout(() => {
      this.#timer = null;
      const count = this.#waiting.length;
      while (this.#waiting.length && this.done(this.#waiting[0])) this.#waiting.shift();
      if (this.#waiting.length) this.#look();
      if (this.#waiting.length < count) this.#wake();
    }, 1);
  }
}

// GL's names of one kind of object, and the WebGL object of each. 0 is none.
class Names {
  #objects = [null];
  #free = [];
  add(object) {
    const name = this.#free.pop() ?? this.#objects.length;
    this.#objects[name] = object;
    return name;
  }
  get(name) { return name ? this.#objects[name] ?? null : null; }
  set(name, object) {
    if (!name) return;
    while (this.#objects.length <= name) this.#objects.push(null);
    this.#objects[name] = object;
  }
  remove(name) {
    const object = this.get(name);
    if (object) this.#objects[name] = null, this.#free.push(name);
    return object;
  }
  entries() {
    const out = [];
    for (let i = 1; i < this.#objects.length; ++i) {
      if (this.#objects[i]) out.push([i, this.#objects[i]]);
    }
    return out;
  }
  clear() {
    this.#objects = [null];
    this.#free = [];
  }
  rebuildFree() {
    this.#free = [];
    for (let i = 1; i < this.#objects.length; ++i) {
      if (!this.#objects[i]) this.#free.push(i);
    }
  }
}

export class WebGL2Gl {
  #gl;
  #memory = null; // () => the module's WebAssembly.Memory
  #extensions = ['GL_EXT_buffer_storage']; // the GL names of the extensions on, in the order glGetStringi gives them
  #ext = {}; // WebGL extension objects by WebGL name
  #names = {
    buffer: new Names(), texture: new Names(), framebuffer: new Names(), renderbuffer: new Names(),
    vertexArray: new Names(), sampler: new Names(), query: new Names(), transformFeedback: new Names(),
    program: new Names(), // programs and shaders: one namespace in GL
    sync: new Names(),
  };
  #ids = new WeakMap(); // WebGL object -> its GL name
  #programs = new WeakMap(); // WebGLProgram -> {locations: [WebGLUniformLocation], byName: Map}
  #contexts = new Map(); // context id -> {state, vertexArray}
  #nextContext = 1;
  #current = 0;
  #error = 0; // an error of ours, before WebGL's
  #reported = new Set();
  #pristine; // the state of a new context
  #gone = new WeakSet(); // the objects deleted
  #deletions = 0;
  // virtio-gpu resource id -> [kind, name]: what a compositor shows of it. A 'renderbuffer' is the
  // GLES forwarding's, its first row the bottom one, as GL draws; a 'texture' is virglrenderer's,
  // its first row the top one, as Gallium lays out what it shares.
  #exported = new Map();
  #exportFb = null;
  #pendingSnapshot = null; // Uint8Array prepared by prepareSnapshot() for vmia_gpu_snapshot_save_*
  // Lightweight O(live objects) metadata for v2 live-state snapshots (zero command journal).
  #shaderMeta = new Map();  // id -> {type, source, compiled}
  #programMeta = new Map(); // id -> {shaders: Set<id>, attribLocs: Map, tfVaryings: [names, mode]|null, linked, uboBindings: Map, uniforms: Map}
  #bufMeta = new Map();     // id -> {size, usage}
  #texMeta = new Map();     // id -> {target, internal, width, height, format, type, params: Map}
  #rbMeta = new Map();      // id -> {format, width, height, samples}
  #fbMeta = new Map();      // id -> Map<attachment, {kind, target, id, level, layer}>
  #vaoMeta = new Map();     // id -> {elemBuf, attribs: Map<idx, {enabled, bufId, size, type, normalized, stride, offset, isInt, divisor}>}
  #samplerMeta = new Map(); // id -> Map<pname, [isFloat, val]>

  #back = null; // backs a buffer with the module's memory (gl_buffers.mjs)
  #contents = null; // what textures hold (gl_contents.mjs)

  constructor(canvas = new OffscreenCanvas(1, 1)) {
    this.#gl = canvas.getContext('webgl2', {alpha: false, depth: false, stencil: false, antialias: false,
                                            premultipliedAlpha: false, preserveDrawingBuffer: false});
    if (!this.#gl) return;
    trackState(this.#gl);
    this.#back = backBuffers(this.#gl, () => this.#memory());
    this.#contents = textureContents(this.#gl);
    for (const [name, glName] of Object.entries(EXTENSIONS)) {
      const extension = this.#gl.getExtension(name);
      if (extension) this.#ext[name] = extension, this.#extensions.push(glName);
    }
    this.#pristine = this.#save();
  }

  // Whether there is a WebGL2 to render on.
  get available() { return !!this.#gl; }

  #fences = null;
  #exportRaw = null;
  #exportOut = null;

  // Attaches what `resId` exports to READ_FRAMEBUFFER (#exportFb); its kind, or null for none.
  #attachExported(resId) {
    const gl = this.#gl;
    const [kind, name] = this.#exported.get(resId) ?? [];
    const object = kind ? this.#names[kind].get(name) : null;
    if (!object) return null;
    if (!this.#exportFb) this.#exportFb = gl.createFramebuffer();
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, this.#exportFb);
    if (kind === 'texture') gl.framebufferTexture2D(gl.READ_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, object, 0);
    else gl.framebufferRenderbuffer(gl.READ_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.RENDERBUFFER, object);
    return kind;
  }

  // Hardware GPU-to-GPU blit of an exported resource onto this context's OffscreenCanvas.
  // Eliminates gl.readPixels() synchronous GPU pipeline stall and CPU RGBA->BGRA swizzle!
  blitExportedToCanvas(resId, width, height) {
    const gl = this.#gl;
    if (!gl || !this.#exported.has(resId) || width <= 0 || height <= 0) return null;
    if (gl.canvas.width !== width || gl.canvas.height !== height) {
      gl.canvas.width = width;
      gl.canvas.height = height;
    }
    const prevRead = gl.getParameter(gl.READ_FRAMEBUFFER_BINDING);
    const prevDraw = gl.getParameter(gl.DRAW_FRAMEBUFFER_BINDING);
    const prevScissor = gl.isEnabled(gl.SCISSOR_TEST);
    if (prevScissor) gl.disable(gl.SCISSOR_TEST);
    const kind = this.#attachExported(resId);
    gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, null);
    const [bottom, top] = kind === 'texture' ? [height, 0] : [0, height];
    gl.blitFramebuffer(0, 0, width, height, 0, bottom, width, top, gl.COLOR_BUFFER_BIT, gl.NEAREST);
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, prevRead);
    gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, prevDraw);
    if (prevScissor) gl.enable(gl.SCISSOR_TEST);
    return kind && gl.canvas;
  }

  // Fallback for 2D canvas screen: reads an exported resource as top-down BGRA8888 pixels.
  readExportedPixels(resId, width, height) {
    const gl = this.#gl;
    if (!gl || !this.#exported.has(resId) || width <= 0 || height <= 0) return null;
    const prevFb = gl.getParameter(gl.READ_FRAMEBUFFER_BINDING);
    const prevPack = gl.getParameter(gl.PIXEL_PACK_BUFFER_BINDING);
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
    const topDown = this.#attachExported(resId) === 'texture';
    const need = width * height * 4;
    if (!this.#exportRaw || this.#exportRaw.byteLength < need) {
      this.#exportRaw = new Uint8Array(need);
      this.#exportOut = new Uint8Array(need);
    }
    const raw = this.#exportRaw.subarray(0, need);
    gl.readPixels(0, 0, width, height, gl.RGBA, gl.UNSIGNED_BYTE, raw);
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, prevFb);
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, prevPack);
    const raw32 = new Uint32Array(this.#exportRaw.buffer, 0, width * height);
    const out32 = new Uint32Array(this.#exportOut.buffer, 0, width * height);
    for (let y = 0; y < height; ++y) {
      const srcRow = (topDown ? y : height - 1 - y) * width;
      const dstRow = y * width;
      for (let x = 0; x < width; ++x) {
        const px = raw32[srcRow + x];
        out32[dstRow + x] = (px & 0xff00ff00) | ((px & 0xff) << 16) | ((px >>> 16) & 0xff);
      }
    }
    return this.#exportOut.subarray(0, need);
  }

  // The module "gl": `memory()` is the module's memory, once it is instantiated.
  // `wake` is called when the GPU has done what a fence stands for (glFenceSync).
  imports(memory, wake) {
    this.#memory = memory;
    this.#fences = new Fences(this.#gl, wake);
    const commands = this.#commands();
    return new Proxy(commands, {
      get: (target, name) => target[name] ?? ((...args) => this.#unsupported(name, args)),
      has: () => true,
    });
  }

  // ---- The module's memory ----------------------------------------------------------------------

  #scratchBuf = new ArrayBuffer(256);
  #buffer() { return this.#memory().buffer; }
  #view() { return new DataView(this.#buffer()); }
  #bytes(at, length) { return new Uint8Array(this.#buffer(), at >>> 0, length >>> 0); }
  #typed32(Kind, at, count) {
    const p = at >>> 0;
    const buf = this.#buffer();
    if ((p & 3) === 0) return new Kind(buf, p, count);
    const bytes = count * 4;
    if (this.#scratchBuf.byteLength < bytes) this.#scratchBuf = new ArrayBuffer(bytes);
    new Uint8Array(this.#scratchBuf, 0, bytes).set(new Uint8Array(buf, p, bytes));
    return new Kind(this.#scratchBuf, 0, count);
  }
  #f32(at, count) { return this.#typed32(Float32Array, at, count); }
  #i32(at, count) { return this.#typed32(Int32Array, at, count); }
  #u32(at, count) { return this.#typed32(Uint32Array, at, count); }
  #string(at, length = -1) {
    at >>>= 0;
    const bytes = new Uint8Array(this.#buffer());
    let end = at;
    if (length >= 0) end = at + length;
    else while (bytes[end]) ++end;
    return new TextDecoder().decode(bytes.slice(at, end));
  }
  // `text` into `capacity` bytes at `at`, NUL-terminated; its length, written at `lengthAt`.
  #putString(text, capacity, lengthAt, at) {
    at >>>= 0;
    lengthAt >>>= 0;
    const bytes = new TextEncoder().encode(text);
    const length = Math.max(0, Math.min(bytes.length, capacity - 1));
    if (at && capacity > 0) {
      this.#bytes(at, length).set(bytes.subarray(0, length));
      new Uint8Array(this.#buffer())[at + length] = 0;
    }
    if (lengthAt) this.#view().setInt32(lengthAt, length, true);
  }
  #names32(count, at) {
    at >>>= 0;
    const view = this.#view();
    return Array.from({length: count}, (_, i) => view.getUint32(at + 4 * i, true));
  }
  #pixelBytes(width, height, depth, format, type) {
    const gl = this.#gl;
    const comps = {
      [gl.RED]: 1, [gl.RED_INTEGER]: 1, [gl.ALPHA]: 1, [gl.LUMINANCE]: 1, [gl.DEPTH_COMPONENT]: 1,
      [gl.RG]: 2, [gl.RG_INTEGER]: 2, [gl.LUMINANCE_ALPHA]: 2,
      [gl.RGB]: 3, [gl.RGB_INTEGER]: 3,
      [gl.RGBA]: 4, [gl.RGBA_INTEGER]: 4, [gl.DEPTH_STENCIL]: 1,
    }[format] ?? 4;
    const bpe = {
      [gl.UNSIGNED_BYTE]: 1, [gl.BYTE]: 1,
      [gl.UNSIGNED_SHORT]: 2, [gl.SHORT]: 2, [gl.HALF_FLOAT]: 2,
      [gl.UNSIGNED_SHORT_5_6_5]: 2, [gl.UNSIGNED_SHORT_4_4_4_4]: 2, [gl.UNSIGNED_SHORT_5_5_5_1]: 2,
      [gl.UNSIGNED_INT]: 4, [gl.INT]: 4, [gl.FLOAT]: 4,
      [gl.UNSIGNED_INT_2_10_10_10_REV]: 4, [gl.UNSIGNED_INT_10F_11F_11F_REV]: 4,
      [gl.UNSIGNED_INT_5_9_9_9_REV]: 4, [gl.UNSIGNED_INT_24_8]: 4,
    }[type] ?? 4;
    const packed = type === gl.UNSIGNED_SHORT_5_6_5 || type === gl.UNSIGNED_SHORT_4_4_4_4 ||
                   type === gl.UNSIGNED_SHORT_5_5_5_1 || type === gl.UNSIGNED_INT_2_10_10_10_REV ||
                   type === gl.UNSIGNED_INT_10F_11F_11F_REV || type === gl.UNSIGNED_INT_5_9_9_9_REV ||
                   type === gl.UNSIGNED_INT_24_8;
    const row = Math.ceil((Math.max(1, width) * (packed ? bpe : comps * bpe)) / 8) * 8;
    return row * Math.max(1, height) * Math.max(1, depth);
  }
  // An ArrayBufferView of the module's memory at `at` for pixels of `type`, or null for none.
  #pixels(type, at, maxBytes = 0) {
    at >>>= 0;
    if (!at) return null;
    const gl = this.#gl;
    const Kind = {
      [gl.UNSIGNED_BYTE]: Uint8Array, [gl.BYTE]: Int8Array, [gl.UNSIGNED_SHORT]: Uint16Array, [gl.SHORT]: Int16Array,
      [gl.UNSIGNED_INT]: Uint32Array, [gl.INT]: Int32Array, [gl.FLOAT]: Float32Array, [gl.HALF_FLOAT]: Uint16Array,
      [gl.UNSIGNED_SHORT_5_6_5]: Uint16Array, [gl.UNSIGNED_SHORT_4_4_4_4]: Uint16Array,
      [gl.UNSIGNED_SHORT_5_5_5_1]: Uint16Array, [gl.UNSIGNED_INT_2_10_10_10_REV]: Uint32Array,
      [gl.UNSIGNED_INT_10F_11F_11F_REV]: Uint32Array, [gl.UNSIGNED_INT_5_9_9_9_REV]: Uint32Array,
      [gl.UNSIGNED_INT_24_8]: Uint32Array,
    }[type] ?? Uint8Array;
    const buffer = this.#buffer();
    const avail = buffer.byteLength - at;
    const span = maxBytes > 0 ? Math.min(avail, maxBytes) : avail;
    const length = Math.floor(span / Kind.BYTES_PER_ELEMENT);
    if (at % Kind.BYTES_PER_ELEMENT === 0) return new Kind(buffer, at, length);
    return new Kind(buffer.slice(at, at + length * Kind.BYTES_PER_ELEMENT)); // reads only
  }
  // Whether a buffer is bound to `binding` (PIXEL_UNPACK_BUFFER_BINDING, PIXEL_PACK_BUFFER_BINDING).
  #bound(binding) { return !!this.#gl.getParameter(binding); }

  #fail(error) { if (!this.#error) this.#error = error; }
  // Takes WebGL's pending errors into ours, the first of them, so that a query of our own cannot lose it.
  #keepError() {
    let error; // WebGL keeps one of each kind; a lost context's is given once
    while ((error = this.#gl.getError())) this.#fail(error);
  }
  #unsupported(name, args) {
    if (!this.#reported.has(name)) {
      this.#reported.add(name);
      console.warn(`vmia: GL: ${String(name)} is not in WebGL2`);
    }
    this.#fail(GL.INVALID_OPERATION);
    return 0;
  }
  #id(object) { return object ? this.#ids.get(object) ?? 0 : 0; }
  #make(kind, object) {
    if (!object) return 0;
    const name = this.#names[kind].add(object);
    this.#ids.set(object, name);
    return name;
  }
  #gen(kind, create, count, at) {
    at >>>= 0;
    const view = this.#view();
    for (let i = 0; i < count; ++i) view.setUint32(at + 4 * i, this.#make(kind, create()), true);
  }
  #delete(kind, remove, count, at, meta = null) {
    for (const name of this.#names32(count, at)) {
      const object = this.#names[kind].remove(name);
      if (object) { this.#gone.add(object); ++this.#deletions; remove(object); }
      if (meta) meta.delete(name);
    }
  }
  #boundId(pname) { return this.#id(this.#gl.getParameter(pname)); }
  #boundVaoId() {
    const cur = this.#gl.getParameter(this.#gl.VERTEX_ARRAY_BINDING);
    if (!cur || cur === this.#vertexArray()) return 0;
    return this.#id(cur);
  }
  #getVaoMeta(id) {
    let m = this.#vaoMeta.get(id);
    if (!m) { m = {elemBuf: 0, attribs: new Map()}; this.#vaoMeta.set(id, m); }
    return m;
  }
  #recordUniform(loc, kind, value) {
    const p = this.#gl.getParameter(this.#gl.CURRENT_PROGRAM);
    const pid = p ? this.#id(p) : 0;
    const pm = pid ? this.#programMeta.get(pid) : null;
    if (pm) pm.uniforms.set(loc, [kind, value]);
  }
  #serializeState(state) {
    if (!state) return null;
    const gl = this.#gl;
    const objBindings = new Set([
      gl.ARRAY_BUFFER_BINDING, gl.COPY_READ_BUFFER_BINDING, gl.COPY_WRITE_BUFFER_BINDING,
      gl.PIXEL_PACK_BUFFER_BINDING, gl.PIXEL_UNPACK_BUFFER_BINDING, gl.UNIFORM_BUFFER_BINDING,
      gl.TRANSFORM_FEEDBACK_BUFFER_BINDING, gl.DRAW_FRAMEBUFFER_BINDING, gl.READ_FRAMEBUFFER_BINDING,
      gl.RENDERBUFFER_BINDING, gl.VERTEX_ARRAY_BINDING, gl.CURRENT_PROGRAM, gl.TRANSFORM_FEEDBACK_BINDING,
    ]);
    const vals = {};
    for (const [k, v] of Object.entries(state.values)) {
      const nk = Number(k);
      if (objBindings.has(nk)) {
        vals[k] = nk === gl.VERTEX_ARRAY_BINDING && v === this.#vertexArray() ? 0 : this.#id(v);
      } else if (ArrayBuffer.isView(v) || Array.isArray(v)) {
        vals[k] = Array.from(v);
      } else {
        vals[k] = v;
      }
    }
    return {
      active: state.active,
      values: vals,
      units: state.units.map(([t2, t3, tc, ta, s]) => [this.#id(t2), this.#id(t3), this.#id(tc), this.#id(ta), this.#id(s)]),
      uniformBuffers: state.uniformBuffers.map(([b, st, sz]) => [this.#id(b), st, sz]),
    };
  }
  #deserializeState(s) {
    if (!s) return null;
    const gl = this.#gl;
    const kindOf = {
      [gl.ARRAY_BUFFER_BINDING]: 'buffer', [gl.COPY_READ_BUFFER_BINDING]: 'buffer',
      [gl.COPY_WRITE_BUFFER_BINDING]: 'buffer', [gl.PIXEL_PACK_BUFFER_BINDING]: 'buffer',
      [gl.PIXEL_UNPACK_BUFFER_BINDING]: 'buffer', [gl.UNIFORM_BUFFER_BINDING]: 'buffer',
      [gl.TRANSFORM_FEEDBACK_BUFFER_BINDING]: 'buffer',
      [gl.DRAW_FRAMEBUFFER_BINDING]: 'framebuffer', [gl.READ_FRAMEBUFFER_BINDING]: 'framebuffer',
      [gl.RENDERBUFFER_BINDING]: 'renderbuffer', [gl.VERTEX_ARRAY_BINDING]: 'vertexArray',
      [gl.CURRENT_PROGRAM]: 'program', [gl.TRANSFORM_FEEDBACK_BINDING]: 'transformFeedback',
    };
    const values = {};
    for (const [k, v] of Object.entries(s.values || {})) {
      const nk = Number(k);
      values[nk] = kindOf[nk] ? this.#object(kindOf[nk], v) : v;
    }
    return {
      active: s.active ?? gl.TEXTURE0,
      values,
      units: (s.units || []).map(([t2, t3, tc, ta, sm]) => [
        this.#object('texture', t2), this.#object('texture', t3), this.#object('texture', tc),
        this.#object('texture', ta), this.#object('sampler', sm),
      ]),
      uniformBuffers: (s.uniformBuffers || []).map(([b, st, sz]) => [this.#object('buffer', b), st, sz]),
    };
  }

  async prepareSnapshot() {
    const gl = this.#gl;
    if (!gl) return;
    this.#keepError();
    const curCtx = this.#contexts.get(this.#current);
    if (curCtx) curCtx.state = this.#save();

    const blobs = [];
    let blobOff = 0;
    const addBlob = u8 => {
      if (!u8 || !u8.byteLength) return [0, 0];
      const off = blobOff;
      blobs.push(u8);
      blobOff += u8.byteLength;
      return [off, u8.byteLength];
    };

    // Read live buffer contents synchronously via COPY_READ_BUFFER.
    const prevCopyRead = gl.getParameter(gl.COPY_READ_BUFFER_BINDING);
    const buffers = [];
    for (const [id, buf] of this.#names.buffer.entries()) {
      const m = this.#bufMeta.get(id) || {size: 0, usage: gl.STATIC_DRAW};
      let data = null;
      if (m.size > 0) {
        data = new Uint8Array(m.size);
        gl.bindBuffer(gl.COPY_READ_BUFFER, buf);
        try { gl.getBufferSubData(gl.COPY_READ_BUFFER, 0, data); } catch { data = null; }
      }
      const [off, len] = addBlob(data);
      buffers.push([id, m.size, m.usage, off, len]);
    }
    gl.bindBuffer(gl.COPY_READ_BUFFER, prevCopyRead);

    // Read live 2D textures & color renderbuffers via scratch FBO + readPixels.
    if (!this.#exportFb) this.#exportFb = gl.createFramebuffer();
    const prevReadFb = gl.getParameter(gl.READ_FRAMEBUFFER_BINDING);
    const prevPackBuf = gl.getParameter(gl.PIXEL_PACK_BUFFER_BINDING);
    const prevPackAlign = gl.getParameter(gl.PACK_ALIGNMENT);
    const prevPackRow = gl.getParameter(gl.PACK_ROW_LENGTH);
    const prevPackSkipR = gl.getParameter(gl.PACK_SKIP_ROWS);
    const prevPackSkipP = gl.getParameter(gl.PACK_SKIP_PIXELS);
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
    gl.pixelStorei(gl.PACK_ALIGNMENT, 1);
    gl.pixelStorei(gl.PACK_ROW_LENGTH, 0);
    gl.pixelStorei(gl.PACK_SKIP_ROWS, 0);
    gl.pixelStorei(gl.PACK_SKIP_PIXELS, 0);
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, this.#exportFb);

    const textures = [];
    for (const [id, tex] of this.#names.texture.entries()) {
      const m = this.#texMeta.get(id) || {target: gl.TEXTURE_2D, internal: gl.RGBA8, width: 0, height: 0, format: gl.RGBA, type: gl.UNSIGNED_BYTE, params: new Map()};
      let px = null;
      if (m.target === gl.TEXTURE_2D && m.width > 0 && m.height > 0) {
        gl.framebufferTexture2D(gl.READ_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, tex, 0);
        if (gl.checkFramebufferStatus(gl.READ_FRAMEBUFFER) === gl.FRAMEBUFFER_COMPLETE) {
          px = new Uint8Array(m.width * m.height * 4);
          gl.readPixels(0, 0, m.width, m.height, gl.RGBA, gl.UNSIGNED_BYTE, px);
          if (gl.getError() !== gl.NO_ERROR) px = null;
        }
        gl.framebufferTexture2D(gl.READ_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, null, 0);
      }
      const [off, len] = addBlob(px);
      textures.push([id, m.target, m.internal, m.width, m.height, m.format, m.type, [...m.params.entries()], off, len]);
    }

    const renderbuffers = [];
    for (const [id, rb] of this.#names.renderbuffer.entries()) {
      const m = this.#rbMeta.get(id) || {format: gl.RGBA8, width: 0, height: 0, samples: 0};
      let px = null;
      if (m.samples === 0 && m.width > 0 && m.height > 0) {
        gl.framebufferRenderbuffer(gl.READ_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.RENDERBUFFER, rb);
        if (gl.checkFramebufferStatus(gl.READ_FRAMEBUFFER) === gl.FRAMEBUFFER_COMPLETE) {
          px = new Uint8Array(m.width * m.height * 4);
          gl.readPixels(0, 0, m.width, m.height, gl.RGBA, gl.UNSIGNED_BYTE, px);
          if (gl.getError() !== gl.NO_ERROR) px = null;
        }
        gl.framebufferRenderbuffer(gl.READ_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.RENDERBUFFER, null);
      }
      const [off, len] = addBlob(px);
      renderbuffers.push([id, m.format, m.width, m.height, m.samples, off, len]);
    }

    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, prevReadFb);
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, prevPackBuf);
    gl.pixelStorei(gl.PACK_ALIGNMENT, prevPackAlign);
    gl.pixelStorei(gl.PACK_ROW_LENGTH, prevPackRow);
    gl.pixelStorei(gl.PACK_SKIP_ROWS, prevPackSkipR);
    gl.pixelStorei(gl.PACK_SKIP_PIXELS, prevPackSkipP);

    const shaders = [];
    const programs = [];
    for (const [id, obj] of this.#names.program.entries()) {
      if (this.#shaderMeta.has(id)) {
        const s = this.#shaderMeta.get(id);
        shaders.push([id, s.type, s.source, Boolean(s.compiled)]);
      } else if (this.#programMeta.has(id)) {
        const p = this.#programMeta.get(id);
        const rec = this.#programs.get(obj);
        const locNames = rec ? [...rec.byName.entries()] : [];
        programs.push([
          id, [...p.shaders], [...p.attribLocs.entries()], p.tfVaryings,
          Boolean(p.linked), [...p.uboBindings.entries()], locNames, [...p.uniforms.entries()],
        ]);
      }
    }
    const framebuffers = [];
    for (const [id] of this.#names.framebuffer.entries()) {
      const m = this.#fbMeta.get(id);
      framebuffers.push([id, m ? [...m.entries()] : []]);
    }
    const vaos = [];
    for (const [id] of this.#names.vertexArray.entries()) {
      const m = this.#vaoMeta.get(id);
      vaos.push([id, m ? m.elemBuf : 0, m ? [...m.attribs.entries()] : []]);
    }
    const samplers = [];
    for (const [id] of this.#names.sampler.entries()) {
      const m = this.#samplerMeta.get(id);
      samplers.push([id, m ? [...m.entries()] : []]);
    }
    const contexts = [];
    for (const [id, c] of this.#contexts) {
      contexts.push([id, this.#serializeState(c.state)]);
    }

    const meta = {
      nextContext: this.#nextContext,
      current: this.#current,
      contexts,
      exported: [...this.#exported.entries()],
      buffers, textures, renderbuffers, framebuffers, vaos, samplers, shaders, programs,
    };
    const metaBytes = new TextEncoder().encode(JSON.stringify(meta));
    const total = 12 + metaBytes.byteLength + blobOff;
    const out = new Uint8Array(total);
    const dv = new DataView(out.buffer);
    dv.setUint32(0, 0x324C4757, true); // 'WGL2'
    dv.setUint32(4, 1, true);
    dv.setUint32(8, metaBytes.byteLength, true);
    out.set(metaBytes, 12);
    let pos = 12 + metaBytes.byteLength;
    for (const b of blobs) {
      out.set(b, pos);
      pos += b.byteLength;
    }
    this.#pendingSnapshot = out;
  }

  restoreSnapshot(bytes) {
    const gl = this.#gl;
    if (!gl || !bytes || bytes.byteLength < 12) return false;
    const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    if (dv.getUint32(0, true) !== 0x324C4757 || dv.getUint32(4, true) !== 1) return false;
    const metaLen = dv.getUint32(8, true);
    if (12 + metaLen > bytes.byteLength) return false;
    const meta = JSON.parse(new TextDecoder().decode(bytes.subarray(12, 12 + metaLen)));
    const blobBase = 12 + metaLen;
    const sliceBlob = (off, len) => (len > 0 && blobBase + off + len <= bytes.byteLength)
      ? bytes.subarray(blobBase + off, blobBase + off + len) : null;

    // Tear down previous WebGL2 objects cleanly.
    for (const [, b] of this.#names.buffer.entries()) gl.deleteBuffer(b);
    for (const [, t] of this.#names.texture.entries()) gl.deleteTexture(t);
    for (const [, r] of this.#names.renderbuffer.entries()) gl.deleteRenderbuffer(r);
    for (const [, f] of this.#names.framebuffer.entries()) gl.deleteFramebuffer(f);
    for (const [, v] of this.#names.vertexArray.entries()) gl.deleteVertexArray(v);
    for (const [, s] of this.#names.sampler.entries()) gl.deleteSampler(s);
    for (const [id, p] of this.#names.program.entries()) {
      if (this.#shaderMeta.has(id)) gl.deleteShader(p);
      else gl.deleteProgram(p);
    }
    for (const [, c] of this.#contexts) gl.deleteVertexArray(c.vertexArray);
    for (const n of Object.values(this.#names)) n.clear();
    this.#contexts.clear();
    this.#exported.clear();
    this.#shaderMeta.clear();
    this.#programMeta.clear();
    this.#bufMeta.clear();
    this.#texMeta.clear();
    this.#rbMeta.clear();
    this.#fbMeta.clear();
    this.#vaoMeta.clear();
    this.#samplerMeta.clear();

    const put = (kind, id, obj) => {
      if (!obj) return null;
      this.#names[kind].set(id, obj);
      this.#ids.set(obj, id);
      return obj;
    };

    // 1. Buffers
    for (const [id, size, usage, off, len] of meta.buffers || []) {
      const b = put('buffer', id, gl.createBuffer());
      this.#bufMeta.set(id, {size, usage});
      if (b && size > 0) {
        gl.bindBuffer(gl.COPY_WRITE_BUFFER, b);
        const data = sliceBlob(off, len);
        if (data) gl.bufferData(gl.COPY_WRITE_BUFFER, data, usage || gl.STATIC_DRAW);
        else gl.bufferData(gl.COPY_WRITE_BUFFER, size, usage || gl.STATIC_DRAW);
      }
    }
    gl.bindBuffer(gl.COPY_WRITE_BUFFER, null);

    // 2. Textures
    gl.bindBuffer(gl.PIXEL_UNPACK_BUFFER, null);
    gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
    for (const [id, target, internal, w, h, format, type, params, off, len] of meta.textures || []) {
      const t = put('texture', id, gl.createTexture());
      const pm = new Map(params || []);
      this.#texMeta.set(id, {target, internal, width: w, height: h, format, type, params: pm});
      if (t) {
        const tgt = target || gl.TEXTURE_2D;
        gl.bindTexture(tgt, t);
        for (const [pname, [isFloat, val]] of pm) {
          if (isFloat) gl.texParameterf(tgt, pname, val);
          else gl.texParameteri(tgt, pname, val);
        }
        if (tgt === gl.TEXTURE_2D && w > 0 && h > 0) {
          const px = sliceBlob(off, len);
          if (px) gl.texImage2D(gl.TEXTURE_2D, 0, internal || gl.RGBA8, w, h, 0, gl.RGBA, gl.UNSIGNED_BYTE, px);
          else gl.texImage2D(gl.TEXTURE_2D, 0, internal || gl.RGBA8, w, h, 0, format || gl.RGBA, type || gl.UNSIGNED_BYTE, null);
        }
      }
    }

    // 3. Renderbuffers
    if (!this.#exportFb) this.#exportFb = gl.createFramebuffer();
    for (const [id, format, w, h, samples, off, len] of meta.renderbuffers || []) {
      const rb = put('renderbuffer', id, gl.createRenderbuffer());
      this.#rbMeta.set(id, {format, width: w, height: h, samples});
      if (rb && w > 0 && h > 0) {
        gl.bindRenderbuffer(gl.RENDERBUFFER, rb);
        if (samples) gl.renderbufferStorageMultisample(gl.RENDERBUFFER, samples, format || gl.RGBA8, w, h);
        else gl.renderbufferStorage(gl.RENDERBUFFER, format || gl.RGBA8, w, h);
        const px = sliceBlob(off, len);
        if (px && !samples) {
          const tmpTex = gl.createTexture();
          gl.bindTexture(gl.TEXTURE_2D, tmpTex);
          gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, w, h, 0, gl.RGBA, gl.UNSIGNED_BYTE, px);
          const srcFb = gl.createFramebuffer();
          gl.bindFramebuffer(gl.READ_FRAMEBUFFER, srcFb);
          gl.framebufferTexture2D(gl.READ_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, tmpTex, 0);
          gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, this.#exportFb);
          gl.framebufferRenderbuffer(gl.DRAW_FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.RENDERBUFFER, rb);
          gl.disable(gl.SCISSOR_TEST);
          gl.blitFramebuffer(0, 0, w, h, 0, 0, w, h, gl.COLOR_BUFFER_BIT, gl.NEAREST);
          gl.bindFramebuffer(gl.READ_FRAMEBUFFER, null);
          gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, null);
          gl.deleteFramebuffer(srcFb);
          gl.deleteTexture(tmpTex);
        }
      }
    }
    gl.bindRenderbuffer(gl.RENDERBUFFER, null);

    // 4. Framebuffers
    for (const [id, atts] of meta.framebuffers || []) {
      const fb = put('framebuffer', id, gl.createFramebuffer());
      const fm = new Map(atts || []);
      this.#fbMeta.set(id, fm);
      if (fb) {
        gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, fb);
        for (const [att, info] of fm) {
          if (info.kind === 'rb') gl.framebufferRenderbuffer(gl.DRAW_FRAMEBUFFER, att, gl.RENDERBUFFER, this.#object('renderbuffer', info.id));
          else if (info.kind === 'tex') gl.framebufferTexture2D(gl.DRAW_FRAMEBUFFER, att, info.target || gl.TEXTURE_2D, this.#object('texture', info.id), info.level || 0);
          else if (info.kind === 'layer') gl.framebufferTextureLayer(gl.DRAW_FRAMEBUFFER, att, this.#object('texture', info.id), info.level || 0, info.layer || 0);
        }
      }
    }
    gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, null);

    // 5. Samplers
    for (const [id, params] of meta.samplers || []) {
      const s = put('sampler', id, gl.createSampler());
      const sm = new Map(params || []);
      this.#samplerMeta.set(id, sm);
      if (s) {
        for (const [pname, [isFloat, val]] of sm) {
          if (isFloat) gl.samplerParameterf(s, pname, val);
          else gl.samplerParameteri(s, pname, val);
        }
      }
    }

    // 6. Shaders & Programs
    for (const [id, type, source, compiled] of meta.shaders || []) {
      const s = put('program', id, gl.createShader(type));
      this.#shaderMeta.set(id, {type, source: source || '', compiled: Boolean(compiled)});
      if (s) {
        if (source) gl.shaderSource(s, source);
        if (compiled) gl.compileShader(s);
      }
    }
    for (const [id, shIds, attribLocs, tfVaryings, linked, uboBindings, locNames, uniforms] of meta.programs || []) {
      const p = put('program', id, gl.createProgram());
      const pm = {
        shaders: new Set(shIds || []),
        attribLocs: new Map(attribLocs || []),
        tfVaryings: tfVaryings || null,
        linked: Boolean(linked),
        uboBindings: new Map(uboBindings || []),
        uniforms: new Map(uniforms || []),
      };
      this.#programMeta.set(id, pm);
      if (p) {
        for (const sid of pm.shaders) {
          const sh = this.#object('program', sid);
          if (sh) gl.attachShader(p, sh);
        }
        for (const [name, idx] of pm.attribLocs) gl.bindAttribLocation(p, idx, name);
        if (pm.tfVaryings) gl.transformFeedbackVaryings(p, pm.tfVaryings[0], pm.tfVaryings[1]);
        if (pm.linked) {
          gl.linkProgram(p);
          const rec = {locations: [], byName: new Map()};
          for (const [name, num] of locNames || []) {
            const loc = gl.getUniformLocation(p, name);
            if (loc && num >= 0) {
              while (rec.locations.length <= num) rec.locations.push(null);
              rec.locations[num] = loc;
              rec.byName.set(name, num);
            }
          }
          this.#programs.set(p, rec);
          for (const [idx, binding] of pm.uboBindings) gl.uniformBlockBinding(p, idx, binding);
          gl.useProgram(p);
          for (const [locNum, [kind, val]] of pm.uniforms) {
            const uloc = rec.locations[locNum];
            if (!uloc) continue;
            if (kind === '1i') gl.uniform1i(uloc, val);
            else if (kind === '1iv') gl.uniform1iv(uloc, new Int32Array(val));
            else if (kind === '1f') gl.uniform1f(uloc, val);
            else if (kind === '2f') gl.uniform2f(uloc, val[0], val[1]);
            else if (kind === '3f') gl.uniform3f(uloc, val[0], val[1], val[2]);
            else if (kind === '4f') gl.uniform4f(uloc, val[0], val[1], val[2], val[3]);
            else if (kind === '4uiv') gl.uniform4uiv(uloc, new Uint32Array(val));
            else if (kind === 'm3') gl.uniformMatrix3fv(uloc, val[0], new Float32Array(val[1]));
            else if (kind === 'm4') gl.uniformMatrix4fv(uloc, val[0], new Float32Array(val[1]));
          }
        }
      }
    }
    gl.useProgram(null);

    // 7. VAOs
    for (const [id, elemBuf, attribs] of meta.vaos || []) {
      const v = put('vertexArray', id, gl.createVertexArray());
      const vm = {elemBuf: elemBuf || 0, attribs: new Map(attribs || [])};
      this.#vaoMeta.set(id, vm);
      if (v) {
        gl.bindVertexArray(v);
        if (vm.elemBuf) gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, this.#object('buffer', vm.elemBuf));
        for (const [idx, a] of vm.attribs) {
          if (a.bufId) {
            gl.bindBuffer(gl.ARRAY_BUFFER, this.#object('buffer', a.bufId));
            if (a.isInt) gl.vertexAttribIPointer(idx, a.size, a.type, a.stride, a.offset);
            else gl.vertexAttribPointer(idx, a.size, a.type, Boolean(a.normalized), a.stride, a.offset);
          }
          if (a.divisor) gl.vertexAttribDivisor(idx, a.divisor);
          if (a.enabled) gl.enableVertexAttribArray(idx);
        }
      }
    }
    gl.bindVertexArray(null);

    for (const n of Object.values(this.#names)) n.rebuildFree();

    // 8. Contexts & exported renderbuffers
    this.#nextContext = meta.nextContext || 1;
    for (const [id, st] of meta.contexts || []) {
      this.#contexts.set(id, {state: this.#deserializeState(st), vertexArray: gl.createVertexArray()});
    }
    for (const [resId, what] of meta.exported || [])
      this.#exported.set(resId, Array.isArray(what) ? what : ['renderbuffer', what]);
    this.#current = meta.current || 0;
    const cur = this.#contexts.get(this.#current);
    if (cur) {
      const state = cur.state ? this.#living(cur.state) : {...this.#pristine, values: {...this.#pristine.values, [gl.VERTEX_ARRAY_BINDING]: null}};
      this.#restore(state, cur.vertexArray);
    }
    gl.getError();
    return true;
  }
  #object(kind, name) { return this.#names[kind].get(name); }
  // A program's uniform location by the number the module was given for it.
  #location(location) {
    const program = this.#gl.getParameter(this.#gl.CURRENT_PROGRAM);
    return program ? this.#programs.get(program)?.locations[location] ?? null : null;
  }

  // ---- Contexts ---------------------------------------------------------------------------------

  // The state a context keeps: what it binds, enables and sets. Objects stay WebGL's.
  #save() {
    const gl = this.#gl, get = name => gl.getParameter(name); // each answered by gl_state.mjs
    const state = {
      values: {}, units: [], uniformBuffers: [], deletions: this.#deletions,
      active: get(gl.ACTIVE_TEXTURE),
    };
    for (const name of SAVED_VALUES(gl)) state.values[name] = get(name);
    if (this.#ext.EXT_depth_clamp) state.values[GL.DEPTH_CLAMP] = get(GL.DEPTH_CLAMP);
    const units = Math.min(get(gl.MAX_COMBINED_TEXTURE_IMAGE_UNITS), 32);
    for (let unit = 0; unit < units; ++unit) {
      gl.activeTexture(gl.TEXTURE0 + unit);
      state.units.push([get(gl.TEXTURE_BINDING_2D), get(gl.TEXTURE_BINDING_3D), get(gl.TEXTURE_BINDING_CUBE_MAP),
                        get(gl.TEXTURE_BINDING_2D_ARRAY), get(gl.SAMPLER_BINDING)]);
    }
    gl.activeTexture(state.active);
    const bindings = get(gl.MAX_UNIFORM_BUFFER_BINDINGS);
    for (let i = 0; i < bindings; ++i) {
      state.uniformBuffers.push([gl.getIndexedParameter(gl.UNIFORM_BUFFER_BINDING, i),
                                 gl.getIndexedParameter(gl.UNIFORM_BUFFER_START, i),
                                 gl.getIndexedParameter(gl.UNIFORM_BUFFER_SIZE, i)]);
    }
    return state;
  }

  // Makes `state` WebGL's. Only what differs from `now`, the state it is in, is sent, where that is
  // given: two contexts taking turns within a frame share most of it, and all of it is some 300 commands.
  #restore(state, vertexArray, now = null) {
    const gl = this.#gl, v = state.values, was = now?.values;
    const same = (a, b) => a === b || (a?.length !== undefined && a.length === b?.length && a.every((x, i) => x === b[i]));
    const set = (command, ...names) => {
      if (!was || names.some(name => !same(v[name], was[name]))) command(...names.map(name => v[name]));
    };
    const caps = this.#ext.EXT_depth_clamp ? [...SAVED_CAPS(gl), GL.DEPTH_CLAMP] : SAVED_CAPS(gl);
    for (const cap of caps) set(on => (on ? gl.enable(cap) : gl.disable(cap)), cap);
    set(color => gl.blendColor(...color), gl.BLEND_COLOR);
    set((rgb, alpha) => gl.blendEquationSeparate(rgb, alpha), gl.BLEND_EQUATION_RGB, gl.BLEND_EQUATION_ALPHA);
    set((...factors) => gl.blendFuncSeparate(...factors), gl.BLEND_SRC_RGB, gl.BLEND_DST_RGB, gl.BLEND_SRC_ALPHA, gl.BLEND_DST_ALPHA);
    set(color => gl.clearColor(...color), gl.COLOR_CLEAR_VALUE);
    set(mask => gl.colorMask(...mask), gl.COLOR_WRITEMASK);
    set(mode => gl.cullFace(mode), gl.CULL_FACE_MODE);
    set(depth => gl.clearDepth(depth), gl.DEPTH_CLEAR_VALUE);
    set(func => gl.depthFunc(func), gl.DEPTH_FUNC);
    set(range => gl.depthRange(...range), gl.DEPTH_RANGE);
    set(flag => gl.depthMask(flag), gl.DEPTH_WRITEMASK);
    set(mode => gl.frontFace(mode), gl.FRONT_FACE);
    set(width => gl.lineWidth(width), gl.LINE_WIDTH);
    set((factor, units) => gl.polygonOffset(factor, units), gl.POLYGON_OFFSET_FACTOR, gl.POLYGON_OFFSET_UNITS);
    set((value, invert) => gl.sampleCoverage(value, invert), gl.SAMPLE_COVERAGE_VALUE, gl.SAMPLE_COVERAGE_INVERT);
    set(box => gl.scissor(...box), gl.SCISSOR_BOX);
    set(box => gl.viewport(...box), gl.VIEWPORT);
    set((...func) => gl.stencilFuncSeparate(gl.FRONT, ...func), gl.STENCIL_FUNC, gl.STENCIL_REF, gl.STENCIL_VALUE_MASK);
    set((...func) => gl.stencilFuncSeparate(gl.BACK, ...func), gl.STENCIL_BACK_FUNC, gl.STENCIL_BACK_REF, gl.STENCIL_BACK_VALUE_MASK);
    set((...ops) => gl.stencilOpSeparate(gl.FRONT, ...ops), gl.STENCIL_FAIL, gl.STENCIL_PASS_DEPTH_FAIL, gl.STENCIL_PASS_DEPTH_PASS);
    set((...ops) => gl.stencilOpSeparate(gl.BACK, ...ops), gl.STENCIL_BACK_FAIL, gl.STENCIL_BACK_PASS_DEPTH_FAIL, gl.STENCIL_BACK_PASS_DEPTH_PASS);
    set(mask => gl.stencilMaskSeparate(gl.FRONT, mask), gl.STENCIL_WRITEMASK);
    set(mask => gl.stencilMaskSeparate(gl.BACK, mask), gl.STENCIL_BACK_WRITEMASK);
    set(value => gl.clearStencil(value), gl.STENCIL_CLEAR_VALUE);
    for (const name of SAVED_PIXEL_STORE(gl)) set(value => gl.pixelStorei(name, value), name);
    for (const [target, name] of [[gl.ARRAY_BUFFER, gl.ARRAY_BUFFER_BINDING], [gl.COPY_READ_BUFFER, gl.COPY_READ_BUFFER_BINDING],
                                  [gl.COPY_WRITE_BUFFER, gl.COPY_WRITE_BUFFER_BINDING],
                                  [gl.PIXEL_PACK_BUFFER, gl.PIXEL_PACK_BUFFER_BINDING],
                                  [gl.PIXEL_UNPACK_BUFFER, gl.PIXEL_UNPACK_BUFFER_BINDING]])
      set(buffer => gl.bindBuffer(target, buffer), name);
    set(object => gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, object), gl.DRAW_FRAMEBUFFER_BINDING);
    set(object => gl.bindFramebuffer(gl.READ_FRAMEBUFFER, object), gl.READ_FRAMEBUFFER_BINDING);
    set(object => gl.bindRenderbuffer(gl.RENDERBUFFER, object), gl.RENDERBUFFER_BINDING);
    const array = v[gl.VERTEX_ARRAY_BINDING] ?? vertexArray;
    if (!was || array !== was[gl.VERTEX_ARRAY_BINDING]) gl.bindVertexArray(array);
    set(program => gl.useProgram(program), gl.CURRENT_PROGRAM);
    set((feedback, buffer) => {
      gl.bindTransformFeedback(gl.TRANSFORM_FEEDBACK, feedback);
      gl.bindBuffer(gl.TRANSFORM_FEEDBACK_BUFFER, buffer);
    }, gl.TRANSFORM_FEEDBACK_BINDING, gl.TRANSFORM_FEEDBACK_BUFFER_BINDING);
    let general = was?.[gl.UNIFORM_BUFFER_BINDING]; // each indexed binding is the general one too
    state.uniformBuffers.forEach((binding, i) => {
      if (now && same(binding, now.uniformBuffers[i])) return;
      const [buffer, start, size] = binding;
      if (buffer && size) gl.bindBufferRange(gl.UNIFORM_BUFFER, i, buffer, start, size);
      else gl.bindBufferBase(gl.UNIFORM_BUFFER, i, buffer);
      general = buffer;
    });
    if (!was || general !== v[gl.UNIFORM_BUFFER_BINDING]) gl.bindBuffer(gl.UNIFORM_BUFFER, v[gl.UNIFORM_BUFFER_BINDING]);
    let active = now?.active;
    const targets = [gl.TEXTURE_2D, gl.TEXTURE_3D, gl.TEXTURE_CUBE_MAP, gl.TEXTURE_2D_ARRAY];
    state.units.forEach((bindings, unit) => {
      const other = now?.units[unit];
      targets.forEach((target, i) => {
        if (other && bindings[i] === other[i]) return;
        if (active !== gl.TEXTURE0 + unit) gl.activeTexture(active = gl.TEXTURE0 + unit);
        gl.bindTexture(target, bindings[i]);
      });
      if (!other || bindings[4] !== other[4]) gl.bindSampler(unit, bindings[4]);
    });
    if (active !== state.active) gl.activeTexture(state.active);
  }

  // Runs `work` with WebGL in a new context's state, then puts back the state there was. 0, or -EIO
  // when WebGL refused a command of it, or what `work` returns when that is an error.
  #apart(work) {
    const gl = this.#gl;
    this.#keepError();
    const was = this.#save();
    this.#restore(this.#pristine, null, was);
    let result;
    try { result = work() ?? 0; } catch (error) { console.warn(String(error)); result = -5; }
    if (gl.getError() !== gl.NO_ERROR) result ||= -5; // -EIO
    this.#restore(was, null, this.#save());
    return result;
  }

  // The texture bound to `target`.
  #textureAt(target) {
    const gl = this.#gl;
    return gl.getParameter({[gl.TEXTURE_2D]: gl.TEXTURE_BINDING_2D, [gl.TEXTURE_3D]: gl.TEXTURE_BINDING_3D,
                            [gl.TEXTURE_2D_ARRAY]: gl.TEXTURE_BINDING_2D_ARRAY}[target] ?? gl.TEXTURE_BINDING_CUBE_MAP);
  }

  // Compressed blocks WebGL was given, for textureContents: it does not give them back.
  #keepBlocks(target, level, x, y, z, width, height, depth, size, at) {
    const gl = this.#gl, face = target - gl.TEXTURE_CUBE_MAP_POSITIVE_X, cube = face >= 0 && face < 6;
    this.#contents.compressed(this.#textureAt(target), level, x, y, cube ? face : z, width, height, depth,
                              this.#bound(gl.PIXEL_UNPACK_BUFFER_BINDING) ? null : this.#bytes(at, size));
  }

  // `state`, a context's from before, without the objects deleted since. GL keeps one alive for the contexts
  // that have it bound; WebGL, whose one context had it unbound by then, refuses to bind it again.
  #living(state) {
    if (state.deletions === this.#deletions) return state;
    const alive = object => this.#gone.has(object) ? null : object;
    for (const name in state.values) state.values[name] = alive(state.values[name]);
    for (const bindings of state.units) bindings.forEach((object, i) => { bindings[i] = alive(object); });
    for (const binding of state.uniformBuffers) binding[0] = alive(binding[0]);
    return state;
  }

  #contextCreate() {
    if (!this.#gl) return 0;
    const id = this.#nextContext++;
    // Each GL context has a vertex array of its own where it binds 0; WebGL2 has one for all.
    this.#contexts.set(id, {state: null, vertexArray: this.#gl.createVertexArray()});
    return id;
  }

  #contextDestroy(id) {
    const context = this.#contexts.get(id);
    if (!context) return;
    if (this.#current === id) this.#makeCurrent(0);
    this.#gl.deleteVertexArray(context.vertexArray);
    this.#contexts.delete(id);
  }

  #makeCurrent(id) {
    if (id === this.#current) return 0;
    if (id && !this.#contexts.has(id)) return -22; // -EINVAL
    const leaving = this.#contexts.get(this.#current);
    if (leaving) leaving.state = this.#save();
    this.#current = id;
    const entering = this.#contexts.get(id);
    if (entering) {
      // A new context starts from GL's defaults, with its own vertex array bound.
      const state = entering.state ? this.#living(entering.state) : {...this.#pristine, values: {...this.#pristine.values, [this.#gl.VERTEX_ARRAY_BINDING]: null}};
      this.#restore(state, entering.vertexArray, leaving?.state);
    }
    return 0;
  }

  #vertexArray() { return this.#contexts.get(this.#current)?.vertexArray ?? null; }

  // ---- Queries of GL's ---------------------------------------------------------------------------

  #glString(name, index) {
    const gl = this.#gl;
    if (!gl) return null;
    if (name === GL.EXTENSIONS) return index >= 0 ? this.#extensions[index] ?? null : this.#extensions.join(' ');
    if (index >= 0) return null;
    switch (name) {
    // What it is: virglrenderer writes the shaders and lays out BGRA by it.
    case GL.VERSION: return `OpenGL ES 3.0 (${gl.getParameter(gl.VERSION)})`;
    case GL.SHADING_LANGUAGE_VERSION: return 'OpenGL ES GLSL ES 3.00';
    case GL.VENDOR: return gl.getParameter(gl.VENDOR);
    case GL.RENDERER: return `vmia WebGL2 (${gl.getParameter(gl.RENDERER)})`;
    }
    return null;
  }

  // GL's glGet* of `name`: a list of numbers (objects as their names).
  #parameter(name) {
    const gl = this.#gl;
    switch (name) {
    case GL.NUM_EXTENSIONS: return [this.#extensions.length];
    case GL.MAJOR_VERSION: return [3];
    case GL.MINOR_VERSION: return [0];
    case GL.CONTEXT_FLAGS: return [0];
    case GL.MAX_DUAL_SOURCE_DRAW_BUFFERS: return [0];
    }
    const tracked = gl.isTracked(name); // then it raises no error, and nothing waits for WebGL
    if (!tracked) this.#keepError(); // an error of an earlier command is still GL's to give
    const value = gl.getParameter(name);
    if (!tracked && gl.getError() !== gl.NO_ERROR) return this.#fail(GL.INVALID_ENUM), [0];
    return numbers(value, object => object === this.#vertexArray() ? 0 : this.#id(object));
  }
  #putNumbers(numbers, at, set) {
    at >>>= 0;
    const view = this.#view();
    numbers.forEach((value, i) => set(view, at + i * (set === setInt64 ? 8 : 4), value));
  }

  // ---- The commands -----------------------------------------------------------------------------

  #commands() {
    const gl = this.#gl;
    const N = this.#names;
    const object = (kind, name) => N[kind].get(name);
    const ext = this.#ext;
    const draw = indices => indices; // an offset into the bound element array buffer
    const bufferData = (target, size, at, usage) => {
      if (at) gl.bufferData(target, this.#bytes(at, size), usage);
      else gl.bufferData(target, size, usage);
      const bp = {
        [gl.ARRAY_BUFFER]: gl.ARRAY_BUFFER_BINDING, [gl.ELEMENT_ARRAY_BUFFER]: gl.ELEMENT_ARRAY_BUFFER_BINDING,
        [gl.UNIFORM_BUFFER]: gl.UNIFORM_BUFFER_BINDING, [gl.COPY_READ_BUFFER]: gl.COPY_READ_BUFFER_BINDING,
        [gl.COPY_WRITE_BUFFER]: gl.COPY_WRITE_BUFFER_BINDING, [gl.PIXEL_PACK_BUFFER]: gl.PIXEL_PACK_BUFFER_BINDING,
        [gl.PIXEL_UNPACK_BUFFER]: gl.PIXEL_UNPACK_BUFFER_BINDING, [gl.TRANSFORM_FEEDBACK_BUFFER]: gl.TRANSFORM_FEEDBACK_BUFFER_BINDING,
      }[target];
      const id = bp ? this.#boundId(bp) : 0;
      if (id) this.#bufMeta.set(id, {size, usage});
    };
    const readPixels = (x, y, width, height, format, type, size, at) => this.#bound(gl.PIXEL_PACK_BUFFER_BINDING)
      ? gl.readPixels(x, y, width, height, format, type, at >>> 0)
      : gl.readPixels(x, y, width, height, format, type, this.#pixels(type, at, size || this.#pixelBytes(width, height, 1, format, type)));
    return {
      vmia_context_create: () => this.#contextCreate(),
      vmia_context_destroy: id => this.#contextDestroy(id),
      vmia_make_current: id => this.#makeCurrent(id),
      vmia_gpu_async_pending: () => 0,
      vmia_gpu_fences_done: () => this.#fences.finished,
      vmia_gpu_export_rb: (rbId, resId) => { this.#exported.set(resId, ['renderbuffer', rbId]); },
      vmia_gpu_export_texture: (texture, resId) => {
        if (texture) this.#exported.set(resId, ['texture', texture]);
        else this.#exported.delete(resId);
      },
      vmia_gpu_snapshot_supported: () => (this.#gl ? 1 : 0),
      vmia_gpu_snapshot_save_size: () => (this.#pendingSnapshot ? this.#pendingSnapshot.byteLength : 0),
      vmia_gpu_snapshot_save_copy: (dstPtr, cap) => {
        const snap = this.#pendingSnapshot;
        this.#pendingSnapshot = null;
        if (!snap || snap.byteLength > (cap >>> 0)) return -1;
        this.#bytes(dstPtr, snap.byteLength).set(snap);
        return snap.byteLength;
      },
      vmia_gpu_snapshot_restore: (srcPtr, len) => {
        try {
          const copy = new Uint8Array(this.#bytes(srcPtr, len >>> 0));
          return this.restoreSnapshot(copy) ? 0 : -1;
        } catch (e) {
          console.error('vmia: WebGL2Gl restoreSnapshot failed:', e);
          return -1;
        }
      },
      glRenderbufferStorage: (target, format, width, height) => {
        gl.renderbufferStorage(target, format, width, height);
        const id = this.#boundId(gl.RENDERBUFFER_BINDING);
        if (id) this.#rbMeta.set(id, {format, width, height, samples: 0});
      },
      glDetachShader: (program, shader) => {
        gl.detachShader(object('program', program), object('program', shader));
        this.#programMeta.get(program)?.shaders.delete(shader);
      },
      glUniform1f: (loc, v0) => { gl.uniform1f(this.#location(loc), v0); this.#recordUniform(loc, '1f', v0); },
      glUniform2f: (loc, v0, v1) => { gl.uniform2f(this.#location(loc), v0, v1); this.#recordUniform(loc, '2f', [v0, v1]); },
      glUniform3f: (loc, v0, v1, v2) => { gl.uniform3f(this.#location(loc), v0, v1, v2); this.#recordUniform(loc, '3f', [v0, v1, v2]); },
      glUniformMatrix4fv: (loc, count, transpose, at) => {
        const vals = this.#f32(at, count * 16);
        gl.uniformMatrix4fv(this.#location(loc), Boolean(transpose), vals);
        this.#recordUniform(loc, 'm4', [Boolean(transpose), Array.from(vals)]);
      },
      glUniformMatrix3fv: (loc, count, transpose, at) => {
        const vals = this.#f32(at, count * 9);
        gl.uniformMatrix3fv(this.#location(loc), Boolean(transpose), vals);
        this.#recordUniform(loc, 'm3', [Boolean(transpose), Array.from(vals)]);
      },
      vmia_string: (name, index, at, capacity) => {
        const text = this.#glString(name, index);
        if (text === null) return -1;
        const bytes = new TextEncoder().encode(text);
        if (at && capacity >= bytes.length) this.#bytes(at, bytes.length).set(bytes);
        return bytes.length;
      },

      glGetError: () => {
        const error = this.#error || gl.getError();
        this.#error = 0;
        return error;
      },
      glFlush: () => gl.flush(),
      glFinish: () => gl.finish(),
      glDebugMessageCallback: () => {},
      glDebugMessageInsert: () => {},
      glDebugMessageInsertKHR: () => {},

      // State.
      glEnable: cap => GL.IGNORED_CAPS.has(cap) || gl.enable(cap),
      glDisable: cap => GL.IGNORED_CAPS.has(cap) || gl.disable(cap),
      glEnableIndexedEXT: (cap, index) => ext.OES_draw_buffers_indexed ? ext.OES_draw_buffers_indexed.enableiOES(cap, index) : this.#unsupported('glEnableIndexedEXT'),
      glDisableIndexedEXT: (cap, index) => ext.OES_draw_buffers_indexed ? ext.OES_draw_buffers_indexed.disableiOES(cap, index) : this.#unsupported('glDisableIndexedEXT'),
      glActiveTexture: unit => gl.activeTexture(unit),
      glBlendColor: (r, g, b, a) => gl.blendColor(r, g, b, a),
      glBlendEquation: mode => gl.blendEquation(mode),
      glBlendEquationSeparate: (rgb, alpha) => gl.blendEquationSeparate(rgb, alpha),
      glBlendFuncSeparate: (sr, dr, sa, da) => gl.blendFuncSeparate(sr, dr, sa, da),
      glBlendEquationSeparateiARB: (buffer, rgb, alpha) => ext.OES_draw_buffers_indexed ? ext.OES_draw_buffers_indexed.blendEquationSeparateiOES(buffer, rgb, alpha) : this.#unsupported('glBlendEquationSeparateiARB'),
      glBlendFuncSeparateiARB: (buffer, sr, dr, sa, da) => ext.OES_draw_buffers_indexed ? ext.OES_draw_buffers_indexed.blendFuncSeparateiOES(buffer, sr, dr, sa, da) : this.#unsupported('glBlendFuncSeparateiARB'),
      glColorMask: (r, g, b, a) => gl.colorMask(!!r, !!g, !!b, !!a),
      glColorMaskIndexedEXT: (index, r, g, b, a) => ext.OES_draw_buffers_indexed ? ext.OES_draw_buffers_indexed.colorMaskiOES(index, !!r, !!g, !!b, !!a) : this.#unsupported('glColorMaskIndexedEXT'),
      glClearColor: (r, g, b, a) => gl.clearColor(r, g, b, a),
      glClearDepth: depth => gl.clearDepth(depth),
      glClearDepthf: depth => gl.clearDepth(depth),
      glClearStencil: s => gl.clearStencil(s),
      glClipControl: (origin, depth) => ext.EXT_clip_control ? ext.EXT_clip_control.clipControlEXT(origin, depth) : this.#unsupported('glClipControl'),
      glCullFace: mode => gl.cullFace(mode),
      glDepthFunc: func => gl.depthFunc(func),
      glDepthMask: flag => gl.depthMask(!!flag),
      glDepthRange: (near, far) => gl.depthRange(near, far),
      glDepthRangefOES: (near, far) => gl.depthRange(near, far),
      glFrontFace: mode => gl.frontFace(mode),
      glLineWidth: width => gl.lineWidth(width),
      glPixelStorei: (name, value) => gl.pixelStorei(name, value),
      glPolygonOffset: (factor, units) => gl.polygonOffset(factor, units),
      glPolygonOffsetClampEXT: (factor, units, clamp) => ext.EXT_polygon_offset_clamp ? ext.EXT_polygon_offset_clamp.polygonOffsetClampEXT(factor, units, clamp) : gl.polygonOffset(factor, units),
      glScissor: (x, y, width, height) => gl.scissor(x, y, width, height),
      glStencilFunc: (func, ref, mask) => gl.stencilFunc(func, ref, mask),
      glStencilFuncSeparate: (face, func, ref, mask) => gl.stencilFuncSeparate(face, func, ref, mask),
      glStencilMask: mask => gl.stencilMask(mask),
      glStencilMaskSeparate: (face, mask) => gl.stencilMaskSeparate(face, mask),
      glStencilOp: (fail, zfail, zpass) => gl.stencilOp(fail, zfail, zpass),
      glStencilOpSeparate: (face, fail, zfail, zpass) => gl.stencilOpSeparate(face, fail, zfail, zpass),
      glViewport: (x, y, width, height) => gl.viewport(x, y, width, height),
      glGetIntegerv: (name, at) => this.#putNumbers(this.#parameter(name), at, setInt32),
      glGetFloatv: (name, at) => this.#putNumbers(this.#parameter(name), at, setFloat32),
      glGetInteger64v: (name, at) => this.#putNumbers(this.#parameter(name), at, setInt64),
      glGetIntegeri_v: (name, index, at) => {
        const value = gl.getIndexedParameter(name, index);
        this.#putNumbers(numbers(value, object => this.#id(object)), at, setInt32);
      },

      // Buffers.
      glGenBuffers: (count, at) => this.#gen('buffer', () => gl.createBuffer(), count, at),
      glGenBuffersARB: (count, at) => this.#gen('buffer', () => gl.createBuffer(), count, at),
      glDeleteBuffers: (count, at) => this.#delete('buffer', b => gl.deleteBuffer(b), count, at, this.#bufMeta),
      glBindBuffer: (target, name) => {
        gl.bindBuffer(target, object('buffer', name));
        if (target === gl.ELEMENT_ARRAY_BUFFER) {
          const vid = this.#boundVaoId();
          if (vid) this.#getVaoMeta(vid).elemBuf = name;
        }
      },
      glBindBufferARB: (target, name) => {
        gl.bindBuffer(target, object('buffer', name));
        if (target === gl.ELEMENT_ARRAY_BUFFER) {
          const vid = this.#boundVaoId();
          if (vid) this.#getVaoMeta(vid).elemBuf = name;
        }
      },
      glBindBufferBase: (target, index, name) => gl.bindBufferBase(target, index, object('buffer', name)),
      glBindBufferRange: (target, index, name, offset, size) => gl.bindBufferRange(target, index, object('buffer', name), offset, size),
      glBufferData: bufferData,
      // Its store is written through a mapping while GL uses it; vmia_buffer_memory says where.
      glBufferStorage: (target, size, at) => bufferData(target, WORDS(size), at, gl.DYNAMIC_DRAW),
      vmia_texture_read: (name, level, layer, at, size) => this.#apart(() => {
        const texture = object('texture', name), bytes = texture && this.#contents.read(texture, level, layer);
        if (!bytes) return -95; // -EOPNOTSUPP
        if (bytes.length !== size) return -22; // -EINVAL
        this.#bytes(at, size).set(bytes);
      }),
      vmia_texture_write_depth: (name, level, layer, at, size) => this.#apart(() => {
        const texture = object('texture', name);
        if (!texture) return -22;
        this.#contents.writeDepth(texture, level, layer, this.#bytes(at, size).slice());
      }),
      vmia_buffer_memory: (name, at, size) => {
        const buffer = object('buffer', name);
        if (buffer) this.#back(buffer, at >>> 0, WORDS(size));
      },
      glBufferSubData: (target, offset, size, at) => gl.bufferSubData(target, offset, this.#bytes(at, size)),
      glGetBufferSubData: (target, offset, size, at) => gl.getBufferSubData(target, offset, this.#bytes(at, size)),
      glCopyBufferSubData: (read, write, readOffset, writeOffset, size) => gl.copyBufferSubData(read, write, readOffset, writeOffset, size),

      // Vertex arrays.
      glGenVertexArrays: (count, at) => this.#gen('vertexArray', () => gl.createVertexArray(), count, at),
      glDeleteVertexArrays: (count, at) => this.#delete('vertexArray', v => gl.deleteVertexArray(v), count, at, this.#vaoMeta),
      glBindVertexArray: name => gl.bindVertexArray(name ? object('vertexArray', name) : this.#vertexArray()),
      glEnableVertexAttribArray: index => {
        gl.enableVertexAttribArray(index);
        const vid = this.#boundVaoId();
        if (vid) {
          const vm = this.#getVaoMeta(vid);
          const a = vm.attribs.get(index) || {enabled: false, bufId: 0, size: 4, type: gl.FLOAT, normalized: false, stride: 0, offset: 0, isInt: false, divisor: 0};
          a.enabled = true;
          vm.attribs.set(index, a);
        }
      },
      glDisableVertexAttribArray: index => {
        gl.disableVertexAttribArray(index);
        const vid = this.#boundVaoId();
        const a = vid ? this.#vaoMeta.get(vid)?.attribs.get(index) : null;
        if (a) a.enabled = false;
      },
      glVertexAttribPointer: (index, size, type, normalized, stride, offset) => {
        gl.vertexAttribPointer(index, size, type, !!normalized, stride, offset);
        const vid = this.#boundVaoId();
        if (vid) {
          const vm = this.#getVaoMeta(vid);
          const prev = vm.attribs.get(index);
          vm.attribs.set(index, {
            enabled: prev?.enabled ?? false, bufId: this.#boundId(gl.ARRAY_BUFFER_BINDING),
            size, type, normalized: !!normalized, stride, offset, isInt: false, divisor: prev?.divisor ?? 0,
          });
        }
      },
      glVertexAttribIPointer: (index, size, type, stride, offset) => {
        gl.vertexAttribIPointer(index, size, type, stride, offset);
        const vid = this.#boundVaoId();
        if (vid) {
          const vm = this.#getVaoMeta(vid);
          const prev = vm.attribs.get(index);
          vm.attribs.set(index, {
            enabled: prev?.enabled ?? false, bufId: this.#boundId(gl.ARRAY_BUFFER_BINDING),
            size, type, normalized: false, stride, offset, isInt: true, divisor: prev?.divisor ?? 0,
          });
        }
      },
      glVertexAttribDivisor: (index, divisor) => {
        gl.vertexAttribDivisor(index, divisor);
        const vid = this.#boundVaoId();
        if (vid) {
          const vm = this.#getVaoMeta(vid);
          const a = vm.attribs.get(index) || {enabled: false, bufId: 0, size: 4, type: gl.FLOAT, normalized: false, stride: 0, offset: 0, isInt: false, divisor: 0};
          a.divisor = divisor;
          vm.attribs.set(index, a);
        }
      },
      glVertexAttribDivisorARB: (index, divisor) => {
        gl.vertexAttribDivisor(index, divisor);
        const vid = this.#boundVaoId();
        if (vid) {
          const vm = this.#getVaoMeta(vid);
          const a = vm.attribs.get(index) || {enabled: false, bufId: 0, size: 4, type: gl.FLOAT, normalized: false, stride: 0, offset: 0, isInt: false, divisor: 0};
          a.divisor = divisor;
          vm.attribs.set(index, a);
        }
      },
      glVertexAttrib1fv: (index, at) => gl.vertexAttrib1fv(index, this.#f32(at, 1)),
      glVertexAttrib2fv: (index, at) => gl.vertexAttrib2fv(index, this.#f32(at, 2)),
      glVertexAttrib3fv: (index, at) => gl.vertexAttrib3fv(index, this.#f32(at, 3)),
      glVertexAttrib4fv: (index, at) => gl.vertexAttrib4fv(index, this.#f32(at, 4)),

      // Drawing.
      glClear: mask => gl.clear(mask),
      glClearBufferfv: (buffer, index, at) => gl.clearBufferfv(buffer, index, this.#f32(at, 4)),
      glClearBufferiv: (buffer, index, at) => gl.clearBufferiv(buffer, index, this.#i32(at, 4)),
      glClearBufferuiv: (buffer, index, at) => gl.clearBufferuiv(buffer, index, this.#u32(at, 4)),
      glDrawArrays: (mode, first, count) => gl.drawArrays(mode, first, count),
      glDrawArraysInstancedARB: (mode, first, count, instances) => gl.drawArraysInstanced(mode, first, count, instances),
      glDrawElements: (mode, count, type, indices) => gl.drawElements(mode, count, type, draw(indices)),
      glDrawRangeElements: (mode, start, end, count, type, indices) => gl.drawRangeElements(mode, start, end, count, type, draw(indices)),
      glDrawElementsInstanced: (mode, count, type, indices, instances) => gl.drawElementsInstanced(mode, count, type, draw(indices), instances),
      glDrawElementsInstancedARB: (mode, count, type, indices, instances) => gl.drawElementsInstanced(mode, count, type, draw(indices), instances),
      glDrawElementsBaseVertex: (mode, count, type, indices, base) => base ? this.#unsupported('glDrawElementsBaseVertex') : gl.drawElements(mode, count, type, draw(indices)),
      glDrawRangeElementsBaseVertex: (mode, start, end, count, type, indices, base) => base ? this.#unsupported('glDrawRangeElementsBaseVertex') : gl.drawRangeElements(mode, start, end, count, type, draw(indices)),
      glDrawElementsInstancedBaseVertex: (mode, count, type, indices, instances, base) => base ? this.#unsupported('glDrawElementsInstancedBaseVertex') : gl.drawElementsInstanced(mode, count, type, draw(indices), instances),
      glDrawBuffers: (count, at) => gl.drawBuffers(this.#names32(count, at)),
      glReadBuffer: source => gl.readBuffer(source),

      // Textures and samplers.
      glGenTextures: (count, at) => this.#gen('texture', () => gl.createTexture(), count, at),
      glDeleteTextures: (count, at) => this.#delete('texture', t => gl.deleteTexture(t), count, at, this.#texMeta),
      glBindTexture: (target, name) => gl.bindTexture(target, object('texture', name)),
      glTexParameteri: (target, name, value) => {
        gl.texParameteri(target, name, value);
        const tp = {[gl.TEXTURE_2D]: gl.TEXTURE_BINDING_2D, [gl.TEXTURE_3D]: gl.TEXTURE_BINDING_3D, [gl.TEXTURE_CUBE_MAP]: gl.TEXTURE_BINDING_CUBE_MAP, [gl.TEXTURE_2D_ARRAY]: gl.TEXTURE_BINDING_2D_ARRAY}[target];
        const id = tp ? this.#boundId(tp) : 0;
        if (id) {
          let m = this.#texMeta.get(id);
          if (!m) { m = {target, internal: gl.RGBA8, width: 0, height: 0, format: gl.RGBA, type: gl.UNSIGNED_BYTE, params: new Map()}; this.#texMeta.set(id, m); }
          m.params.set(name, [false, value]);
        }
      },
      glTexParameterf: (target, name, value) => {
        gl.texParameterf(target, name, value);
        const tp = {[gl.TEXTURE_2D]: gl.TEXTURE_BINDING_2D, [gl.TEXTURE_3D]: gl.TEXTURE_BINDING_3D, [gl.TEXTURE_CUBE_MAP]: gl.TEXTURE_BINDING_CUBE_MAP, [gl.TEXTURE_2D_ARRAY]: gl.TEXTURE_BINDING_2D_ARRAY}[target];
        const id = tp ? this.#boundId(tp) : 0;
        if (id) {
          let m = this.#texMeta.get(id);
          if (!m) { m = {target, internal: gl.RGBA8, width: 0, height: 0, format: gl.RGBA, type: gl.UNSIGNED_BYTE, params: new Map()}; this.#texMeta.set(id, m); }
          m.params.set(name, [true, value]);
        }
      },
      glTexParameteriv: (target, name, at) => {
        const value = this.#view().getInt32(at >>> 0, true);
        gl.texParameteri(target, name, value);
        const tp = {[gl.TEXTURE_2D]: gl.TEXTURE_BINDING_2D, [gl.TEXTURE_3D]: gl.TEXTURE_BINDING_3D, [gl.TEXTURE_CUBE_MAP]: gl.TEXTURE_BINDING_CUBE_MAP, [gl.TEXTURE_2D_ARRAY]: gl.TEXTURE_BINDING_2D_ARRAY}[target];
        const id = tp ? this.#boundId(tp) : 0;
        if (id) {
          let m = this.#texMeta.get(id);
          if (!m) { m = {target, internal: gl.RGBA8, width: 0, height: 0, format: gl.RGBA, type: gl.UNSIGNED_BYTE, params: new Map()}; this.#texMeta.set(id, m); }
          m.params.set(name, [false, value]);
        }
      },
      glTexStorage2D: (target, levels, format, width, height) => {
        gl.texStorage2D(target, levels, format, width, height);
        this.#contents.stored(this.#textureAt(target), target, levels, format, width, height, 1);
        if (target === gl.TEXTURE_2D) {
          const id = this.#boundId(gl.TEXTURE_BINDING_2D);
          if (id) {
            const prev = this.#texMeta.get(id);
            this.#texMeta.set(id, {target, internal: format, width, height, format: gl.RGBA, type: gl.UNSIGNED_BYTE, params: prev?.params ?? new Map()});
          }
        }
      },
      glTexStorage3D: (target, levels, format, width, height, depth) => {
        gl.texStorage3D(target, levels, format, width, height, depth);
        this.#contents.stored(this.#textureAt(target), target, levels, format, width, height, depth);
      },
      glTexImage2D: (target, level, internal, width, height, border, format, type, at) => {
        if (this.#bound(gl.PIXEL_UNPACK_BUFFER_BINDING)) gl.texImage2D(target, level, internal, width, height, border, format, type, at >>> 0);
        else gl.texImage2D(target, level, internal, width, height, border, format, type, this.#pixels(type, at, this.#pixelBytes(width, height, 1, format, type)));
        if (target === gl.TEXTURE_2D && level === 0) {
          const id = this.#boundId(gl.TEXTURE_BINDING_2D);
          if (id) {
            const prev = this.#texMeta.get(id);
            this.#texMeta.set(id, {target, internal, width, height, format, type, params: prev?.params ?? new Map()});
          }
        }
      },
      glTexImage3D: (target, level, internal, width, height, depth, border, format, type, at) => this.#bound(gl.PIXEL_UNPACK_BUFFER_BINDING)
        ? gl.texImage3D(target, level, internal, width, height, depth, border, format, type, at >>> 0)
        : gl.texImage3D(target, level, internal, width, height, depth, border, format, type, this.#pixels(type, at, this.#pixelBytes(width, height, depth, format, type))),
      glTexSubImage2D: (target, level, x, y, width, height, format, type, at) => this.#bound(gl.PIXEL_UNPACK_BUFFER_BINDING)
        ? gl.texSubImage2D(target, level, x, y, width, height, format, type, at >>> 0)
        : gl.texSubImage2D(target, level, x, y, width, height, format, type, this.#pixels(type, at, this.#pixelBytes(width, height, 1, format, type))),
      glTexSubImage3D: (target, level, x, y, z, width, height, depth, format, type, at) => this.#bound(gl.PIXEL_UNPACK_BUFFER_BINDING)
        ? gl.texSubImage3D(target, level, x, y, z, width, height, depth, format, type, at >>> 0)
        : gl.texSubImage3D(target, level, x, y, z, width, height, depth, format, type, this.#pixels(type, at, this.#pixelBytes(width, height, depth, format, type))),
      glCompressedTexSubImage2D: (target, level, x, y, width, height, format, size, at) => {
        if (this.#bound(gl.PIXEL_UNPACK_BUFFER_BINDING)) gl.compressedTexSubImage2D(target, level, x, y, width, height, format, size, at);
        else gl.compressedTexSubImage2D(target, level, x, y, width, height, format, this.#bytes(at, size));
        this.#keepBlocks(target, level, x, y, 0, width, height, 1, size, at);
      },
      glCompressedTexSubImage3D: (target, level, x, y, z, width, height, depth, format, size, at) => {
        if (this.#bound(gl.PIXEL_UNPACK_BUFFER_BINDING)) gl.compressedTexSubImage3D(target, level, x, y, z, width, height, depth, format, size, at);
        else gl.compressedTexSubImage3D(target, level, x, y, z, width, height, depth, format, this.#bytes(at, size));
        this.#keepBlocks(target, level, x, y, z, width, height, depth, size, at);
      },
      glGenSamplers: (count, at) => this.#gen('sampler', () => gl.createSampler(), count, at),
      glDeleteSamplers: (count, at) => this.#delete('sampler', s => gl.deleteSampler(s), count, at, this.#samplerMeta),
      glBindSampler: (unit, name) => gl.bindSampler(unit, object('sampler', name)),
      glSamplerParameteri: (name, pname, value) => {
        gl.samplerParameteri(object('sampler', name), pname, value);
        let m = this.#samplerMeta.get(name);
        if (!m) { m = new Map(); this.#samplerMeta.set(name, m); }
        m.set(pname, [false, value]);
      },
      glSamplerParameterf: (name, pname, value) => {
        gl.samplerParameterf(object('sampler', name), pname, value);
        let m = this.#samplerMeta.get(name);
        if (!m) { m = new Map(); this.#samplerMeta.set(name, m); }
        m.set(pname, [true, value]);
      },
      glSamplerParameterIuiv: () => {}, // the border colour: WebGL2 has no border

      // Framebuffers.
      glGenFramebuffers: (count, at) => this.#gen('framebuffer', () => gl.createFramebuffer(), count, at),
      glDeleteFramebuffers: (count, at) => this.#delete('framebuffer', f => gl.deleteFramebuffer(f), count, at, this.#fbMeta),
      glBindFramebuffer: (target, name) => gl.bindFramebuffer(target, object('framebuffer', name)),
      glCheckFramebufferStatus: target => gl.checkFramebufferStatus(target),
      glFramebufferTexture2D: (target, attachment, textarget, name, level) => {
        gl.framebufferTexture2D(target, attachment, textarget, object('texture', name), level);
        const fid = this.#boundId(target === gl.READ_FRAMEBUFFER ? gl.READ_FRAMEBUFFER_BINDING : gl.DRAW_FRAMEBUFFER_BINDING);
        if (fid) {
          let m = this.#fbMeta.get(fid);
          if (!m) { m = new Map(); this.#fbMeta.set(fid, m); }
          if (name) m.set(attachment, {kind: 'tex', target: textarget, id: name, level, layer: 0});
          else m.delete(attachment);
        }
      },
      // A slice of a 3D texture, as GLES 2's extension names it.
      glFramebufferTexture3DOES: (target, attachment, textarget, name, level, slice) =>
        gl.framebufferTextureLayer(target, attachment, object('texture', name), level, slice),
      glFramebufferTextureLayer: (target, attachment, name, level, layer) => {
        gl.framebufferTextureLayer(target, attachment, object('texture', name), level, layer);
        const fid = this.#boundId(target === gl.READ_FRAMEBUFFER ? gl.READ_FRAMEBUFFER_BINDING : gl.DRAW_FRAMEBUFFER_BINDING);
        if (fid) {
          let m = this.#fbMeta.get(fid);
          if (!m) { m = new Map(); this.#fbMeta.set(fid, m); }
          if (name) m.set(attachment, {kind: 'layer', target: 0, id: name, level, layer});
          else m.delete(attachment);
        }
      },
      glFramebufferRenderbuffer: (target, attachment, rbtarget, name) => {
        gl.framebufferRenderbuffer(target, attachment, rbtarget, object('renderbuffer', name));
        const fid = this.#boundId(target === gl.READ_FRAMEBUFFER ? gl.READ_FRAMEBUFFER_BINDING : gl.DRAW_FRAMEBUFFER_BINDING);
        if (fid) {
          let m = this.#fbMeta.get(fid);
          if (!m) { m = new Map(); this.#fbMeta.set(fid, m); }
          if (name) m.set(attachment, {kind: 'rb', target: rbtarget, id: name, level: 0, layer: 0});
          else m.delete(attachment);
        }
      },
      glGenRenderbuffers: (count, at) => this.#gen('renderbuffer', () => gl.createRenderbuffer(), count, at),
      glDeleteRenderbuffers: (count, at) => this.#delete('renderbuffer', r => gl.deleteRenderbuffer(r), count, at, this.#rbMeta),
      glBindRenderbuffer: (target, name) => gl.bindRenderbuffer(target, object('renderbuffer', name)),
      glRenderbufferStorageMultisampleEXT: (target, samples, format, width, height) => {
        if (samples) gl.renderbufferStorageMultisample(target, samples, format, width, height);
        else gl.renderbufferStorage(target, format, width, height);
        const id = this.#boundId(gl.RENDERBUFFER_BINDING);
        if (id) this.#rbMeta.set(id, {format, width, height, samples: samples || 0});
      },
      glBlitFramebuffer: (x0, y0, x1, y1, dx0, dy0, dx1, dy1, mask, filter) => gl.blitFramebuffer(x0, y0, x1, y1, dx0, dy0, dx1, dy1, mask, filter),
      glReadPixels: (x, y, width, height, format, type, at) => this.#bound(gl.PIXEL_PACK_BUFFER_BINDING)
        ? gl.readPixels(x, y, width, height, format, type, at)
        : gl.readPixels(x, y, width, height, format, type, this.#pixels(type, at)),
      glReadnPixels: readPixels,
      glReadnPixelsKHR: readPixels,
      glReadnPixelsARB: readPixels,

      // Programs and shaders.
      glCreateProgram: () => {
        const id = this.#make('program', gl.createProgram());
        if (id) this.#programMeta.set(id, {shaders: new Set(), attribLocs: new Map(), tfVaryings: null, linked: false, uboBindings: new Map(), uniforms: new Map()});
        return id;
      },
      glCreateShader: type => {
        const id = this.#make('program', gl.createShader(type));
        if (id) this.#shaderMeta.set(id, {type, source: '', compiled: false});
        return id;
      },
      glDeleteProgram: name => { const p = N.program.remove(name); if (p) gl.deleteProgram(p); this.#programMeta.delete(name); },
      glDeleteShader: name => { const s = N.program.remove(name); if (s) gl.deleteShader(s); this.#shaderMeta.delete(name); },
      glAttachShader: (program, shader) => {
        const p = object('program', program), s = object('program', shader);
        if (p && s) {
          gl.attachShader(p, s);
          this.#programMeta.get(program)?.shaders.add(shader);
        }
      },
      glShaderSource: (shader, count, strings, lengths) => {
        const s = object('program', shader);
        if (!s) return;
        const view = this.#view();
        let source = '';
        for (let i = 0; i < count; ++i) {
          const length = lengths ? view.getInt32((lengths >>> 0) + 4 * i, true) : -1;
          source += this.#string(view.getUint32((strings >>> 0) + 4 * i, true), length);
        }
        if (/^\s*#version\s+(?:1[12345]0|330|4\d\d)\b/.test(source)) {
          const hasSamplerBuf = /\b(?:u|i)?samplerBuffer\b/.test(source);
          source = source
            .replace(/^\s*#version\s+[^\r\n]*/, '#version 300 es\nprecision highp float;\nprecision highp int;')
            .replace(/\bnoperspective\s+/g, '')
            .replace(/\bsample\b/g, '_vmia_sample')
            .replace(/\b(u|i)?samplerBuffer\b/g, '$1sampler2D');
          if (hasSamplerBuf) {
            source = source.replace(
              /\btexelFetch\s*\(\s*(\w+)\s*,\s*([^,()]+(?:\([^()]*\)[^,()]*)*)\)/g,
              'texelFetch($1, ivec2(($2) & 4095, ($2) >> 12), 0)',
            );
          }
        }
        gl.shaderSource(s, source);
        const sm = this.#shaderMeta.get(shader);
        if (sm) sm.source = source;
      },
      glCompileShader: shader => {
        const s = object('program', shader);
        if (s) {
          gl.compileShader(s);
          const sm = this.#shaderMeta.get(shader);
          if (sm) sm.compiled = true;
        }
      },
      glGetShaderiv: (shader, name, at) => {
        const s = object('program', shader);
        if (!s) { this.#view().setInt32(at >>> 0, 0, true); return; }
        let value;
        if (name === GL.INFO_LOG_LENGTH) value = (gl.getShaderInfoLog(s) ?? '').length + 1;
        else if (name === GL.SHADER_SOURCE_LENGTH) value = (gl.getShaderSource(s) ?? '').length + 1;
        else value = Number(gl.getShaderParameter(s, name));
        this.#view().setInt32(at >>> 0, value, true);
      },
      glGetShaderInfoLog: (shader, capacity, lengthAt, at) => {
        const s = object('program', shader);
        this.#putString(s ? (gl.getShaderInfoLog(s) ?? '') : '', capacity, lengthAt, at);
      },
      glBindAttribLocation: (program, index, name) => {
        const str = this.#string(name);
        gl.bindAttribLocation(object('program', program), index, str);
        this.#programMeta.get(program)?.attribLocs.set(str, index);
      },
      glTransformFeedbackVaryings: (program, count, at, mode) => {
        const view = this.#view();
        const names = Array.from({length: count}, (_, i) => this.#string(view.getUint32((at >>> 0) + 4 * i, true)));
        gl.transformFeedbackVaryings(object('program', program), names, mode);
        const pm = this.#programMeta.get(program);
        if (pm) pm.tfVaryings = [names, mode];
      },
      glLinkProgram: program => {
        const p = object('program', program);
        gl.linkProgram(p);
        this.#programs.set(p, {locations: [], byName: new Map()});
        const pm = this.#programMeta.get(program);
        if (pm) { pm.linked = true; pm.uniforms.clear(); }
      },
      glGetProgramiv: (program, name, at) => {
        const p = object('program', program);
        const value = name === GL.INFO_LOG_LENGTH ? (gl.getProgramInfoLog(p) ?? '').length + 1 : Number(gl.getProgramParameter(p, name));
        this.#view().setInt32(at >>> 0, value, true);
      },
      glGetProgramInfoLog: (program, capacity, lengthAt, at) => this.#putString(gl.getProgramInfoLog(object('program', program)) ?? '', capacity, lengthAt, at),
      glUseProgram: program => gl.useProgram(object('program', program)),
      glGetAttribLocation: (program, name) => gl.getAttribLocation(object('program', program), this.#string(name)),
      glGetUniformLocation: (program, at) => {
        const p = object('program', program);
        const record = this.#programs.get(p);
        if (!record) return -1;
        const name = this.#string(at);
        if (record.byName.has(name)) return record.byName.get(name);
        const location = gl.getUniformLocation(p, name);
        const number = location ? record.locations.push(location) - 1 : -1;
        record.byName.set(name, number);
        return number;
      },
      glUniform1i: (location, value) => { gl.uniform1i(this.#location(location), value); this.#recordUniform(location, '1i', value); },
      glUniform1iv: (location, count, at) => {
        const vals = this.#i32(at, count);
        gl.uniform1iv(this.#location(location), vals);
        this.#recordUniform(location, '1iv', Array.from(vals));
      },
      glUniform4f: (location, x, y, z, w) => { gl.uniform4f(this.#location(location), x, y, z, w); this.#recordUniform(location, '4f', [x, y, z, w]); },
      glUniform4uiv: (location, count, at) => {
        const vals = this.#u32(at, count * 4);
        gl.uniform4uiv(this.#location(location), vals);
        this.#recordUniform(location, '4uiv', Array.from(vals));
      },
      glGetUniformBlockIndex: (program, name) => gl.getUniformBlockIndex(object('program', program), this.#string(name)),
      glUniformBlockBinding: (program, index, binding) => {
        gl.uniformBlockBinding(object('program', program), index, binding);
        this.#programMeta.get(program)?.uboBindings.set(index, binding);
      },
      glGetActiveUniformBlockiv: (program, index, name, at) => {
        const value = gl.getActiveUniformBlockParameter(object('program', program), index, name);
        this.#putNumbers(numbers(value, () => 0), at, setInt32);
      },

      // Queries, transform feedback, fences.
      glGenQueries: (count, at) => this.#gen('query', () => gl.createQuery(), count, at),
      glDeleteQueries: (count, at) => this.#delete('query', q => gl.deleteQuery(q), count, at),
      glBeginQuery: (target, name) => gl.beginQuery(target, object('query', name)),
      glEndQuery: target => gl.endQuery(target),
      glGetQueryObjectuiv: (name, pname, at) => this.#view().setUint32(at >>> 0, Number(gl.getQueryParameter(object('query', name), pname)), true),
      glGetQueryObjectiv: (name, pname, at) => this.#view().setInt32(at >>> 0, Number(gl.getQueryParameter(object('query', name), pname)), true),
      glGetQueryObjectui64v: (name, pname, at) => this.#view().setBigUint64(at, BigInt(Number(gl.getQueryParameter(object('query', name), pname))), true),
      glGetQueryObjecti64v: (name, pname, at) => this.#view().setBigInt64(at, BigInt(Number(gl.getQueryParameter(object('query', name), pname))), true),
      glGenTransformFeedbacks: (count, at) => this.#gen('transformFeedback', () => gl.createTransformFeedback(), count, at),
      glDeleteTransformFeedbacks: (count, at) => this.#delete('transformFeedback', t => gl.deleteTransformFeedback(t), count, at),
      glBindTransformFeedback: (target, name) => gl.bindTransformFeedback(target, object('transformFeedback', name)),
      glBeginTransformFeedback: mode => gl.beginTransformFeedback(mode),
      glEndTransformFeedback: () => gl.endTransformFeedback(),
      glPauseTransformFeedback: () => gl.pauseTransformFeedback(),
      glResumeTransformFeedback: () => gl.resumeTransformFeedback(),
      glFenceSync: () => N.sync.add(this.#fences.make()),
      glDeleteSync: sync => { this.#fences.drop(object('sync', sync)); N.sync.remove(sync); },
      // Nothing waits in a worker whose event loop has to turn for a fence to be done: who asks again
      // when the fences' turn wakes it gets the answer.
      glClientWaitSync: sync => this.#fences.done(object('sync', sync)) ? GL.ALREADY_SIGNALED : GL.TIMEOUT_EXPIRED,
      glWaitSync: () => {},
    };
  }
}

// The state a context saves (WebGL2RenderingContext's names).
const SAVED_CAPS = gl => [gl.BLEND, gl.CULL_FACE, gl.DEPTH_TEST, gl.DITHER, gl.POLYGON_OFFSET_FILL, gl.RASTERIZER_DISCARD,
                          gl.SAMPLE_ALPHA_TO_COVERAGE, gl.SAMPLE_COVERAGE, gl.SCISSOR_TEST, gl.STENCIL_TEST];
const SAVED_PIXEL_STORE = gl => [gl.PACK_ALIGNMENT, gl.UNPACK_ALIGNMENT, gl.PACK_ROW_LENGTH, gl.PACK_SKIP_ROWS,
                                 gl.PACK_SKIP_PIXELS, gl.UNPACK_ROW_LENGTH, gl.UNPACK_IMAGE_HEIGHT, gl.UNPACK_SKIP_ROWS,
                                 gl.UNPACK_SKIP_PIXELS, gl.UNPACK_SKIP_IMAGES];
const SAVED_VALUES = gl => [
  ...SAVED_CAPS(gl), ...SAVED_PIXEL_STORE(gl),
  gl.BLEND_COLOR, gl.BLEND_EQUATION_RGB, gl.BLEND_EQUATION_ALPHA, gl.BLEND_SRC_RGB, gl.BLEND_DST_RGB, gl.BLEND_SRC_ALPHA,
  gl.BLEND_DST_ALPHA, gl.COLOR_CLEAR_VALUE, gl.COLOR_WRITEMASK, gl.CULL_FACE_MODE, gl.DEPTH_CLEAR_VALUE, gl.DEPTH_FUNC,
  gl.DEPTH_RANGE, gl.DEPTH_WRITEMASK, gl.FRONT_FACE, gl.LINE_WIDTH, gl.POLYGON_OFFSET_FACTOR, gl.POLYGON_OFFSET_UNITS,
  gl.SAMPLE_COVERAGE_VALUE, gl.SAMPLE_COVERAGE_INVERT, gl.SCISSOR_BOX, gl.VIEWPORT,
  gl.STENCIL_FUNC, gl.STENCIL_REF, gl.STENCIL_VALUE_MASK, gl.STENCIL_FAIL, gl.STENCIL_PASS_DEPTH_FAIL,
  gl.STENCIL_PASS_DEPTH_PASS, gl.STENCIL_WRITEMASK, gl.STENCIL_BACK_FUNC, gl.STENCIL_BACK_REF,
  gl.STENCIL_BACK_VALUE_MASK, gl.STENCIL_BACK_FAIL, gl.STENCIL_BACK_PASS_DEPTH_FAIL, gl.STENCIL_BACK_PASS_DEPTH_PASS,
  gl.STENCIL_BACK_WRITEMASK, gl.STENCIL_CLEAR_VALUE,
  gl.ARRAY_BUFFER_BINDING, gl.COPY_READ_BUFFER_BINDING, gl.COPY_WRITE_BUFFER_BINDING, gl.PIXEL_PACK_BUFFER_BINDING,
  gl.PIXEL_UNPACK_BUFFER_BINDING, gl.UNIFORM_BUFFER_BINDING, gl.TRANSFORM_FEEDBACK_BUFFER_BINDING,
  gl.DRAW_FRAMEBUFFER_BINDING, gl.READ_FRAMEBUFFER_BINDING, gl.RENDERBUFFER_BINDING, gl.VERTEX_ARRAY_BINDING,
  gl.CURRENT_PROGRAM, gl.TRANSFORM_FEEDBACK_BINDING,
];

// A value of getParameter as GL's glGet gives it: a list of numbers.
function numbers(value, name) {
  if (value === null || value === undefined) return [0];
  if (typeof value === 'boolean') return [value ? 1 : 0];
  if (typeof value === 'number') return [value];
  if (ArrayBuffer.isView(value) || Array.isArray(value)) return Array.from(value, v => (typeof v === 'boolean' ? (v ? 1 : 0) : Number(v)));
  if (typeof value === 'string') return [0];
  return [name(value)];
}
const setInt32 = (view, at, value) => view.setInt32(at, Math.trunc(value) | 0, true);
const setFloat32 = (view, at, value) => view.setFloat32(at, value, true);
const setInt64 = (view, at, value) => view.setBigInt64(at, BigInt(Math.trunc(value)), true);
