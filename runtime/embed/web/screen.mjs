// The screen of the desktop page (desktop.mjs; refactor/40-display.md): draws the guest's windows
// on a canvas (an OffscreenCanvas in the worker), each window a texture of its last frame. It
// draws with WebGPU where the browser has it, else WebGL2, else a 2D canvas; all three take the
// same frames and draw the same picture.
//
//   const screen = await createScreen(canvas)  screen.kind: 'webgpu' | 'webgl2' | '2d'
//   screen.upload(id, pixels, width, height, stride, alpha)  a frame: B, G, R, A bytes, rows
//     `stride` bytes apart, read before upload returns; with `alpha` premultiplied (Wayland's
//     ARGB8888), without it opaque whatever the A bytes are (XRGB8888)
//   screen.remove(id)
//   screen.draw(windows, width, height, background)  the canvas `width` x `height` device pixels, the
//     windows bottom to top, each {id, x, y, width, height} in device pixels. A window drawn larger
//     than its frame keeps its pixels' edges, one device pixel soft, so that letters and pixel art
//     stay sharp at any size and no pixel is wider than its neighbour; one of the frame's own size
//     is the frame, pixel by pixel
//   screen.lost  a WebGPU or WebGL2 screen: a promise of {message} once what it draws with is gone
//     (WebGPU's device.lost, WebGL2's webglcontextlost: a GPU process that crashed, a driver reset,
//     a canvas the browser cannot composite). It draws nothing more, and its canvas keeps the
//     context it gave: the next screen needs a new canvas (worker.mjs). A 2D screen has none.
//   screen.lose()  for the test only (tests/web/page.mjs, through page.mjs's vmiaLoseScreen): loses
//     it as the browser would, device.destroy() or WEBGL_lose_context

const BACKGROUND = [0.11, 0.12, 0.14];

export const SCREENS = ['webgpu', 'webgl2', '2d'];

export async function createScreen(canvas, prefer = SCREENS) {
  for (const kind of prefer) {
    try {
      const screen = kind === 'webgpu' ? await webgpuScreen(canvas) : kind === 'webgl2' ? webgl2Screen(canvas) : canvas2dScreen(canvas);
      if (screen) return screen;
    } catch {
      // the next one
    }
  }
  throw new Error('the browser can draw on this canvas with none of WebGPU, WebGL2 and a 2D canvas');
}

// ---- WebGPU ---------------------------------------------------------------------------------------

const WGSL = `
struct Rect { at: vec4f, opaque: vec4f };  // x, y, width, height in clip space; opaque.x 1 for XRGB
@group(0) @binding(0) var<uniform> rect: Rect;
@group(0) @binding(1) var frame: texture_2d<f32>;
@group(0) @binding(2) var linear: sampler;
struct Out { @builtin(position) position: vec4f, @location(0) uv: vec2f };
@vertex fn vertex(@builtin(vertex_index) index: u32) -> Out {
  let corner = vec2f(f32(index & 1u), f32(index >> 1u));
  var out: Out;
  out.position = vec4f(rect.at.xy + corner * rect.at.zw, 0.0, 1.0);
  out.uv = vec2f(corner.x, select(corner.y, 1.0 - corner.y, rect.opaque.y > 0.5));
  return out;
}
@fragment fn fragment(in: Out) -> @location(0) vec4f {
  let size = vec2f(textureDimensions(frame));
  let at = in.uv * size;
  let edge = floor(at + 0.5);
  let color = textureSample(frame, linear, (edge + clamp((at - edge) / fwidth(at), vec2f(-0.5), vec2f(0.5))) / size);
  return select(color, vec4f(color.rgb, 1.0), rect.opaque.x > 0.5);
}
`;

