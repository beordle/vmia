#!/usr/bin/env node
// Step 1 verification for VMIA's Vulkan 1.1 Graphics -> WebGPU stack:
// 1) Compiles real SPIR-V 1.0 Vertex & Fragment triangle shaders via naga (glsl2wgsl.wasm spv2wgsl_compile).
// 2) Exercises WebGPUVk graphics pipeline creation, RenderPass, draw, WGSL caching, and zero-copy exportedTexture().

import assert from 'node:assert/strict';
import fs from 'node:fs';
import {WebGPUVk} from '../../runtime/embed/web/webgpu_vk.mjs';

const glsl2wgslPath = new URL('../../runtime/embed/web/glsl2wgsl.wasm', import.meta.url);
const compilerBytes = fs.readFileSync(glsl2wgslPath);
const compilerInst = new WebAssembly.Instance(new WebAssembly.Module(compilerBytes), {});

// Real SPIR-V 1.0 Vertex Shader: writes vec4(0, 0, 0, 1) to BuiltIn Position (gl_Position).
const spvVertex = new Uint8Array(new Uint32Array([
  0x07230203, 0x00010000, 0x00000000, 16, 0,
  (2 << 16) | 17, 1,                       // OpCapability Shader
  (3 << 16) | 14, 0, 1,                    // OpMemoryModel Logical GLSL450
  (6 << 16) | 15, 0, 4, 0x6e69616d, 0, 11, // OpEntryPoint Vertex %4 "main" %11
  (4 << 16) | 71, 11, 11, 0,               // OpDecorate %11 BuiltIn Position
  (2 << 16) | 19, 1,                       // %1 = OpTypeVoid
  (3 << 16) | 33, 2, 1,                    // %2 = OpTypeFunction %1
  (3 << 16) | 22, 5, 32,                   // %5 = OpTypeFloat 32
  (4 << 16) | 23, 6, 5, 4,                 // %6 = OpTypeVector %5 4
  (4 << 16) | 32, 10, 3, 6,                // %10 = OpTypePointer Output %6
  (4 << 16) | 59, 10, 11, 3,               // %11 = OpVariable %10 Output
  (4 << 16) | 43, 5, 12, 0x00000000,       // %12 = 0.0f
  (4 << 16) | 43, 5, 13, 0x3f800000,       // %13 = 1.0f
  (7 << 16) | 44, 6, 14, 12, 12, 12, 13,   // %14 = vec4(0, 0, 0, 1)
  (5 << 16) | 54, 1, 4, 0, 2,              // %4 = OpFunction %1 None %2
  (2 << 16) | 248, 3,                      // %3 = OpLabel
  (3 << 16) | 62, 11, 14,                  // OpStore %11 %14
  (1 << 16) | 253,                         // OpReturn
  (1 << 16) | 56,                          // OpFunctionEnd
]).buffer);

// Real SPIR-V 1.0 Fragment Shader: writes vec4(1, 0, 0, 1) to Location 0.
const spvFragment = new Uint8Array(new Uint32Array([
  0x07230203, 0x00010000, 0x00000000, 14, 0,
  (2 << 16) | 17, 1,                       // OpCapability Shader
  (3 << 16) | 14, 0, 1,                    // OpMemoryModel Logical GLSL450
  (6 << 16) | 15, 4, 4, 0x6e69616d, 0, 9,  // OpEntryPoint Fragment %4 "main" %9
  (3 << 16) | 16, 4, 7,                    // OpExecutionMode %4 OriginUpperLeft
  (4 << 16) | 71, 9, 30, 0,                // OpDecorate %9 Location 0
  (2 << 16) | 19, 1,                       // %1 = OpTypeVoid
  (3 << 16) | 33, 2, 1,                    // %2 = OpTypeFunction %1
  (3 << 16) | 22, 5, 32,                   // %5 = OpTypeFloat 32
  (4 << 16) | 23, 6, 5, 4,                 // %6 = OpTypeVector %5 4
  (4 << 16) | 32, 8, 3, 6,                 // %8 = OpTypePointer Output %6
  (4 << 16) | 59, 8, 9, 3,                 // %9 = OpVariable %8 Output
  (4 << 16) | 43, 5, 10, 0x3f800000,       // %10 = 1.0f
  (4 << 16) | 43, 5, 11, 0x00000000,       // %11 = 0.0f
  (7 << 16) | 44, 6, 12, 10, 11, 11, 10,   // %12 = vec4(1, 0, 0, 1)
  (5 << 16) | 54, 1, 4, 0, 2,              // %4 = OpFunction %1 None %2
  (2 << 16) | 248, 3,                      // %3 = OpLabel
  (3 << 16) | 62, 9, 12,                   // OpStore %9 %12
  (1 << 16) | 253,                         // OpReturn
  (1 << 16) | 56,                          // OpFunctionEnd
]).buffer);

// Minimal WebGPU constants + mock GPUDevice to verify WebGPUVk command recording cleanly in Node.
globalThis.GPUTextureUsage = {
  COPY_SRC: 1, COPY_DST: 2, TEXTURE_BINDING: 4, STORAGE_BINDING: 8, RENDER_ATTACHMENT: 16,
};
globalThis.GPUBufferUsage = {
  MAP_READ: 1, MAP_WRITE: 2, COPY_SRC: 4, COPY_DST: 8, INDEX: 16, VERTEX: 32, UNIFORM: 64, STORAGE: 128,
};

