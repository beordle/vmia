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

function swizzleChan(sw, r, g, b, a) {
  switch (sw) {
  case 0x0000: return 0;   // GL_ZERO
  case 0x0001: return 255; // GL_ONE
  case 0x1903: return r;   // GL_RED
  case 0x1904: return g;   // GL_GREEN
  case 0x1905: return b;   // GL_BLUE
  default: return a;       // GL_ALPHA
  }
}

function expandToRgba8(src, w, h, fmt, swizzle = null) {
  if (!src) return new Uint8Array(w * h * 4);
  const hasSwizzle = swizzle && (
    swizzle[0] !== 0x1903 || swizzle[1] !== 0x1904 || swizzle[2] !== 0x1905 || swizzle[3] !== 0x1906
  );
  if (fmt === GL.RGBA && !hasSwizzle) return new Uint8Array(src);
  const out = new Uint8Array(w * h * 4);
  const pixels = w * h;
  if (fmt === GL.RGBA) {
    out.set(src.subarray(0, pixels * 4));
  } else if (fmt === 0x80E1 /* GL_BGRA */) {
    for (let i = 0; i < pixels; ++i) {
      out[i * 4] = src[i * 4 + 2];
      out[i * 4 + 1] = src[i * 4 + 1];
      out[i * 4 + 2] = src[i * 4];
      out[i * 4 + 3] = src[i * 4 + 3];
    }
  } else if (fmt === GL.RGB) {
    for (let i = 0; i < pixels; ++i) {
      out[i * 4] = src[i * 3];
      out[i * 4 + 1] = src[i * 3 + 1];
      out[i * 4 + 2] = src[i * 3 + 2];
      out[i * 4 + 3] = 255;
    }
  } else if (fmt === GL.LUMINANCE_ALPHA || fmt === GL.RG) {
    for (let i = 0; i < pixels; ++i) {
      const v = src[i * 2];
      out[i * 4] = v;
      out[i * 4 + 1] = fmt === GL.RG ? src[i * 2 + 1] : v;
      out[i * 4 + 2] = fmt === GL.RG ? 0 : v;
      out[i * 4 + 3] = fmt === GL.RG ? 255 : src[i * 2 + 1];
    }
  } else if (fmt === GL.ALPHA) {
    for (let i = 0; i < pixels; ++i) {
      out[i * 4] = 0;
      out[i * 4 + 1] = 0;
      out[i * 4 + 2] = 0;
      out[i * 4 + 3] = src[i];
    }
  } else if (fmt === GL.RED) {
    for (let i = 0; i < pixels; ++i) {
      const v = src[i];
      out[i * 4] = v;
      out[i * 4 + 1] = 0;
      out[i * 4 + 2] = 0;
      out[i * 4 + 3] = 255;
    }
  } else {
    // GL_LUMINANCE
    for (let i = 0; i < pixels; ++i) {
      const v = src[i];
      out[i * 4] = v;
      out[i * 4 + 1] = v;
      out[i * 4 + 2] = v;
      out[i * 4 + 3] = 255;
    }
  }
  if (hasSwizzle) {
    const [sr, sg, sb, sa] = swizzle;
    for (let i = 0; i < pixels; ++i) {
      const o = i * 4;
      const r = out[o], g = out[o + 1], b = out[o + 2], a = out[o + 3];
      out[o] = swizzleChan(sr, r, g, b, a);
      out[o + 1] = swizzleChan(sg, r, g, b, a);
      out[o + 2] = swizzleChan(sb, r, g, b, a);
      out[o + 3] = swizzleChan(sa, r, g, b, a);
    }
  }
  return out;
}

function blendFactorOf(f) {
  switch (f) {
  case 0x0000: return 'zero';
  case 0x0001: return 'one';
  case 0x0300: return 'src';
  case 0x0301: return 'one-minus-src';
  case 0x0302: return 'src-alpha';
  case 0x0303: return 'one-minus-src-alpha';
  case 0x0304: return 'dst-alpha';
  case 0x0305: return 'one-minus-dst-alpha';
  case 0x0306: return 'dst';
  case 0x0307: return 'one-minus-dst';
  case 0x0308: return 'src-alpha-saturated';
  default: return 'one';
  }
}

export class WebGPUGl {
  #device;
  #adapterInfo;
  #memory = null;
  #wake = null;
  #compiler = null; // glsl2wgsl.wasm exports
  #nextId = 1;
  #nextCtx = 1;
  #error = 0;
  #pendingReads = 0;
  #pendingSnapshot = null;
  #linkProgramFn = null;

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

  // Batched frame encoder, active RenderPass & dynamic UBO ring buffer
  #uboRingCap = 4 << 20; // 4 MiB per-submit UBO ring
  #uboRingGpu = null;
  #uboRingCpu = null;
  #uboRingPos = 0;
  #uploadRingCap = 4 * 1024 * 1024;
  #uploadRingGpu = null;
  #uploadRingCpu = null;
  #uploadRingPos = 0;
  #deferredDestroy = [];
  #activeEnc = null;
  #activePass = null;
  #activeTarget = null;
  #activePipeline = null;
  #encGen = 1;
  #texVerSeq = 1;
  #wgslCache = new Map(); // hashKey -> compiled glsl2wgsl JSON result
  #wgslDb = null;
  stats = {submits: 0, passes: 0, draws: 0, bgHits: 0, bgMisses: 0, wgslCacheHits: 0, wgslCacheMisses: 0};

