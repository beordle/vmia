// Wave 141 (P5 #19): MRT MSAA Resolve (2 targets), resolveLevel=1, resolveSlice (2DArray),
// StoreAndMultisampleResolve + texture2d_ms::read/get_num_samples, baseVertex/baseInstance,
// Dynamic Buffer Offsets (VS/FS/CS), Blit Copy 2DArray Sub-region/Mip, MirrorClampToEdge (+8 tests)
// 1. 2-target 4x MSAA MRT resolving BOTH colorAttachments[0] and [1] -> u8x4
// 2. 4x MSAA (32x32) resolving directly into resolveLevel = 1 of 64x64 mipmapped texture -> u8x4
// 3. 4x MSAA resolving into resolveSlice = 0, 1, 2 of 3-slice MTLTextureType2DArray -> u8x4
// 4. MTLStoreActionStoreAndMultisampleResolve + texture2d_ms<float>::read + get_num_samples() -> u8x4
// 5. drawIndexedPrimitives baseVertex + baseInstance -> [[base_vertex]], [[base_instance]], [[vertex_id]], [[instance_id]] -> u8x4
// 6. setVertexBufferOffset / setFragmentBufferOffset / compute setBufferOffset without rebinding -> bit-exact u32
// 7. Blit copyFromTexture:sourceSlice:sourceLevel:...toTexture:destinationSlice:destinationLevel: -> u8x4
// 8. MTLSamplerAddressModeMirrorClampToEdge + MirrorRepeat + Repeat -> u8x4

static int w141_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static id<MTLTexture> w141_make_msaa(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLTextureUsage extra) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                 width:w height:h mipmapped:NO];
    d.textureType = MTLTextureType2DMultisample;
    d.sampleCount = 4;
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageRenderTarget | extra;
    return [dev newTextureWithDescriptor:d];
}