const log = [];
const mockDevice = {
  limits: {
    maxComputeWorkgroupsPerDimension: 65535,
    maxComputeWorkgroupSizeX: 256,
    maxComputeWorkgroupSizeY: 256,
    maxComputeWorkgroupSizeZ: 64,
    maxComputeInvocationsPerWorkgroup: 256,
    maxStorageBufferBindingSize: 134217728,
  },
  queue: {
    submit(cbs) { log.push({op: 'submit', count: cbs.length}); },
    writeBuffer() {},
    onSubmittedWorkDone() { return Promise.resolve(); },
  },
  createSampler(desc) {
    return {desc};
  },
  createTexture(desc) {
    const tex = {
      desc,
      createView(vdesc) {
        if (vdesc?.dimension) log.push({op: 'createView', dimension: vdesc.dimension});
        return {tex, dimension: vdesc?.dimension || '2d', baseMipLevel: vdesc?.baseMipLevel ?? 0, mipLevelCount: vdesc?.mipLevelCount ?? (desc.mipLevelCount || 1)};
      },
      destroy() { log.push({op: 'destroyTexture'}); },
    };
    log.push({op: 'createTexture', size: desc.size, format: desc.format, sampleCount: desc.sampleCount || 1, mipLevelCount: desc.mipLevelCount || 1});
    return tex;
  },
  createShaderModule(desc) {
    log.push({op: 'createShaderModule', hasVertex: desc.code.includes('@vertex'), hasFragment: desc.code.includes('@fragment'), code: desc.code});
    return {code: desc.code};
  },
  createBuffer(desc) {
    const backing = new Uint8Array(desc.size || 256);
    return {
      desc,
      backing,
      mapAsync() { return Promise.resolve(); },
      getMappedRange() { return backing.buffer; },
      unmap() {},
      destroy() {},
    };
  },
  createBindGroup(desc) {
    log.push({op: 'createBindGroup', entries: desc.entries.length});
    return {desc};
  },
  createRenderPipeline(desc) {
    log.push({
      op: 'createRenderPipeline',
      topology: desc.primitive.topology,
      cullMode: desc.primitive.cullMode,
      frontFace: desc.primitive.frontFace,
      targetCount: desc.fragment.targets.length,
      colorFormat: desc.fragment.targets[0].format,
      sampleCount: desc.multisample?.count || 1,
      blend0: desc.fragment.targets[0].blend || null,
      writeMask0: desc.fragment.targets[0].writeMask,
      depthStencil: desc.depthStencil || null,
    });
    return {desc, getBindGroupLayout() { return {}; }};
  },
  createCommandEncoder() {
    log.push({op: 'createCommandEncoder'});
    return {
      beginRenderPass(desc) {
        log.push({
          op: 'beginRenderPass',
          loadOp: desc.colorAttachments[0].loadOp,
          colorCount: desc.colorAttachments.length,
          hasResolve: Boolean(desc.colorAttachments[0].resolveTarget),
          stencilLoadOp: desc.depthStencilAttachment?.stencilLoadOp || null,
          stencilClearValue: desc.depthStencilAttachment?.stencilClearValue ?? null,
        });
        return {
          setPipeline() { log.push({op: 'setPipeline'}); },
          setBindGroup(g) { log.push({op: 'setBindGroup', g}); },
          setVertexBuffer(slot, _buf, off) { log.push({op: 'setVertexBuffer', slot, off}); },
          setViewport(x, y, w, h, minD, maxD) { log.push({op: 'setViewport', x, y, w, h, minD, maxD}); },
          setScissorRect(x, y, w, h) { log.push({op: 'setScissorRect', x, y, w, h}); },
          setStencilReference(ref) { log.push({op: 'setStencilReference', ref}); },
          draw(vc, ic, fv, fi) { log.push({op: 'draw', vc, ic, fv, fi}); },
          end() { log.push({op: 'endPass'}); },
        };
      },
      copyBufferToBuffer() { log.push({op: 'copyBufferToBuffer'}); },
      copyTextureToTexture() { log.push({op: 'copyTextureToTexture'}); },
      copyTextureToBuffer(src, dst, size) {
        log.push({op: 'copyTextureToBuffer', origin: src.origin, bytesPerRow: dst.bytesPerRow, size});
        // Fill 2 rows of 2x2 RGBA8 pixels (8 bytes/row) into aligned staging buffer
        const bpr = dst.bytesPerRow;
        dst.buffer.backing.set([0xde, 0xad, 0xbe, 0xef, 0x11, 0x22, 0x33, 0x44], 0);
        dst.buffer.backing.set([0xaa, 0xbb, 0xcc, 0xdd, 0x55, 0x66, 0x77, 0x88], bpr);
      },
      finish() { return {cmdBuf: true}; },
    };
  },
};

const vk = WebGPUVk.fromDevice(mockDevice, 'NodeMockWebGPU');
vk.setCompiler(compilerInst.exports);