  // Bound state
  #boundRb = 0;
  #boundFb = 0;
  #boundReadFb = 0;
  #blitPipeline = null;
  #blitLayout = null;
  #blitUbo = null;
  #boundArrayBuf = 0;
  #boundElemBuf = 0;
  #boundTexBuf = 0;
  #boundUniformBuf = 0;
  #boundBufByTarget = new Map(); // target -> bufId
  #uboBindings = new Map(); // bindingPoint -> {bufId, offset, size}
  #fallbackUbo = null;
  #boundVao = 0;
  #usedProgram = 0;
  #activeTexUnit = 0;
  #boundTex = new Map();    // unit -> 2D texId
  #boundTboTex = new Map(); // unit -> TBO texId
  #constAttribs = new Map(); // loc -> {vals: Float32Array, buf: GPUBuffer}
  #blendSrc = 0x0001; // GL_ONE
  #blendDst = 0x0000; // GL_ZERO
  #blendSrcAlpha = 0x0001; // GL_ONE
  #blendDstAlpha = 0x0000; // GL_ZERO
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
      const wantFeatures = [
        'float32-filterable',
        'float32-blendable',
        'indirect-first-instance',
        'depth-clip-control',
        'depth32float-stencil8',
        'rg11b10ufloat-renderable',
        'texture-compression-bc',
        'primitive-index',
        'subgroups',
        'dual-source-blending',
        'bgra8unorm-storage',
      ];
      const requiredFeatures = wantFeatures.filter(f => adapter.features.has(f));
      const requiredLimits = {};
      const wantLimits = [
        'maxBufferSize',
        'maxStorageBufferBindingSize',
        'maxColorAttachments',
        'maxColorAttachmentBytesPerSample',
        'maxVertexBuffers',
        'maxVertexAttributes',
        'maxInterStageShaderVariables',
        'maxBindGroups',
        'maxBindingsPerBindGroup',
        'maxUniformBuffersPerShaderStage',
        'maxStorageBuffersPerShaderStage',
        'maxSampledTexturesPerShaderStage',
        'maxSamplersPerShaderStage',
        'maxComputeInvocationsPerWorkgroup',
        'maxComputeWorkgroupSizeX',
        'maxComputeWorkgroupSizeY',
        'maxComputeWorkgroupSizeZ',
        'maxComputeWorkgroupStorageSize',
        'maxComputeWorkgroupsPerDimension',
      ];
      for (const k of wantLimits) {
        if (adapter.limits && typeof adapter.limits[k] === 'number' && adapter.limits[k] > 0) {
          requiredLimits[k] = adapter.limits[k];
        }
      }
      const device = await adapter.requestDevice({requiredFeatures, requiredLimits});
      const info = adapter.info?.description || adapter.info?.architecture || 'WebGPU';
      const inst = new WebGPUGl(device, info);
      await inst.initCompiler();
      return inst;
    } catch {
      return null;
    }
  }

  static #wgslHash(vsSrc, fsSrc) {
    let h1 = 0x811c9dc5 >>> 0;
    let h2 = 0x9e3779b9 >>> 0;
    for (let i = 0; i < vsSrc.length; ++i) {
      const c = vsSrc.charCodeAt(i);
      h1 = Math.imul(h1 ^ c, 0x01000193) >>> 0;
      h2 = Math.imul(h2 ^ (c + i), 0x85ebca6b) >>> 0;
    }
    h1 = Math.imul(h1 ^ 0xff, 0x01000193) >>> 0;
    for (let i = 0; i < fsSrc.length; ++i) {
      const c = fsSrc.charCodeAt(i);
      h1 = Math.imul(h1 ^ c, 0x01000193) >>> 0;
      h2 = Math.imul(h2 ^ (c + i), 0xc2b2ae35) >>> 0;
    }
    return `v1:${vsSrc.length}:${fsSrc.length}:${h1.toString(16)}_${h2.toString(16)}`;
  }

  async #openWgslCache() {
    if (this.#wgslDb || typeof globalThis.indexedDB === 'undefined') return;
    try {
      const db = await new Promise((resolve, reject) => {
        const req = globalThis.indexedDB.open('vmia-wgsl-cache', 1);
        req.onupgradeneeded = () => {
          const d = req.result;
          if (!d.objectStoreNames.contains('programs')) d.createObjectStore('programs', {keyPath: 'key'});
        };
        req.onsuccess = () => resolve(req.result);
        req.onerror = () => reject(req.error);
      });
      this.#wgslDb = db;
      const rows = await new Promise(resolve => {
        const tx = db.transaction('programs', 'readonly');
        const req = tx.objectStore('programs').getAll();
        req.onsuccess = () => resolve(req.result || []);
        req.onerror = () => resolve([]);
      });
      for (const row of rows) {
        if (row?.key && row?.res?.ok) this.#wgslCache.set(row.key, row.res);
      }
    } catch {
      // IndexedDB unavailable (private mode / Node); in-memory cache still works.
    }
  }

  #persistWgsl(key, res) {
    if (!this.#wgslDb) return;
    try {
      const tx = this.#wgslDb.transaction('programs', 'readwrite');
      tx.objectStore('programs').put({key, res});
    } catch {
      // Ignore quota / transient IDB write errors.
    }
  }

  async initCompiler(url = new URL('./glsl2wgsl.wasm', import.meta.url)) {
    if (this.#compiler) return true;
    const cacheReady = this.#openWgslCache();
    try {
      const resp = await fetch(url);
      if (!resp.ok) return false;
      const bytes = await resp.arrayBuffer();
      const {instance} = await WebAssembly.instantiate(bytes, {});
      this.#compiler = instance.exports;
      await cacheReady;
      return true;
    } catch (err) {
      console.warn('vmia: WebGPUGl failed to load glsl2wgsl.wasm:', err);
      return false;
    }
  }

  #compileProgramWasm(vsSrc, fsSrc) {
    const key = WebGPUGl.#wgslHash(vsSrc, fsSrc);
    const cached = this.#wgslCache.get(key);
    if (cached) {
      this.stats.wgslCacheHits++;
      return cached;
    }
    if (!this.#compiler) {
      return {ok: false, error: 'glsl2wgsl.wasm not loaded'};
    }
    this.stats.wgslCacheMisses++;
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
    const res = JSON.parse(json);
    if (res?.ok) {
      this.#wgslCache.set(key, res);
      this.#persistWgsl(key, res);
    }
    return res;
  }

  // Async live-state snapshot: flushes active passes, reads back all live color textures &
  // renderbuffers in one GPU submission, and packs O(live objects) metadata + raw pixels.
  async prepareSnapshot() {
    if (!this.#device) return;
    if (this.#activeEnc) this.#flushFrame();
    const enc = this.#device.createCommandEncoder();
    const readbacks = [];
    const scheduleTexReadback = (kind, id, tex, w, h) => {
      const bpr = (w * 4 + 255) & ~255;
      const staging = this.#device.createBuffer({
        size: bpr * h,
        usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ,
      });
      enc.copyTextureToBuffer({texture: tex}, {buffer: staging, bytesPerRow: bpr, rowsPerImage: h}, [w, h]);
      readbacks.push({kind, id, w, h, bpr, staging, pixels: null});
    };
    for (const [id, rb] of this.#renderbuffers) {
      if (rb.texture && rb.width > 0 && rb.height > 0) scheduleTexReadback('rb', id, rb.texture, rb.width, rb.height);
    }
    for (const [id, t] of this.#textures) {
      if (t.texture && t.width > 0 && t.height > 0 && !t.tboBufId) scheduleTexReadback('tex', id, t.texture, t.width, t.height);
    }
    const bufReadbacks = [];
    for (const [id, b] of this.#buffers) {
      if (b.gpuBuffer && b.size > 0 && !b.cpuData) {
        const aligned = (b.size + 3) & ~3;
        const staging = this.#device.createBuffer({
          size: aligned,
          usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ,
        });
        enc.copyBufferToBuffer(b.gpuBuffer, 0, staging, 0, aligned);
        bufReadbacks.push({id, size: b.size, staging, data: null});
      }
    }
    if (readbacks.length > 0 || bufReadbacks.length > 0) {
      this.#device.queue.submit([enc.finish()]);
      await Promise.all([
        ...readbacks.map(async r => {
          await r.staging.mapAsync(GPUMapMode.READ);
          const mapped = new Uint8Array(r.staging.getMappedRange());
          const out = new Uint8Array(r.w * r.h * 4);
          const rowBytes = r.w * 4;
          for (let y = 0; y < r.h; ++y) out.set(mapped.subarray(y * r.bpr, y * r.bpr + rowBytes), y * rowBytes);
          r.staging.unmap();
          r.staging.destroy();
          r.pixels = out;
        }),
        ...bufReadbacks.map(async r => {
          await r.staging.mapAsync(GPUMapMode.READ);
          const mapped = new Uint8Array(r.staging.getMappedRange());
          r.data = new Uint8Array(mapped.subarray(0, r.size));
          r.staging.unmap();
          r.staging.destroy();
        }),
      ]);
    }
    const rbPixels = new Map(readbacks.filter(r => r.kind === 'rb').map(r => [r.id, r.pixels]));
    const texPixels = new Map(readbacks.filter(r => r.kind === 'tex').map(r => [r.id, r.pixels]));
    const bufExtra = new Map(bufReadbacks.map(r => [r.id, r.data]));

    const blobs = [];
    let blobOff = 0;
    const addBlob = u8 => {
      if (!u8 || !u8.byteLength) return [0, 0];
      const off = blobOff;
      blobs.push(u8);
      blobOff += u8.byteLength;
      return [off, u8.byteLength];
    };

    const shaders = [];
    for (const [id, s] of this.#shaders) {
      shaders.push([id, s.type, s.source || '', Boolean(s.compiled), s.attachCount || 0, Boolean(s.deleted)]);
    }
    const programs = [];
    for (const [id, p] of this.#programs) {
      const [vo, vl] = addBlob(p.vsUboData);
      const [fo, fl] = addBlob(p.fsUboData);
      const texUnits = (p.textures || []).map(t => t.unit || 0);
      const uboBindings = (p.uboBlocks || []).map(u => u.glBinding || 0);
      programs.push([id, p.vsId || 0, p.fsId || 0, Boolean(p.linked), vo, vl, fo, fl, texUnits, uboBindings]);
    }
    const buffers = [];
    for (const [id, b] of this.#buffers) {
      const data = b.cpuData || bufExtra.get(id) || null;
      const [off, len] = addBlob(data);
      buffers.push([id, b.size || 0, off, len]);
    }
    const textures = [];
    for (const [id, t] of this.#textures) {
      const px = texPixels.get(id) || null;
      const [po, pl] = addBlob(px);
      const [ro, rl] = addBlob(t.raw?.data || null);
      textures.push([
        id, t.width || 0, t.height || 0, t.swizzle ? [...t.swizzle] : null,
        t.tboBufId || 0, t.tboFmt || 0, po, pl,
        t.raw?.fmt || 0, t.raw?.bpp || 0, ro, rl,
      ]);
    }
    const renderbuffers = [];
    for (const [id, rb] of this.#renderbuffers) {
      const [po, pl] = addBlob(rbPixels.get(id) || null);
      renderbuffers.push([id, rb.width || 0, rb.height || 0, rb.format || 0, po, pl]);
    }
    const framebuffers = [];
    for (const [id, fb] of this.#framebuffers) {
      framebuffers.push([id, fb.colorRb || 0, fb.colorTex || 0]);
    }
    const vaos = [];
    for (const [id, v] of this.#vaos) {
      const attribs = [];
      for (const [loc, a] of v.attribs) {
        attribs.push([loc, a.bufId || 0, a.size || 4, a.type || 0x1406, Boolean(a.normalized), a.stride || 0, a.offset || 0, Boolean(a.enabled), a.divisor || 0]);
      }
      vaos.push([id, v.elemBuf || 0, attribs]);
    }
    const constAttribs = [];
    for (const [loc, ca] of this.#constAttribs) {
      constAttribs.push([loc, Array.from(ca.vals)]);
    }
    const meta = {
      nextId: this.#nextId,
      nextCtx: this.#nextCtx,
      shaders,
      programs,
      buffers,
      textures,
      renderbuffers,
      framebuffers,
      vaos,
      exported: [...this.#exported.entries()],
      state: {
        boundRb: this.#boundRb,
        boundFb: this.#boundFb,
        boundReadFb: this.#boundReadFb,
        boundArrayBuf: this.#boundArrayBuf,
        boundElemBuf: this.#boundElemBuf,
        boundTexBuf: this.#boundTexBuf,
        boundUniformBuf: this.#boundUniformBuf,
        boundBufByTarget: [...this.#boundBufByTarget.entries()],
        uboBindings: [...this.#uboBindings.entries()],
        boundVao: this.#boundVao,
        usedProgram: this.#usedProgram,
        activeTexUnit: this.#activeTexUnit,
        boundTex: [...this.#boundTex.entries()],
        boundTboTex: [...this.#boundTboTex.entries()],
        constAttribs,
        blendSrc: this.#blendSrc,
        blendDst: this.#blendDst,
        blendSrcAlpha: this.#blendSrcAlpha,
        blendDstAlpha: this.#blendDstAlpha,
        clearColor: this.#clearColor,
        clearDepth: this.#clearDepth,
        viewport: this.#viewport,
        depthTest: this.#depthTest,
        depthMask: this.#depthMask,
        blend: this.#blend,
        cullFace: this.#cullFace,
      },
    };
    const metaBytes = new TextEncoder().encode(JSON.stringify(meta));
    const total = 12 + metaBytes.byteLength + blobOff;
    const out = new Uint8Array(total);
    const dv = new DataView(out.buffer);
    dv.setUint32(0, 0x57475055, true); // 'WGPU'
    dv.setUint32(4, 1, true);          // version 1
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
    if (!this.#device || !bytes || bytes.byteLength < 12) return false;
    const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    if (dv.getUint32(0, true) !== 0x57475055 || dv.getUint32(4, true) !== 1) return false;
    const metaLen = dv.getUint32(8, true);
    if (12 + metaLen > bytes.byteLength) return false;
    const meta = JSON.parse(new TextDecoder().decode(bytes.subarray(12, 12 + metaLen)));
    const blobBase = 12 + metaLen;
    const sliceBlob = (off, len) => (len > 0 ? bytes.subarray(blobBase + off, blobBase + off + len) : null);

    if (this.#activeEnc) this.#flushFrame();
    for (const rb of this.#renderbuffers.values()) { rb.texture?.destroy?.(); rb.depthTexture?.destroy?.(); }
    for (const t of this.#textures.values()) { t.texture?.destroy?.(); t.depthTexture?.destroy?.(); }
    for (const b of this.#buffers.values()) { b.gpuBuffer?.destroy?.(); b.gpuBufferU16?.destroy?.(); }
    this.#renderbuffers.clear();
    this.#framebuffers.clear();
    this.#buffers.clear();
    this.#vaos.clear();
    this.#shaders.clear();
    this.#programs.clear();
    this.#textures.clear();
    this.#exported.clear();
    this.#constAttribs.clear();

    this.#nextId = meta.nextId || 1;
    this.#nextCtx = meta.nextCtx || 1;

    for (const [id, type, source, compiled, attachCount, deleted] of meta.shaders || []) {
      this.#shaders.set(id, {type, source, compiled, log: '', attachCount, deleted});
    }
    for (const [id, vsId, fsId, linked, vo, vl, fo, fl, texUnits, uboBindings] of meta.programs || []) {
      const p = {
        vsId, fsId, linked: false, log: '',
        vsModule: null, fsModule: null,
        vsUboData: null, vsUboView: null, vsUboGpu: null, vsUboDirty: false,
        fsUboData: null, fsUboView: null, fsUboGpu: null, fsUboDirty: false,
        attribMap: new Map(), attribLocs: new Set(),
        uniformMap: new Map(), uniformLocs: [null],
        textures: [], textureMap: new Map(),
        bindGroupLayout: null, pipelineLayout: null,
        pipelines: new Map(),
      };
      this.#programs.set(id, p);
      if (linked && this.#linkProgramFn) {
        this.#linkProgramFn(id);
        const vb = sliceBlob(vo, vl);
        if (vb && p.vsUboData && vb.byteLength <= p.vsUboData.byteLength) p.vsUboData.set(vb);
        const fb = sliceBlob(fo, fl);
        if (fb && p.fsUboData && fb.byteLength <= p.fsUboData.byteLength) p.fsUboData.set(fb);
        if (Array.isArray(texUnits) && p.textures) {
          for (let i = 0; i < Math.min(texUnits.length, p.textures.length); ++i) p.textures[i].unit = texUnits[i];
        }
        if (Array.isArray(uboBindings) && p.uboBlocks) {
          for (let i = 0; i < Math.min(uboBindings.length, p.uboBlocks.length); ++i) p.uboBlocks[i].glBinding = uboBindings[i];
        }
      }
    }
    for (const [id, size, off, len] of meta.buffers || []) {
      const buf = {gpuBuffer: null, gpuBufferU16: null, size, cpuData: null, ver: this.#texVerSeq++};
      if (size > 0) {
        const aligned = Math.max(16, (size + 15) & ~15);
        buf.gpuBuffer = this.#device.createBuffer({
          size: aligned,
          usage: GPUBufferUsage.VERTEX | GPUBufferUsage.INDEX | GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST | GPUBufferUsage.COPY_SRC,
        });
        const data = sliceBlob(off, len);
        if (data) {
          const copy = new Uint8Array(aligned);
          copy.set(data);
          this.#device.queue.writeBuffer(buf.gpuBuffer, 0, copy);
          if (size <= (32 << 20)) buf.cpuData = new Uint8Array(data);
        } else if (size <= (32 << 20)) {
          buf.cpuData = new Uint8Array(size);
        }
      }
      this.#buffers.set(id, buf);
    }
    for (const [id, w, h, swizzle, tboBufId, tboFmt, po, pl, rawFmt, rawBpp, ro, rl] of meta.textures || []) {
      const t = {texture: null, view: null, width: w, height: h, ver: this.#texVerSeq++, swizzle: swizzle ? [...swizzle] : null, raw: null, swizzleDirty: false};
      this.#textures.set(id, t);
      if (tboBufId && tboFmt) {
        t.tboBufId = tboBufId;
        t.tboFmt = tboFmt;
        const buf = this.#buffers.get(tboBufId);
        if (buf) this.#uploadTbo(t, buf, tboFmt);
      } else if (w > 0 && h > 0) {
        t.texture = this.#device.createTexture({
          size: [w, h],
          format: 'rgba8unorm',
          usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST | GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_SRC,
        });
        t.view = t.texture.createView();
        const px = sliceBlob(po, pl);
        if (px) this.#device.queue.writeTexture({texture: t.texture}, px, {bytesPerRow: w * 4}, [w, h]);
        const rawBytes = sliceBlob(ro, rl);
        if (rawBytes && rawFmt && rawBpp) t.raw = {fmt: rawFmt, bpp: rawBpp, data: new Uint8Array(rawBytes)};
      }
    }
    for (const [id, w, h, format, po, pl] of meta.renderbuffers || []) {
      const rb = {width: w, height: h, format, texture: null, view: null, depthTexture: null, depthView: null};
      if (w > 0 && h > 0) {
        rb.texture = this.#device.createTexture({
          size: [w, h],
          format: 'rgba8unorm',
          usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_SRC | GPUTextureUsage.COPY_DST,
        });
        rb.view = rb.texture.createView();
        const px = sliceBlob(po, pl);
        if (px) this.#device.queue.writeTexture({texture: rb.texture}, px, {bytesPerRow: w * 4}, [w, h]);
      }
      this.#renderbuffers.set(id, rb);
    }
    for (const [id, colorRb, colorTex] of meta.framebuffers || []) {
      this.#framebuffers.set(id, {colorRb, colorTex});
    }
    for (const [id, elemBuf, attribs] of meta.vaos || []) {
      const m = new Map();
      for (const [loc, bufId, size, type, normalized, stride, offset, enabled, divisor] of attribs) {
        m.set(loc, {bufId, size, type, normalized, stride, offset, enabled, divisor});
      }
      this.#vaos.set(id, {attribs: m, elemBuf});
    }
    if (!this.#vaos.has(0)) this.#vaos.set(0, {attribs: new Map(), elemBuf: 0});
    for (const [resId, rbId] of meta.exported || []) this.#exported.set(resId, rbId);

    const st = meta.state || {};
    this.#boundRb = st.boundRb || 0;
    this.#boundFb = st.boundFb || 0;
    this.#boundReadFb = st.boundReadFb || 0;
    this.#boundArrayBuf = st.boundArrayBuf || 0;
    this.#boundElemBuf = st.boundElemBuf || 0;
    this.#boundTexBuf = st.boundTexBuf || 0;
    this.#boundUniformBuf = st.boundUniformBuf || 0;
    this.#boundBufByTarget = new Map(st.boundBufByTarget || []);
    this.#uboBindings = new Map(st.uboBindings || []);
    this.#boundVao = st.boundVao || 0;
    this.#usedProgram = st.usedProgram || 0;
    this.#activeTexUnit = st.activeTexUnit || 0;
    this.#boundTex = new Map(st.boundTex || []);
    this.#boundTboTex = new Map(st.boundTboTex || []);
    for (const [loc, vals] of st.constAttribs || []) {
      const f32 = new Float32Array(vals);
      const buf = this.#device.createBuffer({size: 16, usage: GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST});
      this.#device.queue.writeBuffer(buf, 0, f32);
      this.#constAttribs.set(loc, {vals: f32, buf});
    }
    this.#blendSrc = st.blendSrc ?? 0x0001;
    this.#blendDst = st.blendDst ?? 0x0000;
    this.#blendSrcAlpha = st.blendSrcAlpha ?? 0x0001;
    this.#blendDstAlpha = st.blendDstAlpha ?? 0x0000;
    this.#clearColor = st.clearColor || {r: 0, g: 0, b: 0, a: 1};
    this.#clearDepth = st.clearDepth ?? 1.0;
    this.#viewport = st.viewport || {x: 0, y: 0, w: 0, h: 0};
    this.#depthTest = Boolean(st.depthTest);
    this.#depthMask = st.depthMask !== false;
    this.#blend = Boolean(st.blend);
    this.#cullFace = Boolean(st.cullFace);
    return true;
  }

  get available() { return Boolean(this.#device); }
  get device() { return this.#device; }
  get adapterInfo() { return this.#adapterInfo; }
  get rendererName() { return `vmia WebGPU (${this.#adapterInfo})`; }

  exportedTexture(resId) {
    this.#flushFrame();
    const rbId = this.#exported.get(resId);
    if (!rbId) return null;
    return this.#renderbuffers.get(rbId)?.texture || null;
  }

  getExportedTexture(resId) {
    return this.exportedTexture(resId);
  }

  #bytes(ptr, len) { return new Uint8Array(this.#memory().buffer, ptr >>> 0, len); }
  #u32(ptr, count) { return new Uint32Array(this.#memory().buffer, ptr >>> 0, count); }
  #i32(ptr, count) { return new Int32Array(this.#memory().buffer, ptr >>> 0, count); }
  #f32(ptr, count) { return new Float32Array(this.#memory().buffer, ptr >>> 0, count); }
  #cstr(ptr) {
    const p = ptr >>> 0;
    if (!p) return '';
    const mem = new Uint8Array(this.#memory().buffer);
    let len = 0;
    while (p + len < mem.length && mem[p + len] !== 0) ++len;
    return new TextDecoder().decode(mem.slice(p, p + len));
  }
  #decoder = new TextDecoder();
  #str(ptr, len) { return this.#decoder.decode(this.#bytes(ptr, len).slice()); }

  #targetFor(fbId) {
    const fb = this.#framebuffers.get(fbId);
    if (!fb) return null;
    if (fb.colorRb) return this.#renderbuffers.get(fb.colorRb) || null;
    if (fb.colorTex) return this.#textures.get(fb.colorTex) || null;
    return null;
  }

  #currentTarget() {
    return this.#targetFor(this.#boundFb);
  }

  #ensureBlitPipeline() {
    if (this.#blitPipeline) return;
    const wgsl = `
      struct BlitRect { u0: f32, v0: f32, u1: f32, v1: f32 };
      @group(0) @binding(0) var<uniform> rect: BlitRect;
      @group(0) @binding(1) var srcTex: texture_2d<f32>;
      @group(0) @binding(2) var srcSamp: sampler;
      struct VSOut { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
      @vertex fn vs(@builtin(vertex_index) idx: u32) -> VSOut {
        var p = array<vec2<f32>, 4>(vec2<f32>(-1.0, 1.0), vec2<f32>(1.0, 1.0), vec2<f32>(-1.0, -1.0), vec2<f32>(1.0, -1.0));
        var t = array<vec2<f32>, 4>(vec2<f32>(0.0, 0.0), vec2<f32>(1.0, 0.0), vec2<f32>(0.0, 1.0), vec2<f32>(1.0, 1.0));
        var out: VSOut;
        out.pos = vec4<f32>(p[idx], 0.0, 1.0);
        out.uv = vec2<f32>(mix(rect.u0, rect.u1, t[idx].x), mix(rect.v0, rect.v1, t[idx].y));
        return out;
      }
      @fragment fn fs(in: VSOut) -> @location(0) vec4<f32> {
        return textureSample(srcTex, srcSamp, in.uv);
      }
    `;
    const mod = this.#device.createShaderModule({code: wgsl});
    this.#blitLayout = this.#device.createBindGroupLayout({
      entries: [
        {binding: 0, visibility: GPUShaderStage.VERTEX, buffer: {type: 'uniform', hasDynamicOffset: true}},
        {binding: 1, visibility: GPUShaderStage.FRAGMENT, texture: {sampleType: 'float'}},
        {binding: 2, visibility: GPUShaderStage.FRAGMENT, sampler: {type: 'filtering'}},
      ],
    });
    this.#blitPipeline = this.#device.createRenderPipeline({
      layout: this.#device.createPipelineLayout({bindGroupLayouts: [this.#blitLayout]}),
      vertex: {module: mod, entryPoint: 'vs'},
      fragment: {module: mod, entryPoint: 'fs', targets: [{format: 'rgba8unorm'}]},
      primitive: {topology: 'triangle-strip'},
    });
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

  #retireGpu(resource) {
    if (!resource) return;
    if (this.#activeEnc) this.#deferredDestroy.push(resource);
    else this.#device.queue.onSubmittedWorkDone().then(() => resource.destroy());
  }

  #flushFrame() {
    this.#endPass();
    if (!this.#activeEnc) return;
    if (this.#uboRingPos > 0) {
      this.#device.queue.writeBuffer(this.#uboRingGpu, 0, this.#uboRingCpu, 0, this.#uboRingPos);
      this.#uboRingPos = 0;
    }
    if (this.#uploadRingPos > 0 && this.#uploadRingGpu) {
      this.#device.queue.writeBuffer(this.#uploadRingGpu, 0, this.#uploadRingCpu, 0, this.#uploadRingPos);
      this.#uploadRingPos = 0;
    }
    this.#device.queue.submit([this.#activeEnc.finish()]);
    this.#activeEnc = null;
    this.#encGen++;
    this.stats.submits++;
    if (this.#deferredDestroy.length > 0) {
      const toDestroy = this.#deferredDestroy;
      this.#deferredDestroy = [];
      this.#device.queue.onSubmittedWorkDone().then(() => {
        for (const r of toDestroy) r.destroy();
      });
    }
  }

  #stageBufferCopy(dstBuf, dstOff, rawBytes, aligned) {
    if (!this.#uploadRingGpu) {
      this.#uploadRingGpu = this.#device.createBuffer({
        size: this.#uploadRingCap,
        usage: GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST,
      });
      this.#uploadRingCpu = new Uint8Array(this.#uploadRingCap);
    }
    if (this.#uploadRingPos + aligned > this.#uploadRingCap) {
      this.#flushFrame();
    }
    this.#endPass();
    if (!this.#activeEnc) this.#activeEnc = this.#device.createCommandEncoder();
    const off = this.#uploadRingPos;
    this.#uploadRingCpu.set(rawBytes, off);
    if (aligned > rawBytes.byteLength) this.#uploadRingCpu.fill(0, off + rawBytes.byteLength, off + aligned);
    this.#uploadRingPos = off + aligned;
    this.#activeEnc.copyBufferToBuffer(this.#uploadRingGpu, off, dstBuf, dstOff, aligned);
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

  #ensurePass(target, clearColor = false, clearDepth = false) {
    if (!clearColor && !clearDepth && this.#activePass && this.#activeTarget === target) {
      return this.#activePass;
    }
    this.#endPass();
    if (!this.#activeEnc) this.#activeEnc = this.#device.createCommandEncoder();
    target.usedEnc = this.#encGen;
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
      passDesc.depthStencilAttachment = {
        view: target.depthView || depthTex.createView(),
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
    this.stats.passes++;
    return this.#activePass;
  }

  static #EXTS = [
    'GL_ARB_framebuffer_object', 'GL_EXT_framebuffer_object', 'GL_EXT_framebuffer_blit',
    'GL_EXT_framebuffer_multisample', 'GL_ARB_polygon_offset_clamp', 'GL_ARB_sampler_objects',
    'GL_ARB_uniform_buffer_object', 'GL_ARB_vertex_array_object', 'GL_ARB_instanced_arrays',
    'GL_ARB_draw_elements_base_vertex', 'GL_ARB_texture_non_power_of_two', 'GL_ARB_texture_swizzle',
    'GL_ARB_draw_buffers', 'GL_ARB_draw_buffers_blend',
    'GL_ARB_texture_cube_map_array', 'GL_EXT_blend_equation_separate',
    'GL_EXT_blend_func_separate', 'GL_ARB_shader_bit_encoding', 'GL_EXT_shader_integer_mix',
    'GL_ARB_vertex_buffer_object', 'GL_ARB_vertex_shader', 'GL_ARB_fragment_shader',
    'GL_ARB_shader_objects', 'GL_ARB_shading_language_100', 'GL_ARB_map_buffer_range',
    'GL_ARB_texture_float', 'GL_ARB_texture_rg', 'GL_ARB_depth_texture',
    'GL_ARB_half_float_pixel', 'GL_ARB_half_float_vertex', 'GL_ARB_framebuffer_sRGB',
    'GL_EXT_framebuffer_sRGB', 'GL_EXT_texture_sRGB', 'GL_EXT_packed_depth_stencil',
    'GL_ARB_color_buffer_float', 'GL_ARB_texture_storage', 'GL_ARB_texture_multisample',
  ];

  #glString(name, index) {
    if (index >= 0) return name === GL.EXTENSIONS ? (WebGPUGl.#EXTS[index] ?? null) : null;
    switch (name) {
    case GL.VENDOR: return 'vmia';
    case GL.RENDERER: return this.rendererName;
    case GL.VERSION: return '3.3 (vmia WebGPU)';
    case GL.SHADING_LANGUAGE_VERSION: return '3.30 (vmia WebGPU)';
    case GL.EXTENSIONS: return WebGPUGl.#EXTS.join(' ');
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
    if (texObj.texture) this.#retireGpu(texObj.texture);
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
      const baseOff = (a.stride > 0 ? Math.floor(a.offset / a.stride) * a.stride : a.offset) & ~3;
      const relOff = a.offset - baseOff;
      const key = `${a.bufferId}:${a.stride}:${stepMode}:${baseOff}`;
      let slot = slotMap.get(key);
      if (!slot) {
        slot = {bufferId: a.bufferId, baseOffset: baseOff, arrayStride: a.stride, stepMode, attributes: []};
        slotMap.set(key, slot);
        slots.push(slot);
      }
      let fmt = vertexFormatOf(a.size, a.type, a.normalized, Boolean(a.isInt));
      const wantSigned = prog.attribSigned?.get(loc);
      if (wantSigned === true && fmt.startsWith('uint')) fmt = 's' + fmt.slice(1);
      else if (wantSigned === false && fmt.startsWith('sint')) fmt = 'u' + fmt.slice(1);
      slot.attributes.push({
        shaderLocation: loc,
        offset: relOff,
        format: fmt,
      });
    }

    // Provide constant generic vertex attributes (glVertexAttrib4f, default 0,0,0,1) for disabled arrays.
    const providedLocs = new Set();
    for (const s of slots) for (const attr of s.attributes) providedLocs.add(attr.shaderLocation);
    for (const reqLoc of prog.attribLocs) {
      if (providedLocs.has(reqLoc)) continue;
      let ca = this.#constAttribs.get(reqLoc);
      if (!ca) {
        const vals = new Float32Array([0, 0, 0, 1]);
        const buf = this.#device.createBuffer({
          size: 16,
          usage: GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST,
        });
        this.#device.queue.writeBuffer(buf, 0, vals);
        ca = {vals, buf};
        this.#constAttribs.set(reqLoc, ca);
      }
      slots.push({
        bufferId: 0,
        constBuf: ca.buf,
        arrayStride: 0,
        stepMode: 'instance',
        attributes: [{shaderLocation: reqLoc, offset: 0, format: 'float32x4'}],
      });
    }

    const depthTex = this.#ensureDepth(target);
    const topology = topologyOf(mode);
    const stripIndexFormat = (topology === 'triangle-strip' || topology === 'line-strip')
      ? ((indexType === GL.UNSIGNED_SHORT || indexType === GL.UNSIGNED_BYTE) ? 'uint16' : 'uint32')
      : undefined;
    const depthWrite = this.#depthTest && this.#depthMask && (!this.#blend || instanceCount > 1);
    const bSrc = blendFactorOf(this.#blendSrc);
    const bDst = blendFactorOf(this.#blendDst);
    const bSrcA = blendFactorOf(this.#blendSrcAlpha);
    const bDstA = blendFactorOf(this.#blendDstAlpha);
    const pipeKey = `${topology}|${this.#depthTest ? 1 : 0}|${depthWrite ? 1 : 0}|${this.#blend ? `${bSrc}:${bDst}:${bSrcA}:${bDstA}` : '0'}|${this.#cullFace ? 1 : 0}|${stripIndexFormat || ''}|${JSON.stringify(slots.map(s => [s.arrayStride, s.stepMode, s.attributes]))}`;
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
              blend: this.#blend ? {
                color: {srcFactor: bSrc, dstFactor: bDst, operation: 'add'},
                alpha: {srcFactor: bSrcA, dstFactor: bDstA, operation: 'add'},
              } : undefined,
            }],
          },
          primitive: {
            topology,
            stripIndexFormat,
            cullMode: 'none',
          },
          depthStencil: depthTex ? {
            format: 'depth24plus-stencil8',
            depthWriteEnabled: depthWrite,
            depthCompare: this.#depthTest ? 'less-equal' : 'always',
          } : undefined,
        });
        prog.pipelines.set(pipeKey, pipeline);
      } catch (err) {
        console.warn('vmia: WebGPUGl createRenderPipeline failed:', err);
        return;
      }
    }

    // Allocate UBO slices from per-frame dynamic ring buffer (zero per-draw writeBuffer)
    const dynOffsets = [];
    if (prog.vsUboSize > 0) dynOffsets.push(this.#allocUboSlice(prog.vsUboData));
    if (prog.fsUboSize > 0) dynOffsets.push(this.#allocUboSlice(prog.fsUboData));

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
          if (texObj?.swizzleDirty && texObj.raw && texObj.texture) {
            if (this.#activeEnc && texObj.usedEnc === this.#encGen) this.#flushFrame();
            const rgba = expandToRgba8(texObj.raw.data, texObj.width, texObj.height, texObj.raw.fmt, texObj.swizzle);
            this.#device.queue.writeTexture({texture: texObj.texture}, rgba, {bytesPerRow: texObj.width * 4}, [texObj.width, texObj.height]);
            texObj.swizzleDirty = false;
          }
          if (texObj) texObj.usedEnc = this.#encGen;
          bgKey += (i ? ',' : '') + (texObj?.ver || 0);
        }
      }
      if (prog.uboBlocks?.length > 0) {
        for (const ub of prog.uboBlocks) {
          const b = this.#uboBindings.get(ub.glBinding);
          const buf = b ? this.#buffers.get(b.bufId) : null;
          if (buf) buf.usedEnc = this.#encGen;
          bgKey += `|u:${ub.binding}:${buf?.ver || 0}:${b?.offset || 0}:${b?.size || 0}`;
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
            entries.push({binding: t.sampler_binding, resource: this.#defaultSampler});
          }
        }
        if (prog.uboBlocks?.length > 0) {
          if (!this.#fallbackUbo) {
            this.#fallbackUbo = this.#device.createBuffer({
              size: 65536,
              usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST,
            });
          }
          for (const ub of prog.uboBlocks) {
            const b = this.#uboBindings.get(ub.glBinding);
            const buf = b ? this.#buffers.get(b.bufId) : null;
            if (buf?.gpuBuffer) {
              const off = (b.offset || 0) & ~255;
              const avail = Math.max(16, buf.gpuBuffer.size - off);
              const sz = b.size > 0 ? Math.min(b.size, avail) : avail;
              entries.push({binding: ub.binding, resource: {buffer: buf.gpuBuffer, offset: off, size: sz}});
            } else {
              entries.push({binding: ub.binding, resource: {buffer: this.#fallbackUbo, offset: 0, size: 65536}});
            }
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
      const vy = Math.max(0, this.#viewport.y);
      const vw = Math.min(this.#viewport.w, target.width - vx);
      const vh = Math.min(this.#viewport.h, target.height - vy);
      if (vw > 0 && vh > 0) pass.setViewport(vx, vy, vw, vh, 0, 1);
    }
    if (this.#activePipeline !== pipeline) {
      pass.setPipeline(pipeline);
      this.#activePipeline = pipeline;
    }
    if (bindGroup) pass.setBindGroup(0, bindGroup, dynOffsets);
    for (let i = 0; i < slots.length; ++i) {
      if (slots[i].constBuf) {
        const ca = this.#constAttribs.get(slots[i].attributes[0]?.shaderLocation);
        if (ca) ca.usedEnc = this.#encGen;
        pass.setVertexBuffer(i, slots[i].constBuf);
      } else {
        const b = this.#buffers.get(slots[i].bufferId);
        if (b?.gpuBuffer) {
          b.usedEnc = this.#encGen;
          pass.setVertexBuffer(i, b.gpuBuffer, slots[i].baseOffset || 0);
        }
      }
    }
    if (indexed) {
      const eb = this.#buffers.get(this.#currentElemBuf());
      if (eb?.gpuBuffer) {
        eb.usedEnc = this.#encGen;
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
      vmia_gpu_fences_done: () => 0, // it has no fences: virglrenderer does not run on it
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
        case 0x821D: /* GL_NUM_EXTENSIONS */
          this.#i32(outPtr, 1)[0] = WebGPUGl.#EXTS.length;
          break;
        case 0x8824: /* GL_MAX_DRAW_BUFFERS */
        case 0x8CDF: /* GL_MAX_COLOR_ATTACHMENTS */
          this.#i32(outPtr, 1)[0] = 4;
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
        case 0x910E: /* GL_MAX_COLOR_TEXTURE_SAMPLES */
        case 0x910F: /* GL_MAX_DEPTH_TEXTURE_SAMPLES */
        case 0x9110: /* GL_MAX_INTEGER_SAMPLES */
          this.#i32(outPtr, 1)[0] = 8;
          break;
        case 0x8A2B: /* GL_MAX_VERTEX_UNIFORM_BLOCKS */
        case 0x8A2D: /* GL_MAX_FRAGMENT_UNIFORM_BLOCKS */
          this.#i32(outPtr, 1)[0] = 14;
          break;
        case 0x8A2E: /* GL_MAX_COMBINED_UNIFORM_BLOCKS */
        case 0x8A2F: /* GL_MAX_UNIFORM_BUFFER_BINDINGS */
          this.#i32(outPtr, 1)[0] = 28;
          break;
        case 0x8A30: /* GL_MAX_UNIFORM_BLOCK_SIZE */
          this.#i32(outPtr, 1)[0] = 65536;
          break;
        case 0x8A34: /* GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT */
          this.#i32(outPtr, 1)[0] = 256;
          break;
        case 0x8B4A: /* GL_MAX_VERTEX_UNIFORM_COMPONENTS */
        case 0x8B49: /* GL_MAX_FRAGMENT_UNIFORM_COMPONENTS */
          this.#i32(outPtr, 1)[0] = 4096;
          break;
        case 0x8B4B: /* GL_MAX_VARYING_COMPONENTS / GL_MAX_VARYING_FLOATS */
        case 0x9122: /* GL_MAX_VERTEX_OUTPUT_COMPONENTS */
        case 0x9125: /* GL_MAX_FRAGMENT_INPUT_COMPONENTS */
          this.#i32(outPtr, 1)[0] = 64;
          break;
        case 0x8DFC: /* GL_MAX_VARYING_VECTORS */
          this.#i32(outPtr, 1)[0] = 16;
          break;
        case 0x8DFB: /* GL_MAX_VERTEX_UNIFORM_VECTORS */
        case 0x8DFD: /* GL_MAX_FRAGMENT_UNIFORM_VECTORS */
          this.#i32(outPtr, 1)[0] = 1024;
          break;
        case 0x0D32: /* GL_MAX_CLIP_DISTANCES */
          this.#i32(outPtr, 1)[0] = 8;
          break;
        case 0x88FF: /* GL_MAX_ARRAY_TEXTURE_LAYERS */
          this.#i32(outPtr, 1)[0] = 256;
          break;
        case 0x8073: /* GL_MAX_3D_TEXTURE_SIZE */
          this.#i32(outPtr, 1)[0] = 2048;
          break;
        case 0x851C: /* GL_MAX_CUBE_MAP_TEXTURE_SIZE */
          this.#i32(outPtr, 1)[0] = 4096;
          break;
        case 0x8C2B: /* GL_MAX_TEXTURE_BUFFER_SIZE */
          this.#i32(outPtr, 1)[0] = 65536;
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
      glScissor: () => {},
      glEnable: cap => {
        if (cap === GL.DEPTH_TEST) this.#depthTest = true;
        else if (cap === GL.BLEND) this.#blend = true;
        else if (cap === GL.CULL_FACE) this.#cullFace = true;
      },
      glDisable: cap => {
        if (cap === GL.DEPTH_TEST) this.#depthTest = false;
        else if (cap === GL.BLEND) this.#blend = false;
        else if (cap === GL.CULL_FACE) this.#cullFace = false;
      },
      glBlendFunc: (sfactor, dfactor) => {
        this.#blendSrc = sfactor;
        this.#blendDst = dfactor;
        this.#blendSrcAlpha = sfactor;
        this.#blendDstAlpha = dfactor;
      },
      glBlendFuncSeparate: (srcRGB, dstRGB, srcAlpha, dstAlpha) => {
        this.#blendSrc = srcRGB;
        this.#blendDst = dstRGB;
        this.#blendSrcAlpha = srcAlpha;
        this.#blendDstAlpha = dstAlpha;
      },
      glDepthFunc: () => {},
      glCullFace: () => {},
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
        const ids = this.#u32(ptr, n);
        for (let i = 0; i < n; ++i) {
          const id = ids[i];
          const rb = this.#renderbuffers.get(id);
          if (rb?.texture) this.#retireGpu(rb.texture);
          if (rb?.depthTexture) this.#retireGpu(rb.depthTexture);
          this.#renderbuffers.delete(id);
          for (const fb of this.#framebuffers.values()) {
            if (fb.colorRb === id) fb.colorRb = 0;
            if (fb.depthRb === id) fb.depthRb = 0;
          }
        }
      },
      glBindRenderbuffer: (target, id) => { this.#boundRb = id; },
      glRenderbufferStorage: (target, format, width, height) => {
        const rb = this.#renderbuffers.get(this.#boundRb);
        if (!rb || width <= 0 || height <= 0) return;
        if (rb.texture) this.#retireGpu(rb.texture);
        if (rb.depthTexture) this.#retireGpu(rb.depthTexture);
        rb.usedEnc = 0;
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
        } else if (target === 0x8CA9 /* GL_DRAW_FRAMEBUFFER */) {
          if (this.#boundFb !== id) { this.#endPass(); this.#boundFb = id; }
        } else {
          if (this.#boundFb !== id) { this.#endPass(); this.#boundFb = id; }
          this.#boundReadFb = id;
        }
      },
      glFramebufferRenderbuffer: (target, attachment, rbTarget, rbId) => {
        this.#endPass();
        const fbId = (target === 0x8CA8) ? this.#boundReadFb : this.#boundFb;
        const fb = this.#framebuffers.get(fbId);
        if (fb && attachment === GL.COLOR_ATTACHMENT0) { fb.colorRb = rbId; fb.colorTex = 0; }
        else if (fb && (attachment === 0x8D00 || attachment === 0x8D20 || attachment === 0x821A)) { fb.depthRb = rbId; fb.depthTex = 0; }
      },
      glFramebufferTexture2D: (target, attachment, textarget, texId, level) => {
        this.#endPass();
        const fbId = (target === 0x8CA8) ? this.#boundReadFb : this.#boundFb;
        const fb = this.#framebuffers.get(fbId);
        if (fb && attachment === GL.COLOR_ATTACHMENT0) { fb.colorTex = texId; fb.colorRb = 0; }
        else if (fb && (attachment === 0x8D00 || attachment === 0x8D20 || attachment === 0x821A)) { fb.depthTex = texId; fb.depthRb = 0; }
      },
      glCheckFramebufferStatus: target => {
        const fbId = (target === 0x8CA8) ? this.#boundReadFb : this.#boundFb;
        const fb = this.#framebuffers.get(fbId);
        return (this.#targetFor(fbId)?.texture || (fb && (fb.depthTex || fb.depthRb))) ? GL.FRAMEBUFFER_COMPLETE : 0;
      },
      glBlitFramebuffer: (sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter) => {
        if (!(mask & GL.COLOR_BUFFER_BIT)) return;
        const src = this.#targetFor(this.#boundReadFb);
        const dst = this.#targetFor(this.#boundFb);
        if (!src?.texture || !dst?.texture || src === dst) return;
        const vx = Math.max(0, Math.min(dx0, dx1));
        const maxDx = Math.min(dst.width, Math.max(dx0, dx1));
        const minDy = Math.max(0, Math.min(dy0, dy1));
        const maxDy = Math.min(dst.height, Math.max(dy0, dy1));
        const vw = maxDx - vx;
        const vh = maxDy - minDy;
        const vy = dst.height - maxDy;
        if (vw <= 0 || vh <= 0 || src.width <= 0 || src.height <= 0) return;
        this.#endPass();
        this.#ensureBlitPipeline();
        const u0 = (dx0 <= dx1 ? sx0 : sx1) / src.width;
        const u1 = (dx0 <= dx1 ? sx1 : sx0) / src.width;
        const vTop = 1.0 - (dy0 <= dy1 ? sy1 : sy0) / src.height;
        const vBot = 1.0 - (dy0 <= dy1 ? sy0 : sy1) / src.height;
        const rectBytes = new Uint8Array(new Float32Array([u0, vTop, u1, vBot]).buffer);
        const uboOff = this.#allocUboSlice(rectBytes);
        if (!this.#activeEnc) this.#activeEnc = this.#device.createCommandEncoder();
        src.usedEnc = this.#encGen;
        dst.usedEnc = this.#encGen;
        const bg = this.#device.createBindGroup({
          layout: this.#blitLayout,
          entries: [
            {binding: 0, resource: {buffer: this.#uboRingGpu, offset: 0, size: 16}},
            {binding: 1, resource: src.view || (src.view = src.texture.createView())},
            {binding: 2, resource: this.#defaultSampler},
          ],
        });
        const pass = this.#activeEnc.beginRenderPass({
          colorAttachments: [{
            view: dst.view || (dst.view = dst.texture.createView()),
            loadOp: 'load',
            storeOp: 'store',
          }],
        });
        pass.setViewport(vx, vy, vw, vh, 0, 1);
        pass.setPipeline(this.#blitPipeline);
        pass.setBindGroup(0, bg, [uboOff]);
        pass.draw(4);
        pass.end();
        this.stats.draws++;
        this.stats.passes++;
      },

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
        const ids = this.#u32(ptr, n);
        for (let i = 0; i < n; ++i) {
          const id = ids[i];
          const t = this.#textures.get(id);
          if (t?.texture) this.#retireGpu(t.texture);
          if (t?.depthTexture) this.#retireGpu(t.depthTexture);
          this.#textures.delete(id);
          for (const fb of this.#framebuffers.values()) {
            if (fb.colorTex === id) fb.colorTex = 0;
            if (fb.depthTex === id) fb.depthTex = 0;
          }
        }
      },
      glActiveTexture: unit => { this.#activeTexUnit = Math.max(0, unit - GL.TEXTURE0); },
      glBindTexture: (target, id) => {
        if (target === GL.TEXTURE_BUFFER) this.#boundTboTex.set(this.#activeTexUnit, id);
        else this.#boundTex.set(this.#activeTexUnit, id);
      },
      glTexParameteri: (target, pname, param) => {
        if (pname >= 0x8E42 && pname <= 0x8E45) { // GL_TEXTURE_SWIZZLE_R..A
          const id = this.#boundTex.get(this.#activeTexUnit) || 0;
          const t = this.#textures.get(id);
          if (t) {
            if (!t.swizzle) t.swizzle = [0x1903, 0x1904, 0x1905, 0x1906];
            const idx = pname - 0x8E42;
            if (t.swizzle[idx] !== param) {
              t.swizzle[idx] = param;
              if (t.raw) t.swizzleDirty = true;
            }
          }
        }
      },
      glTexImage2D: (target, level, internalFmt, w, h, border, fmt, type, pixelsPtr) => {
        if (level !== 0 || w <= 0 || h <= 0) return;
        const id = this.#boundTex.get(this.#activeTexUnit) || 0;
        const t = this.#textures.get(id);
        if (!t) return;
        if (t.texture) this.#retireGpu(t.texture);
        if (t.depthTexture) this.#retireGpu(t.depthTexture);
        t.usedEnc = 0;
        t.depthTexture = null;
        t.depthView = null;
        t.raw = null;
        t.swizzleDirty = false;
        t.width = w;
        t.height = h;
        t.texture = this.#device.createTexture({
          size: [w, h],
          format: 'rgba8unorm',
          usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST | GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_SRC,
        });
        t.view = t.texture.createView();
        t.ver = this.#texVerSeq++;
        const bpp = (fmt === GL.RGBA || fmt === 0x80E1) ? 4 : fmt === GL.RGB ? 3 : (fmt === GL.LUMINANCE_ALPHA || fmt === GL.RG) ? 2 : 1;
        if (bpp <= 2 && (w * h * bpp) <= (16 << 20)) {
          t.raw = {fmt, bpp, data: new Uint8Array(w * h * bpp)};
        }
        if (pixelsPtr) {
          const src = this.#bytes(pixelsPtr, w * h * bpp);
          if (t.raw) t.raw.data.set(src.subarray(0, t.raw.data.length));
          const rgba = expandToRgba8(src, w, h, fmt, t.swizzle);
          this.#device.queue.writeTexture({texture: t.texture}, rgba, {bytesPerRow: w * 4}, [w, h]);
        }
      },
      glTexSubImage2D: (target, level, x, y, w, h, fmt, type, pixelsPtr) => {
        if (level !== 0 || w <= 0 || h <= 0 || !pixelsPtr) return;
        const id = this.#boundTex.get(this.#activeTexUnit) || 0;
        const t = this.#textures.get(id);
        if (!t?.texture) return;
        if (this.#activeEnc && t.usedEnc === this.#encGen) this.#flushFrame();
        const bpp = (fmt === GL.RGBA || fmt === 0x80E1) ? 4 : fmt === GL.RGB ? 3 : (fmt === GL.LUMINANCE_ALPHA || fmt === GL.RG) ? 2 : 1;
        const src = this.#bytes(pixelsPtr, w * h * bpp);
        if (bpp <= 2 && (t.width * t.height * bpp) <= (16 << 20)) {
          if (!t.raw || t.raw.fmt !== fmt || t.raw.bpp !== bpp) {
            t.raw = {fmt, bpp, data: new Uint8Array(t.width * t.height * bpp)};
          }
          const dstRow = t.width * bpp;
          const srcRow = w * bpp;
          for (let r = 0; r < h; ++r) {
            const dy = y + r;
            if (dy < 0 || dy >= t.height) continue;
            t.raw.data.set(src.subarray(r * srcRow, (r + 1) * srcRow), dy * dstRow + x * bpp);
          }
        }
        const rgba = expandToRgba8(src, w, h, fmt, t.swizzle);
        this.#device.queue.writeTexture({texture: t.texture, origin: [x, y, 0]}, rgba, {bytesPerRow: w * 4}, [w, h]);
      },

      // Shaders & Programs (compiled together via naga glsl2wgsl.wasm at glLinkProgram)
      glCreateShader: type => {
        const id = this.#nextId++;
        this.#shaders.set(id, {type, source: '', compiled: false, log: '', attachCount: 0, deleted: false});
        return id;
      },
      glDeleteShader: id => {
        const sh = this.#shaders.get(id);
        if (!sh) return;
        sh.deleted = true;
        if (sh.attachCount <= 0) this.#shaders.delete(id);
      },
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
        if (maxLen > 0) this.#bytes(logPtr + n, 1)[0] = 0;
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
        if (p) {
          for (const shId of [p.vsId, p.fsId]) {
            if (!shId) continue;
            const s = this.#shaders.get(shId);
            if (s && --s.attachCount <= 0 && s.deleted) this.#shaders.delete(shId);
          }
          p.vsUboGpu?.destroy();
          p.fsUboGpu?.destroy();
        }
        this.#programs.delete(id);
      },
      glAttachShader: (progId, shId) => {
        const p = this.#programs.get(progId);
        const s = this.#shaders.get(shId);
        if (!p || !s) return;
        if (s.type === GL.VERTEX_SHADER) {
          if (p.vsId !== shId) {
            const old = p.vsId ? this.#shaders.get(p.vsId) : null;
            if (old && --old.attachCount <= 0 && old.deleted) this.#shaders.delete(p.vsId);
            p.vsId = shId;
            s.attachCount++;
          }
        } else if (s.type === GL.FRAGMENT_SHADER) {
          if (p.fsId !== shId) {
            const old = p.fsId ? this.#shaders.get(p.fsId) : null;
            if (old && --old.attachCount <= 0 && old.deleted) this.#shaders.delete(p.fsId);
            p.fsId = shId;
            s.attachCount++;
          }
        }
      },
      glDetachShader: (progId, shId) => {
        const p = this.#programs.get(progId);
        const s = this.#shaders.get(shId);
        if (!p || !s) return;
        if (p.vsId === shId) { p.vsId = 0; if (--s.attachCount <= 0 && s.deleted) this.#shaders.delete(shId); }
        else if (p.fsId === shId) { p.fsId = 0; if (--s.attachCount <= 0 && s.deleted) this.#shaders.delete(shId); }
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
        // Lower GLSL global initializers that read `in` variables (e.g. wined3d's
        // `vec4 vs_in2 = intBitsToFloat(vs_in_int2);`) into `main()`, since Naga's
        // GLSL->WGSL emitter drops global-scope initializers referencing vertex inputs.
        let vsSource = vs.source;
        const hoistedInits = [];
        vsSource = vsSource.replace(
          /^(\s*)(vec[234]|ivec[234]|uvec[234]|float|int|uint)\s+(\w+)\s*=\s*((?:intBitsToFloat|uintBitsToFloat|floatBitsToInt|floatBitsToUint)\s*\([^;]+\))\s*;/gm,
          (_, indent, ty, name, expr) => {
            hoistedInits.push(`${name} = ${expr};`);
            return `${indent}${ty} ${name};`;
          }
        );
        if (hoistedInits.length > 0) {
          vsSource = vsSource.replace(/void\s+main\s*\(\s*\)\s*\{/, m => `${m}\n${hoistedInits.join('\n')}\n`);
        }
        const res = this.#compileProgramWasm(vsSource, fs.source);
        if (!res.ok) {
          p.linked = false;
          p.log = res.error || 'glsl2wgsl failed';
          console.warn('vmia: WebGPUGl shader link failed:', p.log);
          return;
        }
        // Align OpenGL FBO NDC Y-axis (+1 = top = row H-1) with WebGPU render targets (+1 = row 0)
        // so multi-pass FBO rendering and texture sampling match OpenGL's bottom-left convention.
        const vsWgsl = res.vs_wgsl.replace(
          'gl_Position.z = gl_Position.z * 0.5 + gl_Position.w * 0.5;',
          'gl_Position.y = -gl_Position.y;\n    gl_Position.z = gl_Position.z * 0.5 + gl_Position.w * 0.5;'
        );
        p.vsModule = this.#device.createShaderModule({code: vsWgsl});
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
        }
        if (res.vs_wgsl) {
          const sig = res.vs_wgsl.match(/@vertex\s+fn\s+main\s*\(([\s\S]*?)\)\s*(?:->|\{)/);
          if (sig) {
            for (const m of sig[1].matchAll(/@location\((\d+)\)\s+(?:@\w+(?:\([^)]*\))?\s+)*(\w+)\s*:\s*(?:vec\d<)?([iu]|f)32\b/g)) {
              const loc = Number(m[1]);
              const name = m[2].replace(/_$/, '');
              p.attribLocs.add(loc);
              if (!p.attribMap.has(name)) p.attribMap.set(name, loc);
              if (m[3] === 'i' || m[3] === 'u') p.attribSigned.set(loc, m[3] === 'i');
            }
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
        p.uboBlocks = (res.ubo_blocks || []).map(u => ({
          name: u.name,
          binding: u.binding,
          stage_mask: u.stage_mask,
          glBinding: 0,
        }));
        for (const ub of p.uboBlocks) {
          const vis = (ub.stage_mask & 1 ? GPUShaderStage.VERTEX : 0) | (ub.stage_mask & 2 ? GPUShaderStage.FRAGMENT : 0);
          layoutEntries.push({binding: ub.binding, visibility: vis, buffer: {type: 'uniform'}});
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
        if (maxLen > 0) this.#bytes(logPtr + n, 1)[0] = 0;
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

      glGenBuffers: (n, outPtr) => {
        const out = this.#u32(outPtr, n);
        for (let i = 0; i < n; ++i) {
          const id = this.#nextId++;
          this.#buffers.set(id, {gpuBuffer: null, gpuBufferU16: null, cpuData: null, size: 0});
          out[i] = id;
        }
      },
      glDeleteBuffers: (n, ptr) => {
        const ids = this.#u32(ptr, n);
        for (let i = 0; i < n; ++i) {
          const b = this.#buffers.get(ids[i]);
          if (b?.gpuBuffer) this.#retireGpu(b.gpuBuffer);
          if (b?.gpuBufferU16) this.#retireGpu(b.gpuBufferU16);
          this.#buffers.delete(ids[i]);
        }
      },
      glGetUniformBlockIndex: (progId, namePtr) => {
        const p = this.#programs.get(progId);
        if (!p?.linked || !p.uboBlocks) return 0xFFFFFFFF;
        const name = this.#cstr(namePtr);
        for (let i = 0; i < p.uboBlocks.length; ++i) {
          if (p.uboBlocks[i].name === name) return i;
        }
        return 0xFFFFFFFF;
      },
      glUniformBlockBinding: (progId, blockIdx, binding) => {
        const p = this.#programs.get(progId);
        if (!p?.uboBlocks || blockIdx >= p.uboBlocks.length) return;
        p.uboBlocks[blockIdx].glBinding = binding >>> 0;
      },
      glBindBufferRange: (target, index, bufId, offset, size) => {
        if (target === 0x8A11 /* GL_UNIFORM_BUFFER */) {
          this.#uboBindings.set(index >>> 0, {bufId, offset: offset >>> 0, size: size >>> 0});
          this.#boundUniformBuf = bufId;
          this.#boundBufByTarget.set(target, bufId);
        }
      },
      glBindBuffer: (target, id) => {
        this.#boundBufByTarget.set(target, id);
        if (target === GL.ARRAY_BUFFER) this.#boundArrayBuf = id;
        else if (target === GL.ELEMENT_ARRAY_BUFFER) {
          const vao = this.#vaos.get(this.#boundVao) || this.#vaos.get(0);
          if (vao) vao.elemBuf = id;
        } else if (target === GL.TEXTURE_BUFFER) this.#boundTexBuf = id;
        else if (target === 0x8A11 /* GL_UNIFORM_BUFFER */) this.#boundUniformBuf = id;
      },
      glBufferData: (target, size, dataPtr, usage) => {
        const id = target === GL.ELEMENT_ARRAY_BUFFER ? this.#currentElemBuf()
          : (this.#boundBufByTarget.get(target) || 0);
        const buf = this.#buffers.get(id);
        if (!buf || size <= 0) return;
        if (buf.gpuBuffer) this.#retireGpu(buf.gpuBuffer);
        if (buf.gpuBufferU16) this.#retireGpu(buf.gpuBufferU16);
        buf.gpuBufferU16 = null;
        buf.usedEnc = 0;
        const aligned = Math.max(16, (size + 15) & ~15);
        buf.size = size;
        buf.ver = this.#texVerSeq++;
        buf.gpuBuffer = this.#device.createBuffer({
          size: aligned,
          usage: GPUBufferUsage.VERTEX | GPUBufferUsage.INDEX | GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST | GPUBufferUsage.COPY_SRC,
        });
        const keepCpu = size <= (32 << 20);
        if (dataPtr) {
          const raw = this.#bytes(dataPtr, size);
          const copy = new Uint8Array(aligned);
          copy.set(raw);
          this.#device.queue.writeBuffer(buf.gpuBuffer, 0, copy);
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
          : (this.#boundBufByTarget.get(target) || 0);
        const buf = this.#buffers.get(id);
        if (!buf?.gpuBuffer || !dataPtr || size <= 0) return;
        if (buf.gpuBufferU16) this.#retireGpu(buf.gpuBufferU16);
        buf.gpuBufferU16 = null;
        const raw = this.#bytes(dataPtr, size);
        if (buf.cpuData && offset + size <= buf.cpuData.length) {
          buf.cpuData.set(raw, offset);
          for (const texObj of this.#textures.values()) {
            if (texObj.tboBufId === id && texObj.tboFmt) this.#uploadTbo(texObj, buf, texObj.tboFmt);
          }
        }
        const aligned = (size + 3) & ~3;
        if (this.#activeEnc && buf.usedEnc === this.#encGen) {
          if (aligned <= 512 * 1024) {
            this.#stageBufferCopy(buf.gpuBuffer, offset & ~3, raw, aligned);
            return;
          }
          this.#flushFrame();
        }
        const copy = new Uint8Array(aligned);
        copy.set(raw);
        this.#device.queue.writeBuffer(buf.gpuBuffer, offset & ~3, copy);
      },
      glCopyBufferSubData: (readTarget, writeTarget, readOff, writeOff, size) => {
        const srcId = readTarget === GL.ELEMENT_ARRAY_BUFFER ? this.#currentElemBuf()
          : (this.#boundBufByTarget.get(readTarget) || 0);
        const dstId = writeTarget === GL.ELEMENT_ARRAY_BUFFER ? this.#currentElemBuf()
          : (this.#boundBufByTarget.get(writeTarget) || 0);
        const src = this.#buffers.get(srcId);
        const dst = this.#buffers.get(dstId);
        if (!src?.gpuBuffer || !dst?.gpuBuffer || size <= 0) return;
        if (dst.gpuBufferU16) { this.#retireGpu(dst.gpuBufferU16); dst.gpuBufferU16 = null; }
        if (src.cpuData && dst.cpuData && readOff + size <= src.cpuData.length && writeOff + size <= dst.cpuData.length) {
          dst.cpuData.set(src.cpuData.subarray(readOff, readOff + size), writeOff);
        }
        const copySize = Math.min((size + 3) & ~3, src.gpuBuffer.size - (readOff & ~3), dst.gpuBuffer.size - (writeOff & ~3));
        if (copySize > 0) {
          this.#endPass();
          if (!this.#activeEnc) this.#activeEnc = this.#device.createCommandEncoder();
          src.usedEnc = this.#encGen;
          dst.usedEnc = this.#encGen;
          this.#activeEnc.copyBufferToBuffer(src.gpuBuffer, readOff & ~3, dst.gpuBuffer, writeOff & ~3, copySize);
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
      glVertexAttrib4f: (idx, x, y, z, w) => {
        let ca = this.#constAttribs.get(idx);
        if (!ca) {
          const vals = new Float32Array([x, y, z, w]);
          const buf = this.#device.createBuffer({
            size: 16,
            usage: GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST,
          });
          this.#device.queue.writeBuffer(buf, 0, vals);
          this.#constAttribs.set(idx, {vals, buf});
        } else {
          if (ca.vals[0] === x && ca.vals[1] === y && ca.vals[2] === z && ca.vals[3] === w) return;
          if (this.#activeEnc && ca.usedEnc === this.#encGen) this.#flushFrame();
          ca.vals[0] = x; ca.vals[1] = y; ca.vals[2] = z; ca.vals[3] = w;
          this.#device.queue.writeBuffer(ca.buf, 0, ca.vals);
        }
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

      vmia_gpu_export_rb: (rbId, resId) => {
        this.#exported.set(resId, rbId);
      },

      glReadPixels: (x, y, width, height, format, type, dstPtr) => {
        this.#flushFrame();
        const target = this.#targetFor(this.#boundReadFb);
        if (!target?.texture || width <= 0 || height <= 0 || !dstPtr) return;
        const copyX = Math.max(0, Math.min(x, target.width - 1));
        const copyW = Math.min(width, target.width - copyX);
        const texY = Math.max(0, Math.min(target.height - 1, target.height - y - height));
        const copyH = Math.min(height, target.height - texY);
        if (copyW <= 0 || copyH <= 0) return;
        const rowBytes = width * 4;
        const copyRowBytes = copyW * 4;
        const bytesPerRow = Math.ceil(copyRowBytes / 256) * 256;
        const totalSize = bytesPerRow * copyH;
        const staging = this.#device.createBuffer({
          size: totalSize,
          usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ,
        });
        const enc = this.#device.createCommandEncoder();
        enc.copyTextureToBuffer(
          {texture: target.texture, origin: {x: copyX, y: texY, z: 0}},
          {buffer: staging, bytesPerRow, rowsPerImage: copyH},
          {width: copyW, height: copyH, depthOrArrayLayers: 1},
        );
        this.#device.queue.submit([enc.finish()]);

        this.#pendingReads++;
        staging.mapAsync(GPUMapMode.READ).then(() => {
          const mapped = new Uint8Array(staging.getMappedRange());
          const dst = new Uint8Array(this.#memory().buffer, dstPtr >>> 0, rowBytes * height);
          const swapRB = (format === 0x80E1 /* GL_BGRA */);
          for (let r = 0; r < copyH; ++r) {
            const srcRow = (copyH - 1 - r) * bytesPerRow;
            const dstRow = r * rowBytes;
            if (swapRB) {
              for (let px = 0; px < copyRowBytes; px += 4) {
                dst[dstRow + px + 0] = mapped[srcRow + px + 2];
                dst[dstRow + px + 1] = mapped[srcRow + px + 1];
                dst[dstRow + px + 2] = mapped[srcRow + px + 0];
                dst[dstRow + px + 3] = mapped[srcRow + px + 3];
              }
            } else {
              dst.set(mapped.subarray(srcRow, srcRow + copyRowBytes), dstRow);
            }
          }
          staging.unmap();
          staging.destroy();
          this.#pendingReads--;
          this.#wake?.();
        }).catch(() => {
          staging.destroy();
          this.#pendingReads--;
          this.#wake?.();
        });
      },
      // virglrenderer's textures: it is not started here (vmia_context_create).
      vmia_texture_read: () => -95,
      vmia_texture_write_depth: () => -95, // -EOPNOTSUPP
      vmia_gpu_snapshot_supported: () => 1,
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
          console.error('vmia: WebGPUGl restoreSnapshot failed:', e);
          return -1;
        }
      },
    };
    this.#linkProgramFn = api.glLinkProgram;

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
