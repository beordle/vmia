// Wave 133 (P5 #11): 3D Engine & Metal 3 Stress Suite (+8 tests)
// 1. drawIndexedPrimitives:indirectBuffer: (indexStart=3, baseVertex=1) + [[barycentric_coord]] -> u8x4
// 2. Indexed TriangleStrip with MTLIndexTypeUInt32 + 0xFFFFFFFF primitive restart + [[barycentric_coord]] -> u8x4
// 3. Compute [[stage_in]] with Int1010102Normalized & UInt1010102Normalized -> bit-exact u32
// 4. 2x2 register-tiled simdgroup_float8x8 16x16x16 K-loop GEMM (4 accumulators) -> bit-exact u32
// 5. simdgroup_load/store with matrix_origin(2,2) + stride=12 on [[threadgroup(0)]] -> bit-exact u32
// 6. Metal 3 device atomic<float>: store + fetch_add + fetch_sub + load -> bit-exact u32
// 7. Hardware Tessellation Triangle patch with FractionalOdd (factor=3.5) -> u8x4
// 8. Reverse-Z depth buffer (clearDepth=0, GreaterEqual) + setDepthBias coplanar decal -> u8x4

static int w133_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static uint32_t w133_pack_i1010102(int x, int y, int z, int w) {
    return ((uint32_t)(x & 0x3FF)) |
           (((uint32_t)(y & 0x3FF)) << 10) |
           (((uint32_t)(z & 0x3FF)) << 20) |
           (((uint32_t)(w & 0x3)) << 30);
}

static uint32_t w133_pack_u1010102(uint32_t x, uint32_t y, uint32_t z, uint32_t w) {
    return (x & 0x3FFu) | ((y & 0x3FFu) << 10) | ((z & 0x3FFu) << 20) | ((w & 0x3u) << 30);
}