// 1. Verify SPIR-V -> WGSL compilation + caching
const vsRes = vk.compileSpirvNaga(spvVertex);
assert.equal(vsRes.ok, true, `VS compile failed: ${vsRes.error}`);
assert.ok(vsRes.wgsl.includes('@vertex'), 'VS WGSL missing @vertex');
assert.equal(vsRes.entry_points[0].stage, 'vertex');

const fsRes = vk.compileSpirvNaga(spvFragment);
assert.equal(fsRes.ok, true, `FS compile failed: ${fsRes.error}`);
assert.ok(fsRes.wgsl.includes('@fragment'), 'FS WGSL missing @fragment');
assert.equal(fsRes.entry_points[0].stage, 'fragment');

// Cache hit returns identical object reference
assert.equal(vk.compileSpirvNaga(spvVertex), vsRes, 'SPIR-V WGSL cache miss');

// 2. Exercise full Graphics RenderPass -> Draw -> ExportedTexture pipeline
assert.equal(vk.createImage(1, 256, 256, 37), 0);
assert.equal(vk.createShaderSPIRV(10, spvVertex), 0);
assert.equal(vk.createShaderSPIRV(11, spvFragment), 0);
assert.equal(vk.createGraphicsPipeline(20, {vsShaderId: 10, fsShaderId: 11, colorFormat: 37, topology: 3}), 0);
assert.equal(vk.beginRenderPass(1, 0, {r: 0, g: 0, b: 0, a: 1}), 0);
assert.equal(vk.draw(20, 3, 1, 0, 0), 0);
assert.equal(vk.exportImage(1, 99), 0);

// exportedTexture() must auto-end pass and submit CommandEncoder!
const tex = vk.exportedTexture(99);
assert.ok(tex, 'exportedTexture returned null');
// Default Vulkan NDC is Y-down, so the first draw compiles the Y-flipped VS variant.
assert.deepEqual(
  log.map(e => e.op),
  ['createTexture', 'createShaderModule', 'createShaderModule', 'createRenderPipeline', 'createCommandEncoder', 'beginRenderPass', 'createShaderModule', 'createRenderPipeline', 'setPipeline', 'draw', 'endPass', 'submit'],
);
assert.equal(log.find(e => e.op === 'draw').vc, 3);

// 3. Exercise MRT (2 color targets + D24S8), full Blend/Cull/FrontFace/Stencil,
//    Dynamic Viewport (incl. negative-height Y-flip) & Scissor clamping,
//    CommandEncoder batching (multi-pass + copyBuffer -> 1 submit), and BindGroup cache hits.
log.length = 0;
assert.equal(vk.createImage(2, 128, 128, 37), 0);   // MRT color 0 (RGBA8)
assert.equal(vk.createImage(3, 128, 128, 97), 0);   // MRT color 1 (RGBA16F)
assert.equal(vk.createImage(4, 128, 128, 129), 0);  // Depth24PlusStencil8
assert.equal(vk.createBuffer(50, 256), 0);
assert.equal(vk.createBuffer(51, 256), 0);
assert.equal(vk.createShaderWGSL(12, '@group(0) @binding(0) var<uniform> u: vec4<f32>; @fragment fn main() -> @location(0) vec4<f32> { return u; }'), 0);
assert.equal(vk.createGraphicsPipeline(21, {
  vsShaderId: 10, fsShaderId: 12,
  colorCount: 2, colorFormats: [37, 97],
  depthFormat: 129, depthTest: true, depthWrite: true, depthCompareOp: 1, // less
  topology: 3, cullMode: 2, frontFace: 1, // back + cw
  blendStates: [
    {blendEnable: true, srcColorFactor: 6, dstColorFactor: 7, colorBlendOp: 0, srcAlphaFactor: 1, dstAlphaFactor: 7, alphaBlendOp: 0, writeMask: 0x7},
    {blendEnable: false, srcColorFactor: 1, dstColorFactor: 0, colorBlendOp: 0, srcAlphaFactor: 1, dstAlphaFactor: 0, alphaBlendOp: 0, writeMask: 0xF},
  ],
  stencilEnable: true, stencilReadMask: 0xFF, stencilWriteMask: 0x0F,
  stencilFront: {failOp: 0, passOp: 2, depthFailOp: 0, compareOp: 7},
  stencilBack: {failOp: 0, passOp: 0, depthFailOp: 0, compareOp: 7},
}), 0);
const pipeEv = log.find(e => e.op === 'createRenderPipeline');
assert.equal(pipeEv.targetCount, 2);
assert.equal(pipeEv.cullMode, 'back');
assert.equal(pipeEv.frontFace, 'cw');
assert.equal(pipeEv.writeMask0, 0x7);
assert.equal(pipeEv.blend0.color.srcFactor, 'src-alpha');
assert.equal(pipeEv.depthStencil.depthCompare, 'less');
assert.equal(pipeEv.depthStencil.stencilFront.passOp, 'replace');
assert.equal(pipeEv.depthStencil.stencilWriteMask, 0x0F);

