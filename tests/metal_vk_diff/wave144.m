// Wave 144 (P5 #22): Metal 3.1+ Texture Atomics (OpImageTexelPointer + OpAtomic* on 2D/2DArray/3D uint/sint + Fragment) (+8 tests)
// 1. texture2d<uint, access::read_write>::atomic_fetch_add + atomic_fetch_sub (64 threads) -> bit-exact u32
// 2. texture2d<uint, access::read_write>::atomic_fetch_min + atomic_fetch_max (64 threads) -> bit-exact u32
// 3. texture2d<int, access::read_write>::atomic_fetch_min + atomic_fetch_max (signed negative values) -> bit-exact u32
// 4. texture2d<uint, access::read_write>::atomic_fetch_or / and / xor / exchange -> bit-exact u32
// 5. texture2d_array<uint, access::read_write>::atomic_fetch_add across 3 slices -> bit-exact u32
// 6. texture3d<uint, access::read_write>::atomic_fetch_add + atomic_fetch_max (4x4x4) -> bit-exact u32
// 7. Fragment shader texture2d<uint, access::read_write>::atomic_fetch_add overdraw heatmap -> bit-exact u8x4
// 8. Single-thread return-old-value verification for add / or / xor / exchange -> bit-exact u32

static int w144_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static id<MTLTexture> w144_make_atomic_2d(id<MTLDevice> dev, MTLPixelFormat fmt, uint32_t w, uint32_t h, uint32_t fill) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | (MTLTextureUsage)0x20 /* ShaderAtomic */;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [dev newTextureWithDescriptor:td];
    uint32_t *buf = (uint32_t *)malloc((size_t)w * h * 4);
    for (uint32_t i = 0; i < w * h; ++i) buf[i] = fill;
    [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:buf bytesPerRow:w * 4];
    free(buf);
    return t;
}