static void run_wave133_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: drawIndexedPrimitives:indirectBuffer: + [[barycentric_coord]] ----
    if (w133_match(filter, "w133_01_barycentric_indexed_indirect_3d")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_bary_persp"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert verts[5] = {
            {{ 0.0f,  0.0f, 0.0f}, {0, 0, 0}}, // dummy vertex 0 (skipped via baseVertex=1)
            {{-0.80f, -0.75f, 0.0f}, {1, 0, 0}},
            {{ 0.80f, -0.75f, 0.0f}, {0, 1, 0}},
            {{ 0.80f,  0.75f, 0.0f}, {0, 0, 1}},
            {{-0.80f,  0.75f, 0.0f}, {1, 1, 0}},
        };
        uint16_t idx[9] = {0, 0, 0, 0, 1, 2, 0, 2, 3}; // first 3 skipped via indexStart=3
        MTLDrawIndexedPrimitivesIndirectArguments args = {
            .indexCount = 6,
            .instanceCount = 1,
            .indexStart = 3,
            .baseVertex = 1,
            .baseInstance = 0,
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLBuffer> indBuf = [dev newBufferWithBytes:&args length:sizeof(args) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.09, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 indirectBuffer:indBuf indirectBufferOffset:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w133_01_barycentric_indexed_indirect_3d", 4);
    }

    // ---- Test 2: Indexed TriangleStrip UInt32 + 0xFFFFFFFF restart + [[barycentric_coord]] ----
    if (w133_match(filter, "w133_02_barycentric_tristrip_restart_u32")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_bary_persp"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert verts[8] = {
            {{-0.85f, -0.80f, 0.0f}, {1, 0, 0}},
            {{ 0.85f, -0.80f, 0.0f}, {0, 1, 0}},
            {{-0.85f, -0.15f, 0.0f}, {0, 0, 1}},
            {{ 0.85f, -0.15f, 0.0f}, {1, 1, 0}},
            {{-0.85f,  0.15f, 0.0f}, {1, 0, 0}},
            {{ 0.85f,  0.15f, 0.0f}, {0, 1, 0}},
            {{-0.85f,  0.80f, 0.0f}, {0, 0, 1}},
            {{ 0.85f,  0.80f, 0.0f}, {1, 1, 0}},
        };
        uint32_t idx[9] = {0, 1, 2, 3, 0xFFFFFFFFu, 4, 5, 6, 7};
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
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w133_02_barycentric_tristrip_restart_u32", 4);
    }

    // ---- Test 3: Compute [[stage_in]] with Int1010102Normalized & UInt1010102Normalized ----
    if (w133_match(filter, "w133_03_comp_stage_in_1010102_exact")) {
        MTLStageInputOutputDescriptor *sid = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
        sid.attributes[0].format = MTLAttributeFormatInt1010102Normalized;
        sid.attributes[0].offset = 0;
        sid.attributes[0].bufferIndex = 0;
        sid.attributes[1].format = MTLAttributeFormatUInt1010102Normalized;
        sid.attributes[1].offset = 0;
        sid.attributes[1].bufferIndex = 1;
        sid.layouts[0].stride = 4;
        sid.layouts[0].stepFunction = MTLStepFunctionThreadPositionInGridX;
        sid.layouts[0].stepRate = 1;
        sid.layouts[1].stride = 4;
        sid.layouts[1].stepFunction = MTLStepFunctionThreadPositionInGridX;
        sid.layouts[1].stepRate = 1;

        MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
        cpd.computeFunction = [lib newFunctionWithName:@"cs_w133_stage_in_1010102"];
        cpd.stageInputDescriptor = sid;
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&err];

        uint32_t sn[16], un[16];
        for (int i = 0; i < 16; ++i) {
            sn[i] = w133_pack_i1010102((i - 8) * 50, (7 - i) * 40, (i - 4) * 30, (i % 3) - 1);
            un[i] = w133_pack_u1010102((uint32_t)(i * 60), (uint32_t)((15 - i) * 60), (uint32_t)(i * 30 + 100), (uint32_t)(i & 3));
        }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:sn length:sizeof(sn) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:un length:sizeof(un) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:16 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 16 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:b0 offset:0 atIndex:0];
        [enc setBuffer:b1 offset:0 atIndex:1];
        [enc setBuffer:bOut offset:0 atIndex:2];
        [enc setStageInRegion:MTLRegionMake1D(0, 16)];
        [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w133_03_comp_stage_in_1010102_exact", bOut, 16);
    }

    // ---- Test 4: 2x2 register-tiled simdgroup_float8x8 16x16x16 K-loop GEMM ----
    if (w133_match(filter, "w133_04_sgm_2x2_reg_tiled_gemm_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w133_sgm_2x2_reg_tiled_gemm"] error:&err];
        float A[256], B[256];
        for (int r = 0; r < 16; ++r)
            for (int c = 0; c < 16; ++c) {
                A[r * 16 + c] = (float)((r * 3 + c) % 5 + 1);
                B[r * 16 + c] = (float)((r + c * 2) % 4 + 1);
            }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:256 * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:256 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bC.contents, 0, 256 * sizeof(float));
        memset(bOut.contents, 0, 256 * sizeof(uint32_t));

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
        dump_buf_u32(out_dir, "w133_04_sgm_2x2_reg_tiled_gemm_exact", bOut, 256);
    }

    // ---- Test 5: simdgroup_load/store with matrix_origin(2,2) + stride=12 on threadgroup ----
    if (w133_match(filter, "w133_05_sgm_tg_origin_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w133_sgm_tg_origin"] error:&err];
        float A[144], B[144];
        for (int i = 0; i < 144; ++i) {
            A[i] = (float)((i * 2 + 1) % 7 + 1);
            B[i] = (float)((i * 3 + 2) % 5 + 1);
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
        [enc setThreadgroupMemoryLength:288 * sizeof(float) atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w133_05_sgm_tg_origin_exact", bOut, 64);
    }

    // ---- Test 6: device atomic<float> store + fetch_add + fetch_sub + load ----
    if (w133_match(filter, "w133_06_atomic_float_sub_load_store_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w133_atomic_f32_sub_ls"] error:&err];
        id<MTLBuffer> bAcc = [dev newBufferWithLength:4 * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:2 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bAcc.contents, 0, 4 * sizeof(float));
        memset(bOut.contents, 0, 2 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bAcc offset:0 atIndex:0];
        [enc setBuffer:bOut offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w133_06_atomic_float_sub_load_store_exact", bOut, 2);
    }

    // ---- Test 7: Hardware Tessellation Triangle patch with FractionalOdd (factor=3.5) ----
    if (w133_match(filter, "w133_07_tess_tri_frac_odd")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w124_tri_dome"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w124_tess_lit"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.maxTessellationFactor = 16;
        rpd.tessellationPartitionMode = MTLTessellationPartitionModeFractionalOdd;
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
        dump_tex_rgba8(rt, out_dir, "w133_07_tess_tri_frac_odd", 4);
    }

    // ---- Test 8: Reverse-Z depth buffer + setDepthBias coplanar decal ----
    if (w133_match(filter, "w133_08_reverse_z_depth_bias_3d")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionGreater;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> rt = w128_make_rt(dev);

        // Base sloped quad at z=0.5..0.6, plus coplanar decal quad at EXACT same z!
        // With Reverse-Z (Greater) and positive depthBias (+4.0), decal wins cleanly everywhere without Z-fighting.
        W128Vert baseQuad[4] = {
            {{-0.85f, -0.85f, 0.50f}, {0.15f, 0.30f, 0.75f}},
            {{ 0.85f, -0.85f, 0.60f}, {0.15f, 0.30f, 0.75f}},
            {{-0.85f,  0.85f, 0.50f}, {0.15f, 0.30f, 0.75f}},
            {{ 0.85f,  0.85f, 0.60f}, {0.15f, 0.30f, 0.75f}},
        };
        W128Vert decalQuad[4] = {
            {{-0.45f, -0.45f, 0.5235294f}, {0.95f, 0.75f, 0.15f}},
            {{ 0.45f, -0.45f, 0.5764706f}, {0.95f, 0.75f, 0.15f}},
            {{-0.45f,  0.45f, 0.5235294f}, {0.95f, 0.75f, 0.15f}},
            {{ 0.45f,  0.45f, 0.5764706f}, {0.95f, 0.75f, 0.15f}},
        };
        id<MTLBuffer> vbBase = [dev newBufferWithBytes:baseQuad length:sizeof(baseQuad) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbDecal = [dev newBufferWithBytes:decalQuad length:sizeof(decalQuad) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.10, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dt;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 0.0;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBuffer:vbBase offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc setDepthBias:4.0f slopeScale:1.0f clamp:0.0f];
        [enc setVertexBuffer:vbDecal offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w133_08_reverse_z_depth_bias_3d", 4);
    }
}
