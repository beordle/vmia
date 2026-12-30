// Wave 83 (+100 tests; Blit Operations, Mipmap Pyramids, Buffer Copies & Multi-Encoder Pipelines)

static id<MTLTexture> make_rt_w83(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w83(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w83(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w83] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w83] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave83_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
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
        uint32_t idx = 0u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 1u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b range:NSMakeRange(16, 128) value:(uint8_t)(0x33 + (idx & 15))];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4289_blit_fill_buf_00", b, 64);
    }
    {
        uint32_t idx = 1u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 2u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:256];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4290_blit_copy_buf_aligned_01", b, 64);
    }
    {
        uint32_t idx = 2u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 3u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:a sourceOffset:12 toBuffer:b destinationOffset:20 size:192];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4291_blit_copy_buf_unaligned_02", b, 64);
    }
    {
        uint32_t idx = 3u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 4u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:b sourceOffset:0 toBuffer:b destinationOffset:32 size:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4292_blit_copy_buf_overlap_fwd_03", b, 64);
    }
    {
        uint32_t idx = 4u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 5u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:b sourceOffset:32 toBuffer:b destinationOffset:0 size:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4293_blit_copy_buf_overlap_bwd_04", b, 64);
    }
    {
        uint32_t idx = 5u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 6u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b range:NSMakeRange(16, 128) value:(uint8_t)(0x33 + (idx & 15))];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4294_blit_fill_buf_05", b, 64);
    }
    {
        uint32_t idx = 6u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 7u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:256];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4295_blit_copy_buf_aligned_06", b, 64);
    }
    {
        uint32_t idx = 7u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 8u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:a sourceOffset:12 toBuffer:b destinationOffset:20 size:192];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4296_blit_copy_buf_unaligned_07", b, 64);
    }
    {
        uint32_t idx = 8u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 9u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:b sourceOffset:0 toBuffer:b destinationOffset:32 size:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4297_blit_copy_buf_overlap_fwd_08", b, 64);
    }
    {
        uint32_t idx = 9u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 10u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:b sourceOffset:32 toBuffer:b destinationOffset:0 size:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4298_blit_copy_buf_overlap_bwd_09", b, 64);
    }
    {
        uint32_t idx = 10u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 11u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b range:NSMakeRange(16, 128) value:(uint8_t)(0x33 + (idx & 15))];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4299_blit_fill_buf_10", b, 64);
    }
    {
        uint32_t idx = 11u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 12u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:256];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4300_blit_copy_buf_aligned_11", b, 64);
    }
    {
        uint32_t idx = 12u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 13u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:a sourceOffset:12 toBuffer:b destinationOffset:20 size:192];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4301_blit_copy_buf_unaligned_12", b, 64);
    }
    {
        uint32_t idx = 13u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 14u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:b sourceOffset:0 toBuffer:b destinationOffset:32 size:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4302_blit_copy_buf_overlap_fwd_13", b, 64);
    }
    {
        uint32_t idx = 14u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 15u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:b sourceOffset:32 toBuffer:b destinationOffset:0 size:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4303_blit_copy_buf_overlap_bwd_14", b, 64);
    }
    {
        uint32_t idx = 15u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 16u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b range:NSMakeRange(16, 128) value:(uint8_t)(0x33 + (idx & 15))];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4304_blit_fill_buf_15", b, 64);
    }
    {
        uint32_t idx = 16u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 17u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:256];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4305_blit_copy_buf_aligned_16", b, 64);
    }
    {
        uint32_t idx = 17u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 18u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:a sourceOffset:12 toBuffer:b destinationOffset:20 size:192];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4306_blit_copy_buf_unaligned_17", b, 64);
    }
    {
        uint32_t idx = 18u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 19u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:b sourceOffset:0 toBuffer:b destinationOffset:32 size:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4307_blit_copy_buf_overlap_fwd_18", b, 64);
    }
    {
        uint32_t idx = 19u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 20u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:b sourceOffset:32 toBuffer:b destinationOffset:0 size:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4308_blit_copy_buf_overlap_bwd_19", b, 64);
    }
    {
        uint32_t idx = 20u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 21u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b range:NSMakeRange(16, 128) value:(uint8_t)(0x33 + (idx & 15))];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4309_blit_fill_buf_20", b, 64);
    }
    {
        uint32_t idx = 21u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 22u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:256];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4310_blit_copy_buf_aligned_21", b, 64);
    }
    {
        uint32_t idx = 22u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 23u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:a sourceOffset:12 toBuffer:b destinationOffset:20 size:192];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4311_blit_copy_buf_unaligned_22", b, 64);
    }
    {
        uint32_t idx = 23u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 24u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:b sourceOffset:0 toBuffer:b destinationOffset:32 size:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4312_blit_copy_buf_overlap_fwd_23", b, 64);
    }
    {
        uint32_t idx = 24u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 25u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:b sourceOffset:32 toBuffer:b destinationOffset:0 size:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4313_blit_copy_buf_overlap_bwd_24", b, 64);
    }
    {
        uint32_t idx = 25u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 26u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b range:NSMakeRange(16, 128) value:(uint8_t)(0x33 + (idx & 15))];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4314_blit_fill_buf_25", b, 64);
    }
    {
        uint32_t idx = 26u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 27u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:256];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4315_blit_copy_buf_aligned_26", b, 64);
    }
    {
        uint32_t idx = 27u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 28u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:a sourceOffset:12 toBuffer:b destinationOffset:20 size:192];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4316_blit_copy_buf_unaligned_27", b, 64);
    }
    {
        uint32_t idx = 28u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 29u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:b sourceOffset:0 toBuffer:b destinationOffset:32 size:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4317_blit_copy_buf_overlap_fwd_28", b, 64);
    }
    {
        uint32_t idx = 29u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 30u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:b sourceOffset:32 toBuffer:b destinationOffset:0 size:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4318_blit_copy_buf_overlap_bwd_29", b, 64);
    }
    {
        uint32_t idx = 30u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 31u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b range:NSMakeRange(16, 128) value:(uint8_t)(0x33 + (idx & 15))];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4319_blit_fill_buf_30", b, 64);
    }
    {
        uint32_t idx = 31u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 32u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:256];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4320_blit_copy_buf_aligned_31", b, 64);
    }
    {
        uint32_t idx = 32u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 33u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:a sourceOffset:12 toBuffer:b destinationOffset:20 size:192];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4321_blit_copy_buf_unaligned_32", b, 64);
    }
    {
        uint32_t idx = 33u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 34u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:b sourceOffset:0 toBuffer:b destinationOffset:32 size:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4322_blit_copy_buf_overlap_fwd_33", b, 64);
    }
    {
        uint32_t idx = 34u; (void)idx;
        id<MTLBuffer> a = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *pa = (uint32_t *)a.contents, *pb = (uint32_t *)b.contents;
        for (uint32_t i = 0; i < 64; ++i) { pa[i] = i * 0x01020304u + 35u; pb[i] = 0x10000000u + i * 17u; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:b sourceOffset:32 toBuffer:b destinationOffset:0 size:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "4323_blit_copy_buf_overlap_bwd_34", b, 64);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i = 0; i < 64*64; ++i) { p[i*4]=(i*3+0)&255; p[i*4+1]=(i*5)&255; p[i*4+2]=120; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:16384 sourceSize:MTLSizeMake(64, 64, 1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4324_blit_b2t_00", 4);
    }
    {
        id<MTLTexture> st = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*7+5)&255; px[i*4+1]=200-(i&127); px[i*4+2]=90; px[i*4+3]=255; }
        [st replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:st sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4325_blit_t2t_01", 4);
    }
    {
        id<MTLTexture> t = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*11+6)&255; px[i*4+1]=(i>>2)&255; px[i*4+2]=210; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,16,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(t, out_dir, "4326_blit_self_t2t_02", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, 4, 1);
        uint8_t px[64*64*4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            int o = (y*32+x)*4; px[o]=(x*8+15)&255; px[o+1]=(y*8)&255; px[o+2]=((x^y)*8)&255; px[o+3]=255;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be generateMipmapsForTexture:t]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4327_blit_genmip_lv1_03", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i = 0; i < 64*64; ++i) { p[i*4]=(i*3+36)&255; p[i*4+1]=(i*5)&255; p[i*4+2]=120; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:16384 sourceSize:MTLSizeMake(64, 64, 1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4328_blit_b2t_04", 4);
    }
    {
        id<MTLTexture> st = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*7+25)&255; px[i*4+1]=200-(i&127); px[i*4+2]=90; px[i*4+3]=255; }
        [st replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:st sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4329_blit_t2t_05", 4);
    }
    {
        id<MTLTexture> t = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*11+18)&255; px[i*4+1]=(i>>2)&255; px[i*4+2]=210; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,16,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(t, out_dir, "4330_blit_self_t2t_06", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, 4, 1);
        uint8_t px[64*64*4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            int o = (y*32+x)*4; px[o]=(x*8+35)&255; px[o+1]=(y*8)&255; px[o+2]=((x^y)*8)&255; px[o+3]=255;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {2.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be generateMipmapsForTexture:t]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4331_blit_genmip_lv2_07", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i = 0; i < 64*64; ++i) { p[i*4]=(i*3+72)&255; p[i*4+1]=(i*5)&255; p[i*4+2]=120; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:16384 sourceSize:MTLSizeMake(64, 64, 1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4332_blit_b2t_08", 4);
    }
    {
        id<MTLTexture> st = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*7+45)&255; px[i*4+1]=200-(i&127); px[i*4+2]=90; px[i*4+3]=255; }
        [st replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:st sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4333_blit_t2t_09", 4);
    }
    {
        id<MTLTexture> t = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*11+30)&255; px[i*4+1]=(i>>2)&255; px[i*4+2]=210; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,16,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(t, out_dir, "4334_blit_self_t2t_10", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, 4, 1);
        uint8_t px[64*64*4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            int o = (y*32+x)*4; px[o]=(x*8+55)&255; px[o+1]=(y*8)&255; px[o+2]=((x^y)*8)&255; px[o+3]=255;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {3.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be generateMipmapsForTexture:t]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4335_blit_genmip_lv3_11", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i = 0; i < 64*64; ++i) { p[i*4]=(i*3+108)&255; p[i*4+1]=(i*5)&255; p[i*4+2]=120; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:16384 sourceSize:MTLSizeMake(64, 64, 1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4336_blit_b2t_12", 4);
    }
    {
        id<MTLTexture> st = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*7+65)&255; px[i*4+1]=200-(i&127); px[i*4+2]=90; px[i*4+3]=255; }
        [st replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:st sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4337_blit_t2t_13", 4);
    }
    {
        id<MTLTexture> t = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*11+42)&255; px[i*4+1]=(i>>2)&255; px[i*4+2]=210; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,16,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(t, out_dir, "4338_blit_self_t2t_14", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, 4, 1);
        uint8_t px[64*64*4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            int o = (y*32+x)*4; px[o]=(x*8+75)&255; px[o+1]=(y*8)&255; px[o+2]=((x^y)*8)&255; px[o+3]=255;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be generateMipmapsForTexture:t]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4339_blit_genmip_lv1_15", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i = 0; i < 64*64; ++i) { p[i*4]=(i*3+144)&255; p[i*4+1]=(i*5)&255; p[i*4+2]=120; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:16384 sourceSize:MTLSizeMake(64, 64, 1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4340_blit_b2t_16", 4);
    }
    {
        id<MTLTexture> st = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*7+85)&255; px[i*4+1]=200-(i&127); px[i*4+2]=90; px[i*4+3]=255; }
        [st replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:st sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4341_blit_t2t_17", 4);
    }
    {
        id<MTLTexture> t = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*11+54)&255; px[i*4+1]=(i>>2)&255; px[i*4+2]=210; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,16,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(t, out_dir, "4342_blit_self_t2t_18", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, 4, 1);
        uint8_t px[64*64*4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            int o = (y*32+x)*4; px[o]=(x*8+95)&255; px[o+1]=(y*8)&255; px[o+2]=((x^y)*8)&255; px[o+3]=255;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {2.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be generateMipmapsForTexture:t]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4343_blit_genmip_lv2_19", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i = 0; i < 64*64; ++i) { p[i*4]=(i*3+180)&255; p[i*4+1]=(i*5)&255; p[i*4+2]=120; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:16384 sourceSize:MTLSizeMake(64, 64, 1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4344_blit_b2t_20", 4);
    }
    {
        id<MTLTexture> st = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*7+105)&255; px[i*4+1]=200-(i&127); px[i*4+2]=90; px[i*4+3]=255; }
        [st replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:st sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4345_blit_t2t_21", 4);
    }
    {
        id<MTLTexture> t = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*11+66)&255; px[i*4+1]=(i>>2)&255; px[i*4+2]=210; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,16,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(t, out_dir, "4346_blit_self_t2t_22", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, 4, 1);
        uint8_t px[64*64*4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            int o = (y*32+x)*4; px[o]=(x*8+115)&255; px[o+1]=(y*8)&255; px[o+2]=((x^y)*8)&255; px[o+3]=255;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {3.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be generateMipmapsForTexture:t]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4347_blit_genmip_lv3_23", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i = 0; i < 64*64; ++i) { p[i*4]=(i*3+216)&255; p[i*4+1]=(i*5)&255; p[i*4+2]=120; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:16384 sourceSize:MTLSizeMake(64, 64, 1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4348_blit_b2t_24", 4);
    }
    {
        id<MTLTexture> st = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*7+125)&255; px[i*4+1]=200-(i&127); px[i*4+2]=90; px[i*4+3]=255; }
        [st replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:st sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4349_blit_t2t_25", 4);
    }
    {
        id<MTLTexture> t = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*11+78)&255; px[i*4+1]=(i>>2)&255; px[i*4+2]=210; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,16,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(t, out_dir, "4350_blit_self_t2t_26", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, 4, 1);
        uint8_t px[64*64*4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            int o = (y*32+x)*4; px[o]=(x*8+135)&255; px[o+1]=(y*8)&255; px[o+2]=((x^y)*8)&255; px[o+3]=255;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be generateMipmapsForTexture:t]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4351_blit_genmip_lv1_27", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i = 0; i < 64*64; ++i) { p[i*4]=(i*3+252)&255; p[i*4+1]=(i*5)&255; p[i*4+2]=120; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:16384 sourceSize:MTLSizeMake(64, 64, 1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4352_blit_b2t_28", 4);
    }
    {
        id<MTLTexture> st = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*7+145)&255; px[i*4+1]=200-(i&127); px[i*4+2]=90; px[i*4+3]=255; }
        [st replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:st sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4353_blit_t2t_29", 4);
    }
    {
        id<MTLTexture> t = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*11+90)&255; px[i*4+1]=(i>>2)&255; px[i*4+2]=210; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,16,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(t, out_dir, "4354_blit_self_t2t_30", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, 4, 1);
        uint8_t px[64*64*4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            int o = (y*32+x)*4; px[o]=(x*8+155)&255; px[o+1]=(y*8)&255; px[o+2]=((x^y)*8)&255; px[o+3]=255;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {2.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be generateMipmapsForTexture:t]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4355_blit_genmip_lv2_31", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i = 0; i < 64*64; ++i) { p[i*4]=(i*3+288)&255; p[i*4+1]=(i*5)&255; p[i*4+2]=120; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:16384 sourceSize:MTLSizeMake(64, 64, 1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4356_blit_b2t_32", 4);
    }
    {
        id<MTLTexture> st = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> dt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*7+165)&255; px[i*4+1]=200-(i&127); px[i*4+2]=90; px[i*4+3]=255; }
        [st replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:st sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "4357_blit_t2t_33", 4);
    }
    {
        id<MTLTexture> t = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t px[64*64*4];
        for (int i = 0; i < 64*64; ++i) { px[i*4]=(i*11+102)&255; px[i*4+1]=(i>>2)&255; px[i*4+2]=210; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,16,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(t, out_dir, "4358_blit_self_t2t_34", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {2u, 0u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4359_blit_multi_enc_00", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {3u, 3u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4360_blit_multi_enc_01", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {4u, 6u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4361_blit_multi_enc_02", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {5u, 9u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4362_blit_multi_enc_03", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {6u, 12u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4363_blit_multi_enc_04", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {7u, 15u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4364_blit_multi_enc_05", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {8u, 18u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4365_blit_multi_enc_06", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {9u, 21u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4366_blit_multi_enc_07", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {10u, 24u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4367_blit_multi_enc_08", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {11u, 27u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4368_blit_multi_enc_09", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {12u, 30u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4369_blit_multi_enc_10", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {13u, 33u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4370_blit_multi_enc_11", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {14u, 36u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4371_blit_multi_enc_12", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {15u, 39u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4372_blit_multi_enc_13", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {16u, 42u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4373_blit_multi_enc_14", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {17u, 45u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4374_blit_multi_enc_15", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {18u, 48u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4375_blit_multi_enc_16", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {19u, 51u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4376_blit_multi_enc_17", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {20u, 54u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4377_blit_multi_enc_18", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {21u, 57u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4378_blit_multi_enc_19", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {22u, 60u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4379_blit_multi_enc_20", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {23u, 63u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4380_blit_multi_enc_21", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {24u, 66u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4381_blit_multi_enc_22", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {25u, 69u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4382_blit_multi_enc_23", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {26u, 72u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4383_blit_multi_enc_24", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {27u, 75u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4384_blit_multi_enc_25", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {28u, 78u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4385_blit_multi_enc_26", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {29u, 81u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4386_blit_multi_enc_27", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {30u, 84u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4387_blit_multi_enc_28", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w83(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLBuffer> rb = [dev newBufferWithLength:64*64*4 options:MTLResourceStorageModeShared];
        uint32_t params[4] = {31u, 87u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w83(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setBytes:params length:16 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w83(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4388_blit_multi_enc_29", 4);
    }
    }
}