async function webgpuScreen(canvas) {
  if (!globalThis.navigator?.gpu) return null;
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
  if (adapter.limits?.maxBufferSize) requiredLimits.maxBufferSize = adapter.limits.maxBufferSize;
  if (adapter.limits?.maxStorageBufferBindingSize) requiredLimits.maxStorageBufferBindingSize = adapter.limits.maxStorageBufferBindingSize;
  if (adapter.limits?.maxColorAttachmentBytesPerSample) requiredLimits.maxColorAttachmentBytesPerSample = adapter.limits.maxColorAttachmentBytesPerSample;
  if (adapter.limits?.maxVertexBuffers) requiredLimits.maxVertexBuffers = adapter.limits.maxVertexBuffers;
  if (adapter.limits?.maxComputeInvocationsPerWorkgroup) requiredLimits.maxComputeInvocationsPerWorkgroup = adapter.limits.maxComputeInvocationsPerWorkgroup;
  if (adapter.limits?.maxComputeWorkgroupSizeX) requiredLimits.maxComputeWorkgroupSizeX = adapter.limits.maxComputeWorkgroupSizeX;
  if (adapter.limits?.maxComputeWorkgroupSizeY) requiredLimits.maxComputeWorkgroupSizeY = adapter.limits.maxComputeWorkgroupSizeY;
  if (adapter.limits?.maxComputeWorkgroupSizeZ) requiredLimits.maxComputeWorkgroupSizeZ = adapter.limits.maxComputeWorkgroupSizeZ;
  if (adapter.limits?.maxComputeWorkgroupStorageSize) requiredLimits.maxComputeWorkgroupStorageSize = adapter.limits.maxComputeWorkgroupStorageSize;
  if (adapter.limits?.maxComputeWorkgroupsPerDimension) requiredLimits.maxComputeWorkgroupsPerDimension = adapter.limits.maxComputeWorkgroupsPerDimension;
  if (adapter.limits?.maxStorageBuffersPerShaderStage) requiredLimits.maxStorageBuffersPerShaderStage = adapter.limits.maxStorageBuffersPerShaderStage;
  if (adapter.limits?.maxStorageTexturesPerShaderStage) requiredLimits.maxStorageTexturesPerShaderStage = adapter.limits.maxStorageTexturesPerShaderStage;
  if (adapter.limits?.maxSampledTexturesPerShaderStage) requiredLimits.maxSampledTexturesPerShaderStage = adapter.limits.maxSampledTexturesPerShaderStage;
  if (adapter.limits?.maxSamplersPerShaderStage) requiredLimits.maxSamplersPerShaderStage = adapter.limits.maxSamplersPerShaderStage;
  if (adapter.limits?.maxUniformBuffersPerShaderStage) requiredLimits.maxUniformBuffersPerShaderStage = adapter.limits.maxUniformBuffersPerShaderStage;
  if (adapter.limits?.maxBindingsPerBindGroup) requiredLimits.maxBindingsPerBindGroup = adapter.limits.maxBindingsPerBindGroup;
  if (adapter.limits?.maxDynamicUniformBuffersPerPipelineLayout) requiredLimits.maxDynamicUniformBuffersPerPipelineLayout = adapter.limits.maxDynamicUniformBuffersPerPipelineLayout;
  if (adapter.limits?.maxDynamicStorageBuffersPerPipelineLayout) requiredLimits.maxDynamicStorageBuffersPerPipelineLayout = adapter.limits.maxDynamicStorageBuffersPerPipelineLayout;
  const device = await adapter.requestDevice({requiredFeatures, requiredLimits});
  device.addEventListener('uncapturederror', event => console.error(`screen (WebGPU): ${event.error.message}`));
  const context = canvas.getContext('webgpu');
  if (!context) return null;
  const format = navigator.gpu.getPreferredCanvasFormat();
  context.configure({device, format, alphaMode: 'opaque'});
  const module = device.createShaderModule({code: WGSL});
  const pipeline = device.createRenderPipeline({
    layout: 'auto',
    vertex: {module, entryPoint: 'vertex'},
    fragment: {
      module, entryPoint: 'fragment',
      targets: [{format, blend: {
        color: {srcFactor: 'one', dstFactor: 'one-minus-src-alpha'}, // premultiplied, as Wayland's
        alpha: {srcFactor: 'one', dstFactor: 'one-minus-src-alpha'},
      }}],
    },
    primitive: {topology: 'triangle-strip'},
  });
  const sampler = device.createSampler({magFilter: 'linear', minFilter: 'linear'});
  const textures = new Map(); // id -> {texture, uniform, group, width, height, owned}
  const ubuf = new Float32Array(8);
  const adapterInfo = adapter.info
    ? [adapter.info.vendor, adapter.info.architecture, adapter.info.description].filter(Boolean).join(' ')
    : 'WebGPU';

  return {
    kind: 'webgpu',
    adapter, // held: Chromium loses the device once nothing holds its adapter
    device,
    adapterInfo,
    lost: device.lost.then(info => ({message: `WebGPU device lost (${info.reason}): ${info.message}`})),
    lose() { device.destroy(); },
    upload(id, pixels, width, height, stride, alpha, damage = null) {
      let entry = textures.get(id);
      const resized = !entry || !entry.owned || entry.isCanvas || entry.width !== width || entry.height !== height;
      if (resized) {
        if (entry?.owned) entry.texture.destroy();
        const texture = device.createTexture({
          size: [width, height], format: 'bgra8unorm',
          usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
        });
        const uniform = entry?.uniform ?? device.createBuffer({size: 32, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST});
        const group = device.createBindGroup({layout: pipeline.getBindGroupLayout(0), entries: [
          {binding: 0, resource: {buffer: uniform}}, {binding: 1, resource: texture.createView()}, {binding: 2, resource: sampler},
        ]});
        entry = {texture, uniform, group, width, height, owned: true, isCanvas: false};
        textures.set(id, entry);
      }
      entry.alpha = alpha;
      if (!resized && damage) {
        const {x: dx, y: dy, width: dw, height: dh} = damage;
        const off = dy * stride + dx * 4;
        const span = (dh - 1) * stride + dw * 4;
        device.queue.writeTexture(
          {texture: entry.texture, origin: [dx, dy, 0]},
          pixels.subarray(off, off + span),
          {offset: 0, bytesPerRow: stride, rowsPerImage: dh},
          [dw, dh]
        );
      } else {
        device.queue.writeTexture({texture: entry.texture}, pixels, {bytesPerRow: stride, rowsPerImage: height}, [width, height]);
      }
    },
    presentGpuTexture(id, texture, width, height, alpha, flipY = false) {
      let entry = textures.get(id);
      if (!entry || entry.texture !== texture) {
        if (entry?.owned) entry.texture.destroy();
        const uniform = entry?.uniform ?? device.createBuffer({size: 32, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST});
        const group = device.createBindGroup({layout: pipeline.getBindGroupLayout(0), entries: [
          {binding: 0, resource: {buffer: uniform}}, {binding: 1, resource: texture.createView()}, {binding: 2, resource: sampler},
        ]});
        entry = {texture, uniform, group, width, height, owned: false, isCanvas: false, flipY: Boolean(flipY)};
        textures.set(id, entry);
      }
      entry.width = width;
      entry.height = height;
      entry.alpha = alpha;
      entry.flipY = Boolean(flipY);
    },
    presentGpuCanvas(id, sourceCanvas, width, height, alpha) {
      let entry = textures.get(id);
      if (!entry || !entry.owned || !entry.isCanvas || entry.width !== width || entry.height !== height) {
        if (entry?.owned) entry.texture.destroy();
        const texture = device.createTexture({
          size: [width, height], format: 'rgba8unorm',
          usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST | GPUTextureUsage.RENDER_ATTACHMENT,
        });
        const uniform = entry?.uniform ?? device.createBuffer({size: 32, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST});
        const group = device.createBindGroup({layout: pipeline.getBindGroupLayout(0), entries: [
          {binding: 0, resource: {buffer: uniform}}, {binding: 1, resource: texture.createView()}, {binding: 2, resource: sampler},
        ]});
        entry = {texture, uniform, group, width, height, owned: true, isCanvas: true};
        textures.set(id, entry);
      }
      entry.alpha = alpha;
      device.queue.copyExternalImageToTexture({source: sourceCanvas}, {texture: entry.texture}, [width, height]);
    },
    remove(id) {
      const entry = textures.get(id);
      if (!entry) return;
      if (entry.owned) entry.texture.destroy();
      entry.uniform.destroy();
      textures.delete(id);
    },
    draw(windows, width, height, background = BACKGROUND) {
      if (canvas.width !== width || canvas.height !== height) canvas.width = width, canvas.height = height;
      const encoder = device.createCommandEncoder();
      const pass = encoder.beginRenderPass({colorAttachments: [{
        view: context.getCurrentTexture().createView(), loadOp: 'clear', storeOp: 'store',
        clearValue: {r: background[0], g: background[1], b: background[2], a: 1},
      }]});
      pass.setPipeline(pipeline);
      for (const window of windows) {
        const entry = textures.get(window.id);
        if (!entry) continue;
        ubuf[0] = (2 * window.x) / width - 1;
        ubuf[1] = 1 - (2 * window.y) / height;
        ubuf[2] = (2 * window.width) / width;
        ubuf[3] = (-2 * window.height) / height;
        ubuf[4] = entry.alpha ? 0 : 1;
        ubuf[5] = entry.flipY ? 1 : 0; ubuf[6] = 0; ubuf[7] = 0;
        device.queue.writeBuffer(entry.uniform, 0, ubuf);
        pass.setBindGroup(0, entry.group);
        pass.draw(4);
      }
      pass.end();
      device.queue.submit([encoder.finish()]);
    },
  };
}

