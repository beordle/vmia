// Wave 132 (P5 #10): Spec-Compliance & Edge-Case Hardening Suite (+8 tests)
// 1. Indexed MTLPrimitiveTypeTriangleStrip with 0xFFFF primitive restart + [[barycentric_coord]] -> u8x4
// 2. Hardware Tessellation Quad with MTLTessellationPartitionModeFractionalOdd (factor=3.5) -> u8x4
// 3. Hardware Tessellation Triangle with MTLTessellationPartitionModeFractionalEven (factor=3.5) -> u8x4
// 4. Multi-simdgroup threadgroup (threadsPerThreadgroup=64, 2 simdgroups) simdgroup_float8x8 -> bit-exact u32
// 5. simdgroup_store(mC, C, 8, ulong2(0,0), true) transpose=true (float8x8) -> bit-exact u32
// 6. simdgroup_store(mC, C, 8, ulong2(0,0), true) transpose=true (half8x8) -> bit-exact u32
// 7. Compute [[stage_in]] 2D non-zero origin(2,1) + Short2Normalized + Half2 formats -> bit-exact u32
// 8. E2E Metal 3 device atomic<float> compute splat -> MTLFence -> 3D fragment heatmap -> u8x4

static int w132_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static void run_wave132_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: Indexed TriangleStrip with 0xFFFF primitive restart + [[barycentric_coord]] ----
    if (w132_match(filter, "w132_01_barycentric_tristrip_restart_u16")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_bary_persp"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert verts[8] = {
            // Left quad strip
            {{-0.85f, -0.65f, 0.0f}, {1, 0, 0}},
            {{-0.15f, -0.65f, 0.0f}, {0, 1, 0}},
            {{-0.85f,  0.65f, 0.0f}, {0, 0, 1}},
            {{-0.15f,  0.65f, 0.0f}, {1, 1, 0}},
            // Right quad strip (disjoint, separated by 0xFFFF restart!)
            {{ 0.15f, -0.65f, 0.0f}, {1, 0, 0}},
            {{ 0.85f, -0.65f, 0.0f}, {0, 1, 0}},
            {{ 0.15f,  0.65f, 0.0f}, {0, 0, 1}},
            {{ 0.85f,  0.65f, 0.0f}, {1, 1, 0}},
        };
        uint16_t idx[9] = {0, 1, 2, 3, 0xFFFFu, 4, 5, 6, 7};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.08, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w132_01_barycentric_tristrip_restart_u16", 4);
    }

    // ---- Test 2: Hardware Tessellation Quad with FractionalOdd (factor=3.5) ----
    if (w132_match(filter, "w132_02_tess_quad_frac_odd")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w124_quad_wave"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w124_tess_lit"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.maxTessellationFactor = 16;
        rpd.tessellationPartitionMode = MTLTessellationPartitionModeFractionalOdd;
        rpd.tessellationOutputWindingOrder = MTLWindingClockwise;
        rpd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionConstant;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLQuadTessellationFactorsHalf tf;
        uint16_t h35 = w129_f32_to_f16(3.5f);
        for (int i = 0; i < 4; ++i) tf.edgeTessellationFactor[i] = h35;
        for (int i = 0; i < 2; ++i) tf.insideTessellationFactor[i] = h35;
        id<MTLBuffer> tfBuf = [dev newBufferWithBytes:&tf length:sizeof(tf) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.11, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setTessellationFactorBuffer:tfBuf offset:0 instanceStride:0];
        [enc drawPatches:0 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w132_02_tess_quad_frac_odd", 4);
    }

    // ---- Test 3: Hardware Tessellation Triangle with FractionalEven (factor=3.5) ----
    if (w132_match(filter, "w132_03_tess_tri_frac_even")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w124_tri_dome"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w124_tess_lit"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.maxTessellationFactor = 16;
        rpd.tessellationPartitionMode = MTLTessellationPartitionModeFractionalEven;
        rpd.tessellationOutputWindingOrder = MTLWindingClockwise;
        rpd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionConstant;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLTriangleTessellationFactorsHalf tf;
        uint16_t h35 = w129_f32_to_f16(3.5f);
        for (int i = 0; i < 3; ++i) tf.edgeTessellationFactor[i] = h35;
        tf.insideTessellationFactor = h35;
        id<MTLBuffer> tfBuf = [dev newBufferWithBytes:&tf length:sizeof(tf) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.11, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setTessellationFactorBuffer:tfBuf offset:0 instanceStride:0];
        [enc drawPatches:3 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w132_03_tess_tri_frac_even", 4);
    }

    // ---- Test 4: Multi-simdgroup threadgroup (64 threads = 2 simdgroups) ----
    if (w132_match(filter, "w132_04_sgm_multi_warp_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w132_sgm_multi_warp"] error:&err];
        float A[128], B[128];
        for (int i = 0; i < 128; ++i) {
            A[i] = (float)((i * 3 + 1) % 7 + 1);
            B[i] = (float)((i * 5 + 2) % 6 + 1);
        }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:128 * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:128 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bC.contents, 0, 128 * sizeof(float));
        memset(bOut.contents, 0, 128 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:bC offset:0 atIndex:2];
        [enc setBuffer:bOut offset:0 atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w132_04_sgm_multi_warp_exact", bOut, 128);
    }

    // ---- Test 5: simdgroup_store transpose=true (float8x8) ----
    if (w132_match(filter, "w132_05_sgm_store_transpose_f32_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w132_sgm_store_transpose_f32"] error:&err];
        float A[64], B[64];
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 8; ++c) {
                A[r * 8 + c] = (float)(r + c * 2 + 1);
                B[r * 8 + c] = (float)((r * 4 + c) % 5 + 1);
            }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:64 * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bC.contents, 0, 64 * sizeof(float));
        memset(bOut.contents, 0, 64 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:bC offset:0 atIndex:2];
        [enc setBuffer:bOut offset:0 atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w132_05_sgm_store_transpose_f32_exact", bOut, 64);
    }

    // ---- Test 6: simdgroup_store transpose=true (half8x8) ----
    if (w132_match(filter, "w132_06_sgm_store_transpose_f16_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w132_sgm_store_transpose_f16"] error:&err];
        uint16_t A[64], B[64];
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 8; ++c) {
                A[r * 8 + c] = w129_f32_to_f16((float)((r + c) % 4 + 1) * 0.5f);
                B[r * 8 + c] = w129_f32_to_f16((float)((r * 2 + c) % 3 + 1) * 0.5f);
            }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:64 * sizeof(uint16_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bC.contents, 0, 64 * sizeof(uint16_t));
        memset(bOut.contents, 0, 64 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:bC offset:0 atIndex:2];
        [enc setBuffer:bOut offset:0 atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w132_06_sgm_store_transpose_f16_exact", bOut, 64);
    }

    // ---- Test 7: Compute [[stage_in]] 2D non-zero origin(2,1) + Short2Normalized + Half2 ----
    if (w132_match(filter, "w132_07_comp_stage_in_2d_origin_exact")) {
        MTLStageInputOutputDescriptor *sid = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
        sid.attributes[0].format = MTLAttributeFormatShort2Normalized;
        sid.attributes[0].offset = 0;
        sid.attributes[0].bufferIndex = 0;
        sid.attributes[1].format = MTLAttributeFormatHalf2;
        sid.attributes[1].offset = 0;
        sid.attributes[1].bufferIndex = 1;
        sid.layouts[0].stride = 4;
        sid.layouts[0].stepFunction = MTLStepFunctionThreadPositionInGridX;
        sid.layouts[0].stepRate = 1;
        sid.layouts[1].stride = 4;
        sid.layouts[1].stepFunction = MTLStepFunctionThreadPositionInGridY;
        sid.layouts[1].stepRate = 1;

        MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
        cpd.computeFunction = [lib newFunctionWithName:@"cs_w132_stage_in_2d_origin"];
        cpd.stageInputDescriptor = sid;
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&err];

        int16_t snData[16][2];
        for (int i = 0; i < 16; ++i) {
            snData[i][0] = (int16_t)((i - 8) * 3000);
            snData[i][1] = (int16_t)((7 - i) * 3000);
        }
        uint16_t h2Data[8][2];
        for (int j = 0; j < 8; ++j) {
            h2Data[j][0] = w129_f32_to_f16((float)(j + 1) * 0.5f);
            h2Data[j][1] = w129_f32_to_f16((float)(8 - j) * 0.25f);
        }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:snData length:sizeof(snData) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:h2Data length:sizeof(h2Data) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:32 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 32 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:b0 offset:0 atIndex:0];
        [enc setBuffer:b1 offset:0 atIndex:1];
        [enc setBuffer:bOut offset:0 atIndex:2];
        [enc setStageInRegion:MTLRegionMake2D(2, 1, 8, 4)];
        [enc dispatchThreads:MTLSizeMake(8, 4, 1) threadsPerThreadgroup:MTLSizeMake(8, 4, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w132_07_comp_stage_in_2d_origin_exact", bOut, 32);
    }

    // ---- Test 8: E2E atomic<float> compute splat -> MTLFence -> fragment heatmap ----
    if (w132_match(filter, "w132_08_atomic_float_3d_splat_e2e")) {
        NSError *err = nil;
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w132_atomic_splat"] error:&err];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w132_splat_heatmap"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        id<MTLBuffer> gridBuf = [dev newBufferWithLength:256 * sizeof(float) options:MTLResourceStorageModeShared];
        memset(gridBuf.contents, 0, 256 * sizeof(float));
        W128Vert quad[4] = {
            {{-0.9f, -0.9f, 0.0f}, {0, 0, 0}},
            {{ 0.9f, -0.9f, 0.0f}, {1, 0, 0}},
            {{-0.9f,  0.9f, 0.0f}, {0, 1, 0}},
            {{ 0.9f,  0.9f, 0.0f}, {1, 1, 0}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);
        id<MTLFence> fence = [dev newFence];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> cenc = [cb computeCommandEncoder];
        [cenc setComputePipelineState:cpso];
        [cenc setBuffer:gridBuf offset:0 atIndex:0];
        [cenc dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [cenc updateFence:fence];
        [cenc endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.04, 0.05, 0.08, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:rp];
        [renc waitForFence:fence beforeStages:MTLRenderStageFragment];
        [renc setRenderPipelineState:rpso];
        [renc setVertexBuffer:vb offset:0 atIndex:0];
        [renc setFragmentBuffer:gridBuf offset:0 atIndex:0];
        [renc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [renc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w132_08_atomic_float_3d_splat_e2e", 4);
    }
}
