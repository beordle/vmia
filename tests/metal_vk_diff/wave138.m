// Wave 138 (P5 #16): Rasterizer Discard, ColorWriteMask, BlendOps, sRGB Pack/Unpack, Shadow Compare (+8 tests)
// 1. rpd.rasterizationEnabled = NO, fragmentFunction = nil (vertex-only transform feedback SSBO) -> bit-exact u32
// 2. rpd.rasterizationEnabled = NO with color attachment -> clear color untouched -> bit-exact u8x4
// 3. MTLColorWriteMaskRed / Green / Blue per-channel compositing -> bit-exact u8x4
// 4. MTLBlendOperationMin / Max / ReverseSubtract across 3 quadrants -> bit-exact u8x4
// 5. pack_float_to_srgb_unorm4x8 + unpack_unorm4x8_srgb_to_float -> exact u32
// 6. depth2d<float>::gather_compare 4-tap PCF shadow mapping -> u8x4
// 7. depthcube<float> 6-face omnidirectional shadow map + sample_compare -> u8x4
// 8. Texture metadata queries (get_width/height/depth/array_size/num_mip_levels) -> bit-exact u32

static int w138_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static void run_wave138_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: rasterizationEnabled = NO, fragmentFunction = nil (vertex-only TF SSBO) ----
    if (w138_match(filter, "w138_01_rasterization_disabled_tf_exact")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w138_raster_discard_tf"];
        rpd.fragmentFunction = nil;
        rpd.rasterizationEnabled = NO;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        float inPos[16][4];
        for (int i = 0; i < 16; ++i) {
            inPos[i][0] = (float)(i + 1) * 0.5f;
            inPos[i][1] = (float)(16 - i) * 0.25f;
            inPos[i][2] = (float)(i % 5) * 0.5f;
            inPos[i][3] = 1.0f;
        }
        id<MTLBuffer> bIn = [dev newBufferWithBytes:inPos length:sizeof(inPos) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:16 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 16 * sizeof(uint32_t));
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:bIn offset:0 atIndex:0];
        [enc setVertexBuffer:bOut offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:16];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w138_01_rasterization_disabled_tf_exact", bOut, 16);
    }

    // ---- Test 2: rasterizationEnabled = NO preserves clear color ----
    if (w138_match(filter, "w138_02_rasterization_disabled_preserves_rt")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w138_raster_discard_tf"];
        rpd.fragmentFunction = nil;
        rpd.rasterizationEnabled = NO;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pso) { fprintf(stderr, "w138_02 pso err: %s\n", err.localizedDescription.UTF8String); }

        float inPos[4][4] = {{1,0,0,1}, {0,1,0,1}, {0,0,1,1}, {1,1,1,1}};
        id<MTLBuffer> bIn = [dev newBufferWithBytes:inPos length:sizeof(inPos) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:4 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 4 * sizeof(uint32_t));
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.20, 0.40, 0.60, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:bIn offset:0 atIndex:0];
        [enc setVertexBuffer:bOut offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w138_02_rasterization_disabled_preserves_rt", 4);
    }

    // ---- Test 3: MTLColorWriteMaskRed / Green / Blue ----
    if (w138_match(filter, "w138_03_color_write_mask_channels_3d")) {
        NSError *err = nil;
        MTLColorWriteMask masks[3] = {MTLColorWriteMaskRed, MTLColorWriteMaskGreen, MTLColorWriteMaskBlue};
        id<MTLRenderPipelineState> psos[3];
        for (int i = 0; i < 3; ++i) {
            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
            rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
            rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
            rpd.vertexDescriptor = w128_vdesc();
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            rpd.colorAttachments[0].writeMask = masks[i];
            psos[i] = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        }
        W128Vert qR[4] = {{{-0.75f,-0.75f,0},{1,1,1}}, {{0.25f,-0.75f,0},{1,1,1}}, {{-0.75f,0.25f,0},{1,1,1}}, {{0.25f,0.25f,0},{1,1,1}}};
        W128Vert qG[4] = {{{-0.25f,-0.75f,0},{1,1,1}}, {{0.75f,-0.75f,0},{1,1,1}}, {{-0.25f,0.25f,0},{1,1,1}}, {{0.75f,0.25f,0},{1,1,1}}};
        W128Vert qB[4] = {{{-0.50f,-0.25f,0},{1,1,1}}, {{0.50f,-0.25f,0},{1,1,1}}, {{-0.50f,0.75f,0},{1,1,1}}, {{0.50f,0.75f,0},{1,1,1}}};
        id<MTLBuffer> vbs[3] = {
            [dev newBufferWithBytes:qR length:sizeof(qR) options:MTLResourceStorageModeShared],
            [dev newBufferWithBytes:qG length:sizeof(qG) options:MTLResourceStorageModeShared],
            [dev newBufferWithBytes:qB length:sizeof(qB) options:MTLResourceStorageModeShared],
        };
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.10, 0.10, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        for (int i = 0; i < 3; ++i) {
            [enc setRenderPipelineState:psos[i]];
            [enc setVertexBuffer:vbs[i] offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        }
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w138_03_color_write_mask_channels_3d", 4);
    }

    // ---- Test 4: MTLBlendOperationMin / Max / ReverseSubtract ----
    if (w138_match(filter, "w138_04_blend_op_min_max_revsub_3d")) {
        NSError *err = nil;
        MTLBlendOperation ops[3] = {MTLBlendOperationMin, MTLBlendOperationMax, MTLBlendOperationReverseSubtract};
        id<MTLRenderPipelineState> psos[3];
        for (int i = 0; i < 3; ++i) {
            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
            rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
            rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
            rpd.vertexDescriptor = w128_vdesc();
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            rpd.colorAttachments[0].blendingEnabled = YES;
            rpd.colorAttachments[0].rgbBlendOperation = ops[i];
            rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
            rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
            rpd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
            rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
            rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
            psos[i] = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        }
        W128Vert qs[3][4] = {
            {{{-0.875f,-0.875f,0},{0.2f,0.8f,0.4f}}, {{-0.125f,-0.875f,0},{0.2f,0.8f,0.4f}}, {{-0.875f,0.875f,0},{0.2f,0.8f,0.4f}}, {{-0.125f,0.875f,0},{0.2f,0.8f,0.4f}}},
            {{{ 0.125f,-0.875f,0},{0.2f,0.8f,0.4f}}, {{ 0.875f,-0.875f,0},{0.2f,0.8f,0.4f}}, {{ 0.125f,0.000f,0},{0.2f,0.8f,0.4f}}, {{ 0.875f,0.000f,0},{0.2f,0.8f,0.4f}}},
            {{{ 0.125f, 0.125f,0},{0.2f,0.3f,0.1f}}, {{ 0.875f, 0.125f,0},{0.2f,0.3f,0.1f}}, {{ 0.125f,0.875f,0},{0.2f,0.3f,0.1f}}, {{ 0.875f,0.875f,0},{0.2f,0.3f,0.1f}}},
        };
        id<MTLBuffer> vbs[3] = {
            [dev newBufferWithBytes:qs[0] length:sizeof(qs[0]) options:MTLResourceStorageModeShared],
            [dev newBufferWithBytes:qs[1] length:sizeof(qs[1]) options:MTLResourceStorageModeShared],
            [dev newBufferWithBytes:qs[2] length:sizeof(qs[2]) options:MTLResourceStorageModeShared],
        };
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.50, 0.50, 0.50, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        for (int i = 0; i < 3; ++i) {
            [enc setRenderPipelineState:psos[i]];
            [enc setVertexBuffer:vbs[i] offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        }
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w138_04_blend_op_min_max_revsub_3d", 4);
    }

    // ---- Test 5: pack_float_to_srgb_unorm4x8 + unpack_unorm4x8_srgb_to_float ----
    if (w138_match(filter, "w138_05_pack_unpack_srgb4x8")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w138_pack_unpack_srgb4x8"] error:&err];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 64 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bOut offset:0 atIndex:0];
        [enc dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        write_raw(out_dir, "w138_05_pack_unpack_srgb4x8", bOut.contents, 64 * sizeof(uint32_t), "u8x4");
    }

    // ---- Test 6: depth2d<float>::gather_compare 4-tap PCF ----
    if (w138_match(filter, "w138_06_depth2d_gather_compare_pcf_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = nil;
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w138_gather_compare_pcf"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:32 height:32 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> rt = w128_make_rt(dev);

        W128Vert occQ[4] = {
            {{-0.5f, -0.5f, 0.3f}, {0,0,0}}, {{0.5f, -0.5f, 0.3f}, {0,0,0}},
            {{-0.5f,  0.5f, 0.3f}, {0,0,0}}, {{0.5f,  0.5f, 0.3f}, {0,0,0}},
        };
        W128Vert fq[4] = {
            {{-1, -1, 0}, {0, 1, 0}}, {{1, -1, 0}, {1, 1, 0}},
            {{-1,  1, 0}, {0, 0, 0}}, {{1,  1, 0}, {1, 0, 0}},
        };
        id<MTLBuffer> vbOcc = [dev newBufferWithBytes:occQ length:sizeof(occQ) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.depthAttachment.texture = dt;
        rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.clearDepth = 1.0;
        rp1.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [enc1 setRenderPipelineState:pso1];
        [enc1 setDepthStencilState:dss];
        [enc1 setVertexBuffer:vbOcc offset:0 atIndex:0];
        [enc1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [enc2 setRenderPipelineState:pso2];
        [enc2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [enc2 setFragmentTexture:dt atIndex:0];
        [enc2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w138_06_depth2d_gather_compare_pcf_3d", 4);
    }

    // ---- Test 7: depthcube<float> 6-face layered shadow map + sample_compare ----
    if (w138_match(filter, "w138_07_depth_cube_sample_compare_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w138_cube_depth"];
        rpd1.fragmentFunction = nil;
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        rpd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w138_cube_sample_compare"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:16 mipmapped:NO];
        cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        cd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dcube = [dev newTextureWithDescriptor:cd];
        id<MTLTexture> rt = w128_make_rt(dev);

        W128Vert occQ[4] = {
            {{-0.75f, -0.75f, 0}, {0,0,0}}, {{0.75f, -0.75f, 0}, {0,0,0}},
            {{-0.75f,  0.75f, 0}, {0,0,0}}, {{0.75f,  0.75f, 0}, {0,0,0}},
        };
        W128Vert fq[4] = {
            {{-1, -1, 0}, {0, 1, 0}}, {{1, -1, 0}, {1, 1, 0}},
            {{-1,  1, 0}, {0, 0, 0}}, {{1,  1, 0}, {1, 0, 0}},
        };
        id<MTLBuffer> vbOcc = [dev newBufferWithBytes:occQ length:sizeof(occQ) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.depthAttachment.texture = dcube;
        rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.clearDepth = 1.0;
        rp1.depthAttachment.storeAction = MTLStoreActionStore;
        rp1.renderTargetArrayLength = 6;
        id<MTLRenderCommandEncoder> enc1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [enc1 setRenderPipelineState:pso1];
        [enc1 setDepthStencilState:dss];
        [enc1 setVertexBuffer:vbOcc offset:0 atIndex:0];
        [enc1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:6];
        [enc1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [enc2 setRenderPipelineState:pso2];
        [enc2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [enc2 setFragmentTexture:dcube atIndex:0];
        [enc2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w138_07_depth_cube_sample_compare_3d", 4);
    }

    // ---- Test 8: Texture metadata queries (width/height/depth/array_size/num_mip_levels) ----
    if (w138_match(filter, "w138_08_tex_queries_mips_array_samples_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w138_tex_queries"] error:&err];
        MTLTextureDescriptor *d2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:16 mipmapped:YES];
        d2.usage = MTLTextureUsageShaderRead;
        d2.storageMode = MTLStorageModePrivate;
        MTLTextureDescriptor *da = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:24 height:24 mipmapped:NO];
        da.textureType = MTLTextureType2DArray;
        da.arrayLength = 5;
        da.usage = MTLTextureUsageShaderRead;
        da.storageMode = MTLStorageModePrivate;
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D;
        d3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3.width = 8; d3.height = 12; d3.depth = 6;
        d3.usage = MTLTextureUsageShaderRead;
        d3.storageMode = MTLStorageModePrivate;
        id<MTLTexture> t2 = [dev newTextureWithDescriptor:d2];
        id<MTLTexture> ta = [dev newTextureWithDescriptor:da];
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        id<MTLBuffer> bOut = [dev newBufferWithLength:8 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 8 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setTexture:t2 atIndex:0];
        [enc setTexture:ta atIndex:1];
        [enc setTexture:t3 atIndex:2];
        [enc setBuffer:bOut offset:0 atIndex:0];
        [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w138_08_tex_queries_mips_array_samples_exact", bOut, 8);
    }
}
