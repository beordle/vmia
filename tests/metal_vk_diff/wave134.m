// Wave 134 (P5 #12): Indirect Compute/Render & Multi-TG Hardening Suite (+8 tests)
// 1. drawPrimitives:indirectBuffer: with MTLPrimitiveTypeTriangleStrip + vertexStart=1 + [[barycentric_coord]] -> u8x4
// 2. dispatchThreadgroupsWithIndirectBuffer: + Compute [[stage_in]] + Char4Normalized + UShortNormalized -> bit-exact u32
// 3. Multi-threadgroup dispatchThreadgroups(2,2,1) simdgroup_float8x8 16x16x16 GEMM -> bit-exact u32
// 4. simdgroup_half8x8 non-8-multiple stride=12 + matrix_origin(2,2) -> bit-exact u32
// 5. Multi-viewport stereo 3D (setViewports:count:2 + setScissorRects:count:2 + [[viewport_array_index]]) -> u8x4
// 6. MTLVisibilityResultModeCounting occlusion query (exact pixel counts on axis-aligned quads) -> bit-exact u32
// 7. MTLDepthClipModeClamp vs MTLDepthClipModeClip on z > 1.0 triangle -> u8x4
// 8. Two-pass atomic<float> (add pass -> MTLFence -> sub pass -> MTLFence) -> 3D heatmap -> bit-exact u8x4

