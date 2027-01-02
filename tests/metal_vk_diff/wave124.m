// Wave 124 (P5 #2): Zero-Extension Hardware Tessellation
// 1. Quad patch heightfield (constant factors, integer partition, displaced 3D surface)
// 2. Triangle patch barycentric 3D dome
// 3. [[stage_in]] patch_control_point<CP> + drawIndexedPatches (uint16 CP index buffer, perPatch factors)
// 4. Compute -> Tessellation adaptive LOD (GPU writes MTLQuadTessellationFactorsHalf + patch culling)
// 5. FractionalEven partition + tessellationFactorScaleEnabled + CCW winding
// 6. Instanced drawPatches (instanceCount=4, baseInstance=1, perInstance factors, [[instance_id]] + [[patch_id]])

static uint16_t w124_f32_to_f16(float f) {
    uint32_t x = 0;
    memcpy(&x, &f, 4);
    uint32_t s = (x >> 16) & 0x8000u;
    int32_t e = (int32_t)((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = x & 0x7FFFFFu;
    if (e <= 0) return (uint16_t)s;
    if (e >= 31) return (uint16_t)(s | 0x7C00u);
    return (uint16_t)(s | ((uint32_t)e << 10) | (m >> 13));
}

static int w124_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

typedef struct {
    float pos[3];
    float _pad;
    float col[4];
} W124CP;

static void run_wave124_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;

    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                  width:W height:H mipmapped:NO];
    dd.usage = MTLTextureUsageRenderTarget;
    dd.storageMode = MTLStorageModePrivate;

    MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
    dsd.depthCompareFunction = MTLCompareFunctionLess;
    dsd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

    id<MTLFunction> fs_lit = [lib newFunctionWithName:@"fs_w124_tess_lit"];

    // ---- Test 1: Quad patch heightfield (constant factors 8x8, Integer partition, 3D displaced wave) ----
    if (w124_match(filter, "w124_01_tess_quad_heightfield_3d")) {
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w124_quad_wave"];
        rpd.fragmentFunction = fs_lit;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        rpd.maxTessellationFactor = 16;
        rpd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionConstant;
        rpd.tessellationOutputWindingOrder = MTLWindingClockwise;
        rpd.tessellationPartitionMode = MTLTessellationPartitionModeInteger;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLQuadTessellationFactorsHalf tf = {
            .edgeTessellationFactor = {w124_f32_to_f16(16.0f), w124_f32_to_f16(16.0f), w124_f32_to_f16(16.0f), w124_f32_to_f16(16.0f)},
            .insideTessellationFactor = {w124_f32_to_f16(16.0f), w124_f32_to_f16(16.0f)},
        };
        id<MTLBuffer> tfBuf = [dev newBufferWithBytes:&tf length:sizeof(tf) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.08, 0.14, 1.0);
        rp.depthAttachment.texture = dt;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.depthAttachment.clearDepth = 1.0;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        [enc setCullMode:MTLCullModeNone];
        [enc setTessellationFactorBuffer:tfBuf offset:0 instanceStride:0];
        [enc drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w124_01_tess_quad_heightfield_3d", 4);
    }

    // ---- Test 2: Triangle patch barycentric 3D dome ----
    if (w124_match(filter, "w124_02_tess_tri_barycentric_3d")) {
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w124_tri_dome"];
        rpd.fragmentFunction = fs_lit;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        rpd.maxTessellationFactor = 16;
        rpd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionConstant;
        rpd.tessellationOutputWindingOrder = MTLWindingClockwise;
        rpd.tessellationPartitionMode = MTLTessellationPartitionModeInteger;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLTriangleTessellationFactorsHalf tf = {
            .edgeTessellationFactor = {w124_f32_to_f16(8.0f), w124_f32_to_f16(8.0f), w124_f32_to_f16(8.0f)},
            .insideTessellationFactor = w124_f32_to_f16(8.0f),
        };
        id<MTLBuffer> tfBuf = [dev newBufferWithBytes:&tf length:sizeof(tf) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.06, 0.12, 1.0);
        rp.depthAttachment.texture = dt;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.depthAttachment.clearDepth = 1.0;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        [enc setCullMode:MTLCullModeNone];
        [enc setTessellationFactorBuffer:tfBuf offset:0 instanceStride:0];
        [enc drawPatches:3 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w124_02_tess_tri_barycentric_3d", 4);
    }

    // ---- Test 3: [[stage_in]] patch_control_point<CP> + drawIndexedPatches (uint16 CP indices, perPatch factors) ----
    if (w124_match(filter, "w124_03_tess_stage_in_cp_indexed_3d")) {
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3;
        vd.attributes[0].offset = 0;
        vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4;
        vd.attributes[1].offset = 16;
        vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(W124CP);
        vd.layouts[0].stepFunction = MTLVertexStepFunctionPerPatchControlPoint;
        vd.layouts[0].stepRate = 1;

        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w124_stage_in_cp"];
        rpd.fragmentFunction = fs_lit;
        rpd.vertexDescriptor = vd;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        rpd.maxTessellationFactor = 16;
        rpd.tessellationControlPointIndexType = MTLTessellationControlPointIndexTypeUInt16;
        rpd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionPerPatch;
        rpd.tessellationOutputWindingOrder = MTLWindingClockwise;
        rpd.tessellationPartitionMode = MTLTessellationPartitionModeInteger;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        // 6 shared vertices forming 2 side-by-side quad patches
        W124CP cps[6] = {
            {{-0.85f, -0.65f, 0.0f}, 0.0f, {0.95f, 0.25f, 0.20f, 1.0f}},
            {{ 0.00f, -0.65f, 0.0f}, 0.0f, {0.25f, 0.90f, 0.35f, 1.0f}},
            {{ 0.85f, -0.65f, 0.0f}, 0.0f, {0.20f, 0.45f, 0.95f, 1.0f}},
            {{-0.85f,  0.65f, 0.0f}, 0.0f, {0.95f, 0.85f, 0.20f, 1.0f}},
            {{ 0.00f,  0.65f, 0.0f}, 0.0f, {0.20f, 0.85f, 0.90f, 1.0f}},
            {{ 0.85f,  0.65f, 0.0f}, 0.0f, {0.90f, 0.30f, 0.85f, 1.0f}},
        };
        uint16_t cpIdx[8] = {0, 1, 4, 3,  1, 2, 5, 4};
        MTLQuadTessellationFactorsHalf tfs[2] = {
            {{w124_f32_to_f16(4.0f), w124_f32_to_f16(4.0f), w124_f32_to_f16(4.0f), w124_f32_to_f16(4.0f)},
             {w124_f32_to_f16(4.0f), w124_f32_to_f16(4.0f)}},
            {{w124_f32_to_f16(8.0f), w124_f32_to_f16(8.0f), w124_f32_to_f16(8.0f), w124_f32_to_f16(8.0f)},
             {w124_f32_to_f16(8.0f), w124_f32_to_f16(8.0f)}},
        };
        id<MTLBuffer> cpBuf = [dev newBufferWithBytes:cps length:sizeof(cps) options:MTLResourceStorageModeShared];
        id<MTLBuffer> idxBuf = [dev newBufferWithBytes:cpIdx length:sizeof(cpIdx) options:MTLResourceStorageModeShared];
        id<MTLBuffer> tfBuf = [dev newBufferWithBytes:tfs length:sizeof(tfs) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.09, 1.0);
        rp.depthAttachment.texture = dt;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.depthAttachment.clearDepth = 1.0;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        [enc setCullMode:MTLCullModeNone];
        [enc setVertexBuffer:cpBuf offset:0 atIndex:0];
        [enc setTessellationFactorBuffer:tfBuf offset:0 instanceStride:0];
        [enc drawIndexedPatches:4 patchStart:0 patchCount:2
               patchIndexBuffer:nil patchIndexBufferOffset:0
        controlPointIndexBuffer:idxBuf controlPointIndexBufferOffset:0
                  instanceCount:1 baseInstance:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w124_03_tess_stage_in_cp_indexed_3d", 4);
    }

    // ---- Test 4: GPU-Driven Compute -> Tessellation adaptive LOD + patch culling (edge=0) ----
    if (w124_match(filter, "w124_04_tess_compute_adaptive_lod_3d")) {
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        NSError *err = nil;
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w124_tess_factors"] error:&err];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w124_grid_patches"];
        rpd.fragmentFunction = fs_lit;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        rpd.maxTessellationFactor = 16;
        rpd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionPerPatch;
        rpd.tessellationOutputWindingOrder = MTLWindingClockwise;
        rpd.tessellationPartitionMode = MTLTessellationPartitionModeInteger;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        id<MTLBuffer> tfBuf = [dev newBufferWithLength:sizeof(MTLQuadTessellationFactorsHalf) * 4 options:MTLResourceStorageModeShared];
        memset(tfBuf.contents, 0, sizeof(MTLQuadTessellationFactorsHalf) * 4);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> cenc = [cb computeCommandEncoder];
        [cenc setComputePipelineState:cpso];
        [cenc setBuffer:tfBuf offset:0 atIndex:0];
        [cenc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [cenc endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.06, 0.12, 1.0);
        rp.depthAttachment.texture = dt;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.depthAttachment.clearDepth = 1.0;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        [enc setCullMode:MTLCullModeNone];
        [enc setTessellationFactorBuffer:tfBuf offset:0 instanceStride:0];
        [enc drawPatches:4 patchStart:0 patchCount:4 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w124_04_tess_compute_adaptive_lod_3d", 4);
    }

    // ---- Test 5: FractionalEven partition + tessellationFactorScale + CCW winding ----
    if (w124_match(filter, "w124_05_tess_fractional_partition_scale_3d")) {
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w124_quad_wave"];
        rpd.fragmentFunction = fs_lit;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        rpd.maxTessellationFactor = 16;
        rpd.tessellationFactorScaleEnabled = YES;
        rpd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionConstant;
        rpd.tessellationOutputWindingOrder = MTLWindingCounterClockwise;
        rpd.tessellationPartitionMode = MTLTessellationPartitionModeFractionalEven;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLQuadTessellationFactorsHalf tf = {
            .edgeTessellationFactor = {w124_f32_to_f16(12.0f), w124_f32_to_f16(12.0f), w124_f32_to_f16(12.0f), w124_f32_to_f16(12.0f)},
            .insideTessellationFactor = {w124_f32_to_f16(12.0f), w124_f32_to_f16(12.0f)},
        };
        id<MTLBuffer> tfBuf = [dev newBufferWithBytes:&tf length:sizeof(tf) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.04, 0.10, 0.12, 1.0);
        rp.depthAttachment.texture = dt;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.depthAttachment.clearDepth = 1.0;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        [enc setCullMode:MTLCullModeNone];
        [enc setTessellationFactorScale:0.5f];
        [enc setTessellationFactorBuffer:tfBuf offset:0 instanceStride:0];
        [enc drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w124_05_tess_fractional_partition_scale_3d", 4);
    }

    // ---- Test 6: Instanced drawPatches (instanceCount=4, baseInstance=1, perInstance factors) ----
    if (w124_match(filter, "w124_06_tess_instanced_patches_3d")) {
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w124_instanced_patches"];
        rpd.fragmentFunction = fs_lit;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        rpd.maxTessellationFactor = 16;
        rpd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionPerInstance;
        rpd.tessellationOutputWindingOrder = MTLWindingClockwise;
        rpd.tessellationPartitionMode = MTLTessellationPartitionModePow2;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLQuadTessellationFactorsHalf tfs[5];
        float facs[5] = {1.0f, 2.0f, 4.0f, 6.0f, 8.0f};
        for (int i = 0; i < 5; ++i) {
            uint16_t fh = w124_f32_to_f16(facs[i]);
            tfs[i].edgeTessellationFactor[0] = fh;
            tfs[i].edgeTessellationFactor[1] = fh;
            tfs[i].edgeTessellationFactor[2] = fh;
            tfs[i].edgeTessellationFactor[3] = fh;
            tfs[i].insideTessellationFactor[0] = fh;
            tfs[i].insideTessellationFactor[1] = fh;
        }
        id<MTLBuffer> tfBuf = [dev newBufferWithBytes:tfs length:sizeof(tfs) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.05, 0.10, 1.0);
        rp.depthAttachment.texture = dt;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.depthAttachment.clearDepth = 1.0;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        [enc setCullMode:MTLCullModeNone];
        [enc setTessellationFactorBuffer:tfBuf offset:0 instanceStride:sizeof(MTLQuadTessellationFactorsHalf)];
        [enc drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:4 baseInstance:1];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w124_06_tess_instanced_patches_3d", 4);
    }
}