// Batch 2 render passes + copyBuffer into ONE CommandEncoder and ONE queue.submit()
assert.equal(vk.beginRenderPass(2, 4, {r: 0.1, g: 0.2, b: 0.3, a: 1}, 1.0, [{imgId: 3, clearColor: {r: 0, g: 0, b: 0, a: 0}}], 5), 0);
vk.setViewport(0, 128, 128, -128, 0, 1);   // Vulkan Y-flip negative height -> normalized (0, 0, 128, 128)
vk.setScissor(-10, -5, 500, 500);          // Clamped to (0, 0, 128, 128)
vk.setStencilRef(7);
const uboBind = [{binding: 0, bufId: 50, offset: 0, range: 64}];
assert.equal(vk.draw(21, 6, 1, 0, 0, [], uboBind), 0);
// Creating and destroying a transient unbound staging buffer must NOT evict cached BindGroups!
assert.equal(vk.createBuffer(99, 64), 0);
vk.destroyBuffer(99);
assert.equal(vk.draw(21, 6, 1, 0, 0, [], uboBind), 0); // Must hit BindGroup cache!
vk.endRenderPass();
assert.equal(vk.copyBuffer(50, 51, 0, 0, 64), 0);     // Batched into same CommandEncoder!
assert.equal(vk.beginRenderPass(2, 4, null, null, [{imgId: 3, clearColor: null}], null), 0);
assert.equal(vk.draw(21, 3, 1, 0, 0, [], uboBind), 0);
vk.flushFrame();

const rpEv = log.find(e => e.op === 'beginRenderPass');
assert.equal(rpEv.colorCount, 2);
assert.equal(rpEv.stencilLoadOp, 'clear');
assert.equal(rpEv.stencilClearValue, 5);
const vpEv = log.find(e => e.op === 'setViewport');
assert.deepEqual({x: vpEv.x, y: vpEv.y, w: vpEv.w, h: vpEv.h}, {x: 0, y: 0, w: 128, h: 128});
const scEv = log.find(e => e.op === 'setScissorRect');
assert.deepEqual({x: scEv.x, y: scEv.y, w: scEv.w, h: scEv.h}, {x: 0, y: 0, w: 128, h: 128});
assert.equal(log.find(e => e.op === 'setStencilReference').ref, 7);
assert.equal(log.filter(e => e.op === 'createCommandEncoder').length, 1, 'Expected single batched CommandEncoder');
assert.equal(log.filter(e => e.op === 'submit').length, 1, 'Expected single batched queue.submit');
assert.equal(log.filter(e => e.op === 'copyBufferToBuffer').length, 1);
assert.equal(log.filter(e => e.op === 'createBindGroup').length, 1, 'Expected BindGroup cache hit across 3 draws');
assert.equal(log.filter(e => e.op === 'setPipeline').length, 2, 'Expected redundant setPipeline elided within pass 1');
assert.equal(log.filter(e => e.op === 'setBindGroup').length, 2, 'Expected redundant setBindGroup elided within pass 1');

// 4. Exercise SPIR-V UNIFORM_TEXEL_BUFFER (GLSL samplerBuffer / texelFetch) -> storage buffer lowering
const spvTexelBufFS = new Uint8Array(new Uint32Array([
  0x07230203, 0x00010000, 0x00000000, 20, 0,
  (2 << 16) | 17, 1,                                 // OpCapability Shader
  (2 << 16) | 17, 41,                                // OpCapability SampledBuffer
  (3 << 16) | 14, 0, 1,                              // OpMemoryModel Logical GLSL450
  (6 << 16) | 15, 4, 4, 0x6e69616d, 0, 9,            // OpEntryPoint Fragment %4 "main" %9
  (3 << 16) | 16, 4, 7,                              // OpExecutionMode %4 OriginUpperLeft
  (4 << 16) | 71, 9, 30, 0,                          // OpDecorate %9 Location 0
  (4 << 16) | 71, 13, 34, 0,                         // OpDecorate %13 DescriptorSet 0
  (4 << 16) | 71, 13, 33, 0,                         // OpDecorate %13 Binding 0
  (2 << 16) | 19, 1,                                 // %1 = OpTypeVoid
  (3 << 16) | 33, 2, 1,                              // %2 = OpTypeFunction %1
  (3 << 16) | 22, 5, 32,                             // %5 = OpTypeFloat 32
  (4 << 16) | 23, 6, 5, 4,                           // %6 = OpTypeVector %5 4
  (4 << 16) | 32, 8, 3, 6,                           // %8 = OpTypePointer Output %6
  (4 << 16) | 59, 8, 9, 3,                           // %9 = OpVariable %8 Output
  (4 << 16) | 21, 10, 32, 1,                         // %10 = OpTypeInt 32 1 (i32)
  (9 << 16) | 25, 11, 5, 5, 0, 0, 0, 1, 0,           // %11 = OpTypeImage %5 Buffer(5) 0 0 0 1 Unknown
  (4 << 16) | 32, 12, 0, 11,                         // %12 = OpTypePointer UniformConstant %11
  (4 << 16) | 59, 12, 13, 0,                         // %13 = OpVariable %12 UniformConstant
  (4 << 16) | 43, 10, 14, 3,                         // %14 = OpConstant %10 3
  (5 << 16) | 54, 1, 4, 0, 2,                        // %4 = OpFunction %1 None %2
  (2 << 16) | 248, 3,                                // %3 = OpLabel
  (4 << 16) | 61, 11, 15, 13,                        // %15 = OpLoad %11 %13
  (5 << 16) | 95, 6, 16, 15, 14,                     // %16 = OpImageFetch %6 %15 %14
  (3 << 16) | 62, 9, 16,                             // OpStore %9 %16
  (1 << 16) | 253,                                   // OpReturn
  (1 << 16) | 56,                                    // OpFunctionEnd
]).buffer);
const tboRes = vk.compileSpirvNaga(spvTexelBufFS);
assert.equal(tboRes.ok, true, `TBO SPIR-V lowering failed: ${tboRes.error}`);
assert.match(tboRes.wgsl, /var<storage(?:,\s*read)?>/, 'Expected TBO lowered to read-only storage buffer');
assert.equal(tboRes.bindings[0].kind, 'storage');

