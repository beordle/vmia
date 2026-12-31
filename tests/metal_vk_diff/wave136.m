// Wave 136 (P5 #14): Goal Audit — TG Atomics, CubeMap RT, 3D Blit, Constant Blend, Quad/SIMD (+8 tests)
// 1. Dynamic threadgroup atomic_uint *tg [[threadgroup(0)]] (add/min/max/or/xchg) -> bit-exact u32
// 2. Static threadgroup atomic_int tg[4] (signed add/sub/min/max with negatives) -> bit-exact u32
// 3. simdgroup_float8x8 in-place simdgroup_store(transpose=true) on [[threadgroup(0)]] -> bit-exact u32
// 4. Layered 6-face MTLTextureTypeCube rendering via [[render_target_array_index]] -> u8x4
// 5. MTLBlitCommandEncoder 3D texture slice-to-slice copyFromTexture:toTexture: -> bit-exact u32
// 6. Compute [[stage_in]] setStageInRegionWithIndirectBuffer: + UInt16 index + stepRate=2 + UShort4Normalized -> bit-exact u32
// 7. setBlendColorRed:green:blue:alpha: with BlendColor / OneMinusBlendAlpha -> u8x4
// 8. quad_shuffle_xor + quad_broadcast + simd_prefix_inclusive/exclusive_sum -> bit-exact u32

