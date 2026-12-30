// Wave 87 (+100 tests; Compute Physics, Cellular Automata & Ray-Tracing Kernels)

static id<MTLTexture> make_rt_w87(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w87(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w87(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w87] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w87] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave87_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w87(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w87(rt, MTLClearColorMake(0,0,0,1))];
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
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 1u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 1; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4689_sim_gol_s1_00", (1&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 4u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4690_sim_gol_s2_01", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 7u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4691_sim_gol_s3_02", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 10u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4692_sim_gol_s4_03", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 13u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 1; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4693_sim_gol_s1_04", (1&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 16u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4694_sim_gol_s2_05", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 19u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4695_sim_gol_s3_06", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 22u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4696_sim_gol_s4_07", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 25u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 1; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4697_sim_gol_s1_08", (1&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 28u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4698_sim_gol_s2_09", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 31u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4699_sim_gol_s3_10", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 34u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4700_sim_gol_s4_11", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 37u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 1; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4701_sim_gol_s1_12", (1&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 40u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4702_sim_gol_s2_13", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 43u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4703_sim_gol_s3_14", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 46u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4704_sim_gol_s4_15", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 49u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 1; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4705_sim_gol_s1_16", (1&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 52u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4706_sim_gol_s2_17", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 55u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4707_sim_gol_s3_18", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 58u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4708_sim_gol_s4_19", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 61u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 1; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4709_sim_gol_s1_20", (1&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 64u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4710_sim_gol_s2_21", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 67u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4711_sim_gol_s3_22", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 70u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4712_sim_gol_s4_23", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i * 7u + 73u) & 3u) == 0u ? 1u : 0u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_gol_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 1; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4713_sim_gol_s1_24", (1&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(0 % 60) + 1] = 1u;
        uint32_t r = 30u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4714_sim_ca1d_r30_s2_00", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(1 % 60) + 1] = 1u;
        uint32_t r = 90u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4715_sim_ca1d_r90_s3_01", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(2 % 60) + 1] = 1u;
        uint32_t r = 110u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4716_sim_ca1d_r110_s4_02", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(3 % 60) + 1] = 1u;
        uint32_t r = 184u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4717_sim_ca1d_r184_s2_03", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(4 % 60) + 1] = 1u;
        uint32_t r = 73u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4718_sim_ca1d_r73_s3_04", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(5 % 60) + 1] = 1u;
        uint32_t r = 30u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4719_sim_ca1d_r30_s4_05", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(6 % 60) + 1] = 1u;
        uint32_t r = 90u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4720_sim_ca1d_r90_s2_06", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(7 % 60) + 1] = 1u;
        uint32_t r = 110u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4721_sim_ca1d_r110_s3_07", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(8 % 60) + 1] = 1u;
        uint32_t r = 184u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4722_sim_ca1d_r184_s4_08", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(9 % 60) + 1] = 1u;
        uint32_t r = 73u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4723_sim_ca1d_r73_s2_09", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(10 % 60) + 1] = 1u;
        uint32_t r = 30u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4724_sim_ca1d_r30_s3_10", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(11 % 60) + 1] = 1u;
        uint32_t r = 90u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4725_sim_ca1d_r90_s4_11", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(12 % 60) + 1] = 1u;
        uint32_t r = 110u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4726_sim_ca1d_r110_s2_12", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(13 % 60) + 1] = 1u;
        uint32_t r = 184u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4727_sim_ca1d_r184_s3_13", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(14 % 60) + 1] = 1u;
        uint32_t r = 73u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4728_sim_ca1d_r73_s4_14", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(15 % 60) + 1] = 1u;
        uint32_t r = 30u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4729_sim_ca1d_r30_s2_15", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(16 % 60) + 1] = 1u;
        uint32_t r = 90u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4730_sim_ca1d_r90_s3_16", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(17 % 60) + 1] = 1u;
        uint32_t r = 110u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4731_sim_ca1d_r110_s4_17", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(18 % 60) + 1] = 1u;
        uint32_t r = 184u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4732_sim_ca1d_r184_s2_18", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(19 % 60) + 1] = 1u;
        uint32_t r = 73u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4733_sim_ca1d_r73_s3_19", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(20 % 60) + 1] = 1u;
        uint32_t r = 30u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4734_sim_ca1d_r30_s4_20", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(21 % 60) + 1] = 1u;
        uint32_t r = 90u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4735_sim_ca1d_r90_s2_21", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(22 % 60) + 1] = 1u;
        uint32_t r = 110u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4736_sim_ca1d_r110_s3_22", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(23 % 60) + 1] = 1u;
        uint32_t r = 184u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4737_sim_ca1d_r184_s4_23", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); ((uint32_t *)b0.contents)[32] = 1u; ((uint32_t *)b0.contents)[(24 % 60) + 1] = 1u;
        uint32_t r = 73u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ca1d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1]; [ce setBytes:&r length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4738_sim_ca1d_r73_s2_24", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 0u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 1; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4739_sim_heat2d_s1_00", (1&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 10u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4740_sim_heat2d_s2_01", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 20u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4741_sim_heat2d_s3_02", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 30u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4742_sim_heat2d_s4_03", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 40u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 1; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4743_sim_heat2d_s1_04", (1&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 50u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4744_sim_heat2d_s2_05", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 60u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4745_sim_heat2d_s3_06", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 70u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4746_sim_heat2d_s4_07", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 80u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 1; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4747_sim_heat2d_s1_08", (1&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 90u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4748_sim_heat2d_s2_09", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 100u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4749_sim_heat2d_s3_10", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 110u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4750_sim_heat2d_s4_11", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 120u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 1; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4751_sim_heat2d_s1_12", (1&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 130u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4752_sim_heat2d_s2_13", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 140u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4753_sim_heat2d_s3_14", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 150u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4754_sim_heat2d_s4_15", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 160u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 1; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4755_sim_heat2d_s1_16", (1&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 170u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4756_sim_heat2d_s2_17", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 180u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4757_sim_heat2d_s3_18", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 190u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4758_sim_heat2d_s4_19", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 200u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 1; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4759_sim_heat2d_s1_20", (1&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 210u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 2; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4760_sim_heat2d_s2_21", (2&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 220u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 3; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4761_sim_heat2d_s3_22", (3&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 230u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 4; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4762_sim_heat2d_s4_23", (4&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i = 0; i < 64; ++i) p[i] = ((i == 27u || i == 36u) ? 4096u : (i * 16u + 240u));
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_heat2d_step_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 1; ++s) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:(s&1)?b1:b0 offset:0 atIndex:0]; [ce setBuffer:(s&1)?b0:b1 offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [ce endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4763_sim_heat2d_s1_24", (1&1)?b1:b0, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 1u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_nbody16_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4764_sim_nbody16_00", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 2u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ray_aabb_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4765_sim_ray_aabb_01", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 3u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_nbody16_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4766_sim_nbody16_02", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 4u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ray_aabb_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4767_sim_ray_aabb_03", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 5u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_nbody16_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4768_sim_nbody16_04", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 6u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ray_aabb_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4769_sim_ray_aabb_05", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 7u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_nbody16_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4770_sim_nbody16_06", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 8u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ray_aabb_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4771_sim_ray_aabb_07", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 9u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_nbody16_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4772_sim_nbody16_08", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 10u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ray_aabb_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4773_sim_ray_aabb_09", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 11u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_nbody16_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4774_sim_nbody16_10", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 12u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ray_aabb_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4775_sim_ray_aabb_11", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 13u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_nbody16_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4776_sim_nbody16_12", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 14u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ray_aabb_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4777_sim_ray_aabb_13", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 15u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_nbody16_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4778_sim_nbody16_14", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 16u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ray_aabb_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4779_sim_ray_aabb_15", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 17u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_nbody16_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4780_sim_nbody16_16", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 18u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ray_aabb_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4781_sim_ray_aabb_17", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 19u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_nbody16_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4782_sim_nbody16_18", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 20u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ray_aabb_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4783_sim_ray_aabb_19", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 21u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_nbody16_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4784_sim_nbody16_20", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 22u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ray_aabb_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4785_sim_ray_aabb_21", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 23u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_nbody16_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4786_sim_nbody16_22", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 24u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_ray_aabb_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4787_sim_ray_aabb_23", ob, 64);
    }
    {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        uint32_t seed = 25u;
        id<MTLComputePipelineState> cps = make_cps_w87(dev, lib, @"cs_nbody16_w87");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4788_sim_nbody16_24", ob, 64);
    }
    }
}