// 5. Exercise MSAA 4x image + pipeline + resolveImage + blitImage (fast 1:1 copy + scaled/Y-flip blit)
log.length = 0;
assert.equal(vk.createImage(60, 128, 128, 37, 4 << 28), 0); // MSAA 4x RGBA8
assert.equal(vk.createImage(61, 128, 128, 37, 0), 0);       // Resolved 1x RGBA8
assert.equal(vk.createImage(62, 64, 64, 37, 0), 0);         // Downscaled blit target
assert.equal(log.find(e => e.op === 'createTexture').sampleCount, 4);
assert.equal(vk.createGraphicsPipeline(22, {vsShaderId: 10, fsShaderId: 11, colorFormat: 37, topology: 3, sampleCount: 4}), 0);
assert.equal(log.find(e => e.op === 'createRenderPipeline').sampleCount, 4);
assert.equal(vk.resolveImage(60, 61, 128, 128), 0);
assert.equal(vk.blitImage(61, 61, 0, 0, 128, 128, 0, 0, 128, 128, 0), 0); // 1:1 fast copyTextureToTexture
assert.equal(vk.blitImage(61, 62, 0, 0, 128, 128, 0, 64, 64, 0, 1), 0);   // Y-flipped downscale blit
vk.flushFrame();
assert.ok(log.some(e => e.op === 'beginRenderPass' && e.hasResolve), 'Expected hardware MSAA resolve pass');
assert.equal(log.filter(e => e.op === 'copyTextureToTexture').length, 1);
assert.equal(log.filter(e => e.op === 'draw' && e.vc === 3).length, 1, 'Expected fullscreen-triangle blit draw');
assert.equal(log.filter(e => e.op === 'submit').length, 1, 'Expected resolve + 2 blits batched in 1 submit');

// 6. Exercise SPIR-V PushConstant -> @group(3) @binding(30) var<uniform> lowering
const spvPushConstFS = new Uint8Array(new Uint32Array([
  0x07230203, 0x00010000, 0x00000000, 20, 0,
  (2 << 16) | 17, 1,                                 // OpCapability Shader
  (3 << 16) | 14, 0, 1,                              // OpMemoryModel Logical GLSL450
  (6 << 16) | 15, 4, 4, 0x6e69616d, 0, 9,            // OpEntryPoint Fragment %4 "main" %9
  (3 << 16) | 16, 4, 7,                              // OpExecutionMode %4 OriginUpperLeft
  (4 << 16) | 71, 9, 30, 0,                          // OpDecorate %9 Location 0
  (3 << 16) | 71, 10, 2,                             // OpDecorate %10 Block
  (5 << 16) | 72, 10, 0, 35, 0,                      // OpMemberDecorate %10 0 Offset 0
  (2 << 16) | 19, 1,                                 // %1 = OpTypeVoid
  (3 << 16) | 33, 2, 1,                              // %2 = OpTypeFunction %1
  (3 << 16) | 22, 5, 32,                             // %5 = OpTypeFloat 32
  (4 << 16) | 23, 6, 5, 4,                           // %6 = OpTypeVector %5 4
  (4 << 16) | 32, 8, 3, 6,                           // %8 = OpTypePointer Output %6
  (4 << 16) | 59, 8, 9, 3,                           // %9 = OpVariable %8 Output
  (3 << 16) | 30, 10, 6,                             // %10 = OpTypeStruct %6
  (4 << 16) | 32, 11, 9, 10,                         // %11 = OpTypePointer PushConstant(9) %10
  (4 << 16) | 59, 11, 12, 9,                         // %12 = OpVariable %11 PushConstant(9)
  (4 << 16) | 21, 13, 32, 1,                         // %13 = OpTypeInt 32 1 (i32)
  (4 << 16) | 43, 13, 14, 0,                         // %14 = OpConstant %13 0
  (4 << 16) | 32, 15, 9, 6,                          // %15 = OpTypePointer PushConstant(9) %6
  (5 << 16) | 54, 1, 4, 0, 2,                        // %4 = OpFunction %1 None %2
  (2 << 16) | 248, 3,                                // %3 = OpLabel
  (5 << 16) | 65, 15, 16, 12, 14,                    // %16 = OpAccessChain %15 %12 %14
  (4 << 16) | 61, 6, 17, 16,                         // %17 = OpLoad %6 %16
  (3 << 16) | 62, 9, 17,                             // OpStore %9 %17
  (1 << 16) | 253,                                   // OpReturn
  (1 << 16) | 56,                                    // OpFunctionEnd
]).buffer);
const pcRes = vk.compileSpirvNaga(spvPushConstFS);
assert.equal(pcRes.ok, true, `PushConstant SPIR-V lowering failed: ${pcRes.error}`);
assert.ok(pcRes.wgsl.includes('@group(3) @binding(30)'), `Expected @group(3) @binding(30) in WGSL: ${pcRes.wgsl}`);
assert.equal(pcRes.bindings.length, 1);
assert.equal(pcRes.bindings[0].group, 3);
assert.equal(pcRes.bindings[0].binding, 30);
assert.equal(pcRes.bindings[0].kind, 'uniform');

