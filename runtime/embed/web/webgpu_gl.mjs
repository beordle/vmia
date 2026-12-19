// WebGPU-backed OpenGL ES 3.0 / GL 3.3 host backend for VMIA's browser worker.
// Uses naga (glsl2wgsl.wasm) for AST/IR-level GLSL -> WGSL compilation & reflection
// (uniform byte offsets, vertex attribute locations, texture/sampler bindings),
// with explicit WebGPU BindGroupLayouts, depth24plus-stencil8, alpha blending,
// 2D textures, and zero-copy dmabuf presentation onto WebGPUScreen.

const GL = {
  COLOR_BUFFER_BIT: 0x00004000,
  DEPTH_BUFFER_BIT: 0x00000100,
  STENCIL_BUFFER_BIT: 0x00000400,
  POINTS: 0x0000,
  LINES: 0x0001,
  LINE_STRIP: 0x0003,
  TRIANGLES: 0x0004,
  TRIANGLE_STRIP: 0x0005,
  UNSIGNED_BYTE: 0x1401,
  UNSIGNED_SHORT: 0x1403,
  UNSIGNED_INT: 0x1405,
  FLOAT: 0x1406,
  DEPTH_TEST: 0x0B71,
  CULL_FACE: 0x0B44,
  BLEND: 0x0BE2,
  ALPHA: 0x1906,
  RGB: 0x1907,
  RGBA: 0x1908,
  LUMINANCE: 0x1909,
  LUMINANCE_ALPHA: 0x190A,
  RED: 0x1903,
  RG: 0x8227,
  VENDOR: 0x1F00,
  RENDERER: 0x1F01,
  VERSION: 0x1F02,
  EXTENSIONS: 0x1F03,
  SHADING_LANGUAGE_VERSION: 0x8B8C,
  ARRAY_BUFFER: 0x8892,
  ELEMENT_ARRAY_BUFFER: 0x8893,
  FRAGMENT_SHADER: 0x8B30,
  VERTEX_SHADER: 0x8B31,
  GEOMETRY_SHADER: 0x8DD9,
  COMPILE_STATUS: 0x8B81,
  LINK_STATUS: 0x8B82,
  INFO_LOG_LENGTH: 0x8B84,
  FRAMEBUFFER_COMPLETE: 0x8CD5,
  COLOR_ATTACHMENT0: 0x8CE0,
  TEXTURE_2D: 0x0DE1,
  TEXTURE_BUFFER: 0x8C2A,
  TEXTURE0: 0x84C0,
  BYTE: 0x1400,
  SHORT: 0x1402,
  INT: 0x1404,
  UNSIGNED_INT: 0x1405,
};

function vertexFormatOf(size, type, normalized, isInt = false) {
  if (type === GL.FLOAT) {
    if (size === 1) return 'float32';
    if (size === 2) return 'float32x2';
    if (size === 3) return 'float32x3';
    if (size === 4) return 'float32x4';
  }
  if (type === GL.INT) {
    if (size === 1) return 'sint32';
    if (size === 2) return 'sint32x2';
    if (size === 3) return 'sint32x3';
    if (size === 4) return 'sint32x4';
  }
  if (type === GL.UNSIGNED_INT) {
    if (size === 1) return 'uint32';
    if (size === 2) return 'uint32x2';
    if (size === 3) return 'uint32x3';
    if (size === 4) return 'uint32x4';
  }
  if (type === GL.UNSIGNED_BYTE) {
    if (size === 4) return (normalized && !isInt) ? 'unorm8x4' : 'uint8x4';
    if (size === 2) return (normalized && !isInt) ? 'unorm8x2' : 'uint8x2';
  }
  if (type === GL.BYTE) {
    if (size === 4) return (normalized && !isInt) ? 'snorm8x4' : 'sint8x4';
    if (size === 2) return (normalized && !isInt) ? 'snorm8x2' : 'sint8x2';
  }
  if (type === GL.UNSIGNED_SHORT) {
    if (size === 2) return (normalized && !isInt) ? 'unorm16x2' : 'uint16x2';
    if (size === 4) return (normalized && !isInt) ? 'unorm16x4' : 'uint16x4';
  }
  if (type === GL.SHORT) {
    if (size === 2) return (normalized && !isInt) ? 'snorm16x2' : 'sint16x2';
    if (size === 4) return (normalized && !isInt) ? 'snorm16x4' : 'sint16x4';
  }
  return isInt ? 'sint32' : 'float32x4';
}

function elemBytesOf(type) {
  if (type === GL.UNSIGNED_BYTE) return 1;
  if (type === GL.UNSIGNED_SHORT) return 2;
  return 4;
}

function topologyOf(mode) {
  switch (mode) {
  case GL.TRIANGLES: return 'triangle-list';
  case GL.TRIANGLE_STRIP: return 'triangle-strip';
  case GL.LINES: return 'line-list';
  case GL.LINE_STRIP: return 'line-strip';
  case GL.POINTS: return 'point-list';
  default: return 'triangle-list';
  }
}

function expandToRgba8(src, w, h, fmt) {
  if (!src) return new Uint8Array(w * h * 4);
  // Zero-copy fast path: device.queue.writeTexture reads the view synchronously.
  if (fmt === GL.RGBA) return src;
  const out = new Uint8Array(w * h * 4);
  const out32 = new Uint32Array(out.buffer);
  const pixels = w * h;
  if (fmt === 0x80E1 /* GL_BGRA */) {
    if ((src.byteOffset & 3) === 0) {
      const src32 = new Uint32Array(src.buffer, src.byteOffset, pixels);
      for (let i = 0; i < pixels; ++i) {
        const p = src32[i];
        out32[i] = (p & 0xff00ff00) | ((p & 0xff) << 16) | ((p >>> 16) & 0xff);
      }
    } else {
      for (let i = 0; i < pixels; ++i) {
        const j = i * 4;
        out32[i] = src[j + 2] | (src[j + 1] << 8) | (src[j] << 16) | (src[j + 3] << 24);
      }
    }
  } else if (fmt === GL.RGB) {
    for (let i = 0; i < pixels; ++i) {
      const j = i * 3;
      out32[i] = src[j] | (src[j + 1] << 8) | (src[j + 2] << 16) | 0xff000000;
    }
  } else if (fmt === GL.LUMINANCE_ALPHA || fmt === GL.RG) {
    for (let i = 0; i < pixels; ++i) {
      const v = src[i * 2];
      out32[i] = v | (v << 8) | (v << 16) | (src[i * 2 + 1] << 24);
    }
  } else if (fmt === GL.ALPHA) {
    for (let i = 0; i < pixels; ++i) {
      out32[i] = 0x00ffffff | (src[i] << 24);
    }
  } else {
    // GL_RED / GL_LUMINANCE
    for (let i = 0; i < pixels; ++i) {
      const v = src[i];
      out32[i] = v | (v << 8) | (v << 16) | 0xff000000;
    }
  }
  return out;
}

export class WebGPUGl {
  #device;
  #adapterInfo;
  #memory = null;
  #wake = null;
  #compiler = null; // glsl2wgsl.wasm exports
  #shaderCache = new Map(); // FNV-1a(vs+fs) -> compiled WGSL + reflection result
  #shaderCacheDirty = false;
  #shaderCacheTimer = null;
  #shaderCacheDir = null;
  #nextId = 1;
  #nextCtx = 1;
  #error = 0;
  #colorWriteMask = 0xF;
  #blendSrc = 'src-alpha';
  #blendDst = 'one-minus-src-alpha';
  #depthFunc = 'less-equal';
  #cullMode = 'back';
  #scissorTest = false;
  #scissor = null;
  #pendingReads = 0;
  #unpackAlignment = 4;
  #unpackRowLength = 0;
  #unpackSkipPixels = 0;
  #unpackSkipRows = 0;

  // Object tables
  #renderbuffers = new Map(); // id -> {width, height, format, texture, depthTexture}
  #framebuffers = new Map();  // id -> {colorRb, colorTex}
  #buffers = new Map();       // id -> {gpuBuffer, size}
  #vaos = new Map();          // id -> {attribs: Map<loc, {...}>}
  #shaders = new Map();       // id -> {type, source, compiled, log}
  #programs = new Map();      // id -> {vsId, fsId, linked, log, ...}
  #textures = new Map();      // id -> {texture, width, height}
  #exported = new Map();      // virtio-gpu resource id -> host renderbuffer id

  // Default fallback textures, cached views & sampler
  #fallbackTex = null;
  #fallbackTexView = null;
  #fallbackFloatTex = null;
  #fallbackFloatTexView = null;
  #fallbackUintTex = null;
  #fallbackUintTexView = null;
  #fallbackSintTex = null;
  #fallbackSintTexView = null;
  #defaultSampler = null;
  #samplerCache = new Map();
  #blitPipeline = null;
  #blitUbo = null;
  #blitUboData = new Float32Array(4);
  #blitLinearSampler = null;
  #blitNearestSampler = null;
  #blitBindGroups = new WeakMap(); // GPUTextureView -> [nearestBg, linearBg]
  #readStagingPool = []; // reusable MAP_READ GPUBuffers for glReadPixels

  // Batched frame encoder, active RenderPass & dynamic UBO ring buffer
  #uboRingCap = 4 << 20; // 4 MiB per-submit UBO ring
  #uboRingGpu = null;
  #uboRingCpu = null;
  #uboRingPos = 0;
  #uboEpoch = 1;
  #dynOff0 = [];
  #dynOff1 = [0];
  #dynOff2 = [0, 0];
  #activeEnc = null;
  #activePass = null;
  #activeTarget = null;
  #activePipeline = null;
  #passVpX = -1; #passVpY = -1; #passVpW = -1; #passVpH = -1;
  #passScX = -1; #passScY = -1; #passScW = -1; #passScH = -1;
  #passVbs = [];
  #texVerSeq = 1;
  stats = {submits: 0, passes: 0, draws: 0, bgHits: 0, bgMisses: 0, stagingHits: 0, stagingMisses: 0};

  // Bound state
  #boundRb = 0;
  #boundFb = 0;
  #boundReadFb = 0;
  #boundArrayBuf = 0;
  #boundElemBuf = 0;
  #boundTexBuf = 0;
  #boundVao = 0;
  #usedProgram = 0;
  #activeTexUnit = 0;
  #boundTex = new Map();    // unit -> 2D texId
  #boundTboTex = new Map(); // unit -> TBO texId
  #clearColor = {r: 0, g: 0, b: 0, a: 1};
  #clearDepth = 1.0;
  #viewport = {x: 0, y: 0, w: 0, h: 0};
  #depthTest = false;
  #depthMask = true;
  #blend = false;
  #cullFace = false;