static int w134_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static void run_wave134_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: drawPrimitives:indirectBuffer: TriangleStrip + vertexStart=1 + [[barycentric_coord]] ----
    if (w134_match(filter, "w134_01_barycentric_draw_indirect_tristrip")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_bary_persp"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert strip[5] = {
            {{ 0.0f,  0.0f, 0.0f}, {0, 0, 0}}, // dummy skipped via vertexStart=1
            {{-0.80f, -0.70f, 0.0f}, {1, 0, 0}},
            {{ 0.80f, -0.70f, 0.0f}, {0, 1, 0}},
            {{-0.80f,  0.70f, 0.0f}, {0, 0, 1}},
            {{ 0.80f,  0.70f, 0.0f}, {1, 1, 0}},
        };
        MTLDrawPrimitivesIndirectArguments args = {
            .vertexCount = 4,
            .instanceCount = 1,
            .vertexStart = 1,
            .baseInstance = 0,
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:strip length:sizeof(strip) options:MTLResourceStorageModeShared];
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
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip indirectBuffer:indBuf indirectBufferOffset:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w134_01_barycentric_draw_indirect_tristrip", 4);
    }

    // ---- Test 2: dispatchThreadgroupsWithIndirectBuffer: + Compute [[stage_in]] + Char4Normalized + UShortNormalized ----
    if (w134_match(filter, "w134_02_comp_stage_in_dispatch_indirect_exact")) {
        MTLStageInputOutputDescriptor *sid = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
        sid.attributes[0].format = MTLAttributeFormatChar4Normalized;
        sid.attributes[0].offset = 0;
        sid.attributes[0].bufferIndex = 0;
        sid.attributes[1].format = MTLAttributeFormatUShortNormalized;
        sid.attributes[1].offset = 0;
        sid.attributes[1].bufferIndex = 1;
        sid.layouts[0].stride = 4;
        sid.layouts[0].stepFunction = MTLStepFunctionThreadPositionInGridX;
        sid.layouts[0].stepRate = 1;
        sid.layouts[1].stride = 2;
        sid.layouts[1].stepFunction = MTLStepFunctionThreadPositionInGridX;
        sid.layouts[1].stepRate = 1;

        MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
        cpd.computeFunction = [lib newFunctionWithName:@"cs_w134_stage_in_indirect"];
        cpd.stageInputDescriptor = sid;
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&err];

        int8_t c4Data[32][4];
        uint16_t usData[32];
        for (int i = 0; i < 32; ++i) {
            c4Data[i][0] = (int8_t)((i - 16) * 7);
            c4Data[i][1] = (int8_t)((15 - i) * 7);
            c4Data[i][2] = (int8_t)((i * 5 - 80));
            c4Data[i][3] = (int8_t)(120 - i * 6);
            usData[i] = (uint16_t)(i * 2000u + 500u);
        }
        MTLDispatchThreadgroupsIndirectArguments dargs = { .threadgroupsPerGrid = {2, 1, 1} };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:c4Data length:sizeof(c4Data) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:usData length:sizeof(usData) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:32 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bInd = [dev newBufferWithBytes:&dargs length:sizeof(dargs) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 32 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:b0 offset:0 atIndex:0];
        [enc setBuffer:b1 offset:0 atIndex:1];
        [enc setBuffer:bOut offset:0 atIndex:2];
        [enc setStageInRegion:MTLRegionMake1D(0, 32)];
        [enc dispatchThreadgroupsWithIndirectBuffer:bInd indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w134_02_comp_stage_in_dispatch_indirect_exact", bOut, 32);
    }

    // ---- Test 3: Multi-threadgroup (2,2,1) simdgroup_float8x8 16x16x16 GEMM ----
    if (w134_match(filter, "w134_03_sgm_multi_tg_16x16_gemm_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w134_sgm_multi_tg_16x16"] error:&err];
        float A[256], B[256];
        for (int r = 0; r < 16; ++r)
            for (int c = 0; c < 16; ++c) {
                A[r * 16 + c] = (float)((r * 2 + c + 1) % 6 + 1);
                B[r * 16 + c] = (float)((r + c * 3 + 2) % 5 + 1);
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
        [enc dispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w134_03_sgm_multi_tg_16x16_gemm_exact", bOut, 256);
    }

    // ---- Test 4: simdgroup_half8x8 non-8-multiple stride=12 + matrix_origin(2,2) ----
    if (w134_match(filter, "w134_04_sgm_f16_non8_stride_origin_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w134_sgm_f16_non8_origin"] error:&err];
        uint16_t A[144], B[144];
        for (int i = 0; i < 144; ++i) {
            A[i] = w129_f32_to_f16((float)((i % 5) + 1) * 0.5f);
            B[i] = w129_f32_to_f16((float)(((i * 3) % 4) + 1) * 0.5f);
        }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:144 * sizeof(uint16_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bC.contents, 0, 144 * sizeof(uint16_t));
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
        dump_buf_u32(out_dir, "w134_04_sgm_f16_non8_stride_origin_exact", bOut, 64);
    }

    // ---- Test 5: Multi-viewport stereo 3D (setViewports:count:2 + [[viewport_array_index]]) ----
    if (w134_match(filter, "w134_05_multi_viewport_stereo_3d")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w134_multi_vp"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w134_multi_vp"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert tri[3] = {
            {{ 0.00f,  0.75f, 0.0f}, {0.95f, 0.20f, 0.20f}},
            {{-0.70f, -0.65f, 0.0f}, {0.20f, 0.90f, 0.30f}},
            {{ 0.70f, -0.65f, 0.0f}, {0.20f, 0.35f, 0.95f}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        MTLViewport vps[2] = {
            {0.0, 0.0, 32.0, 64.0, 0.0, 1.0},
            {32.0, 0.0, 32.0, 64.0, 0.0, 1.0},
        };
        MTLScissorRect scs[2] = {
            {0, 0, 32, 64},
            {32, 0, 32, 64},
        };

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.07, 0.12, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setViewports:vps count:2];
        [enc setScissorRects:scs count:2];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w134_05_multi_viewport_stereo_3d", 4);
    }

    // ---- Test 6: MTLVisibilityResultModeCounting occlusion query (exact pixel counts) ----
    if (w134_match(filter, "w134_06_occlusion_query_counting_3d")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> rt = w128_make_rt(dev);

        // Front quad [-0.5, 0.5] at z=0.3 -> exact 32x32 = 1024 pixels
        // Back quad  [-0.75, 0.75] at z=0.7 -> 48x48 - 32x32 = 1280 pixels
        W128Vert frontQ[4] = {
            {{-0.5f, -0.5f, 0.3f}, {1, 0, 0}},
            {{ 0.5f, -0.5f, 0.3f}, {1, 0, 0}},
            {{-0.5f,  0.5f, 0.3f}, {1, 0, 0}},
            {{ 0.5f,  0.5f, 0.3f}, {1, 0, 0}},
        };
        W128Vert backQ[4] = {
            {{-0.75f, -0.75f, 0.7f}, {0, 1, 0}},
            {{ 0.75f, -0.75f, 0.7f}, {0, 1, 0}},
            {{-0.75f,  0.75f, 0.7f}, {0, 1, 0}},
            {{ 0.75f,  0.75f, 0.7f}, {0, 1, 0}},
        };
        id<MTLBuffer> vbF = [dev newBufferWithBytes:frontQ length:sizeof(frontQ) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbB = [dev newBufferWithBytes:backQ length:sizeof(backQ) options:MTLResourceStorageModeShared];
        id<MTLBuffer> visBuf = [dev newBufferWithLength:2 * sizeof(uint64_t) options:MTLResourceStorageModeShared];
        memset(visBuf.contents, 0, 2 * sizeof(uint64_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dt;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 1.0;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.visibilityResultBuffer = visBuf;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        [enc setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
        [enc setVertexBuffer:vbF offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
        [enc setVertexBuffer:vbB offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];

        const uint64_t *res = (const uint64_t *)visBuf.contents;
        id<MTLBuffer> outBuf = [dev newBufferWithLength:2 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        uint32_t *o = (uint32_t *)outBuf.contents;
        o[0] = (uint32_t)res[0];
        o[1] = (uint32_t)res[1];
        dump_buf_u32(out_dir, "w134_06_occlusion_query_counting_3d", outBuf, 2);
    }

    // ---- Test 7: MTLDepthClipModeClamp vs MTLDepthClipModeClip on z > 1.0 ----
    if (w134_match(filter, "w134_07_depth_clip_clamp_3d")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLessEqual;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> rt = w128_make_rt(dev);

        // Left quad extends past z=1.0 (drawn with Clip -> right half clipped)
        // Right quad extends past z=1.0 (drawn with Clamp -> full quad visible)
        W128Vert leftQ[4] = {
            {{-0.90f, -0.70f, 0.5f}, {0.90f, 0.25f, 0.25f}},
            {{-0.10f, -0.70f, 1.5f}, {0.90f, 0.25f, 0.25f}},
            {{-0.90f,  0.70f, 0.5f}, {0.90f, 0.25f, 0.25f}},
            {{-0.10f,  0.70f, 1.5f}, {0.90f, 0.25f, 0.25f}},
        };
        W128Vert rightQ[4] = {
            {{ 0.10f, -0.70f, 0.5f}, {0.20f, 0.85f, 0.45f}},
            {{ 0.90f, -0.70f, 1.5f}, {0.20f, 0.85f, 0.45f}},
            {{ 0.10f,  0.70f, 0.5f}, {0.20f, 0.85f, 0.45f}},
            {{ 0.90f,  0.70f, 1.5f}, {0.20f, 0.85f, 0.45f}},
        };
        id<MTLBuffer> vbL = [dev newBufferWithBytes:leftQ length:sizeof(leftQ) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbR = [dev newBufferWithBytes:rightQ length:sizeof(rightQ) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.10, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dt;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 1.0;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        [enc setDepthClipMode:MTLDepthClipModeClip];
        [enc setVertexBuffer:vbL offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc setDepthClipMode:MTLDepthClipModeClamp];
        [enc setVertexBuffer:vbR offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w134_07_depth_clip_clamp_3d", 4);
    }

    // ---- Test 8: Two-pass atomic<float> (add -> fence -> sub -> fence) -> 3D heatmap ----
    if (w134_match(filter, "w134_08_atomic_float_e2e_multi_pass_3d")) {
        NSError *err = nil;
        id<MTLComputePipelineState> cpso1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w132_atomic_splat"] error:&err];
        id<MTLComputePipelineState> cpso2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w134_atomic_sub_pass"] error:&err];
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
        id<MTLFence> f1 = [dev newFence];
        id<MTLFence> f2 = [dev newFence];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> cenc1 = [cb computeCommandEncoder];
        [cenc1 setComputePipelineState:cpso1];
        [cenc1 setBuffer:gridBuf offset:0 atIndex:0];
        [cenc1 dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [cenc1 updateFence:f1];
        [cenc1 endEncoding];

        id<MTLComputeCommandEncoder> cenc2 = [cb computeCommandEncoder];
        [cenc2 waitForFence:f1];
        [cenc2 setComputePipelineState:cpso2];
        [cenc2 setBuffer:gridBuf offset:0 atIndex:0];
        [cenc2 dispatchThreads:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [cenc2 updateFence:f2];
        [cenc2 endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.04, 0.05, 0.08, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:rp];
        [renc waitForFence:f2 beforeStages:MTLRenderStageFragment];
        [renc setRenderPipelineState:rpso];
        [renc setVertexBuffer:vb offset:0 atIndex:0];
        [renc setFragmentBuffer:gridBuf offset:0 atIndex:0];
        [renc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [renc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w134_08_atomic_float_e2e_multi_pass_3d", 4);
    }
}