// A window's rectangle in clip space, from its top left corner down: x, y, width, height.
function clipRect(window, width, height) {
  return new Float32Array([
    (2 * window.x) / width - 1, 1 - (2 * window.y) / height, (2 * window.width) / width, (-2 * window.height) / height,
  ]);
}

// ---- WebGL2 ---------------------------------------------------------------------------------------

const VERTEX = `#version 300 es
uniform vec4 rect;
out vec2 uv;
void main() {
  vec2 corner = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
  gl_Position = vec4(rect.xy + corner * rect.zw, 0.0, 1.0);
  uv = corner;
}`;
const FRAGMENT = `#version 300 es
precision highp float;
uniform sampler2D frame;
uniform bool opaque;
uniform bool swizzle;
in vec2 uv;
out vec4 color;
void main() {
  vec2 size = vec2(textureSize(frame, 0)), at = uv * size, edge = floor(at + 0.5);
  vec4 c = texture(frame, (edge + clamp((at - edge) / fwidth(at), -0.5, 0.5)) / size);
  color = swizzle ? c.bgra : c;
  if (opaque) color.a = 1.0;
}`;

function webgl2Screen(canvas) {
  const gl = canvas.getContext('webgl2', {alpha: false, antialias: false, premultipliedAlpha: true});
  if (!gl) return null;
  const shader = (type, source) => {
    const made = gl.createShader(type);
    gl.shaderSource(made, source);
    gl.compileShader(made);
    if (!gl.getShaderParameter(made, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(made));
    return made;
  };
  const program = gl.createProgram();
  gl.attachShader(program, shader(gl.VERTEX_SHADER, VERTEX));
  gl.attachShader(program, shader(gl.FRAGMENT_SHADER, FRAGMENT));
  gl.linkProgram(program);
  if (!gl.getProgramParameter(program, gl.LINK_STATUS)) throw new Error(gl.getProgramInfoLog(program));
  const rect = gl.getUniformLocation(program, 'rect');
  const opaque = gl.getUniformLocation(program, 'opaque');
  const swizzle = gl.getUniformLocation(program, 'swizzle');
  gl.useProgram(program);
  gl.bindVertexArray(gl.createVertexArray());
  gl.enable(gl.BLEND);
  gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
  gl.pixelStorei(gl.UNPACK_ALIGNMENT, 4);
  const textures = new Map(); // id -> {texture, width, height}
  const lost = new Promise(resolve => canvas.addEventListener('webglcontextlost', event => {
    resolve({message: `WebGL2 context lost${event.statusMessage ? `: ${event.statusMessage}` : ''}`});
  }, {once: true}));

  return {
    kind: 'webgl2',
    lost,
    lose() { gl.getExtension('WEBGL_lose_context')?.loseContext(); },
    upload(id, pixels, width, height, stride, alpha, damage = null) {
      let entry = textures.get(id);
      if (!entry) {
        const texture = gl.createTexture();
        gl.bindTexture(gl.TEXTURE_2D, texture);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
        entry = {texture, width: 0, height: 0};
        textures.set(id, entry);
      }
      gl.bindTexture(gl.TEXTURE_2D, entry.texture);
      gl.pixelStorei(gl.UNPACK_ROW_LENGTH, stride / 4);
      if (entry.width !== width || entry.height !== height) {
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, width, height, 0, gl.RGBA, gl.UNSIGNED_BYTE, pixels);
        entry.width = width, entry.height = height;
      } else if (damage) {
        const {x: dx, y: dy, width: dw, height: dh} = damage;
        gl.pixelStorei(gl.UNPACK_SKIP_PIXELS, dx);
        gl.pixelStorei(gl.UNPACK_SKIP_ROWS, dy);
        gl.texSubImage2D(gl.TEXTURE_2D, 0, dx, dy, dw, dh, gl.RGBA, gl.UNSIGNED_BYTE, pixels);
        gl.pixelStorei(gl.UNPACK_SKIP_PIXELS, 0);
        gl.pixelStorei(gl.UNPACK_SKIP_ROWS, 0);
      } else {
        gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, width, height, gl.RGBA, gl.UNSIGNED_BYTE, pixels);
      }
      gl.pixelStorei(gl.UNPACK_ROW_LENGTH, 0);
      entry.alpha = alpha;
      entry.swizzle = true;
    },
    presentGpuCanvas(id, sourceCanvas, width, height, alpha) {
      let entry = textures.get(id);
      if (!entry) {
        const texture = gl.createTexture();
        gl.bindTexture(gl.TEXTURE_2D, texture);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
        gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
        entry = {texture, width: 0, height: 0, swizzle: false};
        textures.set(id, entry);
      }
      gl.bindTexture(gl.TEXTURE_2D, entry.texture);
      if (entry.width !== width || entry.height !== height) {
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, gl.RGBA, gl.UNSIGNED_BYTE, sourceCanvas);
        entry.width = width;
        entry.height = height;
      } else {
        gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, gl.RGBA, gl.UNSIGNED_BYTE, sourceCanvas);
      }
      entry.alpha = alpha;
      entry.swizzle = false;
    },
    remove(id) {
      const entry = textures.get(id);
      if (entry) gl.deleteTexture(entry.texture), textures.delete(id);
    },
    draw(windows, width, height, background = BACKGROUND) {
      if (canvas.width !== width || canvas.height !== height) canvas.width = width, canvas.height = height;
      gl.viewport(0, 0, width, height);
      gl.clearColor(background[0], background[1], background[2], 1);
      gl.clear(gl.COLOR_BUFFER_BIT);
      for (const window of windows) {
        const entry = textures.get(window.id);
        if (!entry) continue;
        gl.bindTexture(gl.TEXTURE_2D, entry.texture);
        gl.uniform4f(rect, (2 * window.x) / width - 1, 1 - (2 * window.y) / height,
                     (2 * window.width) / width, (-2 * window.height) / height);
        gl.uniform1i(opaque, entry.alpha ? 0 : 1);
        gl.uniform1i(swizzle, entry.swizzle ? 1 : 0);
        gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4);
      }
    },
  };
}