  constructor(device, adapterInfo = 'WebGPU') {
    this.#device = device;
    this.#adapterInfo = adapterInfo;
    this.#vaos.set(0, {attribs: new Map(), elemBuf: 0});
    this.#fallbackTex = device.createTexture({
      size: [1, 1],
      format: 'rgba8unorm',
      usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
    });
    this.#fallbackTexView = this.#fallbackTex.createView();
    device.queue.writeTexture(
      {texture: this.#fallbackTex},
      new Uint8Array([255, 255, 255, 255]),
      {bytesPerRow: 4},
      [1, 1],
    );
    this.#fallbackFloatTex = device.createTexture({
      size: [1, 1], format: 'rgba32float',
      usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
    });
    this.#fallbackFloatTexView = this.#fallbackFloatTex.createView();
    this.#fallbackUintTex = device.createTexture({
      size: [1, 1], format: 'r32uint',
      usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
    });
    this.#fallbackUintTexView = this.#fallbackUintTex.createView();
    this.#fallbackSintTex = device.createTexture({
      size: [1, 1], format: 'r32sint',
      usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
    });
    this.#fallbackSintTexView = this.#fallbackSintTex.createView();
    this.#uboRingGpu = device.createBuffer({
      size: this.#uboRingCap,
      usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST,
    });
    this.#uboRingCpu = new Uint8Array(this.#uboRingCap);
    this.#defaultSampler = device.createSampler({
      magFilter: 'linear',
      minFilter: 'linear',
      addressModeU: 'repeat',
      addressModeV: 'repeat',
    });
  }

  static fromDevice(device, adapterInfo = 'WebGPU') {
    return device ? new WebGPUGl(device, adapterInfo) : null;
  }

  static async create() {
    if (!globalThis.navigator?.gpu) return null;
    try {
      const adapter = await navigator.gpu.requestAdapter();
      if (!adapter) return null;
      const device = await adapter.requestDevice();
      const info = adapter.info?.description || adapter.info?.architecture || 'WebGPU';
      const inst = new WebGPUGl(device, info);
      await inst.initCompiler();
      return inst;
    } catch {
      return null;
    }
  }

  async initCompiler(url = new URL('./glsl2wgsl.wasm', import.meta.url)) {
    if (this.#compiler) return true;
    await this.#loadShaderCache();
    try {
      const resp = await fetch(url);
      if (!resp.ok) return false;
      const bytes = await resp.arrayBuffer();
      const {instance} = await WebAssembly.instantiate(bytes, {});
      this.#compiler = instance.exports;
      return true;
    } catch (err) {
      console.warn('vmia: WebGPUGl failed to load glsl2wgsl.wasm:', err);
      return false;
    }
  }

  static #shaderKey(vsSrc, fsSrc) {
    // Dual 32-bit FNV-1a hash + lengths for fast, collision-free cache lookup.
    let h1 = 0x811c9dc5 >>> 0, h2 = 0x01000193 >>> 0;
    const mix = s => {
      for (let i = 0; i < s.length; ++i) {
        const c = s.charCodeAt(i);
        h1 = Math.imul(h1 ^ c, 0x01000193) >>> 0;
        h2 = Math.imul(h2 ^ (c + i), 0x85ebca6b) >>> 0;
      }
    };
    mix(vsSrc);
    h1 ^= 0xff;
    mix(fsSrc);
    return `${vsSrc.length}:${fsSrc.length}:${h1.toString(16)}:${h2.toString(16)}`;
  }

  async #loadShaderCache() {
    try {
      if (!globalThis.navigator?.storage?.getDirectory) return;
      const root = await navigator.storage.getDirectory();
      this.#shaderCacheDir = await root.getDirectoryHandle('vmia-shader-cache', {create: true});
      const fh = await this.#shaderCacheDir.getFileHandle('glsl2wgsl-v1.json');
      const file = await fh.getFile();
      const obj = JSON.parse(await file.text());
      if (obj && typeof obj === 'object') {
        for (const [k, v] of Object.entries(obj)) {
          if (v && v.ok) this.#shaderCache.set(k, v);
        }
      }
    } catch {}
  }

  #scheduleShaderCacheFlush() {
    if (!this.#shaderCacheDir || this.#shaderCacheTimer) return;
    this.#shaderCacheDirty = true;
    this.#shaderCacheTimer = setTimeout(async () => {
      this.#shaderCacheTimer = null;
      if (!this.#shaderCacheDirty || !this.#shaderCacheDir) return;
      this.#shaderCacheDirty = false;
      try {
        // Cap persisted shader cache at 256 programs (~1-2 MiB).
        const entries = [...this.#shaderCache.entries()].slice(-256);
        const bytes = new TextEncoder().encode(JSON.stringify(Object.fromEntries(entries)));
        const fh = await this.#shaderCacheDir.getFileHandle('glsl2wgsl-v1.json', {create: true});
        if (typeof fh.createWritable === 'function') {
          const w = await fh.createWritable();
          await w.write(bytes);
          await w.close();
        } else if (typeof fh.createSyncAccessHandle === 'function') {
          const ah = await fh.createSyncAccessHandle();
          try {
            ah.truncate(0);
            ah.write(bytes, {at: 0});
            ah.flush();
          } finally {
            ah.close();
          }
        }
      } catch {}
    }, 1500);
  }

  #compileProgramWasm(vsSrc, fsSrc) {
    const key = WebGPUGl.#shaderKey(vsSrc, fsSrc);
    const hit = this.#shaderCache.get(key);
    if (hit) return hit;
    if (!this.#compiler) {
      return {ok: false, error: 'glsl2wgsl.wasm not loaded'};
    }
    const ex = this.#compiler;
    const enc = new TextEncoder();
    const vsBytes = enc.encode(vsSrc);
    const fsBytes = enc.encode(fsSrc);
    const vp = ex.glsl2wgsl_alloc(vsBytes.length);
    const fp = ex.glsl2wgsl_alloc(fsBytes.length);
    new Uint8Array(ex.memory.buffer, vp, vsBytes.length).set(vsBytes);
    new Uint8Array(ex.memory.buffer, fp, fsBytes.length).set(fsBytes);
    const outLen = ex.glsl2wgsl_compile(vp, vsBytes.length, fp, fsBytes.length);
    ex.glsl2wgsl_free(vp, vsBytes.length);
    ex.glsl2wgsl_free(fp, fsBytes.length);
    const rp = ex.glsl2wgsl_result_ptr();
    const json = new TextDecoder().decode(new Uint8Array(ex.memory.buffer, rp, outLen));
    const parsed = JSON.parse(json);
    if (parsed && parsed.ok) {
      this.#shaderCache.set(key, parsed);
      this.#scheduleShaderCacheFlush();
    }
    return parsed;
  }

  get available() { return Boolean(this.#device); }
  get device() { return this.#device; }
  get adapterInfo() { return this.#adapterInfo; }
  get rendererName() { return `vmia WebGPU (${this.#adapterInfo})`; }

  exportedTexture(resId) {
    this.#flushFrame();
    const rbId = this.#exported.get(resId);
    if (!rbId) return null;
    const rb = this.#renderbuffers.get(rbId);
    if (!rb?.texture || rb.width <= 0 || rb.height <= 0) return null;
    // Double-buffer snapshot: copy back-buffer rb.texture into rb.frontTexture on glXSwapBuffers
    // so subsequent back-buffer passes (e.g. OpenGL picking pass glClear(0,0,0,0) + glReadPixels
    // without SwapBuffers) never overwrite the live presented frame on screen!
    if (!rb.frontTexture || rb.frontW !== rb.width || rb.frontH !== rb.height) {
      if (rb.frontTexture) {
        const old = rb.frontTexture;
        this.#device.queue.onSubmittedWorkDone().then(() => old.destroy());
      }
      rb.frontTexture = this.#device.createTexture({
        size: [rb.width, rb.height],
        format: 'rgba8unorm',
        usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
      });
      rb.frontW = rb.width;
      rb.frontH = rb.height;
    }
    const enc = this.#device.createCommandEncoder();
    enc.copyTextureToTexture({texture: rb.texture}, {texture: rb.frontTexture}, [rb.width, rb.height, 1]);
    this.#device.queue.submit([enc.finish()]);
    return rb.frontTexture;
  }

  getExportedTexture(resId) {
    return this.exportedTexture(resId);
  }

  #scratchBuf = new ArrayBuffer(256);
  #decoder = new TextDecoder();
  #encoder = new TextEncoder();
  #unpackRgba8(pixelsPtr, w, h, fmt) {
    const bpp = (fmt === GL.RGBA || fmt === 0x80E1) ? 4 : fmt === GL.RGB ? 3 : (fmt === GL.LUMINANCE_ALPHA || fmt === GL.RG) ? 2 : 1;
    const rowPixels = this.#unpackRowLength > 0 ? this.#unpackRowLength : w;
    const align = this.#unpackAlignment || 4;
    const rowStride = (rowPixels * bpp + align - 1) & ~(align - 1);
    const baseOff = this.#unpackSkipRows * rowStride + this.#unpackSkipPixels * bpp;
    const tightRow = w * bpp;
    if (rowStride === tightRow && baseOff === 0) {
      return expandToRgba8(this.#bytes(pixelsPtr, tightRow * h), w, h, fmt);
    }
    const span = baseOff + (h - 1) * rowStride + tightRow;
    const raw = this.#bytes(pixelsPtr, span);
    const packed = new Uint8Array(tightRow * h);
    for (let y = 0; y < h; ++y) {
      const s = baseOff + y * rowStride;
      packed.set(raw.subarray(s, s + tightRow), y * tightRow);
    }
    return expandToRgba8(packed, w, h, fmt);
  }

  #bytes(ptr, len) { return new Uint8Array(this.#memory().buffer, ptr >>> 0, len >>> 0); }
  #typed32(Kind, ptr, count) {
    const p = ptr >>> 0;
    const buf = this.#memory().buffer;
    if ((p & 3) === 0) return new Kind(buf, p, count);
    const bytes = count * 4;
    if (this.#scratchBuf.byteLength < bytes) this.#scratchBuf = new ArrayBuffer(bytes);
    new Uint8Array(this.#scratchBuf, 0, bytes).set(new Uint8Array(buf, p, bytes));
    return new Kind(this.#scratchBuf, 0, count);
  }
  #u32(ptr, count) { return this.#typed32(Uint32Array, ptr, count); }
  #i32(ptr, count) { return this.#typed32(Int32Array, ptr, count); }
  #f32(ptr, count) { return this.#typed32(Float32Array, ptr, count); }
  #decode(view) {
    // TextDecoder.decode forbids SharedArrayBuffer-backed views (vmia-mt.wasm).
    return this.#decoder.decode(view.buffer instanceof ArrayBuffer ? view : view.slice());
  }
  #cstr(ptr) {
    const p = ptr >>> 0;
    if (!p) return '';
    const mem = new Uint8Array(this.#memory().buffer);
    let len = 0;
    while (p + len < mem.length && mem[p + len] !== 0) ++len;
    return this.#decode(mem.subarray(p, p + len));
  }
  #str(ptr, len) { return this.#decode(this.#bytes(ptr, len)); }

  #targetOf(fbId) {
    const fb = this.#framebuffers.get(fbId);
    if (!fb) return null;
    if (fb.colorRb) return this.#renderbuffers.get(fb.colorRb) || null;
    if (fb.colorTex) return this.#textures.get(fb.colorTex) || null;
    return null;
  }

  #currentTarget() {
    return this.#targetOf(this.#boundFb);
  }

  #ensureBlitPipeline() {
    if (this.#blitPipeline) return this.#blitPipeline;
    const wgsl = `
      struct BlitRect { uv: vec4<f32> };
      @group(0) @binding(0) var<uniform> rect: BlitRect;
      @group(0) @binding(1) var srcTex: texture_2d<f32>;
      @group(0) @binding(2) var srcSamp: sampler;
      struct VSOut { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
      @vertex fn vs(@builtin(vertex_index) vid: u32) -> VSOut {
        let p = array<vec2<f32>, 3>(vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
        let t = array<vec2<f32>, 3>(vec2(0.0, 0.0), vec2(2.0, 0.0), vec2(0.0, 2.0));
        var o: VSOut;
        o.pos = vec4(p[vid], 0.0, 1.0);
        o.uv = mix(rect.uv.xy, rect.uv.zw, t[vid]);
        return o;
      }
      @fragment fn fs(in: VSOut) -> @location(0) vec4<f32> {
        return textureSample(srcTex, srcSamp, in.uv);
      }
    `;
    const mod = this.#device.createShaderModule({code: wgsl});
    this.#blitPipeline = this.#device.createRenderPipeline({
      layout: 'auto',
      vertex: {module: mod, entryPoint: 'vs'},
      fragment: {module: mod, entryPoint: 'fs', targets: [{format: 'rgba8unorm'}]},
      primitive: {topology: 'triangle-list', cullMode: 'none'},
    });
    this.#blitUbo = this.#device.createBuffer({size: 16, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST});
    this.#blitLinearSampler = this.#device.createSampler({magFilter: 'linear', minFilter: 'linear', addressModeU: 'clamp-to-edge', addressModeV: 'clamp-to-edge'});
    this.#blitNearestSampler = this.#device.createSampler({magFilter: 'nearest', minFilter: 'nearest', addressModeU: 'clamp-to-edge', addressModeV: 'clamp-to-edge'});
    return this.#blitPipeline;
  }

  #ensureDepth(target) {
    if (!target || target.width <= 0 || target.height <= 0) return null;
    if (target.depthTexture && target.depthW === target.width && target.depthH === target.height) {
      return target.depthTexture;
    }
    target.depthTexture?.destroy();
    target.depthTexture = this.#device.createTexture({
      size: [target.width, target.height],
      format: 'depth24plus-stencil8',
      usage: GPUTextureUsage.RENDER_ATTACHMENT,
    });
    target.depthView = target.depthTexture.createView();
    target.depthW = target.width;
    target.depthH = target.height;
    return target.depthTexture;
  }

  #endPass() {
    if (this.#activePass) {
      this.#activePass.end();
      this.#activePass = null;
      this.#activeTarget = null;
      this.#activePipeline = null;
    }
  }

  #flushFrame() {
    this.#endPass();
    if (!this.#activeEnc) return;
    if (this.#uboRingPos > 0) {
      this.#device.queue.writeBuffer(this.#uboRingGpu, 0, this.#uboRingCpu, 0, this.#uboRingPos);
      this.#uboRingPos = 0;
    }
    this.#uboEpoch++;
    this.#device.queue.submit([this.#activeEnc.finish()]);
    this.#activeEnc = null;
    this.stats.submits++;
  }

  #allocUboSlice(srcBytes) {
    const aligned = (srcBytes.byteLength + 255) & ~255;
    if (this.#uboRingPos + aligned > this.#uboRingCap) {
      this.#flushFrame();
    }
    const off = this.#uboRingPos;
    this.#uboRingCpu.set(srcBytes, off);
    this.#uboRingPos = off + aligned;
    return off;
  }

  #acquireReadStaging(minSize) {
    const want = Math.max(4096, (minSize + 4095) & ~4095);
    let bestIdx = -1;
    let bestSize = Infinity;
    for (let i = 0; i < this.#readStagingPool.length; ++i) {
      const b = this.#readStagingPool[i];
      if (b.size >= want && b.size < bestSize && b.size <= want * 4) {
        bestIdx = i;
        bestSize = b.size;
      }
    }
    if (bestIdx >= 0) {
      this.stats.stagingHits++;
      return this.#readStagingPool.splice(bestIdx, 1)[0];
    }
    this.stats.stagingMisses++;
    return this.#device.createBuffer({
      size: want,
      usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ,
    });
  }

  #releaseReadStaging(buf) {
    if (!buf) return;
    if (this.#readStagingPool.length >= 4) {
      const drop = this.#readStagingPool.shift();
      try { drop.destroy(); } catch {}
    }
    this.#readStagingPool.push(buf);
  }

  #ensurePass(target, clearColor = false, clearDepth = false) {
    if (!clearColor && !clearDepth && this.#activePass && this.#activeTarget === target) {
      return this.#activePass;
    }
    this.#endPass();
    if (!this.#activeEnc) this.#activeEnc = this.#device.createCommandEncoder();
    const depthTex = this.#ensureDepth(target);
    if (!target.view) target.view = target.texture.createView();
    const passDesc = {
      colorAttachments: [{
        view: target.view,
        loadOp: clearColor ? 'clear' : 'load',
        storeOp: 'store',
        clearValue: clearColor ? this.#clearColor : undefined,
      }],
    };
    if (depthTex) {
      if (!target.depthView) target.depthView = depthTex.createView();
      passDesc.depthStencilAttachment = {
        view: target.depthView,
        depthLoadOp: clearDepth ? 'clear' : 'load',
        depthStoreOp: 'store',
        depthClearValue: clearDepth ? this.#clearDepth : undefined,
        stencilLoadOp: 'load',
        stencilStoreOp: 'store',
      };
    }
    this.#activePass = this.#activeEnc.beginRenderPass(passDesc);
    this.#activeTarget = target;
    this.#activePipeline = null;
    this.#passVpX = -1; this.#passVpY = -1; this.#passVpW = -1; this.#passVpH = -1;
    this.#passScX = -1; this.#passScY = -1; this.#passScW = -1; this.#passScH = -1;
    this.#passVbs.length = 0;
    this.stats.passes++;
    return this.#activePass;
  }

  #glString(name, index) {
    if (index >= 0) return null;
    switch (name) {
    case GL.VENDOR: return 'vmia';
    case GL.RENDERER: return this.rendererName;
    case GL.VERSION: return '3.3 (vmia WebGPU)';
    case GL.SHADING_LANGUAGE_VERSION: return '3.30 (vmia WebGPU)';
    case GL.EXTENSIONS: return 'GL_ARB_framebuffer_object GL_EXT_framebuffer_object GL_EXT_framebuffer_blit';
    default: return null;
    }
  }

  #writeUniform(loc, writer) {
    const p = this.#programs.get(this.#usedProgram);
    if (!p || !p.linked || loc <= 0) return;
    const entry = p.uniformLocs[loc];
    if (!entry) return;
    for (const f of entry.fields) {
      if ((f.stage_mask & 1) && p.vsUboView && f.offset + f.size <= p.vsUboData.byteLength) {
        writer(p.vsUboView, f.offset, f.kind);
        p.vsUboDirty = true;
      }
      if ((f.stage_mask & 2) && p.fsUboView && f.offset + f.size <= p.fsUboData.byteLength) {
        writer(p.fsUboView, f.offset, f.kind);
        p.fsUboDirty = true;
      }
    }
  }

  #currentElemBuf() {
    return (this.#vaos.get(this.#boundVao) || this.#vaos.get(0))?.elemBuf || 0;
  }

  #getSampler(texObj) {
    if (!texObj) return this.#defaultSampler;
    const mag = texObj.magFilter || 'linear';
    const min = texObj.minFilter || 'linear';
    const wu = texObj.wrapS || 'repeat';
    const wv = texObj.wrapT || 'repeat';
    const key = `${mag}|${min}|${wu}|${wv}`;
    let s = this.#samplerCache.get(key);
    if (!s) {
      s = this.#device.createSampler({magFilter: mag, minFilter: min, addressModeU: wu, addressModeV: wv});
      this.#samplerCache.set(key, s);
    }
    return s;
  }

  #fallbackViewFor(sampleType) {
    if (sampleType === 'uint') return this.#fallbackUintTexView;
    if (sampleType === 'sint') return this.#fallbackSintTexView;
    if (sampleType === 'unfilterable-float') return this.#fallbackFloatTexView;
    return this.#fallbackTexView;
  }

  #uploadTbo(texObj, buf, internalFmt) {
    if (!texObj || !buf?.cpuData || buf.cpuData.byteLength === 0) return;
    const raw = buf.cpuData;
    let gpuFmt = 'rgba32float';
    let srcStride = 16;
    let dstStride = 16;
    let expandRgb32f = false;
    switch (internalFmt) {
    case 0x8814: /* GL_RGBA32F */ gpuFmt = 'rgba32float'; srcStride = 16; dstStride = 16; break;
    case 0x8815: /* GL_RGB32F */  gpuFmt = 'rgba32float'; srcStride = 12; dstStride = 16; expandRgb32f = true; break;
    case 0x8230: /* GL_RG32F */   gpuFmt = 'rg32float';   srcStride = 8;  dstStride = 8;  break;
    case 0x822E: /* GL_R32F */    gpuFmt = 'r32float';    srcStride = 4;  dstStride = 4;  break;
    case 0x8058: /* GL_RGBA8 */   gpuFmt = 'rgba8unorm';  srcStride = 4;  dstStride = 4;  break;
    case 0x8236: /* GL_R32UI */   gpuFmt = 'r32uint';     srcStride = 4;  dstStride = 4;  break;
    case 0x8238: /* GL_RG32UI */  gpuFmt = 'rg32uint';    srcStride = 8;  dstStride = 8;  break;
    case 0x8D70: /* GL_RGBA32UI */gpuFmt = 'rgba32uint';  srcStride = 16; dstStride = 16; break;
    case 0x8235: /* GL_R32I */    gpuFmt = 'r32sint';     srcStride = 4;  dstStride = 4;  break;
    case 0x8D82: /* GL_RGBA32I */ gpuFmt = 'rgba32sint';  srcStride = 16; dstStride = 16; break;
    default: break;
    }
    const numTexels = Math.max(1, Math.floor(raw.byteLength / srcStride));
    const width = 4096;
    const height = Math.max(1, Math.ceil(numTexels / width));
    const bytesPerRow = width * dstStride;
    const padded = new Uint8Array(bytesPerRow * height);
    if (expandRgb32f) {
      const srcF = new Float32Array(raw.buffer, raw.byteOffset, Math.floor(raw.byteLength / 4));
      const dstF = new Float32Array(padded.buffer);
      for (let i = 0; i < numTexels; ++i) {
        dstF[i * 4 + 0] = srcF[i * 3 + 0];
        dstF[i * 4 + 1] = srcF[i * 3 + 1];
        dstF[i * 4 + 2] = srcF[i * 3 + 2];
        dstF[i * 4 + 3] = 1.0;
      }
    } else {
      padded.set(raw.subarray(0, Math.min(raw.byteLength, padded.byteLength)));
    }
    if (this.#activeEnc) this.#flushFrame();
    if (texObj.texture) {
      const old = texObj.texture;
      this.#device.queue.onSubmittedWorkDone().then(() => old.destroy());
    }
    texObj.width = width;
    texObj.height = height;
    texObj.tboFmt = internalFmt;
    texObj.gpuFormat = gpuFmt;
    texObj.texture = this.#device.createTexture({
      size: [width, height],
      format: gpuFmt,
      usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
    });
    texObj.view = texObj.texture.createView();
    texObj.ver = this.#texVerSeq++;
    this.#device.queue.writeTexture(
      {texture: texObj.texture},
      padded,
      {bytesPerRow, rowsPerImage: height},
      [width, height],
    );
  }

  texBuffer(target, internalFmt, hostBufId = 0) {
    const texId = this.#boundTboTex.get(this.#activeTexUnit) || this.#boundTex.get(this.#activeTexUnit) || 0;
    const texObj = this.#textures.get(texId);
    const bufId = hostBufId || this.#boundTexBuf;
    const buf = this.#buffers.get(bufId);
    if (!texObj || !buf) return;
    texObj.tboBufId = bufId;
    texObj.tboFmt = internalFmt;
    this.#uploadTbo(texObj, buf, internalFmt);
  }

  drawArraysInstanced(mode, first, count, instanceCount) {
    if (instanceCount > 0) this.#executeDraw(mode, count, first, false, GL.UNSIGNED_INT, instanceCount);
  }

  drawElementsInstanced(mode, count, type, offset, instanceCount) {
    if (instanceCount > 0) this.#executeDraw(mode, count, offset, true, type, instanceCount);
  }

  vertexAttribIPointer(idx, size, type, stride, offset) {
    const vao = this.#vaos.get(this.#boundVao) || this.#vaos.get(0);
    if (!vao) return;
    const a = vao.attribs.get(idx) || {enabled: false, divisor: 0};
    a.bufferId = this.#boundArrayBuf;
    a.size = size;
    a.type = type;
    a.normalized = false;
    a.isInt = true;
    a.stride = stride || size * elemBytesOf(type);
    a.offset = offset;
    vao.attribs.set(idx, a);
  }

  vertexAttribDivisor(idx, divisor) {
    const vao = this.#vaos.get(this.#boundVao) || this.#vaos.get(0);
    if (!vao) return;
    const a = vao.attribs.get(idx) || {enabled: false, bufferId: 0, size: 4, type: GL.FLOAT, normalized: false, isInt: false, stride: 0, offset: 0};
    a.divisor = divisor >>> 0;
    vao.attribs.set(idx, a);
  }

  depthMask(flag) {
    this.#depthMask = Boolean(flag);
  }

  uniform2i(loc, v0, v1) {
    this.#writeUniform(loc, (view, off, kind) => {
      if (kind === 'vec2f') {
        view.setFloat32(off, v0, true);
        view.setFloat32(off + 4, v1, true);
      } else {
        view.setInt32(off, v0 | 0, true);
        view.setInt32(off + 4, v1 | 0, true);
      }
    });
  }

  #executeDraw(mode, count, firstOrOffset, indexed, indexType, instanceCount = 1) {
    const target = this.#currentTarget();
    const prog = this.#programs.get(this.#usedProgram);
    const vao = this.#vaos.get(this.#boundVao) || this.#vaos.get(0);
    if (!target?.texture || !prog?.linked || !vao || count <= 0 || instanceCount <= 0) return;

    // Group enabled attributes by (bufferId, stride, stepMode) into WebGPU vertex buffer slots.
    const slotMap = new Map();
    const slots = [];
    for (const [loc, a] of vao.attribs.entries()) {
      if (!a.enabled || !a.bufferId) continue;
      if (!prog.attribLocs.has(loc)) continue;
      const stepMode = a.divisor ? 'instance' : 'vertex';
      const key = `${a.bufferId}:${a.stride}:${stepMode}`;
      let slot = slotMap.get(key);
      if (!slot) {
        slot = {bufferId: a.bufferId, arrayStride: a.stride, stepMode, attributes: []};
        slotMap.set(key, slot);
        slots.push(slot);
      }
      let fmt = vertexFormatOf(a.size, a.type, a.normalized, Boolean(a.isInt));
      const wantSigned = prog.attribSigned?.get(loc);
      if (wantSigned === true && fmt.startsWith('uint')) fmt = 's' + fmt.slice(1);
      else if (wantSigned === false && fmt.startsWith('sint')) fmt = 'u' + fmt.slice(1);
      slot.attributes.push({
        shaderLocation: loc,
        offset: a.offset,
        format: fmt,
      });
    }

    // If the shader expects vertex attributes that aren't bound, skip safely instead of triggering WebGPU validation error.
    const providedLocs = new Set();
    for (const s of slots) for (const attr of s.attributes) providedLocs.add(attr.shaderLocation);
    for (const reqLoc of prog.attribLocs) {
      if (!providedLocs.has(reqLoc)) return;
    }

    const depthTex = this.#ensureDepth(target);
    const topology = topologyOf(mode);
    const stripIndexFormat = (topology === 'triangle-strip' || topology === 'line-strip')
      ? ((indexType === GL.UNSIGNED_SHORT || indexType === GL.UNSIGNED_BYTE) ? 'uint16' : 'uint32')
      : undefined;
    const depthWrite = this.#depthTest && this.#depthMask && (!this.#blend || instanceCount > 1);
    const activeCull = this.#cullFace ? this.#cullMode : 'none';
    const activeDepthCmp = this.#depthTest ? this.#depthFunc : 'always';
    let layoutKey = '';
    for (let i = 0; i < slots.length; ++i) {
      const s = slots[i];
      layoutKey += `;${s.arrayStride},${s.stepMode === 'instance' ? 1 : 0}`;
      for (let j = 0; j < s.attributes.length; ++j) {
        const a = s.attributes[j];
        layoutKey += `:${a.shaderLocation},${a.format},${a.offset}`;
      }
    }
    const pipeKey = `${topology}|${activeDepthCmp}|${depthWrite ? 1 : 0}|${this.#blend ? `${this.#blendSrc},${this.#blendDst}` : '0'}|${activeCull}|${this.#colorWriteMask}|${stripIndexFormat || ''}${layoutKey}`;
    let pipeline = prog.pipelines.get(pipeKey);
    if (!pipeline) {
      try {
        pipeline = this.#device.createRenderPipeline({
          layout: prog.pipelineLayout,
          vertex: {
            module: prog.vsModule,
            entryPoint: 'main',
            buffers: slots.map(s => ({arrayStride: s.arrayStride, stepMode: s.stepMode, attributes: s.attributes})),
          },
          fragment: {
            module: prog.fsModule,
            entryPoint: 'main',
            targets: [{
              format: 'rgba8unorm',
              writeMask: this.#colorWriteMask,
              blend: this.#blend ? {
                color: {srcFactor: this.#blendSrc, dstFactor: this.#blendDst, operation: 'add'},
                alpha: {srcFactor: this.#blendSrc === 'src-alpha' ? 'one' : this.#blendSrc, dstFactor: this.#blendDst, operation: 'add'},
              } : undefined,
            }],
          },
          primitive: {
            topology,
            stripIndexFormat,
            // Keep cullMode 'none' until glFrontFace is wired (avoids culling CW/mirrored meshes & build plate).
            cullMode: 'none',
          },
          depthStencil: depthTex ? {
            format: 'depth24plus-stencil8',
            depthWriteEnabled: depthWrite,
            depthCompare: activeDepthCmp,
          } : undefined,
        });
        prog.pipelines.set(pipeKey, pipeline);
      } catch (err) {
        console.warn('vmia: WebGPUGl createRenderPipeline failed:', err);
        return;
      }
    }

    // Allocate UBO slices from per-frame dynamic ring buffer (skip memcpy when uniforms unchanged in same epoch)
    const hasVs = prog.vsUboSize > 0;
    const hasFs = prog.fsUboSize > 0;
    let vsOff = 0, fsOff = 0;
    if (hasVs) {
      if (prog.vsUboDirty || prog.vsUboEpoch !== this.#uboEpoch) {
        prog.vsUboSlice = this.#allocUboSlice(prog.vsUboData);
        prog.vsUboEpoch = this.#uboEpoch;
        prog.vsUboDirty = false;
      }
      vsOff = prog.vsUboSlice;
    }
    if (hasFs) {
      if (prog.fsUboDirty || prog.fsUboEpoch !== this.#uboEpoch) {
        const prevEpoch = this.#uboEpoch;
        prog.fsUboSlice = this.#allocUboSlice(prog.fsUboData);
        prog.fsUboEpoch = this.#uboEpoch;
        prog.fsUboDirty = false;
        if (hasVs && this.#uboEpoch !== prevEpoch) {
          // Ring flushed while allocating fs slice; re-upload vs slice into the new epoch.
          prog.vsUboSlice = this.#allocUboSlice(prog.vsUboData);
          prog.vsUboEpoch = this.#uboEpoch;
          vsOff = prog.vsUboSlice;
        }
      }
      fsOff = prog.fsUboSlice;
    }
    let dynOffsets;
    if (hasVs && hasFs) {
      this.#dynOff2[0] = vsOff; this.#dynOff2[1] = fsOff; dynOffsets = this.#dynOff2;
    } else if (hasVs) {
      this.#dynOff1[0] = vsOff; dynOffsets = this.#dynOff1;
    } else if (hasFs) {
      this.#dynOff1[0] = fsOff; dynOffsets = this.#dynOff1;
    } else {
      dynOffsets = this.#dynOff0;
    }

    // Lookup or create cached GPUBindGroup keyed by bound texture versions
    let bindGroup = null;
    if (prog.bindGroupLayout) {
      let bgKey = '';
      if (prog.textures.length > 0) {
        for (let i = 0; i < prog.textures.length; ++i) {
          const t = prog.textures[i];
          const unit = t.unit || 0;
          const texId = t.sampler_binding < 0
            ? (this.#boundTboTex.get(unit) || this.#boundTex.get(unit) || 0)
            : (this.#boundTex.get(unit) || 0);
          const texObj = this.#textures.get(texId);
          bgKey += (i ? ',' : '') + (texObj?.ver || 0) + (t.sampler_binding >= 0 && texObj?.skey ? `:${texObj.skey}` : '');
        }
      }
      bindGroup = prog.bindGroups.get(bgKey);
      if (bindGroup) {
        this.stats.bgHits++;
      } else {
        this.stats.bgMisses++;
        const entries = [];
        if (prog.vsUboSize > 0) {
          entries.push({binding: 0, resource: {buffer: this.#uboRingGpu, offset: 0, size: prog.vsUboSize}});
        }
        if (prog.fsUboSize > 0) {
          entries.push({binding: 1, resource: {buffer: this.#uboRingGpu, offset: 0, size: prog.fsUboSize}});
        }
        for (const t of prog.textures) {
          const unit = t.unit || 0;
          const texId = t.sampler_binding < 0
            ? (this.#boundTboTex.get(unit) || this.#boundTex.get(unit) || 0)
            : (this.#boundTex.get(unit) || 0);
          const texObj = this.#textures.get(texId);
          const view = texObj?.view || (texObj?.texture ? (texObj.view = texObj.texture.createView()) : this.#fallbackViewFor(t.sample_type));
          entries.push({binding: t.tex_binding, resource: view});
          if (t.sampler_binding >= 0) {
            entries.push({binding: t.sampler_binding, resource: this.#getSampler(texObj)});
          }
        }
        bindGroup = this.#device.createBindGroup({layout: prog.bindGroupLayout, entries});
        if (prog.bindGroups.size >= 128) prog.bindGroups.clear();
        prog.bindGroups.set(bgKey, bindGroup);
      }
    }

    const pass = this.#ensurePass(target, false, false);
    if (this.#viewport.w > 0 && this.#viewport.h > 0) {
      const vx = Math.max(0, this.#viewport.x);
      const glVy = target.height - (this.#viewport.y + this.#viewport.h);
      const vy = Math.max(0, glVy);
      const vw = Math.min(this.#viewport.w, target.width - vx);
      const vh = Math.min(this.#viewport.h - (vy - glVy), target.height - vy);
      if (vw > 0 && vh > 0 && (vx !== this.#passVpX || vy !== this.#passVpY || vw !== this.#passVpW || vh !== this.#passVpH)) {
        pass.setViewport(vx, vy, vw, vh, 0, 1);
        this.#passVpX = vx; this.#passVpY = vy; this.#passVpW = vw; this.#passVpH = vh;
      }
    }
    let scX = 0, scY = 0, scW = target.width, scH = target.height;
    if (this.#scissorTest && this.#scissor) {
      // OpenGL glScissor origin is bottom-left; WebGPU setScissorRect origin is top-left.
      const sx0 = Math.max(0, this.#scissor.x);
      const sy0 = Math.max(0, target.height - (this.#scissor.y + this.#scissor.h));
      const sx1 = Math.min(target.width, this.#scissor.x + this.#scissor.w);
      const sy1 = Math.min(target.height, target.height - this.#scissor.y);
      if (sx1 <= sx0 || sy1 <= sy0) return;
      scX = sx0; scY = sy0; scW = sx1 - sx0; scH = sy1 - sy0;
    }
    if (scX !== this.#passScX || scY !== this.#passScY || scW !== this.#passScW || scH !== this.#passScH) {
      pass.setScissorRect(scX, scY, scW, scH);
      this.#passScX = scX; this.#passScY = scY; this.#passScW = scW; this.#passScH = scH;
    }
    if (this.#activePipeline !== pipeline) {
      pass.setPipeline(pipeline);
      this.#activePipeline = pipeline;
    }
    if (bindGroup) pass.setBindGroup(0, bindGroup, dynOffsets);
    for (let i = 0; i < slots.length; ++i) {
      const b = this.#buffers.get(slots[i].bufferId);
      if (b?.gpuBuffer && this.#passVbs[i] !== b.gpuBuffer) {
        pass.setVertexBuffer(i, b.gpuBuffer);
        this.#passVbs[i] = b.gpuBuffer;
      }
    }
    if (indexed) {
      const eb = this.#buffers.get(this.#currentElemBuf());
      if (eb?.gpuBuffer) {
        if (indexType === GL.UNSIGNED_BYTE && eb.cpuData) {
          if (!eb.gpuBufferU16) {
            const u16 = new Uint16Array(eb.cpuData.length);
            for (let i = 0; i < eb.cpuData.length; ++i) u16[i] = eb.cpuData[i];
            const byteLen = (u16.byteLength + 3) & ~3;
            eb.gpuBufferU16 = this.#device.createBuffer({
              size: Math.max(4, byteLen),
              usage: GPUBufferUsage.INDEX | GPUBufferUsage.COPY_DST,
            });
            const padded = new Uint8Array(Math.max(4, byteLen));
            padded.set(new Uint8Array(u16.buffer));
            this.#device.queue.writeBuffer(eb.gpuBufferU16, 0, padded);
          }
          pass.setIndexBuffer(eb.gpuBufferU16, 'uint16');
          pass.drawIndexed(count, instanceCount, firstOrOffset, 0, 0);
        } else {
          const fmt = indexType === GL.UNSIGNED_SHORT ? 'uint16' : 'uint32';
          const elemSz = indexType === GL.UNSIGNED_SHORT ? 2 : 4;
          pass.setIndexBuffer(eb.gpuBuffer, fmt);
          pass.drawIndexed(count, instanceCount, Math.floor(firstOrOffset / elemSz), 0, 0);
        }
      }
    } else {
      pass.draw(count, instanceCount, firstOrOffset, 0);
    }
    this.stats.draws++;
  }

  imports(memory, wake) {
    this.#memory = memory;
    this.#wake = wake;
    const api = {
      // Context lifecycle: reject shared==0 (virglrenderer probe) so start_gpu uses host_gles directly.
      vmia_context_create: (major, minor, shared) => (shared ? this.#nextCtx++ : 0),
      vmia_context_destroy: () => {},
      vmia_make_current: () => 0,
      vmia_gpu_async_pending: () => (this.#pendingReads > 0 ? 1 : 0),
      vmia_string: (name, index, at, capacity) => {
        const text = this.#glString(name, index);
        if (text === null) return -1;
        const bytes = new TextEncoder().encode(text);
        if (at && capacity >= bytes.length) this.#bytes(at, bytes.length).set(bytes);
        return bytes.length;
      },

      glGetError: () => {
        const e = this.#error;
        this.#error = 0;
        return e;
      },
      glGetIntegerv: (pname, outPtr) => {
        if (!outPtr) return;
        const maxTex = Math.min(this.#device?.limits?.maxTextureDimension2D || 8192, 8192);
        switch (pname) {
        case 0x0D33: /* GL_MAX_TEXTURE_SIZE */
        case 0x84E8: /* GL_MAX_RENDERBUFFER_SIZE */
          this.#i32(outPtr, 1)[0] = maxTex;
          break;
        case 0x0D3A: /* GL_MAX_VIEWPORT_DIMS */
          this.#i32(outPtr, 2).set([maxTex, maxTex]);
          break;
        case 0x0BA2: /* GL_VIEWPORT */
          this.#i32(outPtr, 4).set([this.#viewport.x, this.#viewport.y, this.#viewport.w, this.#viewport.h]);
          break;
        case 0x821B: /* GL_MAJOR_VERSION */
        case 0x821C: /* GL_MINOR_VERSION */
          this.#i32(outPtr, 1)[0] = 3;
          break;
        case 0x8869: /* GL_MAX_VERTEX_ATTRIBS */
        case 0x8872: /* GL_MAX_TEXTURE_IMAGE_UNITS */
        case 0x8B4C: /* GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS */
          this.#i32(outPtr, 1)[0] = 16;
          break;
        case 0x8B4D: /* GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS */
          this.#i32(outPtr, 1)[0] = 32;
          break;
        case 0x8D57: /* GL_MAX_SAMPLES */
          this.#i32(outPtr, 1)[0] = 4;
          break;
        case 0x8CA6: /* GL_FRAMEBUFFER_BINDING */
          this.#i32(outPtr, 1)[0] = this.#boundFb;
          break;
        case 0x8B8D: /* GL_CURRENT_PROGRAM */
          this.#i32(outPtr, 1)[0] = this.#usedProgram;
          break;
        case 0x8069: /* GL_TEXTURE_BINDING_2D */
          this.#i32(outPtr, 1)[0] = this.#boundTex.get(this.#activeTexUnit) || 0;
          break;
        case 0x8894: /* GL_ARRAY_BUFFER_BINDING */
          this.#i32(outPtr, 1)[0] = this.#boundArrayBuf;
          break;
        case 0x8895: /* GL_ELEMENT_ARRAY_BUFFER_BINDING */
          this.#i32(outPtr, 1)[0] = this.#currentElemBuf();
          break;
        case 0x85B5: /* GL_VERTEX_ARRAY_BINDING */
          this.#i32(outPtr, 1)[0] = this.#boundVao;
          break;
        default:
          this.#i32(outPtr, 1)[0] = 0;
          break;
        }
      },
      glFlush: () => {},
      glFinish: () => { this.#flushFrame(); },

      glViewport: (x, y, w, h) => { this.#viewport = {x, y, w, h}; },
      glScissor: (x, y, w, h) => { this.#scissor = {x: x | 0, y: y | 0, w: Math.max(0, w | 0), h: Math.max(0, h | 0)}; },
      glEnable: cap => {
        if (cap === GL.DEPTH_TEST) this.#depthTest = true;
        else if (cap === GL.BLEND) this.#blend = true;
        else if (cap === GL.CULL_FACE) this.#cullFace = true;
        else if (cap === 0x0C11 /* GL_SCISSOR_TEST */) this.#scissorTest = true;
      },
      glDisable: cap => {
        if (cap === GL.DEPTH_TEST) this.#depthTest = false;
        else if (cap === GL.BLEND) this.#blend = false;
        else if (cap === GL.CULL_FACE) this.#cullFace = false;
        else if (cap === 0x0C11 /* GL_SCISSOR_TEST */) this.#scissorTest = false;
      },
      glBlendFunc: (sfactor, dfactor) => {
        const mapFactor = f => {
          switch (f) {
            case 0: return 'zero';
            case 1: return 'one';
            case 0x0300: return 'src';
            case 0x0301: return 'one-minus-src';
            case 0x0302: return 'src-alpha';
            case 0x0303: return 'one-minus-src-alpha';
            case 0x0304: return 'dst-alpha';
            case 0x0305: return 'one-minus-dst-alpha';
            case 0x0306: return 'dst';
            case 0x0307: return 'one-minus-dst';
            case 0x0308: return 'src-alpha-saturated';
            default: return 'src-alpha';
          }
        };
        this.#blendSrc = mapFactor(sfactor);
        this.#blendDst = mapFactor(dfactor);
      },
      glDepthFunc: func => {
        switch (func) {
          case 0x0200: this.#depthFunc = 'never'; break;
          case 0x0201: this.#depthFunc = 'less'; break;
          case 0x0202: this.#depthFunc = 'equal'; break;
          case 0x0203: this.#depthFunc = 'less-equal'; break;
          case 0x0204: this.#depthFunc = 'greater'; break;
          case 0x0205: this.#depthFunc = 'not-equal'; break;
          case 0x0206: this.#depthFunc = 'greater-equal'; break;
          case 0x0207: this.#depthFunc = 'always'; break;
        }
      },
      glCullFace: mode => {
        if (mode === 0x0404 /* GL_FRONT */) this.#cullMode = 'front';
        else if (mode === 0x0405 /* GL_BACK */) this.#cullMode = 'back';
        else this.#cullMode = 'none';
      },
      glClearDepthf: d => { this.#clearDepth = Math.max(0, Math.min(1, d)); },
      glClearStencil: () => {},
      glClearColor: (r, g, b, a) => { this.#clearColor = {r, g, b, a}; },
      glClear: mask => {
        const target = this.#currentTarget();
        if (!target?.texture) return;
        const clearColor = Boolean(mask & GL.COLOR_BUFFER_BIT);
        const clearDepth = Boolean(mask & GL.DEPTH_BUFFER_BIT);
        if (!clearColor && !clearDepth) return;
        // Opens a batched RenderPass with clear loadOp; subsequent draws on target reuse it!
        this.#ensurePass(target, clearColor, clearDepth);
      },

      glGenRenderbuffers: (n, outPtr) => {
        const out = this.#u32(outPtr, n);
        for (let i = 0; i < n; ++i) {
          const id = this.#nextId++;
          this.#renderbuffers.set(id, {width: 0, height: 0, format: 0, texture: null, depthTexture: null});
          out[i] = id;
        }
      },
      glDeleteRenderbuffers: (n, ptr) => {
        if (this.#activeEnc) this.#flushFrame();
        const ids = this.#u32(ptr, n);
        for (let i = 0; i < n; ++i) {
          const rb = this.#renderbuffers.get(ids[i]);
          if (rb?.texture) { const old = rb.texture; this.#device.queue.onSubmittedWorkDone().then(() => old.destroy()); }
          if (rb?.depthTexture) { const old = rb.depthTexture; this.#device.queue.onSubmittedWorkDone().then(() => old.destroy()); }
          this.#renderbuffers.delete(ids[i]);
        }
      },
      glBindRenderbuffer: (target, id) => { this.#boundRb = id; },
      glRenderbufferStorage: (target, format, width, height) => {
        const rb = this.#renderbuffers.get(this.#boundRb);
        if (!rb || width <= 0 || height <= 0) return;
        if (this.#activeEnc) this.#flushFrame();
        if (rb.texture) { const old = rb.texture; this.#device.queue.onSubmittedWorkDone().then(() => old.destroy()); }
        if (rb.depthTexture) { const old = rb.depthTexture; this.#device.queue.onSubmittedWorkDone().then(() => old.destroy()); }
        // Keep rb.frontTexture intact until exportedTexture() snapshots & replaces it,
        // so screen.mjs never submits a render pass referencing a destroyed texture.
        rb.depthTexture = null;
        rb.depthView = null;
        rb.width = width;
        rb.height = height;
        rb.format = format;
        rb.texture = this.#device.createTexture({
          size: [width, height],
          format: 'rgba8unorm',
          usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_SRC | GPUTextureUsage.COPY_DST,
        });
        rb.view = rb.texture.createView();
      },

      glGenFramebuffers: (n, outPtr) => {
        const out = this.#u32(outPtr, n);
        for (let i = 0; i < n; ++i) {
          const id = this.#nextId++;
          this.#framebuffers.set(id, {colorRb: 0, colorTex: 0});
          out[i] = id;
        }
      },
      glDeleteFramebuffers: (n, ptr) => {
        const ids = this.#u32(ptr, n);
        for (let i = 0; i < n; ++i) this.#framebuffers.delete(ids[i]);
      },
      glBindFramebuffer: (target, id) => {
        if (target === 0x8CA8 /* GL_READ_FRAMEBUFFER */) {
          this.#boundReadFb = id;
          return;
        }
        if (target === 0x8CA9 /* GL_DRAW_FRAMEBUFFER */) {
          if (this.#boundFb !== id) {
            this.#endPass();
            this.#boundFb = id;
          }
          return;
        }
        this.#boundReadFb = id;
        if (this.#boundFb !== id) {
          this.#endPass();
          this.#boundFb = id;
        }
      },
      glBlitFramebuffer: (sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter) => {
        if (!(mask & GL.COLOR_BUFFER_BIT)) return;
        this.#flushFrame();
        const src = this.#targetOf(this.#boundReadFb);
        const dst = this.#targetOf(this.#boundFb);
        if (!src?.texture || !dst?.texture || src.texture === dst.texture) return;
        if (src.width <= 0 || src.height <= 0 || dst.width <= 0 || dst.height <= 0) return;
        const sw = sx1 - sx0, sh = sy1 - sy0, dw = dx1 - dx0, dh = dy1 - dy0;
        if (sw === 0 || sh === 0 || dw === 0 || dh === 0) return;
        // Fast path: 1:1 non-flipped copy via pure GPU copyTextureToTexture (zero shader overhead).
        const srcCanCopy = (src.texture.usage & GPUTextureUsage.COPY_SRC) !== 0;
        const dstCanCopy = (dst.texture.usage & GPUTextureUsage.COPY_DST) !== 0;
        if (srcCanCopy && dstCanCopy && sw > 0 && sh > 0 && sw === dw && sh === dh) {
          let x0 = sx0, y0 = sy0, tx0 = dx0, ty0 = dy0, cw = sw, ch = sh;
          if (x0 < 0) { tx0 -= x0; cw += x0; x0 = 0; }
          if (y0 < 0) { ty0 -= y0; ch += y0; y0 = 0; }
          if (tx0 < 0) { x0 -= tx0; cw += tx0; tx0 = 0; }
          if (ty0 < 0) { y0 -= ty0; ch += ty0; ty0 = 0; }
          cw = Math.min(cw, src.width - x0, dst.width - tx0);
          ch = Math.min(ch, src.height - y0, dst.height - ty0);
          if (cw > 0 && ch > 0) {
            const enc = this.#device.createCommandEncoder();
            enc.copyTextureToTexture(
              {texture: src.texture, origin: [x0, y0, 0]},
              {texture: dst.texture, origin: [tx0, ty0, 0]},
              [cw, ch, 1],
            );
            this.#device.queue.submit([enc.finish()]);
          }
          return;
        }
        // General path: scaling or flipped blit via fullscreen WGSL triangle pass.
        const pipe = this.#ensureBlitPipeline();
        const flipX = (sw < 0) !== (dw < 0);
        const flipY = (sh < 0) !== (dh < 0);
        const sMinX = Math.min(sx0, sx1) / src.width;
        const sMaxX = Math.max(sx0, sx1) / src.width;
        const sMinY = Math.min(sy0, sy1) / src.height;
        const sMaxY = Math.max(sy0, sy1) / src.height;
        const u0 = flipX ? sMaxX : sMinX, u1 = flipX ? sMinX : sMaxX;
        const v0 = flipY ? sMaxY : sMinY, v1 = flipY ? sMinY : sMaxY;
        const dMinX = Math.max(0, Math.min(dx0, dx1));
        const dMinY = Math.max(0, Math.min(dy0, dy1));
        const dMaxX = Math.min(dst.width, Math.max(dx0, dx1));
        const dMaxY = Math.min(dst.height, Math.max(dy0, dy1));
        if (dMaxX <= dMinX || dMaxY <= dMinY) return;
        this.#blitUboData[0] = u0; this.#blitUboData[1] = v0;
        this.#blitUboData[2] = u1; this.#blitUboData[3] = v1;
        this.#device.queue.writeBuffer(this.#blitUbo, 0, this.#blitUboData);
        const isNearest = filter === 0x2600 /* GL_NEAREST */ ? 0 : 1;
        const samp = isNearest === 0 ? this.#blitNearestSampler : this.#blitLinearSampler;
        const srcView = src.view || (src.view = src.texture.createView());
        const dstView = dst.view || (dst.view = dst.texture.createView());
        let pair = this.#blitBindGroups.get(srcView);
        if (!pair) { pair = [null, null]; this.#blitBindGroups.set(srcView, pair); }
        let bg = pair[isNearest];
        if (!bg) {
          bg = this.#device.createBindGroup({
            layout: pipe.getBindGroupLayout(0),
            entries: [
              {binding: 0, resource: {buffer: this.#blitUbo}},
              {binding: 1, resource: srcView},
              {binding: 2, resource: samp},
            ],
          });
          pair[isNearest] = bg;
        }
        const enc = this.#device.createCommandEncoder();
        const pass = enc.beginRenderPass({
          colorAttachments: [{view: dstView, loadOp: 'load', storeOp: 'store'}],
        });
        pass.setViewport(dMinX, dMinY, dMaxX - dMinX, dMaxY - dMinY, 0, 1);
        pass.setScissorRect(dMinX, dMinY, dMaxX - dMinX, dMaxY - dMinY);
        pass.setPipeline(pipe);
        pass.setBindGroup(0, bg);
        pass.draw(3);
        pass.end();
        this.#device.queue.submit([enc.finish()]);
      },
      glFramebufferRenderbuffer: (target, attachment, rbTarget, rbId) => {
        this.#endPass();
        const fb = this.#framebuffers.get(this.#boundFb);
        if (fb && attachment === GL.COLOR_ATTACHMENT0) { fb.colorRb = rbId; fb.colorTex = 0; }
      },
      glFramebufferTexture2D: (target, attachment, textarget, texId, level) => {
        this.#endPass();
        const fb = this.#framebuffers.get(this.#boundFb);
        if (fb && attachment === GL.COLOR_ATTACHMENT0) { fb.colorTex = texId; fb.colorRb = 0; }
      },
      glCheckFramebufferStatus: () => (this.#currentTarget()?.texture ? GL.FRAMEBUFFER_COMPLETE : 0),

      // Textures
      glGenTextures: (n, outPtr) => {
        const out = this.#u32(outPtr, n);
        for (let i = 0; i < n; ++i) {
          const id = this.#nextId++;
          this.#textures.set(id, {texture: null, depthTexture: null, width: 0, height: 0});
          out[i] = id;
        }
      },
      glDeleteTextures: (n, ptr) => {
        if (this.#activeEnc) this.#flushFrame();
        const ids = this.#u32(ptr, n);
        for (let i = 0; i < n; ++i) {
          const t = this.#textures.get(ids[i]);
          if (t?.texture) { const old = t.texture; this.#device.queue.onSubmittedWorkDone().then(() => old.destroy()); }
          if (t?.depthTexture) { const old = t.depthTexture; this.#device.queue.onSubmittedWorkDone().then(() => old.destroy()); }
          this.#textures.delete(ids[i]);
        }
      },
      glActiveTexture: unit => { this.#activeTexUnit = Math.max(0, unit - GL.TEXTURE0); },
      glBindTexture: (target, id) => {
        if (target === GL.TEXTURE_BUFFER) this.#boundTboTex.set(this.#activeTexUnit, id);
        else this.#boundTex.set(this.#activeTexUnit, id);
      },
      glPixelStorei: (pname, param) => {
        if (pname === 0x0CF5 /* GL_UNPACK_ALIGNMENT */) this.#unpackAlignment = (param === 1 || param === 2 || param === 4 || param === 8) ? param : 4;
        else if (pname === 0x0CF2 /* GL_UNPACK_ROW_LENGTH */) this.#unpackRowLength = Math.max(0, param | 0);
        else if (pname === 0x0CF3 /* GL_UNPACK_SKIP_ROWS */) this.#unpackSkipRows = Math.max(0, param | 0);
        else if (pname === 0x0CF4 /* GL_UNPACK_SKIP_PIXELS */) this.#unpackSkipPixels = Math.max(0, param | 0);
      },
      glTexParameteri: (target, pname, param) => {
        const id = this.#boundTex.get(this.#activeTexUnit) || 0;
        const t = this.#textures.get(id);
        if (!t) return;
        const mapFilter = p => (p === 0x2600 || p === 0x2700 || p === 0x2702) ? 'nearest' : 'linear';
        const mapWrap = p => p === 0x812F ? 'clamp-to-edge' : p === 0x8370 ? 'mirror-repeat' : 'repeat';
        if (pname === 0x2800 /* GL_TEXTURE_MAG_FILTER */) t.magFilter = mapFilter(param);
        else if (pname === 0x2801 /* GL_TEXTURE_MIN_FILTER */) t.minFilter = mapFilter(param);
        else if (pname === 0x2802 /* GL_TEXTURE_WRAP_S */) t.wrapS = mapWrap(param);
        else if (pname === 0x2803 /* GL_TEXTURE_WRAP_T */) t.wrapT = mapWrap(param);
        else return;
        t.skey = `${t.magFilter || 'l'}|${t.minFilter || 'l'}|${t.wrapS || 'r'}|${t.wrapT || 'r'}`;
      },
      glTexImage2D: (target, level, internalFmt, w, h, border, fmt, type, pixelsPtr) => {
        if (level !== 0 || w <= 0 || h <= 0) return;
        const id = this.#boundTex.get(this.#activeTexUnit) || 0;
        const t = this.#textures.get(id);
        if (!t) return;
        if (t.texture && this.#activeEnc) this.#flushFrame();
        if (t.texture) { const old = t.texture; this.#device.queue.onSubmittedWorkDone().then(() => old.destroy()); }
        if (t.depthTexture) { const old = t.depthTexture; this.#device.queue.onSubmittedWorkDone().then(() => old.destroy()); }
        t.depthTexture = null;
        t.depthView = null;
        t.width = w;
        t.height = h;
        t.texture = this.#device.createTexture({
          size: [w, h],
          format: 'rgba8unorm',
          usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST | GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_SRC,
        });
        t.view = t.texture.createView();
        t.ver = this.#texVerSeq++;
        if (pixelsPtr) {
          const rgba = this.#unpackRgba8(pixelsPtr, w, h, fmt);
          this.#device.queue.writeTexture({texture: t.texture}, rgba, {bytesPerRow: w * 4}, [w, h]);
        }
      },
      glTexSubImage2D: (target, level, x, y, w, h, fmt, type, pixelsPtr) => {
        if (level !== 0 || w <= 0 || h <= 0 || !pixelsPtr) return;
        const id = this.#boundTex.get(this.#activeTexUnit) || 0;
        const t = this.#textures.get(id);
        if (!t?.texture) return;
        if (this.#activeEnc) this.#flushFrame();
        const rgba = this.#unpackRgba8(pixelsPtr, w, h, fmt);
        this.#device.queue.writeTexture({texture: t.texture, origin: [x, y, 0]}, rgba, {bytesPerRow: w * 4}, [w, h]);
      },

      // Shaders & Programs (compiled together via naga glsl2wgsl.wasm at glLinkProgram)
      glCreateShader: type => {
        const id = this.#nextId++;
        this.#shaders.set(id, {type, source: '', compiled: false, log: ''});
        return id;
      },
      glDeleteShader: id => { this.#shaders.delete(id); },
      glShaderSource: (id, count, strsPtr, lensPtr) => {
        const sh = this.#shaders.get(id);
        if (!sh || count <= 0) return;
        const ptrs = this.#u32(strsPtr, count);
        const lens = lensPtr ? this.#i32(lensPtr, count) : null;
        let full = '';
        for (let i = 0; i < count; ++i) {
          const p = ptrs[i];
          let len = lens ? lens[i] : -1;
          if (len < 0) {
            const mem = new Uint8Array(this.#memory().buffer);
            len = 0;
            while (mem[p + len] !== 0) ++len;
          }
          full += this.#str(p, len);
        }
        if (/^\s*#version\s+(?:1[12345]0|330|4\d\d)\b/.test(full)) {
          const hasSamplerBuf = /\b(?:u|i)?samplerBuffer\b/.test(full);
          full = full
            .replace(/\bsample\b/g, '_vmia_sample')
            .replace(/\b(u|i)?samplerBuffer\b/g, '$1sampler2D');
          if (hasSamplerBuf) {
            full = full.replace(
              /\btexelFetch\s*\(\s*(\w+)\s*,\s*([^,()]+(?:\([^()]*\)[^,()]*)*)\)/g,
              'texelFetch($1, ivec2(($2) & 4095, ($2) >> 12), 0)',
            );
          }
        }
        if (sh.type === GL.VERTEX_SHADER) {
          // Expand `in mat[234] name;` into consecutive `in vecN` columns (WGSL forbids matN entry-point inputs).
          full = full.replace(/(^|\n)[ \t]*(?:layout\s*\([^)]*\)\s*)?in\s+mat([234])\s+(\w+)\s*;/g, (_, nl, dim, name) => {
            const n = Number(dim);
            const cols = Array.from({length: n}, (_, i) => `in vec${n} _vmia_mat${n}_${name}_${i};`);
            const args = Array.from({length: n}, (_, i) => `_vmia_mat${n}_${name}_${i}`).join(', ');
            return `${nl}${cols.join('\n')}\n#define ${name} mat${n}(${args})`;
          });
        }
        // Inline `sampler2D` helper-function parameters (unsupported by naga's Vulkan GLSL texture/sampler splitter).
        {
          const fnRe = /\b(vec[234]|float|void)\s+(\w+)\s*\(\s*(?:(?:in|const)\s+)?sampler2D\s+(\w+)\s*,\s*([^)]*)\)\s*\{/g;
          let m;
          while ((m = fnRe.exec(full)) !== null) {
            const [hdr, ret, fnName, param, restParams] = m;
            const bodyStart = m.index + hdr.length;
            let depth = 1, i = bodyStart;
            while (i < full.length && depth > 0) {
              if (full[i] === '{') depth++;
              else if (full[i] === '}') depth--;
              i++;
            }
            const bodyEnd = i - 1;
            const after = full.slice(bodyEnd + 1);
            const cm = new RegExp(`\\b${fnName}\\s*\\(\\s*(\\w+)\\s*,`).exec(after);
            if (!cm) continue;
            const argName = cm[1];
            const newBody = full.slice(bodyStart, bodyEnd).replace(new RegExp(`\\b${param}\\b`, 'g'), argName);
            const newAfter = after.replace(new RegExp(`\\b${fnName}\\s*\\(\\s*${argName}\\s*,`, 'g'), `${fnName}(`);
            full = full.slice(0, m.index) + `${ret} ${fnName}(${restParams}) {` + newBody + '}' + newAfter;
            fnRe.lastIndex = 0;
          }
        }
        sh.source = full;
      },
      glCompileShader: id => {
        const sh = this.#shaders.get(id);
        if (!sh) return;
        // Full GLSL -> WGSL compilation + cross-stage location matching happens in glLinkProgram via naga.
        sh.compiled = Boolean(sh.source.length > 0 || sh.type === GL.GEOMETRY_SHADER);
        sh.log = sh.compiled ? '' : 'empty shader source';
      },
      glGetShaderiv: (id, pname, outPtr) => {
        const sh = this.#shaders.get(id);
        const out = this.#i32(outPtr, 1);
        if (pname === GL.COMPILE_STATUS) out[0] = sh?.compiled ? 1 : 0;
        else if (pname === GL.INFO_LOG_LENGTH) out[0] = sh ? sh.log.length + 1 : 0;
        else out[0] = 0;
      },
      glGetShaderInfoLog: (id, maxLen, lenPtr, logPtr) => {
        const sh = this.#shaders.get(id);
        const bytes = new TextEncoder().encode(sh?.log || '');
        const n = Math.min(bytes.length, Math.max(0, maxLen - 1));
        if (n) this.#bytes(logPtr, n).set(bytes.subarray(0, n));
        if (maxLen > 0) this.#bytes((logPtr >>> 0) + n, 1)[0] = 0;
        if (lenPtr) this.#i32(lenPtr, 1)[0] = n;
      },

      glCreateProgram: () => {
        const id = this.#nextId++;
        this.#programs.set(id, {
          vsId: 0, fsId: 0, linked: false, log: '',
          vsModule: null, fsModule: null,
          vsUboData: null, vsUboView: null, vsUboGpu: null, vsUboDirty: false,
          fsUboData: null, fsUboView: null, fsUboGpu: null, fsUboDirty: false,
          attribMap: new Map(), attribLocs: new Set(),
          uniformMap: new Map(), uniformLocs: [null],
          textures: [], textureMap: new Map(),
          bindGroupLayout: null, pipelineLayout: null,
          pipelines: new Map(),
        });
        return id;
      },
      glDeleteProgram: id => {
        const p = this.#programs.get(id);
        p?.vsUboGpu?.destroy();
        p?.fsUboGpu?.destroy();
        this.#programs.delete(id);
      },
      glAttachShader: (progId, shId) => {
        const p = this.#programs.get(progId);
        const s = this.#shaders.get(shId);
        if (!p || !s) return;
        if (s.type === GL.VERTEX_SHADER) p.vsId = shId;
        else if (s.type === GL.FRAGMENT_SHADER) p.fsId = shId;
      },
      glLinkProgram: progId => {
        const p = this.#programs.get(progId);
        if (!p) return;
        const vs = this.#shaders.get(p.vsId);
        const fs = this.#shaders.get(p.fsId);
        if (!vs?.source || !fs?.source) {
          p.linked = false;
          p.log = 'missing vertex or fragment shader';
          return;
        }
        const res = this.#compileProgramWasm(vs.source, fs.source);
        if (!res.ok) {
          p.linked = false;
          p.log = res.error || 'glsl2wgsl failed';
          console.warn('vmia: WebGPUGl shader link failed:', p.log);
          return;
        }
        p.vsModule = this.#device.createShaderModule({code: res.vs_wgsl});
        p.fsModule = this.#device.createShaderModule({code: res.fs_wgsl});
        p.vsUboSize = res.vs_ubo_size || 0;
        p.fsUboSize = res.fs_ubo_size || 0;
        if (p.vsUboSize > 0) {
          p.vsUboData = new Uint8Array(p.vsUboSize);
          p.vsUboView = new DataView(p.vsUboData.buffer);
        } else {
          p.vsUboData = null;
          p.vsUboView = null;
        }
        if (p.fsUboSize > 0) {
          p.fsUboData = new Uint8Array(p.fsUboSize);
          p.fsUboView = new DataView(p.fsUboData.buffer);
        } else {
          p.fsUboData = null;
          p.fsUboView = null;
        }
        p.bindGroups = new Map();

        // Reflection: attributes
        p.attribMap.clear();
        p.attribLocs.clear();
        p.attribSigned = new Map();
        for (const a of res.attribs || []) {
          p.attribMap.set(a.name, a.location);
          p.attribLocs.add(a.location);
          const mm = /^_vmia_mat[234]_(\w+)_0$/.exec(a.name);
          if (mm) p.attribMap.set(mm[1], a.location);
        }
        if (res.vs_wgsl) {
          for (const m of res.vs_wgsl.matchAll(/@location\((\d+)\)\s+(?:@\w+(?:\([^)]*\))?\s+)*\w+\s*:\s*(?:vec\d<)?([iu])32\b/g)) {
            p.attribSigned.set(Number(m[1]), m[2] === 'i');
          }
        }

        // Reflection: uniforms (merge same-named VS+FS uniforms under one GL location)
        p.uniformMap.clear();
        p.uniformLocs = [null];
        for (const u of res.uniforms || []) {
          let loc = p.uniformMap.get(u.name);
          if (!loc) {
            loc = p.uniformLocs.length;
            p.uniformMap.set(u.name, loc);
            p.uniformLocs.push({name: u.name, isTexture: false, fields: []});
          }
          p.uniformLocs[loc].fields.push(u);
          // Initialize mat3/mat4 uniforms to identity so unset normal/model matrices stay valid
          if (u.kind === 'mat4x4f') {
            const view = (u.stage_mask & 1) ? p.vsUboView : p.fsUboView;
            if (view && u.offset + 64 <= view.byteLength) {
              view.setFloat32(u.offset + 0, 1, true);
              view.setFloat32(u.offset + 20, 1, true);
              view.setFloat32(u.offset + 40, 1, true);
              view.setFloat32(u.offset + 60, 1, true);
            }
          } else if (u.kind === 'mat3x3f') {
            const view = (u.stage_mask & 1) ? p.vsUboView : p.fsUboView;
            if (view && u.offset + 48 <= view.byteLength) {
              view.setFloat32(u.offset + 0, 1, true);
              view.setFloat32(u.offset + 20, 1, true);
              view.setFloat32(u.offset + 40, 1, true);
            }
          }
        }

        // Reflection: textures & samplers (same uniform name may appear in both VS and FS)
        p.textures = (res.textures || []).map(t => ({...t, unit: 0}));
        p.textureMap.clear();
        for (const t of p.textures) {
          p.textureMap.set(t.name, t);
          if (!p.uniformMap.has(t.name)) {
            const loc = p.uniformLocs.length;
            p.uniformMap.set(t.name, loc);
            p.uniformLocs.push({name: t.name, isTexture: true, texes: [t], fields: []});
          } else {
            const existing = p.uniformLocs[p.uniformMap.get(t.name)];
            if (existing?.isTexture) existing.texes.push(t);
          }
        }

        // Build explicit GPUBindGroupLayout & GPUPipelineLayout (dynamic UBO offsets for batching)
        const layoutEntries = [];
        if (p.vsUboSize > 0) {
          layoutEntries.push({
            binding: 0,
            visibility: GPUShaderStage.VERTEX,
            buffer: {type: 'uniform', hasDynamicOffset: true, minBindingSize: p.vsUboSize},
          });
        }
        if (p.fsUboSize > 0) {
          layoutEntries.push({
            binding: 1,
            visibility: GPUShaderStage.FRAGMENT,
            buffer: {type: 'uniform', hasDynamicOffset: true, minBindingSize: p.fsUboSize},
          });
        }
        for (const t of p.textures) {
          const vis = (t.stage_mask & 1 ? GPUShaderStage.VERTEX : 0) | (t.stage_mask & 2 ? GPUShaderStage.FRAGMENT : 0);
          layoutEntries.push({binding: t.tex_binding, visibility: vis, texture: {sampleType: t.sample_type || 'float'}});
          if (t.sampler_binding >= 0) {
            layoutEntries.push({binding: t.sampler_binding, visibility: vis, sampler: {type: 'filtering'}});
          }
        }
        if (layoutEntries.length > 0) {
          p.bindGroupLayout = this.#device.createBindGroupLayout({entries: layoutEntries});
          p.pipelineLayout = this.#device.createPipelineLayout({bindGroupLayouts: [p.bindGroupLayout]});
        } else {
          p.bindGroupLayout = null;
          p.pipelineLayout = this.#device.createPipelineLayout({bindGroupLayouts: []});
        }

        p.linked = true;
        p.log = '';
        p.pipelines.clear();
      },
      glGetProgramiv: (progId, pname, outPtr) => {
        const p = this.#programs.get(progId);
        const out = this.#i32(outPtr, 1);
        if (pname === GL.LINK_STATUS) out[0] = p?.linked ? 1 : 0;
        else if (pname === GL.INFO_LOG_LENGTH) out[0] = p ? p.log.length + 1 : 0;
        else out[0] = 0;
      },
      glGetProgramInfoLog: (progId, maxLen, lenPtr, logPtr) => {
        const p = this.#programs.get(progId);
        const bytes = new TextEncoder().encode(p?.log || '');
        const n = Math.min(bytes.length, Math.max(0, maxLen - 1));
        if (n) this.#bytes(logPtr, n).set(bytes.subarray(0, n));
        if (maxLen > 0) this.#bytes((logPtr >>> 0) + n, 1)[0] = 0;
        if (lenPtr) this.#i32(lenPtr, 1)[0] = n;
      },
      glUseProgram: progId => { this.#usedProgram = progId; },
      glGetAttribLocation: (progId, namePtr) => {
        const p = this.#programs.get(progId);
        if (!p?.linked) return -1;
        const name = this.#cstr(namePtr);
        return p.attribMap.has(name) ? p.attribMap.get(name) : -1;
      },
      glGetUniformLocation: (progId, namePtr) => {
        const p = this.#programs.get(progId);
        if (!p?.linked) return -1;
        const name = this.#cstr(namePtr);
        return p.uniformMap.has(name) ? p.uniformMap.get(name) : -1;
      },

      glUniform1i: (loc, v0) => {
        const p = this.#programs.get(this.#usedProgram);
        if (!p?.linked || loc <= 0) return;
        const entry = p.uniformLocs[loc];
        if (!entry) return;
        if (entry.isTexture && entry.texes) {
          for (const t of entry.texes) t.unit = v0;
          return;
        }
        this.#writeUniform(loc, (view, off, kind) => {
          if (kind === 'f32') view.setFloat32(off, v0, true);
          else if (kind === 'u32') view.setUint32(off, v0 >>> 0, true);
          else view.setInt32(off, v0 | 0, true);
        });
      },
      glUniform1f: (loc, v0) => {
        this.#writeUniform(loc, (view, off) => { view.setFloat32(off, v0, true); });
      },
      glUniform2f: (loc, v0, v1) => {
        this.#writeUniform(loc, (view, off) => {
          view.setFloat32(off, v0, true);
          view.setFloat32(off + 4, v1, true);
        });
      },
      glUniform3f: (loc, v0, v1, v2) => {
        this.#writeUniform(loc, (view, off) => {
          view.setFloat32(off, v0, true);
          view.setFloat32(off + 4, v1, true);
          view.setFloat32(off + 8, v2, true);
        });
      },
      glUniform4f: (loc, v0, v1, v2, v3) => {
        this.#writeUniform(loc, (view, off) => {
          view.setFloat32(off, v0, true);
          view.setFloat32(off + 4, v1, true);
          view.setFloat32(off + 8, v2, true);
          view.setFloat32(off + 12, v3, true);
        });
      },
      glUniformMatrix4fv: (loc, count, transpose, ptr) => {
        if (!ptr || count <= 0) return;
        const src = this.#f32(ptr, 16);
        this.#writeUniform(loc, (view, off) => {
          for (let i = 0; i < 16; ++i) {
            const idx = transpose ? ((i & 3) * 4 + (i >> 2)) : i;
            view.setFloat32(off + i * 4, src[idx], true);
          }
        });
      },
      glUniformMatrix3fv: (loc, count, transpose, ptr) => {
        if (!ptr || count <= 0) return;
        const src = this.#f32(ptr, 9);
        this.#writeUniform(loc, (view, off) => {
          // WGSL std140 mat3x3<f32>: 3 columns of vec3<f32>, each padded to 16-byte stride (48 bytes).
          for (let col = 0; col < 3; ++col) {
            for (let row = 0; row < 3; ++row) {
              const idx = transpose ? (row * 3 + col) : (col * 3 + row);
              view.setFloat32(off + col * 16 + row * 4, src[idx], true);
            }
          }
        });
      },

      glGenBuffers: (n, outPtr) => {
        const out = this.#u32(outPtr, n);
        for (let i = 0; i < n; ++i) {
          const id = this.#nextId++;
          this.#buffers.set(id, {gpuBuffer: null, gpuBufferU16: null, cpuData: null, size: 0});
          out[i] = id;
        }
      },
      glDeleteBuffers: (n, ptr) => {
        if (this.#activeEnc) this.#flushFrame();
        const ids = this.#u32(ptr, n);
        for (let i = 0; i < n; ++i) {
          const b = this.#buffers.get(ids[i]);
          if (b?.gpuBuffer) { const old = b.gpuBuffer; this.#device.queue.onSubmittedWorkDone().then(() => old.destroy()); }
          if (b?.gpuBufferU16) { const old = b.gpuBufferU16; this.#device.queue.onSubmittedWorkDone().then(() => old.destroy()); }
          this.#buffers.delete(ids[i]);
        }
      },
      glBindBuffer: (target, id) => {
        if (target === GL.ARRAY_BUFFER) this.#boundArrayBuf = id;
        else if (target === GL.ELEMENT_ARRAY_BUFFER) {
          const vao = this.#vaos.get(this.#boundVao) || this.#vaos.get(0);
          if (vao) vao.elemBuf = id;
        } else if (target === GL.TEXTURE_BUFFER) this.#boundTexBuf = id;
      },
      glBufferData: (target, size, dataPtr, usage) => {
        const id = target === GL.ELEMENT_ARRAY_BUFFER ? this.#currentElemBuf()
          : target === GL.TEXTURE_BUFFER ? this.#boundTexBuf
          : this.#boundArrayBuf;
        const buf = this.#buffers.get(id);
        if (!buf || size <= 0) return;
        const aligned = (size + 3) & ~3;
        buf.size = size;
        // Reuse existing GPUBuffer when capacity fits (eliminates per-frame createBuffer/destroy churn for dynamic VBOs).
        if (!buf.gpuBuffer || (buf.gpuCap || 0) < aligned || (buf.gpuCap || 0) > aligned * 4) {
          if (buf.gpuBuffer && this.#activeEnc) this.#flushFrame();
          if (buf.gpuBuffer) { const old = buf.gpuBuffer; this.#device.queue.onSubmittedWorkDone().then(() => old.destroy()); }
          buf.gpuBuffer = this.#device.createBuffer({
            size: aligned,
            usage: GPUBufferUsage.VERTEX | GPUBufferUsage.INDEX | GPUBufferUsage.COPY_DST,
          });
          buf.gpuCap = aligned;
        } else if (this.#activeEnc) {
          this.#flushFrame();
        }
        if (buf.gpuBufferU16) { const old = buf.gpuBufferU16; this.#device.queue.onSubmittedWorkDone().then(() => old.destroy()); }
        buf.gpuBufferU16 = null;
        // Only mirror CPU data for ELEMENT_ARRAY_BUFFER (u8->u16 promotion) and TEXTURE_BUFFER (TBO->2D texture);
        // skipping 32 MiB CPU mirrors for GL_ARRAY_BUFFER halves RAM & upload copy cost!
        const keepCpu = (target === GL.ELEMENT_ARRAY_BUFFER || target === GL.TEXTURE_BUFFER) && size <= (32 << 20);
        if (dataPtr) {
          const raw = this.#bytes(dataPtr, size);
          if ((size & 3) === 0) {
            this.#device.queue.writeBuffer(buf.gpuBuffer, 0, raw);
          } else {
            const copy = new Uint8Array(aligned);
            copy.set(raw);
            this.#device.queue.writeBuffer(buf.gpuBuffer, 0, copy);
          }
          buf.cpuData = keepCpu ? new Uint8Array(raw) : null;
        } else {
          buf.cpuData = keepCpu ? new Uint8Array(size) : null;
        }
        if (buf.cpuData) {
          for (const texObj of this.#textures.values()) {
            if (texObj.tboBufId === id && texObj.tboFmt) this.#uploadTbo(texObj, buf, texObj.tboFmt);
          }
        }
      },
      glBufferSubData: (target, offset, size, dataPtr) => {
        const id = target === GL.ELEMENT_ARRAY_BUFFER ? this.#currentElemBuf()
          : target === GL.TEXTURE_BUFFER ? this.#boundTexBuf
          : this.#boundArrayBuf;
        const buf = this.#buffers.get(id);
        if (!buf?.gpuBuffer || !dataPtr || size <= 0) return;
        if (this.#activeEnc) this.#flushFrame();
        if (buf.gpuBufferU16) { const old = buf.gpuBufferU16; this.#device.queue.onSubmittedWorkDone().then(() => old.destroy()); }
        buf.gpuBufferU16 = null;
        const raw = this.#bytes(dataPtr, size);
        if (buf.cpuData && offset + size <= buf.cpuData.length) {
          buf.cpuData.set(raw, offset);
          for (const texObj of this.#textures.values()) {
            if (texObj.tboBufId === id && texObj.tboFmt) this.#uploadTbo(texObj, buf, texObj.tboFmt);
          }
        }
        if ((size & 3) === 0 && (offset & 3) === 0) {
          this.#device.queue.writeBuffer(buf.gpuBuffer, offset, raw);
        } else {
          const aligned = (size + 3) & ~3;
          const copy = new Uint8Array(aligned);
          copy.set(raw);
          this.#device.queue.writeBuffer(buf.gpuBuffer, offset & ~3, copy);
        }
      },

      glGenVertexArrays: (n, outPtr) => {
        const out = this.#u32(outPtr, n);
        for (let i = 0; i < n; ++i) {
          const id = this.#nextId++;
          this.#vaos.set(id, {attribs: new Map(), elemBuf: 0});
          out[i] = id;
        }
      },
      glDeleteVertexArrays: (n, ptr) => {
        const ids = this.#u32(ptr, n);
        for (let i = 0; i < n; ++i) if (ids[i]) this.#vaos.delete(ids[i]);
      },
      glBindVertexArray: id => { this.#boundVao = id; },
      glEnableVertexAttribArray: idx => {
        const vao = this.#vaos.get(this.#boundVao) || this.#vaos.get(0);
        if (!vao) return;
        const a = vao.attribs.get(idx) || {bufferId: 0, size: 4, type: GL.FLOAT, normalized: false, stride: 0, offset: 0};
        a.enabled = true;
        vao.attribs.set(idx, a);
      },
      glDisableVertexAttribArray: idx => {
        const a = (this.#vaos.get(this.#boundVao) || this.#vaos.get(0))?.attribs.get(idx);
        if (a) a.enabled = false;
      },
      glVertexAttribPointer: (idx, size, type, norm, stride, offset) => {
        const vao = this.#vaos.get(this.#boundVao) || this.#vaos.get(0);
        if (!vao) return;
        const a = vao.attribs.get(idx) || {enabled: false};
        a.bufferId = this.#boundArrayBuf;
        a.size = size;
        a.type = type;
        a.normalized = Boolean(norm);
        a.isInt = false;
        a.stride = stride || size * elemBytesOf(type);
        a.offset = offset;
        vao.attribs.set(idx, a);
      },
      glVertexAttribIPointer: (idx, size, type, stride, offset) => {
        this.vertexAttribIPointer(idx, size, type, stride, offset);
      },
      glVertexAttribDivisor: (idx, divisor) => {
        this.vertexAttribDivisor(idx, divisor);
      },

      glDrawArrays: (mode, first, count) => {
        this.#executeDraw(mode, count, first, false, GL.UNSIGNED_INT, 1);
      },
      glDrawElements: (mode, count, type, offset) => {
        this.#executeDraw(mode, count, offset, true, type, 1);
      },
      glDrawArraysInstanced: (mode, first, count, instanceCount) => {
        this.drawArraysInstanced(mode, first, count, instanceCount);
      },
      glDrawElementsInstanced: (mode, count, type, offset, instanceCount) => {
        this.drawElementsInstanced(mode, count, type, offset, instanceCount);
      },
      glTexBuffer: (target, internalFmt, hostBufId) => {
        this.texBuffer(target, internalFmt, hostBufId);
      },
      glUniform2i: (loc, v0, v1) => {
        this.uniform2i(loc, v0, v1);
      },
      glDepthMask: flag => {
        this.depthMask(flag);
      },
      glColorMask: (r, g, b, a) => {
        // Tracked for WebGPU pipeline colorWriteMask compatibility; no-op fallback avoids unsupported warning.
        this.#colorWriteMask = (r ? 1 : 0) | (g ? 2 : 0) | (b ? 4 : 0) | (a ? 8 : 0);
      },

      vmia_gpu_export_rb: (rbId, resId) => {
        this.#exported.set(resId, rbId);
      },

      glReadPixels: (x, y, width, height, format, type, dstPtr) => {
        this.#flushFrame();
        const target = this.#targetOf(this.#boundReadFb);
        if (!target?.texture || width <= 0 || height <= 0 || !dstPtr) return;
        const cx = Math.max(0, Math.min(target.width - 1, x | 0));
        const cw = Math.min(width | 0, target.width - cx);
        const rawTexY = target.height - (y | 0) - (height | 0);
        const cy = Math.max(0, Math.min(target.height - 1, rawTexY));
        const ch = Math.min(height | 0, target.height - cy);
        if (cw <= 0 || ch <= 0) return;
        const srcRowBytes = cw * 4;
        const bytesPerRow = Math.ceil(srcRowBytes / 256) * 256;
        const totalSize = bytesPerRow * ch;
        const staging = this.#acquireReadStaging(totalSize);
        const enc = this.#device.createCommandEncoder();
        enc.copyTextureToBuffer(
          {texture: target.texture, origin: {x: cx, y: cy, z: 0}},
          {buffer: staging, bytesPerRow, rowsPerImage: ch},
          {width: cw, height: ch, depthOrArrayLayers: 1},
        );
        this.#device.queue.submit([enc.finish()]);

        const isRgb = format === GL.RGB;
        const dstBpp = isRgb ? 3 : 4;
        this.#pendingReads++;
        staging.mapAsync(GPUMapMode.READ, 0, totalSize).then(() => {
          const mapped = new Uint8Array(staging.getMappedRange(0, totalSize));
          const dst = new Uint8Array(this.#memory().buffer, dstPtr >>> 0, width * height * dstBpp);
          for (let r = 0; r < ch; ++r) {
            const srcOff = (ch - 1 - r) * bytesPerRow;
            const dstOff = r * width * dstBpp;
            if (!isRgb) {
              dst.set(mapped.subarray(srcOff, srcOff + cw * 4), dstOff);
            } else {
              for (let c = 0; c < cw; ++c) {
                dst[dstOff + c * 3] = mapped[srcOff + c * 4];
                dst[dstOff + c * 3 + 1] = mapped[srcOff + c * 4 + 1];
                dst[dstOff + c * 3 + 2] = mapped[srcOff + c * 4 + 2];
              }
            }
          }
          staging.unmap();
          this.#releaseReadStaging(staging);
          this.#pendingReads--;
          this.#wake?.();
        }).catch(() => {
          try { staging.destroy(); } catch {}
          this.#pendingReads--;
          this.#wake?.();
        });
      },
    };

    const wrapped = new Map();
    return new Proxy(api, {
      get: (target, name) => {
        if (!(name in target)) return () => 0;
        let fn = wrapped.get(name);
        if (!fn) {
          const raw = target[name];
          fn = (...args) => {
            try {
              return raw(...args);
            } catch (e) {
              console.error(`vmia: WebGPUGl exception in ${String(name)}:`, e);
              return 0;
            }
          };
          wrapped.set(name, fn);
        }
        return fn;
      },
    });
  }
}
