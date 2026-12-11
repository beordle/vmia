// WebGPU backend for vmia.wasm's "gl" import module (refactor/42-gles.md, section 7).
// Implements the same imports(memory, wake) contract as WebGL2Gl (embed/web/gl.mjs) so the page
// can automatically upgrade/downgrade between WebGPU and WebGL2 with zero guest changes and zero
// COOP/COEP or SharedArrayBuffer requirements (glReadPixels uses VIRTGPU_WAIT + KERNEL_PARK).

const GL = {
  NO_ERROR: 0,
  INVALID_ENUM: 0x0500,
  INVALID_VALUE: 0x0501,
  INVALID_OPERATION: 0x0502,
  VENDOR: 0x1f00,
  RENDERER: 0x1f01,
  VERSION: 0x1f02,
  EXTENSIONS: 0x1f03,
  SHADING_LANGUAGE_VERSION: 0x8b8c,
  VERTEX_SHADER: 0x8b31,
  FRAGMENT_SHADER: 0x8b30,
  COMPILE_STATUS: 0x8b81,
  LINK_STATUS: 0x8b82,
  INFO_LOG_LENGTH: 0x8b84,
  FRAMEBUFFER_COMPLETE: 0x8cd5,
  COLOR_BUFFER_BIT: 0x4000,
  ARRAY_BUFFER: 0x8892,
  ELEMENT_ARRAY_BUFFER: 0x8893,
  FLOAT: 0x1406,
  UNSIGNED_BYTE: 0x1401,
  UNSIGNED_SHORT: 0x1403,
  UNSIGNED_INT: 0x1405,
  TRIANGLES: 0x0004,
  TRIANGLE_STRIP: 0x0005,
  LINES: 0x0001,
  POINTS: 0x0000,
};

function glslTypeToWgsl(t) {
  switch (t) {
  case 'vec2': return 'vec2<f32>';
  case 'vec3': return 'vec3<f32>';
  case 'vec4': return 'vec4<f32>';
  case 'ivec2': return 'vec2<i32>';
  case 'ivec3': return 'vec3<i32>';
  case 'ivec4': return 'vec4<i32>';
  case 'uvec2': return 'vec2<u32>';
  case 'uvec3': return 'vec3<u32>';
  case 'uvec4': return 'vec4<u32>';
  case 'mat4': return 'mat4x4<f32>';
  case 'mat3': return 'mat3x3<f32>';
  case 'float': return 'f32';
  case 'int': return 'i32';
  case 'uint': return 'u32';
  default: return t;
  }
}