// ---- A 2D canvas ----------------------------------------------------------------------------------

function canvas2dScreen(canvas) {
  const context = canvas.getContext('2d', {alpha: false});
  if (!context) return null;
  const frames = new Map(); // id -> {canvas, ctx, alpha}

  return {
    kind: '2d',
    upload(id, pixels, width, height, stride, alpha, damage = null) {
      let entry = frames.get(id);
      const same = entry && entry.canvas.width === width && entry.canvas.height === height;
      if (!same) {
        const c = new OffscreenCanvas(width, height);
        entry = {canvas: c, ctx: c.getContext('2d'), alpha};
        frames.set(id, entry);
      } else {
        entry.alpha = alpha;
      }
      const dx = (same && damage) ? damage.x : 0;
      const dy = (same && damage) ? damage.y : 0;
      const dw = (same && damage) ? damage.width : width;
      const dh = (same && damage) ? damage.height : height;
      // ImageData is R, G, B, A and not premultiplied: fast 32-bit integer swizzle for opaque pixels!
      const image = new ImageData(dw, dh);
      const out = image.data;
      const aligned = (pixels.byteOffset & 3) === 0 && (stride & 3) === 0;
      if (aligned) {
        const src32 = new Uint32Array(pixels.buffer, pixels.byteOffset, pixels.byteLength >>> 2);
        const dst32 = new Uint32Array(out.buffer);
        const stride32 = stride >>> 2;
        if (!alpha) {
          for (let row = 0; row < dh; ++row) {
            let s = (dy + row) * stride32 + dx;
            let d = row * dw;
            for (let col = 0; col < dw; ++col, ++s, ++d) {
              const px = src32[s];
              dst32[d] = ((px & 0xFF) << 16) | (px & 0xFF00) | ((px >>> 16) & 0xFF) | 0xFF000000;
            }
          }
        } else {
          for (let row = 0; row < dh; ++row) {
            let s = (dy + row) * stride32 + dx;
            let d = row * dw;
            for (let col = 0; col < dw; ++col, ++s, ++d) {
              const px = src32[s];
              const a = px >>> 24;
              if (a === 255) {
                dst32[d] = ((px & 0xFF) << 16) | (px & 0xFF00) | ((px >>> 16) & 0xFF) | 0xFF000000;
              } else if (a === 0) {
                dst32[d] = 0;
              } else {
                const inv = 255 / a;
                const r = Math.min(255, ((px >>> 16) & 0xFF) * inv) | 0;
                const g = Math.min(255, ((px >>> 8) & 0xFF) * inv) | 0;
                const b = Math.min(255, (px & 0xFF) * inv) | 0;
                dst32[d] = (a << 24) | (b << 16) | (g << 8) | r;
              }
            }
          }
        }
      } else {
        for (let row = 0; row < dh; ++row) {
          let from = (dy + row) * stride + dx * 4;
          let to = row * dw * 4;
          for (let col = 0; col < dw; ++col, from += 4, to += 4) {
            const a = alpha ? pixels[from + 3] : 255;
            const scale = a && a !== 255 ? 255 / a : 1;
            out[to] = pixels[from + 2] * scale;
            out[to + 1] = pixels[from + 1] * scale;
            out[to + 2] = pixels[from] * scale;
            out[to + 3] = a;
          }
        }
      }
      entry.ctx.putImageData(image, dx, dy);
    },
    remove(id) { frames.delete(id); },
    draw(windows, width, height, background = BACKGROUND) {
      if (canvas.width !== width || canvas.height !== height) canvas.width = width, canvas.height = height;
      const covers = windows.length === 1 && windows[0].x <= 0 && windows[0].y <= 0 &&
        windows[0].width >= width && windows[0].height >= height &&
        frames.get(windows[0].id) && !frames.get(windows[0].id).alpha;
      if (!covers) {
        context.fillStyle = `rgb(${background.map(c => Math.round(c * 255)).join(',')})`;
        context.fillRect(0, 0, width, height);
      }
      for (const window of windows) {
        const entry = frames.get(window.id);
        if (entry) context.drawImage(entry.canvas, window.x, window.y, window.width, window.height);
      }
    },
  };
}
