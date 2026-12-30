// Wave 86 (+100 tests; Compute Buffer Sub-Word Offsets, Packed Structs, Multi-Buffer & Bitcasts)

static id<MTLTexture> make_rt_w86(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w86(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w86(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w86] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w86] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave86_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, [NSString stringWithUTF8String:fn]);
        if (!cps) return;
        id<MTLBuffer> ob = [dev newBufferWithLength:out_u32s * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, out_u32s * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(n_threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg_x, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, name, ob, out_u32s);
    };
    (void)run_comp_u32;
    void (^run_fs)(const char *, const char *) = ^(const char *fn, const char *name) {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", [NSString stringWithUTF8String:fn],
                                                  MTLPixelFormatRGBA8Unorm, nil, nil);
        if (!pso) return;
        id<MTLTexture> rt = make_rt_w86(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w86(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, name, 4);
    };
    (void)run_fs;
    id<MTLSamplerState> (^mk_smp)(MTLSamplerMinMagFilter, MTLSamplerMipFilter, MTLSamplerAddressMode) =
        ^(MTLSamplerMinMagFilter f, MTLSamplerMipFilter mf, MTLSamplerAddressMode am) {
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = f; sd.magFilter = f; sd.mipFilter = mf;
        sd.sAddressMode = am; sd.tAddressMode = am; sd.rAddressMode = am;
        return [dev newSamplerStateWithDescriptor:sd];
    };
    (void)mk_smp;
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 3u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4589_buf_suboff_0_00", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 4u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:4 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4590_buf_suboff_4_01", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 5u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:8 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4591_buf_suboff_8_02", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 6u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:12 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4592_buf_suboff_12_03", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 7u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:16 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4593_buf_suboff_16_04", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 8u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:20 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4594_buf_suboff_20_05", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 9u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:28 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4595_buf_suboff_28_06", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 10u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:36 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4596_buf_suboff_36_07", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 11u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:48 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4597_buf_suboff_48_08", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 12u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:60 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4598_buf_suboff_60_09", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 13u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:64 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4599_buf_suboff_64_10", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 14u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:76 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4600_buf_suboff_76_11", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 15u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:100 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4601_buf_suboff_100_12", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 16u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:128 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4602_buf_suboff_128_13", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 17u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:132 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4603_buf_suboff_132_14", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 18u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:196 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4604_buf_suboff_196_15", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 19u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:252 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4605_buf_suboff_252_16", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 20u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:256 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4606_buf_suboff_256_17", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 21u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:260 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4607_buf_suboff_260_18", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 22u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:516 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4608_buf_suboff_516_19", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 23u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4609_buf_suboff_0_20", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 24u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:4 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4610_buf_suboff_4_21", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 25u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:8 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4611_buf_suboff_8_22", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 26u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:12 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4612_buf_suboff_12_23", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 27u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:16 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4613_buf_suboff_16_24", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 28u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:20 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4614_buf_suboff_20_25", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 29u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:28 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4615_buf_suboff_28_26", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 30u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:36 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4616_buf_suboff_36_27", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 31u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:48 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4617_buf_suboff_48_28", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 32u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:60 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4618_buf_suboff_60_29", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 33u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:64 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4619_buf_suboff_64_30", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 34u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:76 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4620_buf_suboff_76_31", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 35u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:100 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4621_buf_suboff_100_32", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 36u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:128 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4622_buf_suboff_128_33", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 37u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:132 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4623_buf_suboff_132_34", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 38u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:196 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4624_buf_suboff_196_35", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 39u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:252 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4625_buf_suboff_252_36", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 40u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:256 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4626_buf_suboff_256_37", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 41u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:260 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4627_buf_suboff_260_38", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 42u;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_suboff_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:516 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4628_buf_suboff_516_39", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 0), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 0u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4629_buf_packed_00", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 1), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 7u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4630_buf_packed_01", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 2), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 14u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4631_buf_packed_02", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 3), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 21u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4632_buf_packed_03", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 4), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 28u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4633_buf_packed_04", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 5), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 35u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4634_buf_packed_05", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 6), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 42u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4635_buf_packed_06", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 7), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 49u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4636_buf_packed_07", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 8), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 56u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4637_buf_packed_08", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 9), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 63u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4638_buf_packed_09", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 10), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 70u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4639_buf_packed_10", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 11), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 77u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4640_buf_packed_11", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 12), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 84u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4641_buf_packed_12", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 13), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 91u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4642_buf_packed_13", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 14), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 98u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4643_buf_packed_14", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 15), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 105u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4644_buf_packed_15", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 16), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 112u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4645_buf_packed_16", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 17), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 119u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4646_buf_packed_17", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 18), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 126u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4647_buf_packed_18", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 24 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) {
            float fp[3] = {(float)(i + 19), (float)(i * 2), -1.0f};
            uint32_t tag = i * 31u + 133u;
            int16_t sp[2] = {(int16_t)(i * 3 - 50), (int16_t)(40 - i)};
            uint8_t cp[4] = {(uint8_t)(i*5), (uint8_t)(i*7), (uint8_t)(i*11), 255};
            memcpy(p + i*24 + 0, fp, 12); memcpy(p + i*24 + 12, &tag, 4);
            memcpy(p + i*24 + 16, sp, 4); memcpy(p + i*24 + 20, cp, 4);
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_packed_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4648_buf_packed_19", ob, 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 0u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4649_buf_multi6_00", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 19u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4650_buf_multi6_01", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 38u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4651_buf_multi6_02", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 57u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4652_buf_multi6_03", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 76u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4653_buf_multi6_04", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 95u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4654_buf_multi6_05", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 114u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4655_buf_multi6_06", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 133u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4656_buf_multi6_07", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 152u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4657_buf_multi6_08", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 171u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4658_buf_multi6_09", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 190u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4659_buf_multi6_10", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 209u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4660_buf_multi6_11", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 228u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4661_buf_multi6_12", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 247u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4662_buf_multi6_13", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 266u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4663_buf_multi6_14", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 285u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4664_buf_multi6_15", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 304u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4665_buf_multi6_16", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 323u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4666_buf_multi6_17", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 342u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4667_buf_multi6_18", bs[5], 64);
    }
    {
        id<MTLBuffer> bs[6];
        for (int k = 0; k < 6; ++k) {
            bs[k] = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bs[k].contents;
            for (uint32_t i = 0; i < 64; ++i) p[i] = i * (uint32_t)(k * 13 + 7) + 361u;
        }
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_multibuf6_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int k = 0; k < 6; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4668_buf_multi6_19", bs[5], 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (3) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_bitcast_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4669_buf_bitcast_00", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (4) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_zigzag_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4670_buf_zigzag_01", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (5) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_bitcast_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4671_buf_bitcast_02", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (6) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_zigzag_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4672_buf_zigzag_03", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (7) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_bitcast_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4673_buf_bitcast_04", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (8) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_zigzag_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4674_buf_zigzag_05", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (9) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_bitcast_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4675_buf_bitcast_06", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (10) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_zigzag_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4676_buf_zigzag_07", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (11) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_bitcast_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4677_buf_bitcast_08", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (12) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_zigzag_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4678_buf_zigzag_09", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (13) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_bitcast_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4679_buf_bitcast_10", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (14) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_zigzag_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4680_buf_zigzag_11", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (15) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_bitcast_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4681_buf_bitcast_12", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (16) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_zigzag_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4682_buf_zigzag_13", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (17) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_bitcast_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4683_buf_bitcast_14", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (18) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_zigzag_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4684_buf_zigzag_15", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (19) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_bitcast_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4685_buf_bitcast_16", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (20) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_zigzag_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4686_buf_zigzag_17", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (21) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_bitcast_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4687_buf_bitcast_18", ob, 64);
    }
    {
        id<MTLBuffer> ib = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        int32_t *ip = (int32_t *)ib.contents;
        for (int i = 0; i < 64; ++i) ip[i] = (i - 32) * (22) * 137;
        id<MTLComputePipelineState> cps = make_cps_w86(dev, lib, @"cs_zigzag_w86");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4688_buf_zigzag_19", ob, 64);
    }
    }
}