// Lightweight GLSL ES 3.00 -> WGSL translator for vertex & fragment shaders.
function transpileGlslToWgsl(source, isVertex) {
  const cleaned = source
    .replace(/\/\/[^\n]*/g, '')
    .replace(/\/\*[\s\S]*?\*\//g, '')
    .replace(/^\s*#.*$/gm, '')
    .replace(/^\s*precision\s+\w+\s+\w+\s*;\s*$/gm, '');

  const inputs = [];
  const outputs = [];
  let nextInLoc = 0;
  let nextOutLoc = 0;

  let body = cleaned.replace(
    /(?:layout\s*\(\s*location\s*=\s*(\d+)\s*\)\s*)?\b(in|out)\s+(\w+)\s+(\w+)\s*;/g,
    (_, locStr, dir, type, name) => {
      if (dir === 'in') {
        const loc = locStr !== undefined ? Number(locStr) : nextInLoc++;
        inputs.push({loc, type, wgslType: glslTypeToWgsl(type), name});
      } else {
        const loc = locStr !== undefined ? Number(locStr) : nextOutLoc++;
        outputs.push({loc, type, wgslType: glslTypeToWgsl(type), name});
      }
      return '';
    },
  );

  // Extract void main() { ... }
  const mainMatch = body.match(/void\s+main\s*\(\s*(?:void)?\s*\)\s*\{([\s\S]*)\}/);
  if (!mainMatch) throw new Error('GLSL->WGSL: missing void main()');
  let mainBody = mainMatch[1];

  // Replace GLSL constructors vec2/3/4(...) -> vec2<f32>/vec3<f32>/vec4<f32>(...)
  mainBody = mainBody.replace(/\b(vec[234]|ivec[234]|uvec[234])\s*\(/g, (_, t) => `${glslTypeToWgsl(t)}(`);
  // Replace local variable declarations `type name = ...;` -> `var name: wgslType = ...;`
  mainBody = mainBody.replace(/\b(float|int|uint|vec2<f32>|vec3<f32>|vec4<f32>)\s+(\w+)\s*=/g,
    (_, t, n) => `var ${n}: ${glslTypeToWgsl(t)} =`);

  for (const inp of inputs) {
    mainBody = mainBody.replace(new RegExp(`\\b${inp.name}\\b`, 'g'), `_in.${inp.name}`);
  }

  if (isVertex) {
    for (const out of outputs) {
      mainBody = mainBody.replace(new RegExp(`\\b${out.name}\\b`, 'g'), `_out.${out.name}`);
    }
    mainBody = mainBody.replace(/\bgl_Position\b/g, '_out._pos');
    const inFields = inputs.map(i => `  @location(${i.loc}) ${i.name}: ${i.wgslType},`).join('\n');
    const outFields = [
      '  @builtin(position) _pos: vec4<f32>,',
      ...outputs.map(o => `  @location(${o.loc}) ${o.name}: ${o.wgslType},`),
    ].join('\n');
    return [
      `struct VsIn {\n${inFields}\n};`,
      `struct VsOut {\n${outFields}\n};`,
      `@vertex fn vs_main(_in: VsIn) -> VsOut {`,
      `  var _out: VsOut;`,
      mainBody,
      `  return _out;`,
      `}`,
    ].join('\n');
  } else {
    const colorOut = outputs[0]?.name || 'fragColor';
    mainBody = mainBody.replace(new RegExp(`\\b${colorOut}\\b`, 'g'), '_outColor');
    const inFields = inputs.map(i => `  @location(${i.loc}) ${i.name}: ${i.wgslType},`).join('\n');
    const inParam = inputs.length ? `_in: FsIn` : '';
    return [
      inputs.length ? `struct FsIn {\n${inFields}\n};` : '',
      `@fragment fn fs_main(${inParam}) -> @location(0) vec4<f32> {`,
      `  var _outColor: vec4<f32> = vec4<f32>(0.0, 0.0, 0.0, 1.0);`,
      mainBody,
      `  return _outColor;`,
      `}`,
    ].join('\n');
  }
}

function vertexFormatOf(size, type, normalized) {
  if (type === GL.FLOAT) {
    if (size === 1) return 'float32';
    if (size === 2) return 'float32x2';
    if (size === 3) return 'float32x3';
    if (size === 4) return 'float32x4';
  }
  if (type === GL.UNSIGNED_BYTE) {
    if (size === 4) return normalized ? 'unorm8x4' : 'uint8x4';
    if (size === 2) return normalized ? 'unorm8x2' : 'uint8x2';
  }
  return 'float32x4';
}

function topologyOf(mode) {
  switch (mode) {
  case GL.TRIANGLES: return 'triangle-list';
  case GL.TRIANGLE_STRIP: return 'triangle-strip';
  case GL.LINES: return 'line-list';
  case GL.POINTS: return 'point-list';
  default: return 'triangle-list';
  }
}

export class WebGPUGl {
  #device;
  #adapterInfo;
  #memory = null;
  #wake = null;
  #nextId = 1;
  #nextCtx = 1;
  #error = 0;
  #pendingReads = 0;

  // Object tables
  #renderbuffers = new Map(); // id -> {width, height, format, texture}
  #framebuffers = new Map();  // id -> {colorRb}
  #buffers = new Map();       // id -> {gpuBuffer, size}
  #vaos = new Map();          // id -> {attribs: Map<loc, {bufferId, size, type, normalized, stride, offset, enabled}>}
  #shaders = new Map();       // id -> {type, source, wgsl, module, compiled, log}
  #programs = new Map();      // id -> {vsId, fsId, linked, log, pipelines: Map<key, GPURenderPipeline>}
  #exported = new Map();      // virtio-gpu resource id -> host renderbuffer id

  // Bound state
  #boundRb = 0;
  #boundFb = 0;
  #boundArrayBuf = 0;
  #boundElemBuf = 0;
  #boundVao = 0;
  #usedProgram = 0;
  #viewport = {x: 0, y: 0, w: 0, h: 0};
  #clearColor = {r: 0, g: 0, b: 0, a: 1};

  constructor(device, adapterInfo) {
    this.#device = device;
    this.#adapterInfo = adapterInfo || '';
    this.#vaos.set(0, {attribs: new Map()});
  }

  get device() { return this.#device; }
  get adapterInfo() { return this.#adapterInfo; }

  static fromDevice(device, adapterInfo) {
    return new WebGPUGl(device, adapterInfo || 'WebGPU');
  }

  static async create() {
    if (typeof navigator === 'undefined' || !navigator.gpu) return null;
    try {
      const adapter = await navigator.gpu.requestAdapter();
      if (!adapter) return null;
      const device = await adapter.requestDevice();
      if (!device) return null;
      const info = adapter.info
        ? [adapter.info.vendor, adapter.info.architecture, adapter.info.description].filter(Boolean).join(' ')
        : 'WebGPU';
      return new WebGPUGl(device, info || 'WebGPU');
    } catch {
      return null;
    }
  }

  get kind() { return 'webgpu'; }
  get rendererName() { return `vmia WebGPU (${this.#adapterInfo})`; }

  getExportedTexture(resId) {
    const rbId = this.#exported.get(resId);
    if (!rbId) return null;
    return this.#renderbuffers.get(rbId)?.texture ?? null;
  }

  #bytes(ptr, len) { return new Uint8Array(this.#memory().buffer, ptr, len); }
  #u32(ptr, count) { return new Uint32Array(this.#memory().buffer, ptr, count); }
  #i32(ptr, count) { return new Int32Array(this.#memory().buffer, ptr, count); }
  #str(ptr, len) { return new TextDecoder().decode(this.#bytes(ptr, len).slice()); }

  #currentTarget() {
    const fb = this.#framebuffers.get(this.#boundFb);
    if (!fb || !fb.colorRb) return null;
    return this.#renderbuffers.get(fb.colorRb) || null;
  }

  #glString(name, index) {
    if (index >= 0) return null;
    switch (name) {
    case GL.VENDOR: return 'vmia';
    case GL.RENDERER: return this.rendererName;
    case GL.VERSION: return 'OpenGL ES 3.0 (vmia WebGPU)';
    case GL.SHADING_LANGUAGE_VERSION: return 'OpenGL ES GLSL ES 3.00';
    case GL.EXTENSIONS: return '';
    default: return null;
    }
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
        if (outPtr) this.#i32(outPtr, 1)[0] = 0;
      },
      glFlush: () => {},
      glFinish: () => {},

      glViewport: (x, y, w, h) => { this.#viewport = {x, y, w, h}; },
      glScissor: () => {},
      glEnable: () => {},
      glDisable: () => {},
      glBlendFunc: () => {},
      glDepthFunc: () => {},
      glCullFace: () => {},
      glClearDepthf: () => {},
      glClearStencil: () => {},
      glClearColor: (r, g, b, a) => { this.#clearColor = {r, g, b, a}; },
      glClear: mask => {
        if (!(mask & GL.COLOR_BUFFER_BIT)) return;
        const target = this.#currentTarget();
        if (!target?.texture) return;
        const enc = this.#device.createCommandEncoder();
        const pass = enc.beginRenderPass({
          colorAttachments: [{
            view: target.texture.createView(),
            clearValue: this.#clearColor,
            loadOp: 'clear',
            storeOp: 'store',
          }],
        });
        pass.end();
        this.#device.queue.submit([enc.finish()]);
      },

      glGenRenderbuffers: (n, outPtr) => {
        const out = this.#u32(outPtr, n);
        for (let i = 0; i < n; ++i) {
          const id = this.#nextId++;
          this.#renderbuffers.set(id, {width: 0, height: 0, format: 0, texture: null});
          out[i] = id;
        }
      },
      glDeleteRenderbuffers: (n, ptr) => {
        const ids = this.#u32(ptr, n);
        for (let i = 0; i < n; ++i) {
          this.#renderbuffers.get(ids[i])?.texture?.destroy();
          this.#renderbuffers.delete(ids[i]);
        }
      },
      glBindRenderbuffer: (target, id) => { this.#boundRb = id; },
      glRenderbufferStorage: (target, format, width, height) => {
        const rb = this.#renderbuffers.get(this.#boundRb);
        if (!rb || width <= 0 || height <= 0) return;
        rb.texture?.destroy();
        rb.width = width;
        rb.height = height;
        rb.format = format;
        rb.texture = this.#device.createTexture({
          size: {width, height},
          format: 'rgba8unorm',
          usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_SRC | GPUTextureUsage.COPY_DST,
        });
      },

      glGenFramebuffers: (n, outPtr) => {
        const out = this.#u32(outPtr, n);
        for (let i = 0; i < n; ++i) {
          const id = this.#nextId++;
          this.#framebuffers.set(id, {colorRb: 0});
          out[i] = id;
        }
      },
      glDeleteFramebuffers: (n, ptr) => {
        const ids = this.#u32(ptr, n);
        for (let i = 0; i < n; ++i) this.#framebuffers.delete(ids[i]);
      },
      glBindFramebuffer: (target, id) => { this.#boundFb = id; },
      glFramebufferRenderbuffer: (target, attachment, rbtarget, rbId) => {
        const fb = this.#framebuffers.get(this.#boundFb);
        if (fb) fb.colorRb = rbId;
      },
      glCheckFramebufferStatus: () => (this.#currentTarget()?.texture ? GL.FRAMEBUFFER_COMPLETE : 0),

      glCreateShader: type => {
        const id = this.#nextId++;
        this.#shaders.set(id, {type, source: '', wgsl: '', module: null, compiled: false, log: ''});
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
        sh.source = full;
      },
      glCompileShader: id => {
        const sh = this.#shaders.get(id);
        if (!sh) return;
        try {
          sh.wgsl = transpileGlslToWgsl(sh.source, sh.type === GL.VERTEX_SHADER);
          sh.module = this.#device.createShaderModule({code: sh.wgsl});
          sh.compiled = true;
          sh.log = '';
        } catch (err) {
          sh.compiled = false;
          sh.log = String(err?.message || err);
        }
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
        this.#programs.set(id, {vsId: 0, fsId: 0, linked: false, log: '', pipelines: new Map()});
        return id;
      },
      glDeleteProgram: id => { this.#programs.delete(id); },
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
        p.linked = Boolean(vs?.compiled && fs?.compiled && vs.module && fs.module);
        p.log = p.linked ? '' : 'missing compiled vertex or fragment shader';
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

      glGenBuffers: (n, outPtr) => {
        const out = this.#u32(outPtr, n);
        for (let i = 0; i < n; ++i) {
          const id = this.#nextId++;
          this.#buffers.set(id, {gpuBuffer: null, size: 0});
          out[i] = id;
        }
      },
      glDeleteBuffers: (n, ptr) => {
        const ids = this.#u32(ptr, n);
        for (let i = 0; i < n; ++i) {
          this.#buffers.get(ids[i])?.gpuBuffer?.destroy();
          this.#buffers.delete(ids[i]);
        }
      },
      glBindBuffer: (target, id) => {
        if (target === GL.ARRAY_BUFFER) this.#boundArrayBuf = id;
        else if (target === GL.ELEMENT_ARRAY_BUFFER) this.#boundElemBuf = id;
      },
      glBufferData: (target, size, dataPtr, usage) => {
        const id = target === GL.ELEMENT_ARRAY_BUFFER ? this.#boundElemBuf : this.#boundArrayBuf;
        const buf = this.#buffers.get(id);
        if (!buf || size <= 0) return;
        buf.gpuBuffer?.destroy();
        const aligned = (size + 3) & ~3;
        buf.size = size;
        buf.gpuBuffer = this.#device.createBuffer({
          size: aligned,
          usage: GPUBufferUsage.VERTEX | GPUBufferUsage.INDEX | GPUBufferUsage.COPY_DST,
        });
        if (dataPtr) {
          const copy = new Uint8Array(aligned);
          copy.set(this.#bytes(dataPtr, size));
          this.#device.queue.writeBuffer(buf.gpuBuffer, 0, copy);
        }
      },
      glBufferSubData: (target, offset, size, dataPtr) => {
        const id = target === GL.ELEMENT_ARRAY_BUFFER ? this.#boundElemBuf : this.#boundArrayBuf;
        const buf = this.#buffers.get(id);
        if (!buf?.gpuBuffer || !dataPtr || size <= 0) return;
        const copy = new Uint8Array(this.#bytes(dataPtr, size));
        this.#device.queue.writeBuffer(buf.gpuBuffer, offset, copy);
      },

      glGenVertexArrays: (n, outPtr) => {
        const out = this.#u32(outPtr, n);
        for (let i = 0; i < n; ++i) {
          const id = this.#nextId++;
          this.#vaos.set(id, {attribs: new Map()});
          out[i] = id;
        }
      },
      glDeleteVertexArrays: (n, ptr) => {
        const ids = this.#u32(ptr, n);
        for (let i = 0; i < n; ++i) this.#vaos.delete(ids[i]);
      },
      glBindVertexArray: id => { this.#boundVao = id; },
      glEnableVertexAttribArray: idx => {
        const vao = this.#vaos.get(this.#boundVao);
        if (!vao) return;
        const a = vao.attribs.get(idx) || {bufferId: 0, size: 4, type: GL.FLOAT, normalized: false, stride: 0, offset: 0};
        a.enabled = true;
        vao.attribs.set(idx, a);
      },
      glDisableVertexAttribArray: idx => {
        const a = this.#vaos.get(this.#boundVao)?.attribs.get(idx);
        if (a) a.enabled = false;
      },
      glVertexAttribPointer: (idx, size, type, norm, stride, offset) => {
        const vao = this.#vaos.get(this.#boundVao);
        if (!vao) return;
        const a = vao.attribs.get(idx) || {enabled: false};
        a.bufferId = this.#boundArrayBuf;
        a.size = size;
        a.type = type;
        a.normalized = Boolean(norm);
        a.stride = stride || size * 4;
        a.offset = offset;
        vao.attribs.set(idx, a);
      },

      glDrawArrays: (mode, first, count) => {
        const target = this.#currentTarget();
        const prog = this.#programs.get(this.#usedProgram);
        const vao = this.#vaos.get(this.#boundVao);
        if (!target?.texture || !prog?.linked || !vao) return;
        const vs = this.#shaders.get(prog.vsId);
        const fs = this.#shaders.get(prog.fsId);

        // Group enabled attributes by (bufferId, stride) into WebGPU vertex buffer slots.
        const slotMap = new Map();
        const slots = [];
        for (const [loc, a] of vao.attribs.entries()) {
          if (!a.enabled || !a.bufferId) continue;
          const key = `${a.bufferId}:${a.stride}`;
          let slot = slotMap.get(key);
          if (!slot) {
            slot = {bufferId: a.bufferId, arrayStride: a.stride, attributes: []};
            slotMap.set(key, slot);
            slots.push(slot);
          }
          slot.attributes.push({
            shaderLocation: loc,
            offset: a.offset,
            format: vertexFormatOf(a.size, a.type, a.normalized),
          });
        }

        const topology = topologyOf(mode);
        const pipeKey = `${topology}|${JSON.stringify(slots.map(s => [s.arrayStride, s.attributes]))}`;
        let pipeline = prog.pipelines.get(pipeKey);
        if (!pipeline) {
          pipeline = this.#device.createRenderPipeline({
            layout: 'auto',
            vertex: {
              module: vs.module,
              entryPoint: 'vs_main',
              buffers: slots.map(s => ({arrayStride: s.arrayStride, attributes: s.attributes})),
            },
            fragment: {
              module: fs.module,
              entryPoint: 'fs_main',
              targets: [{format: 'rgba8unorm'}],
            },
            primitive: {topology},
          });
          prog.pipelines.set(pipeKey, pipeline);
        }

        const enc = this.#device.createCommandEncoder();
        const pass = enc.beginRenderPass({
          colorAttachments: [{
            view: target.texture.createView(),
            loadOp: 'load',
            storeOp: 'store',
          }],
        });
        if (this.#viewport.w > 0 && this.#viewport.h > 0) {
          pass.setViewport(this.#viewport.x, this.#viewport.y, this.#viewport.w, this.#viewport.h, 0, 1);
        }
        pass.setPipeline(pipeline);
        for (let i = 0; i < slots.length; ++i) {
          const b = this.#buffers.get(slots[i].bufferId);
          if (b?.gpuBuffer) pass.setVertexBuffer(i, b.gpuBuffer);
        }
        pass.draw(count, 1, first, 0);
        pass.end();
        this.#device.queue.submit([enc.finish()]);
      },

      vmia_gpu_export_rb: (rbId, resId) => {
        this.#exported.set(resId, rbId);
      },

      glReadPixels: (x, y, width, height, format, type, dstPtr) => {
        const target = this.#currentTarget();
        if (!target?.texture || width <= 0 || height <= 0 || !dstPtr) return;
        const rowBytes = width * 4;
        const bytesPerRow = Math.ceil(rowBytes / 256) * 256;
        const totalSize = bytesPerRow * height;
        const staging = this.#device.createBuffer({
          size: totalSize,
          usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ,
        });
        const enc = this.#device.createCommandEncoder();
        // Flip Y origin from OpenGL bottom-left to WebGPU top-left texture coordinates.
        const texY = Math.max(0, target.height - y - height);
        enc.copyTextureToBuffer(
          {texture: target.texture, origin: {x, y: texY, z: 0}},
          {buffer: staging, bytesPerRow, rowsPerImage: height},
          {width, height, depthOrArrayLayers: 1},
        );
        this.#device.queue.submit([enc.finish()]);

        this.#pendingReads++;
        staging.mapAsync(GPUMapMode.READ).then(() => {
          const mapped = new Uint8Array(staging.getMappedRange());
          const dst = new Uint8Array(this.#memory().buffer, dstPtr, rowBytes * height);
          // Flip rows back so dst row 0 is OpenGL bottom row (y = 0).
          for (let r = 0; r < height; ++r) {
            const srcRow = (height - 1 - r) * bytesPerRow;
            dst.set(mapped.subarray(srcRow, srcRow + rowBytes), r * rowBytes);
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
    };

    return new Proxy(api, {
      get: (target, name) => (name in target ? target[name] : () => 0),
    });
  }
}