// 7. Exercise Mipmap image creation (mipLevels=4) + mip 0 -> mip 1 blit downscale
log.length = 0;
assert.equal(vk.createImage(70, 64, 64, 37, 3 << 20), 0); // mipLevels = 3 + 1 = 4
assert.equal(log.find(e => e.op === 'createTexture').mipLevelCount, 4);
assert.equal(vk.blitImage(70, 70, 0, 0, 64, 64, 0, 0, 32, 32, 1 | (0 << 8) | (1 << 16)), 0);
vk.flushFrame();
assert.equal(log.filter(e => e.op === 'draw' && e.vc === 3).length, 1, 'Expected mip 0 -> mip 1 blit draw');

// 8. Exercise CubeMap (6 layers) & 2D Array (4 layers) texture creation and view dimensions
log.length = 0;
assert.equal(vk.createImage(90, 32, 32, 37, 1 << 26), 0); // CubeMap (6 faces)
assert.equal(vk.createImage(91, 32, 32, 37, 3 << 12), 0); // 2D Array (3 + 1 = 4 layers)
const texEvs = log.filter(e => e.op === 'createTexture');
assert.deepEqual(texEvs[0].size, [32, 32, 6]);
assert.deepEqual(texEvs[1].size, [32, 32, 4]);
const viewDims = log.filter(e => e.op === 'createView').map(e => e.dimension);
assert.ok(viewDims.includes('cube'), 'Expected cube sampleView');
assert.ok(viewDims.includes('2d-array'), 'Expected 2d-array sampleView');
// A mipmapped cube map: layers and mip levels have their own bits of the image word.
log.length = 0;
assert.equal(vk.createImage(92, 32, 32, 37, (1 << 26) | (2 << 20)), 0);
const cubeMip = log.find(e => e.op === 'createTexture');
assert.deepEqual(cubeMip.size, [32, 32, 6]);
assert.equal(cubeMip.mipLevelCount, 3);

// 9. Exercise Wasm imports() cached memory views & scratch vk_draw decoder (incl. after memory.grow)
log.length = 0;
const wasmMem = new WebAssembly.Memory({initial: 1});
const imp = vk.imports(() => wasmMem);
const writeDrawArgs = (vbOff, bindOff, vbId, vbByteOff, bufId, bRange) => {
  const view = new DataView(wasmMem.buffer);
  view.setUint32(vbOff + 0, vbId, true);
  view.setUint32(vbOff + 4, vbByteOff, true);
  view.setUint32(bindOff + 0, 0, true);      // binding 0
  view.setUint32(bindOff + 4, bufId, true);  // bufId
  view.setUint32(bindOff + 8, 0, true);      // offset lo
  view.setUint32(bindOff + 12, 0, true);     // offset hi
  view.setUint32(bindOff + 16, bRange, true);// range lo
  view.setUint32(bindOff + 20, 0, true);     // range hi
};
writeDrawArgs(64, 128, 50, 16, 50, 64);
assert.equal(vk.beginRenderPass(2, 4, null, null, [{imgId: 3, clearColor: null}], null), 0);
assert.equal(imp.vk_draw(21, 3, 1, 0, 0, 64, 1, 128, 1), 0);
wasmMem.grow(1); // Invalidates cached ArrayBuffer; u8/dv must refresh automatically
writeDrawArgs(64, 128, 51, 32, 50, 64);
assert.equal(imp.vk_draw(21, 6, 1, 0, 0, 64, 1, 128, 1), 0);
vk.flushFrame();
const vbs = log.filter(e => e.op === 'setVertexBuffer');
assert.equal(vbs.length, 2);
assert.equal(vbs[0].off, 16);
assert.equal(vbs[1].off, 32);
assert.equal(log.filter(e => e.op === 'setPipeline').length, 1, 'Expected single setPipeline across 2 vk_draw calls');
assert.equal(log.filter(e => e.op === 'setBindGroup').length, 1, 'Expected single setBindGroup across 2 vk_draw calls');

// 9. Exercise integer color target (R16Uint, format 74) paired with float-output FS (Zink u_blitter)
log.length = 0;
assert.equal(vk.createGraphicsPipeline(23, {vsShaderId: 10, fsShaderId: 11, colorFormat: 74, topology: 3, blend: true}), 0);
const patchedMod = log.find(e => e.op === 'createShaderModule');
assert.ok(patchedMod, 'Expected patched integer-output fragment shader module for R16Uint target');
const intPipe = log.find(e => e.op === 'createRenderPipeline');
assert.equal(intPipe.colorFormat, 'r16uint');
assert.equal(intPipe.blend0, null, 'Blending must be disabled on integer color targets');