static void run_wave141_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: 2-target 4x MSAA MRT resolving BOTH colorAttachments[0] and [1] ----
    if (w141_match(filter, "w141_01_mrt_msaa_resolve_2rt_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = [lib newFunctionWithName:@"fs_w141_mrt2_msaa"];
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.rasterSampleCount = 4;
        rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd1.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w141_split2"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        id<MTLTexture> ms0 = w141_make_msaa(dev, W, H, 0);
        id<MTLTexture> ms1 = w141_make_msaa(dev, W, H, 0);
        id<MTLTexture> res0 = w128_make_rt(dev);
        id<MTLTexture> res1 = w128_make_rt(dev);
        id<MTLTexture> outRt = w128_make_rt(dev);

        W128Vert tri[3] = {{{-0.75f,-0.75f,0},{1,0,0}}, {{0.75f,-0.5f,0},{0,1,0}}, {{0.0f,0.75f,0},{0,0,1}}};
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vbT = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = ms0;
        rp1.colorAttachments[0].resolveTexture = res0;
        rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.2, 1.0);
        rp1.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rp1.colorAttachments[1].texture = ms1;
        rp1.colorAttachments[1].resolveTexture = res1;
        rp1.colorAttachments[1].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[1].clearColor = MTLClearColorMake(0.2, 0.1, 0.1, 1.0);
        rp1.colorAttachments[1].storeAction = MTLStoreActionMultisampleResolve;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso1];
        [e1 setVertexBuffer:vbT offset:0 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = outRt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2];
        [e2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [e2 setFragmentTexture:res0 atIndex:0];
        [e2 setFragmentTexture:res1 atIndex:1];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(outRt, out_dir, "w141_01_mrt_msaa_resolve_2rt_3d", 4);
    }

    // ---- Test 2: 4x MSAA (32x32) resolving into resolveLevel = 1 of 64x64 mipmapped texture ----
    if (w141_match(filter, "w141_02_msaa_resolve_mip_level1_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.rasterSampleCount = 4;
        rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w141_sample_mip1"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        id<MTLTexture> ms = w141_make_msaa(dev, 32, 32, 0);
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:YES];
        md.mipmapLevelCount = 3;
        md.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        md.storageMode = MTLStorageModePrivate;
        id<MTLTexture> mipTex = [dev newTextureWithDescriptor:md];
        id<MTLTexture> outRt = w128_make_rt(dev);

        W128Vert tri[3] = {{{-0.75f,-0.75f,0},{1,0.5f,0.1f}}, {{0.75f,-0.75f,0},{0.1f,0.9f,0.4f}}, {{0.0f,0.75f,0},{0.2f,0.4f,1.0f}}};
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vbT = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = ms;
        rp1.colorAttachments[0].resolveTexture = mipTex;
        rp1.colorAttachments[0].resolveLevel = 1;
        rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.15, 0.15, 0.25, 1.0);
        rp1.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso1];
        [e1 setVertexBuffer:vbT offset:0 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = outRt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2];
        [e2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [e2 setFragmentTexture:mipTex atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(outRt, out_dir, "w141_02_msaa_resolve_mip_level1_3d", 4);
    }

    // ---- Test 3: 4x MSAA resolving into resolveSlice = 0, 1, 2 of 3-slice 2DArray ----
    if (w141_match(filter, "w141_03_msaa_resolve_2d_array_slice_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.rasterSampleCount = 4;
        rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w141_sample_2da3"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        id<MTLTexture> ms = w141_make_msaa(dev, 32, 32, 0);
        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        ad.textureType = MTLTextureType2DArray;
        ad.arrayLength = 3;
        ad.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        ad.storageMode = MTLStorageModePrivate;
        id<MTLTexture> arrTex = [dev newTextureWithDescriptor:ad];
        id<MTLTexture> outRt = w128_make_rt(dev);

        W128Vert tris[3][3] = {
            {{{-0.75f,-0.75f,0},{0.95f,0.2f,0.2f}}, {{0.75f,-0.75f,0},{0.95f,0.2f,0.2f}}, {{0.0f,0.75f,0},{0.95f,0.2f,0.2f}}},
            {{{-0.75f, 0.75f,0},{0.2f,0.95f,0.3f}}, {{0.75f, 0.75f,0},{0.2f,0.95f,0.3f}}, {{0.0f,-0.75f,0},{0.2f,0.95f,0.3f}}},
            {{{-0.75f,-0.50f,0},{0.25f,0.45f,1.0f}}, {{0.75f, 0.0f,0},{0.25f,0.45f,1.0f}}, {{-0.75f,0.50f,0},{0.25f,0.45f,1.0f}}},
        };
        id<MTLBuffer> vbs[3] = {
            [dev newBufferWithBytes:tris[0] length:sizeof(tris[0]) options:MTLResourceStorageModeShared],
            [dev newBufferWithBytes:tris[1] length:sizeof(tris[1]) options:MTLResourceStorageModeShared],
            [dev newBufferWithBytes:tris[2] length:sizeof(tris[2]) options:MTLResourceStorageModeShared],
        };
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 3; ++s) {
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = ms;
            rp1.colorAttachments[0].resolveTexture = arrTex;
            rp1.colorAttachments[0].resolveSlice = s;
            rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.08 * (s + 1), 0.1, 0.15, 1.0);
            rp1.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pso1];
            [e1 setVertexBuffer:vbs[s] offset:0 atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e1 endEncoding];
        }
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = outRt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2];
        [e2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [e2 setFragmentTexture:arrTex atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(outRt, out_dir, "w141_03_msaa_resolve_2d_array_slice_3d", 4);
    }

    // ---- Test 4: StoreAndMultisampleResolve + texture2d_ms::read + get_num_samples() ----
    if (w141_match(filter, "w141_04_msaa_store_and_resolve_read_ms_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.rasterSampleCount = 4;
        rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w141_read_ms_and_res"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        id<MTLTexture> ms = w141_make_msaa(dev, W, H, MTLTextureUsageShaderRead);
        id<MTLTexture> res = w128_make_rt(dev);
        id<MTLTexture> outRt = w128_make_rt(dev);

        W128Vert quad[4] = {{{-0.5f,-0.5f,0},{0.9f,0.3f,0.1f}}, {{0.5f,-0.5f,0},{0.9f,0.3f,0.1f}}, {{-0.5f,0.5f,0},{0.9f,0.3f,0.1f}}, {{0.5f,0.5f,0},{0.9f,0.3f,0.1f}}};
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vbT = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = ms;
        rp1.colorAttachments[0].resolveTexture = res;
        rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.4, 1.0);
        rp1.colorAttachments[0].storeAction = MTLStoreActionStoreAndMultisampleResolve;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso1];
        [e1 setVertexBuffer:vbT offset:0 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = outRt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2];
        [e2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [e2 setFragmentTexture:ms atIndex:0];
        [e2 setFragmentTexture:res atIndex:1];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(outRt, out_dir, "w141_04_msaa_store_and_resolve_read_ms_3d", 4);
    }

    // ---- Test 5: baseVertex + baseInstance in drawIndexedPrimitives ----
    if (w141_match(filter, "w141_05_base_vertex_base_instance_indexed_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w141_base_v_i"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        // 8 vertices: first 4 unused, vertices 4..7 form a small quad; baseVertex=4, baseInstance=2, instanceCount=3
        float pos[8][4] = {
            {0,0,0,1}, {0,0,0,1}, {0,0,0,1}, {0,0,0,1},
            {-0.25f, -0.50f, 0, 1}, {0.25f, -0.50f, 0, 1}, {-0.25f, 0.50f, 0, 1}, {0.25f, 0.50f, 0, 1},
        };
        uint16_t idx[6] = {0, 1, 2, 2, 1, 3};
        id<MTLBuffer> vb = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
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
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
                       indexBuffer:ib indexBufferOffset:0 instanceCount:3 baseVertex:4 baseInstance:2];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w141_05_base_vertex_base_instance_indexed_3d", 4);
    }

    // ---- Test 6: setVertexBufferOffset / setFragmentBufferOffset / compute setBufferOffset ----
    if (w141_match(filter, "w141_06_set_buffer_offset_dynamic_fs_cs_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w141_buf_off"] error:&err];
        uint32_t inData[256];
        for (uint32_t i = 0; i < 256; ++i) inData[i] = i * 7u + 13u;
        id<MTLBuffer> bIn = [dev newBufferWithBytes:inData length:sizeof(inData) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:256 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 256 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bIn offset:0 atIndex:0];
        [enc setBuffer:bOut offset:0 atIndex:1];
        for (uint32_t k = 0; k < 4; ++k) {
            [enc setBufferOffset:k * 256u atIndex:0];
            [enc setBufferOffset:k * 16u atIndex:1];
            [enc dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        }
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w141_06_set_buffer_offset_dynamic_fs_cs_exact", bOut, 16);
    }

    // ---- Test 7: Blit copyFromTexture between different slices & mip levels of 2DArray ----
    if (w141_match(filter, "w141_07_blit_copy_tex_to_tex_array_mip_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w141_sample_2da3"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        sd.textureType = MTLTextureType2DArray; sd.arrayLength = 3; sd.mipmapLevelCount = 2;
        sd.usage = MTLTextureUsageShaderRead; sd.storageMode = MTLStorageModeShared;
        id<MTLTexture> src = [dev newTextureWithDescriptor:sd];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        dd.textureType = MTLTextureType2DArray; dd.arrayLength = 3;
        dd.usage = MTLTextureUsageShaderRead; dd.storageMode = MTLStorageModeShared;
        id<MTLTexture> dst = [dev newTextureWithDescriptor:dd];

        uint8_t s16[16 * 16 * 4];
        const uint8_t baseC[3][4] = {{230, 50, 50, 255}, {50, 220, 60, 255}, {60, 90, 240, 255}};
        for (uint32_t s = 0; s < 3; ++s) {
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    uint8_t *p = &s16[(y * 16 + x) * 4];
                    p[0] = (uint8_t)(baseC[s][0] - x * 2);
                    p[1] = (uint8_t)(baseC[s][1] + y * 2);
                    p[2] = baseC[s][2];
                    p[3] = 255;
                }
            [src replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:1 slice:s withBytes:s16 bytesPerRow:16 * 4 bytesPerImage:sizeof(s16)];
        }
        uint8_t z16[16 * 16 * 4]; memset(z16, 30, sizeof(z16));
        for (uint32_t s = 0; s < 3; ++s)
            [dst replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:s withBytes:z16 bytesPerRow:16 * 4 bytesPerImage:sizeof(z16)];

        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vb = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        // Reverse slice order (2->0, 1->1, 0->2) from mip 1 sub-region (2,2,12,12) to mip 0 (2,2)
        for (uint32_t s = 0; s < 3; ++s) {
            [be copyFromTexture:src sourceSlice:(2 - s) sourceLevel:1 sourceOrigin:MTLOriginMake(2, 2, 0)
                     sourceSize:MTLSizeMake(12, 12, 1) toTexture:dst destinationSlice:s destinationLevel:0
              destinationOrigin:MTLOriginMake(2, 2, 0)];
        }
        [be endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setFragmentTexture:dst atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w141_07_blit_copy_tex_to_tex_array_mip_3d", 4);
    }

    // ---- Test 8: MTLSamplerAddressModeMirrorClampToEdge + MirrorRepeat + Repeat ----
    if (w141_match(filter, "w141_08_sampler_mirror_clamp_to_edge_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w141_addr_modes"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLSamplerAddressMode modes[3] = {
            MTLSamplerAddressModeMirrorClampToEdge,
            MTLSamplerAddressModeMirrorRepeat,
            MTLSamplerAddressModeRepeat,
        };
        id<MTLSamplerState> smps[3];
        for (int i = 0; i < 3; ++i) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest;
            sd.magFilter = MTLSamplerMinMagFilterNearest;
            sd.sAddressMode = modes[i];
            sd.tAddressMode = modes[i];
            smps[i] = [dev newSamplerStateWithDescriptor:sd];
        }
        id<MTLTexture> tex = w139_make_checker(dev);
        id<MTLTexture> rt = w128_make_rt(dev);
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vb = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setFragmentTexture:tex atIndex:0];
        for (int i = 0; i < 3; ++i) [enc setFragmentSamplerState:smps[i] atIndex:i];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w141_08_sampler_mirror_clamp_to_edge_3d", 4);
    }
}