static void run_wave144_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: texture2d<uint> atomic_fetch_add + atomic_fetch_sub ----
    if (w144_match(filter, "w144_01_tex2d_atomic_add_sub_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_tex2d_add_sub"] error:&err];
        id<MTLComputePipelineState> pRead = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_read_2d_u32"] error:&err];
        id<MTLTexture> t = w144_make_atomic_2d(dev, MTLPixelFormatR32Uint, 4, 2, 10000u);
        id<MTLBuffer> bOut = [dev newBufferWithLength:8 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 8 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
        [e1 setComputePipelineState:pso];
        [e1 setTexture:t atIndex:0];
        [e1 dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [e1 endEncoding];
        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        [e2 setComputePipelineState:pRead];
        [e2 setTexture:t atIndex:0];
        [e2 setBuffer:bOut offset:0 atIndex:0];
        [e2 dispatchThreads:MTLSizeMake(4, 2, 1) threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w144_01_tex2d_atomic_add_sub_exact", bOut, 8);
    }

    // ---- Test 2: texture2d<uint> atomic_fetch_min + atomic_fetch_max ----
    if (w144_match(filter, "w144_02_tex2d_atomic_min_max_uint_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_tex2d_minmax_u"] error:&err];
        id<MTLComputePipelineState> pRead = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_read_2d_u32"] error:&err];
        id<MTLTexture> t = w144_make_atomic_2d(dev, MTLPixelFormatR32Uint, 4, 2, 500u);
        id<MTLBuffer> bOut = [dev newBufferWithLength:8 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 8 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
        [e1 setComputePipelineState:pso];
        [e1 setTexture:t atIndex:0];
        [e1 dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [e1 endEncoding];
        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        [e2 setComputePipelineState:pRead];
        [e2 setTexture:t atIndex:0];
        [e2 setBuffer:bOut offset:0 atIndex:0];
        [e2 dispatchThreads:MTLSizeMake(4, 2, 1) threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w144_02_tex2d_atomic_min_max_uint_exact", bOut, 8);
    }

    // ---- Test 3: texture2d<int> signed atomic_fetch_min + atomic_fetch_max ----
    if (w144_match(filter, "w144_03_tex2d_atomic_min_max_sint_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_tex2d_minmax_s"] error:&err];
        id<MTLComputePipelineState> pRead = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_read_2d_s32"] error:&err];
        id<MTLTexture> t = w144_make_atomic_2d(dev, MTLPixelFormatR32Sint, 4, 2, 0u);
        id<MTLBuffer> bOut = [dev newBufferWithLength:8 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 8 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
        [e1 setComputePipelineState:pso];
        [e1 setTexture:t atIndex:0];
        [e1 dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [e1 endEncoding];
        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        [e2 setComputePipelineState:pRead];
        [e2 setTexture:t atIndex:0];
        [e2 setBuffer:bOut offset:0 atIndex:0];
        [e2 dispatchThreads:MTLSizeMake(4, 2, 1) threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w144_03_tex2d_atomic_min_max_sint_exact", bOut, 8);
    }

    // ---- Test 4: texture2d<uint> atomic_fetch_or / and / xor / exchange ----
    if (w144_match(filter, "w144_04_tex2d_atomic_bitwise_exchange_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_tex2d_bitwise"] error:&err];
        id<MTLComputePipelineState> pRead = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_read_2d_u32"] error:&err];
        id<MTLTexture> t = w144_make_atomic_2d(dev, MTLPixelFormatR32Uint, 4, 2, 0u);
        uint32_t init[8] = {0u, 0xFFFFFFFFu, 0xAAAAAAAAu, 0x12345678u, 0u, 0xFFFFu, 0x5555u, 0x99u};
        [t replaceRegion:MTLRegionMake2D(0, 0, 4, 2) mipmapLevel:0 withBytes:init bytesPerRow:4 * 4];
        id<MTLBuffer> bOut = [dev newBufferWithLength:8 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 8 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
        [e1 setComputePipelineState:pso];
        [e1 setTexture:t atIndex:0];
        [e1 dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [e1 endEncoding];
        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        [e2 setComputePipelineState:pRead];
        [e2 setTexture:t atIndex:0];
        [e2 setBuffer:bOut offset:0 atIndex:0];
        [e2 dispatchThreads:MTLSizeMake(4, 2, 1) threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w144_04_tex2d_atomic_bitwise_exchange_exact", bOut, 8);
    }

    // ---- Test 5: texture2d_array<uint> atomic_fetch_add across 3 slices ----
    if (w144_match(filter, "w144_05_tex2d_array_atomic_add_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_tex2da_add"] error:&err];
        id<MTLComputePipelineState> pRead = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_read_2da_u32"] error:&err];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:4 height:2 mipmapped:NO];
        td.textureType = MTLTextureType2DArray;
        td.arrayLength = 3;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | (MTLTextureUsage)0x20;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint32_t z[8] = {0};
        for (uint32_t s = 0; s < 3; ++s)
            [ta replaceRegion:MTLRegionMake2D(0, 0, 4, 2) mipmapLevel:0 slice:s withBytes:z bytesPerRow:16 bytesPerImage:32];
        id<MTLBuffer> bOut = [dev newBufferWithLength:24 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 24 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
        [e1 setComputePipelineState:pso];
        [e1 setTexture:ta atIndex:0];
        [e1 dispatchThreads:MTLSizeMake(24, 3, 1) threadsPerThreadgroup:MTLSizeMake(8, 3, 1)];
        [e1 endEncoding];
        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        [e2 setComputePipelineState:pRead];
        [e2 setTexture:ta atIndex:0];
        [e2 setBuffer:bOut offset:0 atIndex:0];
        [e2 dispatchThreads:MTLSizeMake(4, 2, 3) threadsPerThreadgroup:MTLSizeMake(4, 2, 3)];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w144_05_tex2d_array_atomic_add_exact", bOut, 24);
    }

    // ---- Test 6: texture3d<uint> atomic_fetch_add + atomic_fetch_max (4x4x4) ----
    if (w144_match(filter, "w144_06_tex3d_atomic_add_max_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_tex3d_add_max"] error:&err];
        id<MTLComputePipelineState> pRead = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_read_3d_u32"] error:&err];
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D;
        td.pixelFormat = MTLPixelFormatR32Uint;
        td.width = 4; td.height = 4; td.depth = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | (MTLTextureUsage)0x20;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        uint32_t z[64] = {0};
        [t3 replaceRegion:MTLRegionMake3D(0, 0, 0, 4, 4, 4) mipmapLevel:0 slice:0 withBytes:z bytesPerRow:16 bytesPerImage:64];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 64 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
        [e1 setComputePipelineState:pso];
        [e1 setTexture:t3 atIndex:0];
        [e1 dispatchThreads:MTLSizeMake(64, 2, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [e1 endEncoding];
        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        [e2 setComputePipelineState:pRead];
        [e2 setTexture:t3 atIndex:0];
        [e2 setBuffer:bOut offset:0 atIndex:0];
        [e2 dispatchThreads:MTLSizeMake(4, 4, 4) threadsPerThreadgroup:MTLSizeMake(4, 4, 4)];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w144_06_tex3d_atomic_add_max_exact", bOut, 64);
    }

    // ---- Test 7: Fragment shader texture2d<uint> atomic_fetch_add overdraw heatmap ----
    if (w144_match(filter, "w144_07_frag_tex2d_atomic_histogram_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = [lib newFunctionWithName:@"fs_w144_overdraw_cnt"];
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd1.colorAttachments[0].blendingEnabled = YES;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w144_heatmap_vis"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        id<MTLTexture> cntTex = w144_make_atomic_2d(dev, MTLPixelFormatR32Uint, W, H, 0u);
        id<MTLTexture> dummyRt = w128_make_rt(dev);
        id<MTLTexture> outRt = w128_make_rt(dev);

        W128Vert qs[3][4] = {
            {{{-0.75f,-0.75f,0},{1,0,0}}, {{0.25f,-0.75f,0},{1,0,0}}, {{-0.75f,0.25f,0},{1,0,0}}, {{0.25f,0.25f,0},{1,0,0}}},
            {{{-0.25f,-0.75f,0},{0,1,0}}, {{0.75f,-0.75f,0},{0,1,0}}, {{-0.25f,0.25f,0},{0,1,0}}, {{0.75f,0.25f,0},{0,1,0}}},
            {{{-0.50f,-0.25f,0},{0,0,1}}, {{0.50f,-0.25f,0},{0,0,1}}, {{-0.50f,0.75f,0},{0,0,1}}, {{0.50f,0.75f,0},{0,0,1}}},
        };
        id<MTLBuffer> vbs[3] = {
            [dev newBufferWithBytes:qs[0] length:sizeof(qs[0]) options:MTLResourceStorageModeShared],
            [dev newBufferWithBytes:qs[1] length:sizeof(qs[1]) options:MTLResourceStorageModeShared],
            [dev newBufferWithBytes:qs[2] length:sizeof(qs[2]) options:MTLResourceStorageModeShared],
        };
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = dummyRt;
        rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso1];
        [e1 setFragmentTexture:cntTex atIndex:0];
        for (int i = 0; i < 3; ++i) {
            [e1 setVertexBuffer:vbs[i] offset:0 atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        }
        [e1 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];

        id<MTLCommandBuffer> cb2 = [queue commandBuffer];
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = outRt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb2 renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2];
        [e2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [e2 setFragmentTexture:cntTex atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e2 endEncoding];
        [cb2 commit];
        [cb2 waitUntilCompleted];
        dump_tex_rgba8(outRt, out_dir, "w144_07_frag_tex2d_atomic_histogram_3d", 4);
    }

    // ---- Test 8: Single-thread return-old-value verification ----
    if (w144_match(filter, "w144_08_tex2d_atomic_return_old_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_tex2d_ret_old"] error:&err];
        id<MTLTexture> t = w144_make_atomic_2d(dev, MTLPixelFormatR32Uint, 2, 2, 100u);
        id<MTLBuffer> bOut = [dev newBufferWithLength:6 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 6 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
        [e1 setComputePipelineState:pso];
        [e1 setTexture:t atIndex:0];
        [e1 setBuffer:bOut offset:0 atIndex:0];
        [e1 dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [e1 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w144_08_tex2d_atomic_return_old_exact", bOut, 6);
    }
}