// 10. Exercise GL 4.3+ WebGPU compat: 1D texture with COLOR_ATTACHMENT bit, VS/FS interface reconciliation, compute dispatch padding
log.length = 0;
assert.equal(vk.createImage(70, 256, 1, 109, (1 << 27) | 0x10), 0); // VK_IMAGE_TYPE_1D + COLOR_ATTACHMENT_BIT
assert.equal(vk.beginRenderPass(70, 0), 0); // 1D image safely skipped as render pass target
assert.equal(vk.createShaderWGSL(71, `
struct VsOut {
  @builtin(position) pos: vec4<f32>,
  @location(0) col: vec4<f32>,
  @location(1) norm: vec4<f32>,
}
@vertex fn main() -> VsOut { return VsOut(vec4<f32>(0.0), vec4<f32>(1.0), vec4<f32>(0.0)); }
`), 0);
assert.equal(vk.createShaderWGSL(72, `
@fragment fn main(@location(0) @interpolate(flat) c: vec4<f32>, @location(1) n: vec3<f32>, @location(2) extra: vec2<f32>) -> @location(0) vec4<f32> {
  return vec4<f32>(c.rgb + n + vec3<f32>(extra, 0.0), 1.0);
}
`), 0);
const shaderCodesBefore = log.filter(e => e.op === 'createShaderModule').length;
assert.equal(vk.createGraphicsPipeline(73, {vsShaderId: 71, fsShaderId: 72, colorFormat: 37, topology: 3}), 0);
assert.ok(log.filter(e => e.op === 'createShaderModule').length >= shaderCodesBefore + 2, 'Expected both VS and FS patched for flat/vec4->vec3/missing-loc');

// 11. Exercise copyImageToBuffer (glReadPixels / GPU picking readback with 256B row stride unpacking)
log.length = 0;
assert.equal(vk.createBuffer(80, 128), 0);
let readbackWoken = false;
assert.equal(vk.copyImageToBuffer(61, 80, 4, 8, 2, 2, 8, 16, () => { readbackWoken = true; }), 0);
await new Promise(r => setTimeout(r, 0));
assert.equal(readbackWoken, true, 'Expected wake callback after copyImageToBuffer readback');
const c2b = log.find(e => e.op === 'copyTextureToBuffer');
assert.deepEqual(c2b.origin, [4, 8, 0]);
assert.equal(c2b.bytesPerRow, 256);
const rbMem = new WebAssembly.Memory({initial: 1});
const rbImp = vk.imports(() => rbMem);
assert.equal(rbImp.vk_read_buffer(80, 16, 0, 0, 16), 0);
assert.deepEqual(
  Array.from(new Uint8Array(rbMem.buffer, 0, 16)),
  [0xde, 0xad, 0xbe, 0xef, 0x11, 0x22, 0x33, 0x44, 0xaa, 0xbb, 0xcc, 0xdd, 0x55, 0x66, 0x77, 0x88],
);

// 12. Exercise Component-packed varyings (_c3_), VkImageView swizzle (preserving diagnostic directive), and Y-flip frontFace
log.length = 0;
assert.equal(vk.createShaderWGSL(81, `
struct VsOut {
  @builtin(position) pos: vec4<f32>,
  @location(1) @interpolate(flat) col: vec4<f32>,
}
@vertex fn main() -> VsOut { return VsOut(vec4<f32>(0.0), vec4<f32>(1.0, 0.5, 0.25, 0.75)); }
`, ['main'], [], true), 0);
assert.equal(vk.createShaderWGSL(82, `diagnostic(off, derivative_uniformity);
@group(2) @binding(128) var glyph: texture_2d<f32>;
@group(2) @binding(384) var samp: sampler;
@fragment fn main(@location(1) @interpolate(flat) slot_33_: vec3<f32>, @location(13) @interpolate(flat) slot_33_c3_: f32) -> @location(0) vec4<f32> {
  let g = textureSample(glyph, samp, vec2<f32>(0.5, 0.5));
  return vec4<f32>(slot_33_, slot_33_c3_ * g.a);
}
`, ['main'], [], true), 0);
assert.equal(vk.createGraphicsPipeline(83, {vsShaderId: 81, fsShaderId: 82, colorFormat: 37, topology: 3, frontFace: 0, cullMode: 2}), 0);
const compFsMod = log.filter(e => e.op === 'createShaderModule').pop();
assert.ok(compFsMod?.code?.includes('let slot_33_c3_: f32 = _vmia_in_slot_33_.w;'),
  `Expected Component-packed slot_33_c3_ sliced from _vmia_in_slot_33_.w, got:\n${compFsMod?.code}`);
