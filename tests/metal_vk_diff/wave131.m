// Wave 131 (P5 #9): Quality & Edge-Case Hardening Suite (+8 tests)
// 1. In-place simdgroup_store(mC, tg, 8) overwriting dynamic [[threadgroup(0)]] after simdgroup_load -> bit-exact u32
// 2. Non-8-multiple stride (elements_per_row=12) + non-zero matrix_origin(3,2) -> bit-exact u32
// 3. Compute [[stage_in]] with MTLIndexTypeUInt32 + stepRate=2 -> bit-exact u32
// 4. Non-indexed MTLPrimitiveTypeTriangleStrip with [[barycentric_coord]] -> u8x4
// 5. Indexed MTLPrimitiveTypeTriangleStrip + baseVertex=1 with [[barycentric_coord]] -> u8x4
// 6. Deferred MTLStoreActionUnknown -> setColorStoreAction:MTLStoreActionStoreAndMultisampleResolve -> u8x4
// 7. Hardware Tessellation with MTLTessellationPartitionModeFractionalEven (factor=3.5) -> u8x4
// 8. Metal 3 device atomic<float> (atomic_fetch_add_explicit + atomic_exchange_explicit) -> bit-exact u32

static int w131_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static void run_wave131_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: In-place simdgroup_store overwriting dynamic [[threadgroup(0)]] ----
    if (w131_match(filter, "w131_01_sgm_inplace_tg_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w131_sgm_inplace_tg"] error:&err];
        float A[64], B[64];
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 8; ++c) {
                A[r * 8 + c] = (float)(r + c * 2 + 1);
                B[r * 8 + c] = (float)((r * 3 + c) % 5 + 1);
            }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 64 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:bOut offset:0 atIndex:2];
        [enc setThreadgroupMemoryLength:128 * sizeof(float) atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w131_01_sgm_inplace_tg_exact", bOut, 64);
    }

    // ---- Test 2: Non-8-multiple stride (elements_per_row=12) + matrix_origin ----
    if (w131_match(filter, "w131_02_sgm_non8_stride_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w131_sgm_non8_stride"] error:&err];
        float A[144], B[144];
        for (int r = 0; r < 12; ++r)
            for (int c = 0; c < 12; ++c) {
                A[r * 12 + c] = (float)((r * 2 + c) % 7 + 1);
                B[r * 12 + c] = (float)((r + c * 3) % 5 + 1);
            }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:144 * sizeof(float) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 64 * sizeof(uint32_t));
        memset(bC.contents, 0, 144 * sizeof(float));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:bOut offset:0 atIndex:2];
        [enc setBuffer:bC offset:0 atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w131_02_sgm_non8_stride_exact", bOut, 64);
    }

    // ---- Test 3: Compute [[stage_in]] with MTLIndexTypeUInt32 + stepRate=2 ----
    if (w131_match(filter, "w131_03_comp_stage_in_u32_steprate_exact")) {
        MTLStageInputOutputDescriptor *sid = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
        sid.attributes[0].format = MTLAttributeFormatFloat3;
        sid.attributes[0].offset = 0;
        sid.attributes[0].bufferIndex = 0;
        sid.attributes[1].format = MTLAttributeFormatFloat2;
        sid.attributes[1].offset = 16;
        sid.attributes[1].bufferIndex = 0;
        sid.layouts[0].stride = sizeof(W127Elem);
        sid.layouts[0].stepFunction = MTLStepFunctionThreadPositionInGridXIndexed;
        sid.layouts[0].stepRate = 2;
        sid.indexType = MTLIndexTypeUInt32;
        sid.indexBufferIndex = 2;

        MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
        cpd.computeFunction = [lib newFunctionWithName:@"cs_w127_stage_in_1d"];
        cpd.stageInputDescriptor = sid;
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&err];

        W127Elem inData[16];
        for (int i = 0; i < 16; ++i) {
            inData[i].pos[0] = (float)(i + 2);
            inData[i].pos[1] = (float)(i * 3 + 1);
            inData[i].pos[2] = (float)(i + 4);
            inData[i].uv[0] = (float)(i * 2 + 5);
            inData[i].uv[1] = (float)(16 - i);
        }
        uint32_t idx32[16];
        for (int i = 0; i < 16; ++i) idx32[i] = (uint32_t)((i * 5 + 3) % 16);
        id<MTLBuffer> inBuf = [dev newBufferWithBytes:inData length:sizeof(inData) options:MTLResourceStorageModeShared];
        id<MTLBuffer> idxBuf = [dev newBufferWithBytes:idx32 length:sizeof(idx32) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outBuf = [dev newBufferWithLength:32 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(outBuf.contents, 0, 32 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:inBuf offset:0 atIndex:0];
        [enc setBuffer:outBuf offset:0 atIndex:1];
        [enc setBuffer:idxBuf offset:0 atIndex:2];
        [enc setStageInRegion:MTLRegionMake1D(0, 32)];
        [enc dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w131_03_comp_stage_in_u32_steprate_exact", outBuf, 32);
    }

    // ---- Test 4: Non-indexed MTLPrimitiveTypeTriangleStrip with [[barycentric_coord]] ----
    if (w131_match(filter, "w131_04_barycentric_tristrip_nonidx")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_bary_persp"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert strip[4] = {
            {{-0.8f, -0.7f, 0.0f}, {1, 0, 0}},
            {{ 0.8f, -0.7f, 0.0f}, {0, 1, 0}},
            {{-0.8f,  0.7f, 0.0f}, {0, 0, 1}},
            {{ 0.8f,  0.7f, 0.0f}, {1, 1, 0}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:strip length:sizeof(strip) options:MTLResourceStorageModeShared];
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
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w131_04_barycentric_tristrip_nonidx", 4);
    }

    // ---- Test 5: Indexed MTLPrimitiveTypeTriangleStrip + baseVertex=1 with [[barycentric_coord]] ----
    if (w131_match(filter, "w131_05_barycentric_tristrip_indexed")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_bary_cube_wire"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert verts[7] = {
            {{ 0.0f,  0.0f, 0.0f}, {0, 0, 0}}, // dummy vertex 0 (skipped via baseVertex=1)
            {{-0.85f, -0.65f, 0.0f}, {0.95f, 0.25f, 0.25f}},
            {{-0.85f,  0.65f, 0.0f}, {0.25f, 0.90f, 0.35f}},
            {{ 0.00f, -0.65f, 0.0f}, {0.25f, 0.45f, 0.95f}},
            {{ 0.00f,  0.65f, 0.0f}, {0.95f, 0.85f, 0.20f}},
            {{ 0.85f, -0.65f, 0.0f}, {0.90f, 0.30f, 0.85f}},
            {{ 0.85f,  0.65f, 0.0f}, {0.20f, 0.85f, 0.90f}},
        };
        uint16_t idx[6] = {0, 1, 2, 3, 4, 5};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.10, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 instanceCount:1 baseVertex:1 baseInstance:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w131_05_barycentric_tristrip_indexed", 4);
    }

    // ---- Test 6: Deferred MTLStoreActionUnknown -> StoreAndMultisampleResolve ----
    if (w131_match(filter, "w131_06_deferred_store_and_resolve")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.rasterSampleCount = 4;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLTextureDescriptor *msd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
        msd.textureType = MTLTextureType2DMultisample;
        msd.sampleCount = 4;
        msd.usage = MTLTextureUsageRenderTarget;
        msd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msTex = [dev newTextureWithDescriptor:msd];
        id<MTLTexture> resTex = w128_make_rt(dev);

        W128Vert verts[3] = {
            {{-0.70f, -0.75f, 0.0f}, {0.20f, 0.85f, 0.90f}},
            {{ 0.80f, -0.50f, 0.0f}, {0.95f, 0.55f, 0.15f}},
            {{-0.10f,  0.80f, 0.0f}, {0.85f, 0.25f, 0.80f}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = msTex;
        rp.colorAttachments[0].resolveTexture = resTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionUnknown;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setColorStoreAction:MTLStoreActionStoreAndMultisampleResolve atIndex:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(resTex, out_dir, "w131_06_deferred_store_and_resolve", 4);
    }

    // ---- Test 7: Hardware Tessellation with FractionalEven partition mode ----
    if (w131_match(filter, "w131_07_tess_frac_even")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w124_quad_wave"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w124_tess_lit"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.maxTessellationFactor = 16;
        rpd.tessellationPartitionMode = MTLTessellationPartitionModeFractionalEven;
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
        dump_tex_rgba8(rt, out_dir, "w131_07_tess_frac_even", 4);
    }

    // ---- Test 8: Metal 3 device atomic<float> ----
    if (w131_match(filter, "w131_08_atomic_float_compute_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w131_atomic_f32"] error:&err];
        float initAcc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        id<MTLBuffer> bAcc = [dev newBufferWithBytes:initAcc length:sizeof(initAcc) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:4 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 4 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bAcc offset:0 atIndex:0];
        [enc setBuffer:bOut offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w131_08_atomic_float_compute_exact", bOut, 3);
    }
}
