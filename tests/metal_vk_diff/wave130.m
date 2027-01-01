// Wave 130 (P5 #8): Quality, Edge Cases & End-to-End Metal 3 Integration Suite
// 1. Mixed-precision simdgroup_half8x8 * simdgroup_half8x8 + simdgroup_float8x8 (K=16 loop) -> bit-exact u32
// 2. Dynamic threadgroup memory ([[threadgroup(0)]]) with simdgroup_load/store -> bit-exact u32
// 3. 16x16x16 FP16 tiled GEMM (simdgroup_half8x8, K-loop OpPhi, matrix_origin) -> bit-exact u32
// 4. Simultaneous non-zero matrix_origin + transpose=true on 16x16 sub-matrix -> bit-exact u32
// 5. MTLTextureTypeTextureBuffer read + write in Compute -> bit-exact u32
// 6. MTLTextureTypeTextureBuffer RGBA8Unorm palette in Fragment 3D Render Pass -> u8x4
// 7. E2E: simdgroup_float8x8 vertex transform -> 3D [[barycentric_coord]] wireframe + deferred MTLStoreActionUnknown -> u8x4
// 8. E2E: Compute VFT tess factors -> MTLFence -> Hardware Tessellation drawPatches -> Tile imageblock post-process -> u8x4

static int w130_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static void run_wave130_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: Mixed-precision FP16 * FP16 + FP32 accumulator (K=16) ----
    if (w130_match(filter, "w130_01_sgm_mixed_f16_f32_acc_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w130_sgm_mixed_f16_f32"] error:&err];
        uint16_t A[8 * 16], B[16 * 8];
        for (int r = 0; r < 8; ++r)
            for (int k = 0; k < 16; ++k) A[r * 16 + k] = w129_f32_to_f16((float)((r + k) % 5 + 1));
        for (int k = 0; k < 16; ++k)
            for (int c = 0; c < 8; ++c) B[k * 8 + c] = w129_f32_to_f16((float)((k * 2 + c) % 4 + 1));
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:64 * sizeof(float) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0x55, 64 * sizeof(uint32_t));
        memset(bC.contents, 0, 64 * sizeof(float));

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
        dump_buf_u32(out_dir, "w130_01_sgm_mixed_f16_f32_acc_exact", bOut, 64);
    }

    // ---- Test 2: Dynamic threadgroup memory ([[threadgroup(0)]]) with simdgroup_load/store ----
    if (w130_match(filter, "w130_02_sgm_dynamic_tg_mem_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w130_sgm_dyn_tg"] error:&err];
        float A[64], B[64];
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 8; ++c) {
                A[r * 8 + c] = (float)(r * 2 + c + 1);
                B[r * 8 + c] = (float)((r + c * 3) % 5 + 1);
            }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0x55, 64 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:bOut offset:0 atIndex:2];
        [enc setThreadgroupMemoryLength:192 * sizeof(float) atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w130_02_sgm_dynamic_tg_mem_exact", bOut, 64);
    }

    // ---- Test 3: 16x16x16 FP16 tiled GEMM with K-loop OpPhi ----
    if (w130_match(filter, "w130_03_sgm_half_kloop_gemm16_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w130_sgm_half_gemm16"] error:&err];
        uint16_t A[256], B[256];
        for (int r = 0; r < 16; ++r)
            for (int c = 0; c < 16; ++c) {
                A[r * 16 + c] = w129_f32_to_f16((float)((r + c) % 4 + 1));
                B[r * 16 + c] = w129_f32_to_f16((float)((r * 2 + c) % 3 + 1));
            }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:256 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:256 * sizeof(uint16_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 256 * sizeof(uint32_t));
        memset(bC.contents, 0, 256 * sizeof(uint16_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:bOut offset:0 atIndex:2];
        [enc setBuffer:bC offset:0 atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w130_03_sgm_half_kloop_gemm16_exact", bOut, 256);
    }

    // ---- Test 4: Simultaneous non-zero matrix_origin + transpose=true ----
    if (w130_match(filter, "w130_04_sgm_origin_plus_transpose_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w130_sgm_origin_transpose"] error:&err];
        float A[256], B[256];
        for (int r = 0; r < 16; ++r)
            for (int c = 0; c < 16; ++c) {
                A[r * 16 + c] = (float)(r * 2 + c + 1);
                B[r * 16 + c] = (float)(c * 3 + r + 1);
            }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:64 * sizeof(float) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0x55, 64 * sizeof(uint32_t));
        memset(bC.contents, 0, 64 * sizeof(float));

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
        dump_buf_u32(out_dir, "w130_04_sgm_origin_plus_transpose_exact", bOut, 64);
    }

    // ---- Test 5: MTLTextureTypeTextureBuffer read + write in Compute ----
    if (w130_match(filter, "w130_05_texbuf_read_write_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w130_texbuf_rw"] error:&err];
        float inData[32 * 4];
        for (int i = 0; i < 32; ++i) {
            inData[i * 4 + 0] = (float)(i + 1);
            inData[i * 4 + 1] = (float)(i * 2 + 1);
            inData[i * 4 + 2] = (float)(i + 3);
            inData[i * 4 + 3] = (float)(i * 3 + 2);
        }
        id<MTLBuffer> inBuf = [dev newBufferWithBytes:inData length:sizeof(inData) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outTbBuf = [dev newBufferWithLength:sizeof(inData) options:MTLResourceStorageModeShared];
        memset(outTbBuf.contents, 0, sizeof(inData));
        id<MTLBuffer> outU32 = [dev newBufferWithLength:32 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(outU32.contents, 0, 32 * sizeof(uint32_t));

        MTLTextureDescriptor *tbd = [MTLTextureDescriptor new];
        tbd.textureType = MTLTextureTypeTextureBuffer;
        tbd.pixelFormat = MTLPixelFormatRGBA32Float;
        tbd.width = 32;
        tbd.height = 1;
        tbd.depth = 1;
        tbd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        tbd.storageMode = MTLStorageModeShared;
        id<MTLTexture> inTB = [inBuf newTextureWithDescriptor:tbd offset:0 bytesPerRow:32 * 16];
        id<MTLTexture> outTB = [outTbBuf newTextureWithDescriptor:tbd offset:0 bytesPerRow:32 * 16];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setTexture:inTB atIndex:0];
        [enc setTexture:outTB atIndex:1];
        [enc setBuffer:outU32 offset:0 atIndex:0];
        [enc dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w130_05_texbuf_read_write_exact", outU32, 32);
    }

    // ---- Test 6: MTLTextureTypeTextureBuffer RGBA8Unorm palette in Fragment ----
    if (w130_match(filter, "w130_06_texbuf_rgba8_to_3d_render")) {
        NSError *err = nil;
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w126_gen_tri"] error:&err];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w126_buf_tri"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w130_texbuf_palette"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        uint8_t pal[32 * 4];
        for (int i = 0; i < 32; ++i) {
            pal[i * 4 + 0] = (uint8_t)(i * 8);
            pal[i * 4 + 1] = (uint8_t)(255 - i * 7);
            pal[i * 4 + 2] = (uint8_t)((i * 19 + 40) & 255);
            pal[i * 4 + 3] = 255;
        }
        id<MTLBuffer> palBuf = [dev newBufferWithBytes:pal length:sizeof(pal) options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *tbd = [MTLTextureDescriptor new];
        tbd.textureType = MTLTextureTypeTextureBuffer;
        tbd.pixelFormat = MTLPixelFormatRGBA8Unorm;
        tbd.width = 32;
        tbd.height = 1;
        tbd.depth = 1;
        tbd.usage = MTLTextureUsageShaderRead;
        tbd.storageMode = MTLStorageModeShared;
        id<MTLTexture> palTB = [palBuf newTextureWithDescriptor:tbd offset:0 bytesPerRow:32 * 4];

        id<MTLBuffer> vbuf = [dev newBufferWithLength:6 * 32 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget, 1, 1);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> cenc = [cb computeCommandEncoder];
        [cenc setComputePipelineState:cpso];
        [cenc setBuffer:vbuf offset:0 atIndex:0];
        [cenc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [cenc endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.10, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:rp];
        [renc setRenderPipelineState:rpso];
        [renc setVertexBuffer:vbuf offset:0 atIndex:0];
        [renc setFragmentTexture:palTB atIndex:0];
        [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [renc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w130_06_texbuf_rgba8_to_3d_render", 4);
    }

    // ---- Test 7: E2E simdgroup_float8x8 -> [[barycentric_coord]] wireframe + deferred MTLStoreActionUnknown ----
    if (w130_match(filter, "w130_07_multi_feature_sgm_bary_deferred")) {
        NSError *err = nil;
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w129_sgm_to_vtx"] error:&err];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w126_buf_tri"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w130_sgm_bary_wire"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        float inM[64] = {0};
        float pts[6][6] = {
            {-0.75f, -0.65f, 0.0f, 0.90f, 0.25f, 0.25f},
            { 0.75f, -0.65f, 0.0f, 0.20f, 0.85f, 0.35f},
            { 0.75f,  0.65f, 0.0f, 0.25f, 0.45f, 0.95f},
            {-0.75f, -0.65f, 0.0f, 0.90f, 0.25f, 0.25f},
            { 0.75f,  0.65f, 0.0f, 0.25f, 0.45f, 0.95f},
            {-0.75f,  0.65f, 0.0f, 0.95f, 0.80f, 0.20f},
        };
        for (int i = 0; i < 6; ++i)
            for (int j = 0; j < 6; ++j) inM[i * 8 + j] = pts[i][j];
        float wtM[64] = {0};
        wtM[0 * 8 + 0] =  0.94f; wtM[0 * 8 + 1] = -0.25f;
        wtM[1 * 8 + 0] =  0.25f; wtM[1 * 8 + 1] =  0.94f;
        wtM[2 * 8 + 2] =  1.00f;
        wtM[3 * 8 + 3] =  1.00f; wtM[4 * 8 + 4] = 1.00f; wtM[5 * 8 + 5] = 1.00f;
        wtM[6 * 8 + 6] =  1.00f; wtM[7 * 8 + 7] = 1.00f;

        id<MTLBuffer> bIn = [dev newBufferWithBytes:inM length:sizeof(inM) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bW = [dev newBufferWithBytes:wtM length:sizeof(wtM) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bVtx = [dev newBufferWithLength:6 * 32 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLFence> fence = [dev newFence];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> cenc = [cb computeCommandEncoder];
        [cenc setComputePipelineState:cpso];
        [cenc setBuffer:bIn offset:0 atIndex:0];
        [cenc setBuffer:bW offset:0 atIndex:1];
        [cenc setBuffer:bVtx offset:0 atIndex:2];
        [cenc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [cenc updateFence:fence];
        [cenc endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.07, 0.12, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionUnknown;
        id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:rp];
        [renc waitForFence:fence beforeStages:MTLRenderStageVertex];
        [renc setRenderPipelineState:rpso];
        [renc setVertexBuffer:bVtx offset:0 atIndex:0];
        [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [renc setColorStoreAction:MTLStoreActionStore atIndex:0];
        [renc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w130_07_multi_feature_sgm_bary_deferred", 4);
    }

    // ---- Test 8: E2E Compute stage_in -> MTLFence -> Hardware Tessellation -> Tile imageblock ----
    if (w130_match(filter, "w130_08_multi_feature_stage_in_tess_tile")) {
        NSError *err = nil;
        // 1. Compute stage_in generates tessellation factors
        id<MTLComputePipelineState> tfPso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w124_tess_factors"] error:&err];
        // 2. Tessellation render pipeline writing G-Buffer (albedo + normal)
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w124_grid_patches"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w126_tess_gbuf"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.maxTessellationFactor = 16;
        rpd.tessellationPartitionMode = MTLTessellationPartitionModeInteger;
        rpd.tessellationOutputWindingOrder = MTLWindingClockwise;
        rpd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionPerPatch;
        id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        // 3. Tile shader deferred lighting on G-Buffer imageblock
        MTLTileRenderPipelineDescriptor *tpd = [MTLTileRenderPipelineDescriptor new];
        tpd.tileFunction = [lib newFunctionWithName:@"tile_w125_deferred_lit"];
        tpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        tpd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        tpd.threadgroupSizeMatchesTileSize = YES;
        id<MTLRenderPipelineState> tpso = [dev newRenderPipelineStateWithTileDescriptor:tpd options:0 reflection:nil error:&err];

        id<MTLBuffer> tfBuf = [dev newBufferWithLength:sizeof(MTLQuadTessellationFactorsHalf) * 4 options:MTLResourceStorageModeShared];
        memset(tfBuf.contents, 0, sizeof(MTLQuadTessellationFactorsHalf) * 4);
        id<MTLTexture> rt0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> rt1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLFence> fence = [dev newFence];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> cenc = [cb computeCommandEncoder];
        [cenc setComputePipelineState:tfPso];
        [cenc setBuffer:tfBuf offset:0 atIndex:0];
        [cenc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [cenc updateFence:fence];
        [cenc endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.tileWidth = 16;
        rp.tileHeight = 16;
        rp.colorAttachments[0].texture = rt0;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.10, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[1].texture = rt1;
        rp.colorAttachments[1].loadAction = MTLLoadActionClear;
        rp.colorAttachments[1].clearColor = MTLClearColorMake(0.5, 0.5, 1.0, 1.0);
        rp.colorAttachments[1].storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:rp];
        [renc waitForFence:fence beforeStages:MTLRenderStageVertex];
        [renc setRenderPipelineState:rpso];
        [renc setTessellationFactorBuffer:tfBuf offset:0 instanceStride:0];
        [renc drawPatches:0 patchStart:0 patchCount:4 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
        [renc setRenderPipelineState:tpso];
        float light[4] = {0.5f, 0.7f, 0.5f, 1.0f};
        [renc setTileBytes:light length:sizeof(light) atIndex:0];
        [renc dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];
        [renc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt0, out_dir, "w130_08_multi_feature_stage_in_tess_tile", 4);
    }
}