log.length = 0;
assert.equal(vk.createImage(84, 16, 16, 9, 0), 0); // r8unorm
assert.equal(vk.createSampler(85, 1, 1, 2, 2), 0);
assert.equal(vk.beginRenderPass(2, 0, null, null), 0);
vk.setViewport(0, 0, 16, 16, 0, 1); // positive h -> viewportYFlip = true -> flips frontFace ccw -> cw
const swz3222 = 0x3222 * 0x100000000 + 84; // (ONE, ONE, ONE, R)
assert.equal(vk.draw(83, 3, 1, 0, 0, [], [{binding: (0x80000000 | (2 << 16) | 128) >>> 0, bufId: 0, offset: swz3222, range: 85}]), 0);
vk.flushFrame();
const swzFsMod = log.find(e => e.op === 'createShaderModule' && e.code?.includes('_vmia_swz_3222_f32'));
assert.ok(swzFsMod, 'Expected swizzled fragment shader module for 0x3222');
assert.ok(swzFsMod.code.startsWith('diagnostic(off, derivative_uniformity);'),
  'Swizzle helper must be appended after WGSL diagnostic directives');
const flippedPipe = log.find(e => e.op === 'createRenderPipeline');
assert.equal(flippedPipe?.frontFace, 'ccw', 'Positive viewport height cancels WebGPU Y-flip so frontFace stays ccw');
vk.setViewport(0, 16, 16, -16, 0, 1); // negative h (VK_KHR_maintenance1) flips framebuffer Y -> frontFace flips ccw -> cw
log.length = 0;
assert.equal(vk.beginRenderPass(2, 0, null, null), 0);
assert.equal(vk.draw(83, 3, 1, 0, 0, [], [{binding: (0x80000000 | (2 << 16) | 128) >>> 0, bufId: 0, offset: swz3222, range: 85}]), 0);
vk.flushFrame();
const negHPipe = log.find(e => e.op === 'createRenderPipeline');
assert.equal(negHPipe?.frontFace, 'cw', 'Negative viewport height must flip frontFace ccw -> cw');

// 13. Exercise 1:1 sub-rect blitImage -> copyTextureToTexture fast path (works on integer/depth textures)
log.length = 0;
assert.equal(vk.createImage(93, 32, 32, 74, 0), 0); // r16uint
assert.equal(vk.createImage(94, 32, 32, 74, 0), 0); // r16uint
assert.equal(vk.blitImage(93, 94, 4, 6, 12, 14, 8, 10, 16, 18, 0), 0);
vk.flushFrame();
assert.equal(log.filter(e => e.op === 'draw').length, 0, '1:1 same-format sub-rect blit should use copyTextureToTexture, not shader draw');

// 14. Exercise dynamic setBlendConstants, setDepthBias, and point-list quad expansion
log.length = 0;
vk.setBlendConstants(0.25, 0.5, 0.75, 1.0);
vk.setDepthBias(-2.0, 0.0, -2.0);
assert.equal(vk.createShaderWGSL(95, `
struct VsOut { @builtin(position) pos: vec4<f32>, @location(14) psize: f32, }
@vertex fn main() -> VsOut { return VsOut(vec4<f32>(0.0, 0.0, 0.0, 1.0), 16.0); }
`, ['main'], [], true), 0);
assert.equal(vk.createShaderWGSL(96, `
@fragment fn main(@location(15) pc: vec2<f32>) -> @location(0) vec4<f32> { return vec4<f32>(pc, 1.0, 1.0); }
`, ['main'], [], true), 0);
assert.equal(vk.createGraphicsPipeline(97, {vsShaderId: 95, fsShaderId: 96, colorFormat: 37, depthFormat: 126, topology: 0, depthTest: true, depthWrite: true}), 0);
log.length = 0;
assert.equal(vk.beginRenderPass(2, 4, null, null), 0);
assert.equal(vk.draw(97, 2, 1, 0, 0, [], []), 0);
vk.flushFrame();
const ptPipe = log.find(e => e.op === 'createRenderPipeline');
assert.equal(ptPipe?.topology, 'triangle-list', 'Point-sprite pipeline must expand point-list to triangle-list quads');
assert.equal(ptPipe?.depthStencil?.depthBias, -2, 'Dynamic depthBias must be applied to pipeline variant');
const ptDraw = log.find(e => e.op === 'draw');
assert.equal(ptDraw?.vc, 6, 'Expanded point-sprite draw must emit 6 vertices per point');
assert.equal(ptDraw?.ic, 2, 'Expanded point-sprite draw must instance over point count');
vk.setDepthBias(0, 0, 0);

// 15. Exercise 3D texture creation (bit 25 + depth in bits 12..19), storage binding, and comparison sampler
log.length = 0;
assert.equal(vk.createImage(98, 4, 4, 37, (1 << 25) | (3 << 12)), 0); // 4x4x4 3D RGBA8
const tex3d = log.find(e => e.op === 'createTexture');
assert.deepEqual(tex3d?.size, [4, 4, 4]);
const view3d = log.find(e => e.op === 'createView');
assert.equal(view3d?.dimension, '3d');
assert.equal(vk.createSampler(99, 1 | (1 << 8) | (3 << 12), 1, 2 | (2 << 8), 2), 0); // compare LEQUAL + clamp-to-edge W

console.log('vk: naga spv-in (incl. UNIFORM_TEXEL_BUFFER + PushConstant) + WebGPUVk graphics (Blend/Cull/Stencil + MRT + MSAA/Resolve + Mipmap Blit + CopyImageToBuffer + GL4.3 compat + CubeMap/2DArray + Integer color target + Viewport/Scissor + CommandEncoder batching + BindGroup cache + cached memory views) ok');