static int w136_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static void run_wave136_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: Dynamic threadgroup atomic_uint *tg [[threadgroup(0)]] ----
    if (w136_match(filter, "w136_01_tg_dyn_atomic_u32_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w136_tg_dyn_atomic_u32"] error:&err];
        id<MTLBuffer> bOut = [dev newBufferWithLength:5 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 5 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bOut offset:0 atIndex:0];
        [enc setThreadgroupMemoryLength:32 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w136_01_tg_dyn_atomic_u32_exact", bOut, 5);
    }

    // ---- Test 2: Static threadgroup atomic_int tg[4] ----
    if (w136_match(filter, "w136_02_tg_static_atomic_i32_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w136_tg_static_atomic_i32"] error:&err];
        id<MTLBuffer> bOut = [dev newBufferWithLength:4 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 4 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bOut offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w136_02_tg_static_atomic_i32_exact", bOut, 4);
    }

    // ---- Test 3: simdgroup_float8x8 in-place simdgroup_store(transpose=true) on threadgroup ----
    if (w136_match(filter, "w136_03_sgm_tg_store_transpose_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w136_sgm_tg_store_transpose"] error:&err];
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
        dump_buf_u32(out_dir, "w136_03_sgm_tg_store_transpose_exact", bOut, 64);
    }

    // ---- Test 4: Layered 6-face CubeMap rendering via [[render_target_array_index]] ----
    if (w136_match(filter, "w136_04_layered_cubemap_6face_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w136_layered_cube"];
        rpd1.fragmentFunction = [lib newFunctionWithName:@"fs_w135_layered_2d_arr"];
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w136_sample_cube"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        cd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> cubeTex = [dev newTextureWithDescriptor:cd];
        id<MTLTexture> outRt = w128_make_rt(dev);

        W128Vert quad1[4] = {
            {{-0.8f, -0.8f, 0.0f}, {1, 0, 0}},
            {{ 0.8f, -0.8f, 0.0f}, {0, 1, 0}},
            {{-0.8f,  0.8f, 0.0f}, {0, 0, 1}},
            {{ 0.8f,  0.8f, 0.0f}, {1, 1, 0}},
        };
        W128Vert quad2[4] = {
            {{-1.0f, -1.0f, 0.0f}, {0, 1, 0}},
            {{ 1.0f, -1.0f, 0.0f}, {1, 1, 0}},
            {{-1.0f,  1.0f, 0.0f}, {0, 0, 0}},
            {{ 1.0f,  1.0f, 0.0f}, {1, 0, 0}},
        };
        id<MTLBuffer> vb1 = [dev newBufferWithBytes:quad1 length:sizeof(quad1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vb2 = [dev newBufferWithBytes:quad2 length:sizeof(quad2) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = cubeTex;
        rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.08, 1.0);
        rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp1.renderTargetArrayLength = 6;
        id<MTLRenderCommandEncoder> enc1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [enc1 setRenderPipelineState:pso1];
        [enc1 setVertexBuffer:vb1 offset:0 atIndex:0];
        [enc1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:6];
        [enc1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = outRt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [enc2 setRenderPipelineState:pso2];
        [enc2 setVertexBuffer:vb2 offset:0 atIndex:0];
        [enc2 setFragmentTexture:cubeTex atIndex:0];
        [enc2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(outRt, out_dir, "w136_04_layered_cubemap_6face_3d", 4);
    }

    // ---- Test 5: Blit 3D texture slice-to-slice copyFromTexture:toTexture: ----
    if (w136_match(filter, "w136_05_blit_3d_tex_slices_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w136_read_3d_tex"] error:&err];
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 4; td.height = 4; td.depth = 4;
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> srcTex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> dstTex = [dev newTextureWithDescriptor:td];

        uint8_t px[4 * 4 * 4 * 4];
        for (int z = 0; z < 4; ++z)
            for (int y = 0; y < 4; ++y)
                for (int x = 0; x < 4; ++x) {
                    int o = ((z * 4 + y) * 4 + x) * 4;
                    px[o + 0] = (uint8_t)(x * 60 + 20);
                    px[o + 1] = (uint8_t)(y * 60 + 20);
                    px[o + 2] = (uint8_t)(z * 60 + 20);
                    px[o + 3] = 255;
                }
        [srcTex replaceRegion:MTLRegionMake3D(0, 0, 0, 4, 4, 4) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:16 bytesPerImage:64];
        uint8_t zeros[4 * 4 * 4 * 4];
        memset(zeros, 0, sizeof(zeros));
        [dstTex replaceRegion:MTLRegionMake3D(0, 0, 0, 4, 4, 4) mipmapLevel:0 slice:0 withBytes:zeros bytesPerRow:16 bytesPerImage:64];

        id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 64 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> benc = [cb blitCommandEncoder];
        // Reverse Z slice order during 3D blit: src z -> dst (3 - z)
        for (NSUInteger z = 0; z < 4; ++z) {
            [benc copyFromTexture:srcTex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, z) sourceSize:MTLSizeMake(4, 4, 1)
                        toTexture:dstTex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 3 - z)];
        }
        [benc endEncoding];

        id<MTLComputeCommandEncoder> cenc = [cb computeCommandEncoder];
        [cenc setComputePipelineState:pso];
        [cenc setTexture:dstTex atIndex:0];
        [cenc setBuffer:bOut offset:0 atIndex:0];
        [cenc dispatchThreads:MTLSizeMake(4, 4, 4) threadsPerThreadgroup:MTLSizeMake(4, 4, 4)];
        [cenc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w136_05_blit_3d_tex_slices_exact", bOut, 64);
    }

    // ---- Test 6: Compute [[stage_in]] setStageInRegionWithIndirectBuffer: + UInt16 + stepRate=2 + UShort4Normalized ----
    if (w136_match(filter, "w136_06_comp_stage_in_indirect_region_u16_exact")) {
        MTLStageInputOutputDescriptor *sid = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
        sid.attributes[0].format = MTLAttributeFormatUShort4Normalized;
        sid.attributes[0].offset = 0;
        sid.attributes[0].bufferIndex = 0;
        sid.layouts[0].stride = 8;
        sid.layouts[0].stepFunction = MTLStepFunctionThreadPositionInGridXIndexed;
        sid.layouts[0].stepRate = 2;
        sid.indexType = MTLIndexTypeUInt16;
        sid.indexBufferIndex = 2;

        MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
        cpd.computeFunction = [lib newFunctionWithName:@"cs_w136_stage_in_ind_u16"];
        cpd.stageInputDescriptor = sid;
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&err];

        uint16_t us4[12][4];
        for (int i = 0; i < 12; ++i) {
            us4[i][0] = (uint16_t)(i * 5000u + 1000u);
            us4[i][1] = (uint16_t)((11 - i) * 5000u + 1000u);
            us4[i][2] = (uint16_t)(i * 3000u + 500u);
            us4[i][3] = (uint16_t)(60000u - i * 4000u);
        }
        uint16_t idx[16];
        for (int i = 0; i < 16; ++i) idx[i] = (uint16_t)((i * 5 + 2) % 12);
        MTLStageInRegionIndirectArguments regArgs = { .stageInOrigin = {0, 0, 0}, .stageInSize = {16, 1, 1} };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:us4 length:sizeof(us4) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:16 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bIdx = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bReg = [dev newBufferWithBytes:&regArgs length:sizeof(regArgs) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 16 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:b0 offset:0 atIndex:0];
        [enc setBuffer:bOut offset:0 atIndex:1];
        [enc setBuffer:bIdx offset:0 atIndex:2];
        [enc setStageInRegionWithIndirectBuffer:bReg indirectBufferOffset:0];
        [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w136_06_comp_stage_in_indirect_region_u16_exact", bOut, 16);
    }

    // ---- Test 7: setBlendColorRed:green:blue:alpha: with BlendColor / OneMinusBlendAlpha ----
    if (w136_match(filter, "w136_07_blend_color_constant_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[0].blendingEnabled = YES;
        rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
        rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
        rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert q1[4] = {
            {{-0.8f, -0.8f, 0}, {0.8f, 0.4f, 0.2f}}, {{0.3f, -0.8f, 0}, {0.8f, 0.4f, 0.2f}},
            {{-0.8f,  0.8f, 0}, {0.8f, 0.4f, 0.2f}}, {{0.3f,  0.8f, 0}, {0.8f, 0.4f, 0.2f}},
        };
        W128Vert q2[4] = {
            {{-0.3f, -0.6f, 0}, {0.2f, 0.9f, 0.9f}}, {{0.8f, -0.6f, 0}, {0.2f, 0.9f, 0.9f}},
            {{-0.3f,  0.6f, 0}, {0.2f, 0.9f, 0.9f}}, {{0.8f,  0.6f, 0}, {0.2f, 0.9f, 0.9f}},
        };
        id<MTLBuffer> vb1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vb2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.15, 0.25, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setBlendColorRed:0.75f green:0.50f blue:0.90f alpha:0.60f];
        [enc setVertexBuffer:vb1 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc setBlendColorRed:0.40f green:0.80f blue:0.60f alpha:0.50f];
        [enc setVertexBuffer:vb2 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w136_07_blend_color_constant_3d", 4);
    }

    // ---- Test 8: quad_shuffle_xor + quad_broadcast + simd_prefix_inclusive/exclusive_sum ----
    if (w136_match(filter, "w136_08_quad_shuffle_and_simd_prefix_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w136_quad_and_simd_prefix"] error:&err];
        id<MTLBuffer> bOut = [dev newBufferWithLength:32 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 32 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bOut offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w136_08_quad_shuffle_and_simd_prefix_exact", bOut, 32);
    }
}
