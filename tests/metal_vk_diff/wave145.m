// Wave 145 (P5 #23): 100% Metal 3.1+ Texture Atomics (atomic_load, atomic_store, atomic_compare_exchange_weak on
// 2D/2DArray/3D uint/sint, custom float-atomic CAS over R32Uint texture) + depth2d_ms::read/get_num_samples (+8 tests)
// 1. texture2d<uint>::atomic_load + atomic_store across 16 texels -> bit-exact u32
// 2. texture2d<uint>::atomic_compare_exchange_weak 32-thread CAS retry loop -> bit-exact u32
// 3. texture2d<uint>::atomic_compare_exchange_weak mismatch updates *expected + returns false -> bit-exact u32
// 4. texture2d<int>::atomic_compare_exchange_weak signed CAS retry loop with negative deltas -> bit-exact u32
// 5. texture2d_array<uint> atomic_load + atomic_store + atomic_compare_exchange_weak across 3 slices -> bit-exact u32
// 6. texture3d<uint> atomic_load + atomic_store + atomic_compare_exchange_weak -> bit-exact u32
// 7. 4x MSAA depth render -> depth2d_ms<float>::read(coord, sample) + get_num_samples() -> u8x4
// 8. Custom float-max CAS loop on R32Uint texture2d via as_type<uint> + atomic_compare_exchange_weak -> bit-exact u32

