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
  createTexture(desc) {
    const tex = {desc, createView() { return {tex}; }, destroy() { log.push({op: 'destroyTexture'}); }};
    log.push({op: 'createTexture', size: desc.size, format: desc.format});
    return tex;
  },
  createShaderModule(desc) {
    log.push({op: 'createShaderModule', hasVertex: desc.code.includes('@vertex'), hasFragment: desc.code.includes('@fragment')});
    return {code: desc.code};
  },
  createRenderPipeline(desc) {
    log.push({op: 'createRenderPipeline', topology: desc.primitive.topology, colorFormat: desc.fragment.targets[0].format});
    return {desc, getBindGroupLayout() { return {}; }};
  },
  createCommandEncoder() {
    return {
      beginRenderPass(desc) {
        log.push({op: 'beginRenderPass', loadOp: desc.colorAttachments[0].loadOp});
        return {
          setPipeline() { log.push({op: 'setPipeline'}); },
          setBindGroup() {},
          setVertexBuffer() {},
          draw(vc, ic, fv, fi) { log.push({op: 'draw', vc, ic, fv, fi}); },
          end() { log.push({op: 'endPass'}); },
        };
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
assert.deepEqual(
  log.map(e => e.op),
  ['createTexture', 'createShaderModule', 'createShaderModule', 'createRenderPipeline', 'beginRenderPass', 'setPipeline', 'draw', 'endPass', 'submit'],
);
assert.equal(log.find(e => e.op === 'draw').vc, 3);

console.log('vk: naga spv-in (vertex+fragment) + WebGPUVk graphics RenderPass + triangle draw + exportedTexture ok');
