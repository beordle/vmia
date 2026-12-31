// Wave 135 (P5 #13): 3D Engine & Metal 3 Verification Suite (+8 tests)
// 1. simdgroup_half8x8 in-place simdgroup_store over dynamic [[threadgroup(0)]] -> bit-exact u32
// 2. MRT (2 color + depth) deferred MTLStoreActionUnknown -> setColorStoreAction/setDepthStoreAction -> u8x4
// 3. Layered rendering to MTLTextureType2DArray (4 layers) via [[render_target_array_index]] -> u8x4
// 4. Two-sided stencil with separate front/back reference values -> u8x4
// 5. 2x2 register-tiled simdgroup_half8x8 16x16x16 K-loop GEMM -> bit-exact u32
// 6. Compute [[stage_in]] 3D non-zero origin(1,2,1) + UCharNormalized + ShortNormalized -> bit-exact u32
// 7. Perspective-tilted 3D TriangleStrip with [[barycentric_coord, center_no_perspective]] -> u8x4
// 8. Dynamic setScissorRect mid-pass across 4 quadrants -> bit-exact u8x4

static int w135_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static void run_wave135_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: simdgroup_half8x8 in-place simdgroup_store over dynamic [[threadgroup(0)]] ----
    if (w135_match(filter, "w135_01_sgm_f16_inplace_tg_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w135_sgm_f16_inplace_tg"] error:&err];
        uint16_t A[64], B[64];
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 8; ++c) {
                A[r * 8 + c] = w129_f32_to_f16((float)((r + c) % 4 + 1) * 0.5f);
                B[r * 8 + c] = w129_f32_to_f16((float)((r * 2 + c) % 3 + 1) * 0.5f);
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
        [enc setThreadgroupMemoryLength:128 * sizeof(uint16_t) atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w135_01_sgm_f16_inplace_tg_exact", bOut, 64);
    }

    // ---- Test 2: MRT (2 color + depth) deferred MTLStoreActionUnknown ----
    if (w135_match(filter, "w135_02_mrt_deferred_store_unknown")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = [lib newFunctionWithName:@"fs_w135_mrt_write"];
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd1.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w135_mrt_composite"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *ctd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
        ctd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        ctd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> rt0 = [dev newTextureWithDescriptor:ctd];
        id<MTLTexture> rt1 = [dev newTextureWithDescriptor:ctd];
        MTLTextureDescriptor *dtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        dtd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dtd];
        id<MTLTexture> outRt = w128_make_rt(dev);

        W128Vert tri[3] = {
            {{-0.75f, -0.75f, 0.25f}, {0.95f, 0.20f, 0.25f}},
            {{ 0.80f, -0.60f, 0.55f}, {0.20f, 0.90f, 0.35f}},
            {{ 0.00f,  0.80f, 0.85f}, {0.25f, 0.35f, 0.95f}},
        };
        W128Vert quad[4] = {
            {{-1.0f, -1.0f, 0.0f}, {0, 1, 0}},
            {{ 1.0f, -1.0f, 0.0f}, {1, 1, 0}},
            {{-1.0f,  1.0f, 0.0f}, {0, 0, 0}},
            {{ 1.0f,  1.0f, 0.0f}, {1, 0, 0}},
        };
        id<MTLBuffer> vbTri = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbQuad = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt0;
        rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.15, 0.20, 1.0);
        rp1.colorAttachments[0].storeAction = MTLStoreActionUnknown;
        rp1.colorAttachments[1].texture = rt1;
        rp1.colorAttachments[1].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[1].clearColor = MTLClearColorMake(0.20, 0.10, 0.15, 1.0);
        rp1.colorAttachments[1].storeAction = MTLStoreActionUnknown;
        rp1.depthAttachment.texture = dt;
        rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.clearDepth = 1.0;
        rp1.depthAttachment.storeAction = MTLStoreActionUnknown;
        id<MTLRenderCommandEncoder> enc1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [enc1 setRenderPipelineState:pso1];
        [enc1 setDepthStencilState:dss];
        [enc1 setVertexBuffer:vbTri offset:0 atIndex:0];
        [enc1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc1 setColorStoreAction:MTLStoreActionStore atIndex:0];
        [enc1 setColorStoreAction:MTLStoreActionStore atIndex:1];
        [enc1 setDepthStoreAction:MTLStoreActionStore];
        [enc1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = outRt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [enc2 setRenderPipelineState:pso2];
        [enc2 setVertexBuffer:vbQuad offset:0 atIndex:0];
        [enc2 setFragmentTexture:rt0 atIndex:0];
        [enc2 setFragmentTexture:rt1 atIndex:1];
        [enc2 setFragmentTexture:dt atIndex:2];
        [enc2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(outRt, out_dir, "w135_02_mrt_deferred_store_unknown", 4);
    }

    // ---- Test 3: Layered rendering to MTLTextureType2DArray (4 slices) ----
    if (w135_match(filter, "w135_03_layered_rt_2d_array_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w135_layered_2d_arr"];
        rpd1.fragmentFunction = [lib newFunctionWithName:@"fs_w135_layered_2d_arr"];
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w135_sample_2d_arr_quad"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        ad.textureType = MTLTextureType2DArray;
        ad.arrayLength = 4;
        ad.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        ad.storageMode = MTLStorageModePrivate;
        id<MTLTexture> arrTex = [dev newTextureWithDescriptor:ad];
        id<MTLTexture> outRt = w128_make_rt(dev);

        W128Vert tri[3] = {
            {{ 0.0f,  0.85f, 0.0f}, {1, 0, 0}},
            {{-0.85f, -0.75f, 0.0f}, {0, 1, 0}},
            {{ 0.85f, -0.75f, 0.0f}, {0, 0, 1}},
        };
        W128Vert quad[4] = {
            {{-1.0f, -1.0f, 0.0f}, {0, 1, 0}},
            {{ 1.0f, -1.0f, 0.0f}, {1, 1, 0}},
            {{-1.0f,  1.0f, 0.0f}, {0, 0, 0}},
            {{ 1.0f,  1.0f, 0.0f}, {1, 0, 0}},
        };
        id<MTLBuffer> vbTri = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbQuad = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = arrTex;
        rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.07, 0.12, 1.0);
        rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp1.renderTargetArrayLength = 4;
        id<MTLRenderCommandEncoder> enc1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [enc1 setRenderPipelineState:pso1];
        [enc1 setVertexBuffer:vbTri offset:0 atIndex:0];
        [enc1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4];
        [enc1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = outRt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [enc2 setRenderPipelineState:pso2];
        [enc2 setVertexBuffer:vbQuad offset:0 atIndex:0];
        [enc2 setFragmentTexture:arrTex atIndex:0];
        [enc2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(outRt, out_dir, "w135_03_layered_rt_2d_array_3d", 4);
    }

    // ---- Test 4: Two-sided stencil with separate front/back reference values ----
    if (w135_match(filter, "w135_04_two_sided_stencil_separate_ref_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLStencilDescriptor *sWrite = [MTLStencilDescriptor new];
        sWrite.stencilCompareFunction = MTLCompareFunctionAlways;
        sWrite.depthStencilPassOperation = MTLStencilOperationReplace;
        MTLDepthStencilDescriptor *dsWrite = [MTLDepthStencilDescriptor new];
        dsWrite.frontFaceStencil = sWrite;
        dsWrite.backFaceStencil = sWrite;
        id<MTLDepthStencilState> dssWrite = [dev newDepthStencilStateWithDescriptor:dsWrite];

        MTLStencilDescriptor *sEq = [MTLStencilDescriptor new];
        sEq.stencilCompareFunction = MTLCompareFunctionEqual;
        sEq.depthStencilPassOperation = MTLStencilOperationKeep;
        MTLDepthStencilDescriptor *dsEq = [MTLDepthStencilDescriptor new];
        dsEq.frontFaceStencil = sEq;
        dsEq.backFaceStencil = sEq;
        id<MTLDepthStencilState> dssEq = [dev newDepthStencilStateWithDescriptor:dsEq];

        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget;
        sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> stTex = [dev newTextureWithDescriptor:sd];
        id<MTLTexture> rt = w128_make_rt(dev);

        // Left triangle CW (front -> writes ref 3), Right triangle CCW (back -> writes ref 7)
        W128Vert maskTris[6] = {
            {{-0.85f, -0.70f, 0.0f}, {0.1f, 0.1f, 0.1f}},
            {{-0.45f,  0.70f, 0.0f}, {0.1f, 0.1f, 0.1f}},
            {{-0.05f, -0.70f, 0.0f}, {0.1f, 0.1f, 0.1f}},
            {{ 0.05f, -0.70f, 0.0f}, {0.1f, 0.1f, 0.1f}},
            {{ 0.85f, -0.70f, 0.0f}, {0.1f, 0.1f, 0.1f}},
            {{ 0.45f,  0.70f, 0.0f}, {0.1f, 0.1f, 0.1f}},
        };
        W128Vert fullCyan[4] = {
            {{-1, -1, 0}, {0.15f, 0.85f, 0.90f}}, {{1, -1, 0}, {0.15f, 0.85f, 0.90f}},
            {{-1,  1, 0}, {0.15f, 0.85f, 0.90f}}, {{1,  1, 0}, {0.15f, 0.85f, 0.90f}},
        };
        W128Vert fullGold[4] = {
            {{-1, -1, 0}, {0.95f, 0.70f, 0.15f}}, {{1, -1, 0}, {0.95f, 0.70f, 0.15f}},
            {{-1,  1, 0}, {0.95f, 0.70f, 0.15f}}, {{1,  1, 0}, {0.95f, 0.70f, 0.15f}},
        };
        id<MTLBuffer> vbMask = [dev newBufferWithBytes:maskTris length:sizeof(maskTris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbCyan = [dev newBufferWithBytes:fullCyan length:sizeof(fullCyan) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbGold = [dev newBufferWithBytes:fullGold length:sizeof(fullGold) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.10, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.stencilAttachment.texture = stTex;
        rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.clearStencil = 0;
        rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setFrontFacingWinding:MTLWindingClockwise];
        [enc setCullMode:MTLCullModeNone];
        [enc setDepthStencilState:dssWrite];
        [enc setStencilFrontReferenceValue:3 backReferenceValue:7];
        [enc setVertexBuffer:vbMask offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthStencilState:dssEq];
        [enc setStencilReferenceValue:3];
        [enc setVertexBuffer:vbCyan offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc setStencilReferenceValue:7];
        [enc setVertexBuffer:vbGold offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w135_04_two_sided_stencil_separate_ref_3d", 4);
    }

    // ---- Test 5: 2x2 register-tiled simdgroup_half8x8 16x16x16 K-loop GEMM ----
    if (w135_match(filter, "w135_05_sgm_f16_2x2_reg_tiled_gemm_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w135_sgm_f16_2x2_gemm"] error:&err];
        uint16_t A[256], B[256];
        for (int r = 0; r < 16; ++r)
            for (int c = 0; c < 16; ++c) {
                A[r * 16 + c] = w129_f32_to_f16((float)((r + c) % 4 + 1) * 0.25f);
                B[r * 16 + c] = w129_f32_to_f16((float)((r * 2 + c) % 3 + 1) * 0.25f);
            }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:256 * sizeof(uint16_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:256 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bC.contents, 0, 256 * sizeof(uint16_t));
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
        dump_buf_u32(out_dir, "w135_05_sgm_f16_2x2_reg_tiled_gemm_exact", bOut, 256);
    }

    // ---- Test 6: Compute [[stage_in]] 3D non-zero origin(1,2,1) + UCharNormalized + ShortNormalized ----
    if (w135_match(filter, "w135_06_comp_stage_in_3d_origin_exact")) {
        MTLStageInputOutputDescriptor *sid = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
        sid.attributes[0].format = MTLAttributeFormatUCharNormalized;
        sid.attributes[0].offset = 0;
        sid.attributes[0].bufferIndex = 0;
        sid.attributes[1].format = MTLAttributeFormatShortNormalized;
        sid.attributes[1].offset = 0;
        sid.attributes[1].bufferIndex = 1;
        sid.attributes[2].format = MTLAttributeFormatFloat;
        sid.attributes[2].offset = 0;
        sid.attributes[2].bufferIndex = 2;
        sid.layouts[0].stride = 1;
        sid.layouts[0].stepFunction = MTLStepFunctionThreadPositionInGridX;
        sid.layouts[0].stepRate = 1;
        sid.layouts[1].stride = 2;
        sid.layouts[1].stepFunction = MTLStepFunctionThreadPositionInGridY;
        sid.layouts[1].stepRate = 1;
        sid.layouts[2].stride = 4;
        sid.layouts[2].stepFunction = MTLStepFunctionConstant;
        sid.layouts[2].stepRate = 0;

        MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
        cpd.computeFunction = [lib newFunctionWithName:@"cs_w135_stage_in_3d_origin"];
        cpd.stageInputDescriptor = sid;
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&err];

        uint8_t ux[8] = {10, 40, 85, 130, 175, 210, 240, 255};
        int16_t sy[8] = {-30000, -20000, -10000, 0, 10000, 20000, 28000, 32767};
        float fz[4] = {0.5f, 1.5f, 2.5f, 3.5f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:ux length:sizeof(ux) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:sy length:sizeof(sy) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:fz length:sizeof(fz) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:32 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 32 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:b0 offset:0 atIndex:0];
        [enc setBuffer:b1 offset:0 atIndex:1];
        [enc setBuffer:b2 offset:0 atIndex:2];
        [enc setBuffer:bOut offset:0 atIndex:3];
        [enc setStageInRegion:MTLRegionMake3D(1, 2, 1, 4, 4, 2)];
        [enc dispatchThreads:MTLSizeMake(4, 4, 2) threadsPerThreadgroup:MTLSizeMake(4, 4, 2)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w135_06_comp_stage_in_3d_origin_exact", bOut, 32);
    }

    // ---- Test 7: Perspective-tilted 3D TriangleStrip with [[barycentric_coord, center_no_perspective]] ----
    if (w135_match(filter, "w135_07_barycentric_nopersp_tristrip_3d")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w135_tilted_3d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w135_bary_nopersp"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert strip[4] = {
            {{-0.85f, -0.85f, 0.0f}, {1, 0, 0}},
            {{ 0.85f, -0.85f, 0.0f}, {0, 1, 0}},
            {{-0.85f,  0.85f, 0.0f}, {0, 0, 1}},
            {{ 0.85f,  0.85f, 0.0f}, {1, 1, 0}},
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
        dump_tex_rgba8(rt, out_dir, "w135_07_barycentric_nopersp_tristrip_3d", 4);
    }

    // ---- Test 8: Dynamic setScissorRect mid-pass across 4 quadrants ----
    if (w135_match(filter, "w135_08_scissor_clip_3d_quadrants")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        float cols[4][3] = {
            {0.90f, 0.20f, 0.25f}, {0.20f, 0.85f, 0.35f},
            {0.25f, 0.40f, 0.95f}, {0.95f, 0.80f, 0.15f},
        };
        MTLScissorRect scs[4] = {
            {4, 4, 24, 24}, {36, 4, 24, 24}, {4, 36, 24, 24}, {36, 36, 24, 24},
        };
        id<MTLBuffer> vbs[4];
        for (int q = 0; q < 4; ++q) {
            W128Vert fq[4] = {
                {{-1, -1, 0}, {cols[q][0], cols[q][1], cols[q][2]}},
                {{ 1, -1, 0}, {cols[q][0], cols[q][1], cols[q][2]}},
                {{-1,  1, 0}, {cols[q][0], cols[q][1], cols[q][2]}},
                {{ 1,  1, 0}, {cols[q][0], cols[q][1], cols[q][2]}},
            };
            vbs[q] = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];
        }
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.06, 0.10, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            [enc setScissorRect:scs[q]];
            [enc setVertexBuffer:vbs[q] offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        }
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w135_08_scissor_clip_3d_quadrants", 4);
    }
}