static int w145_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static void run_wave145_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: texture2d<uint> atomic_load + atomic_store ----
    if (w145_match(filter, "w145_01_tex2d_atomic_load_store_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w145_tex2d_load_store"] error:&err];
        id<MTLTexture> tSrc = w144_make_atomic_2d(dev, MTLPixelFormatR32Uint, 4, 4, 0u);
        id<MTLTexture> tDst = w144_make_atomic_2d(dev, MTLPixelFormatR32Uint, 4, 4, 0u);
        uint32_t init[16];
        for (uint32_t i = 0; i < 16; ++i) init[i] = (i + 1u) * 37u;
        [tSrc replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:init bytesPerRow:16];
        id<MTLBuffer> bOut = [dev newBufferWithLength:16 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 16 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setTexture:tSrc atIndex:0];
        [enc setTexture:tDst atIndex:1];
        [enc setBuffer:bOut offset:0 atIndex:0];
        [enc dispatchThreads:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w145_01_tex2d_atomic_load_store_exact", bOut, 16);
    }

    // ---- Test 2: texture2d<uint> 32-thread atomic_compare_exchange_weak CAS retry loop ----
    if (w145_match(filter, "w145_02_tex2d_atomic_cas_loop_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w145_tex2d_cas_loop"] error:&err];
        id<MTLComputePipelineState> pRead = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_read_2d_u32"] error:&err];
        id<MTLTexture> t = w144_make_atomic_2d(dev, MTLPixelFormatR32Uint, 4, 2, 100u);
        id<MTLBuffer> bOut = [dev newBufferWithLength:8 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 8 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
        [e1 setComputePipelineState:pso];
        [e1 setTexture:t atIndex:0];
        [e1 dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [e1 endEncoding];
        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        [e2 setComputePipelineState:pRead];
        [e2 setTexture:t atIndex:0];
        [e2 setBuffer:bOut offset:0 atIndex:0];
        [e2 dispatchThreads:MTLSizeMake(4, 2, 1) threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w145_02_tex2d_atomic_cas_loop_exact", bOut, 8);
    }

    // ---- Test 3: atomic_compare_exchange_weak mismatch updates *expected + returns false ----
    if (w145_match(filter, "w145_03_tex2d_atomic_cas_fail_updates_exp_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w145_tex2d_cas_semantics"] error:&err];
        id<MTLTexture> t = w144_make_atomic_2d(dev, MTLPixelFormatR32Uint, 2, 2, 777u);
        id<MTLBuffer> bOut = [dev newBufferWithLength:5 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 5 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setTexture:t atIndex:0];
        [enc setBuffer:bOut offset:0 atIndex:0];
        [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w145_03_tex2d_atomic_cas_fail_updates_exp_exact", bOut, 5);
    }

    // ---- Test 4: Signed texture2d<int> CAS retry loop with negative deltas ----
    if (w145_match(filter, "w145_04_tex2d_sint_atomic_cas_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w145_tex2d_sint_cas"] error:&err];
        id<MTLComputePipelineState> pRead = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_read_2d_s32"] error:&err];
        id<MTLTexture> t = w144_make_atomic_2d(dev, MTLPixelFormatR32Sint, 4, 2, 50u);
        id<MTLBuffer> bOut = [dev newBufferWithLength:8 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 8 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
        [e1 setComputePipelineState:pso];
        [e1 setTexture:t atIndex:0];
        [e1 dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [e1 endEncoding];
        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        [e2 setComputePipelineState:pRead];
        [e2 setTexture:t atIndex:0];
        [e2 setBuffer:bOut offset:0 atIndex:0];
        [e2 dispatchThreads:MTLSizeMake(4, 2, 1) threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w145_04_tex2d_sint_atomic_cas_exact", bOut, 8);
    }

    // ---- Test 5: texture2d_array<uint> atomic_load + atomic_store + CAS ----
    if (w145_match(filter, "w145_05_tex2d_array_atomic_load_store_cas_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w145_tex2da_lsc"] error:&err];
        id<MTLComputePipelineState> pRead = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_read_2da_u32"] error:&err];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:4 height:2 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3;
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
        [e1 dispatchThreads:MTLSizeMake(4, 2, 3) threadsPerThreadgroup:MTLSizeMake(4, 2, 3)];
        [e1 endEncoding];
        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        [e2 setComputePipelineState:pRead];
        [e2 setTexture:ta atIndex:0];
        [e2 setBuffer:bOut offset:0 atIndex:0];
        [e2 dispatchThreads:MTLSizeMake(4, 2, 3) threadsPerThreadgroup:MTLSizeMake(4, 2, 3)];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w145_05_tex2d_array_atomic_load_store_cas_exact", bOut, 24);
    }

    // ---- Test 6: texture3d<uint> atomic_load + atomic_store + CAS ----
    if (w145_match(filter, "w145_06_tex3d_atomic_load_store_cas_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w145_tex3d_lsc"] error:&err];
        id<MTLComputePipelineState> pRead = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_read_3d_u32"] error:&err];
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatR32Uint;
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
        [e1 dispatchThreads:MTLSizeMake(4, 4, 4) threadsPerThreadgroup:MTLSizeMake(4, 4, 4)];
        [e1 endEncoding];
        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        [e2 setComputePipelineState:pRead];
        [e2 setTexture:t3 atIndex:0];
        [e2 setBuffer:bOut offset:0 atIndex:0];
        [e2 dispatchThreads:MTLSizeMake(4, 4, 4) threadsPerThreadgroup:MTLSizeMake(4, 4, 4)];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w145_06_tex3d_atomic_load_store_cas_exact", bOut, 64);
    }

    // ---- Test 7: 4x MSAA depth render -> depth2d_ms<float>::read + get_num_samples() ----
    if (w145_match(filter, "w145_07_depth2d_ms_read_and_samples_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = nil;
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.rasterSampleCount = 4;
        rpd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w145_read_depth_ms"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        dd.textureType = MTLTextureType2DMultisample;
        dd.sampleCount = 4;
        dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dms = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> outRt = w128_make_rt(dev);

        W128Vert occ[4] = {{{-0.5f,-0.5f,0.3f},{0,0,0}}, {{0.5f,-0.5f,0.3f},{0,0,0}}, {{-0.5f,0.5f,0.3f},{0,0,0}}, {{0.5f,0.5f,0.3f},{0,0,0}}};
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vbO = [dev newBufferWithBytes:occ length:sizeof(occ) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.depthAttachment.texture = dms;
        rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.clearDepth = 0.9;
        rp1.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso1];
        [e1 setDepthStencilState:dss];
        [e1 setVertexBuffer:vbO offset:0 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = outRt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2];
        [e2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [e2 setFragmentTexture:dms atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(outRt, out_dir, "w145_07_depth2d_ms_read_and_samples_3d", 4);
    }

    // ---- Test 8: Custom float-max CAS loop on R32Uint texture2d ----
    if (w145_match(filter, "w145_08_tex2d_atomic_float_cas_emulation_3d")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w145_tex2d_fmax_cas"] error:&err];
        id<MTLComputePipelineState> pRead = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w144_read_2d_u32"] error:&err];
        id<MTLTexture> t = w144_make_atomic_2d(dev, MTLPixelFormatR32Uint, 4, 2, 0u);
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
        dump_buf_u32(out_dir, "w145_08_tex2d_atomic_float_cas_emulation_3d", bOut, 8);
    }
}
