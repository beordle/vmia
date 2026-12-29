// Wave 74 (+100 tests; Waves 65..74 = +1,000 -> 3,500 TOTAL)

static id<MTLTexture> make_rt_w74(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w74(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w74(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w74] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w74] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave74_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, name, 4);
    };
    (void)run_fs;
    id<MTLSamplerState> (^mk_smp)(MTLSamplerMinMagFilter, MTLSamplerMipFilter, MTLSamplerAddressMode) =
        ^(MTLSamplerMinMagFilter flt, MTLSamplerMipFilter mip, MTLSamplerAddressMode addr) {
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = flt; sd.magFilter = flt; sd.mipFilter = mip;
        sd.sAddressMode = addr; sd.tAddressMode = addr; sd.rAddressMode = addr;
        return [dev newSamplerStateWithDescriptor:sd];
    };
    (void)mk_smp;


    // 3389: blit_buf_fill_copy_00
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 3u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(0, 16) value:0x11];
        [be copyFromBuffer:b0 sourceOffset:0 toBuffer:b1 destinationOffset:12 size:32];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3389_blit_buf_fill_copy_00", b1, 48);
    }
    // 3390: blit_buf_fill_copy_01
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 4u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(4, 16) value:0x1c];
        [be copyFromBuffer:b0 sourceOffset:4 toBuffer:b1 destinationOffset:16 size:48];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3390_blit_buf_fill_copy_01", b1, 48);
    }
    // 3391: blit_buf_fill_copy_02
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 5u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(8, 16) value:0x27];
        [be copyFromBuffer:b0 sourceOffset:8 toBuffer:b1 destinationOffset:20 size:64];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3391_blit_buf_fill_copy_02", b1, 48);
    }
    // 3392: blit_buf_fill_copy_03
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 6u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(12, 16) value:0x32];
        [be copyFromBuffer:b0 sourceOffset:12 toBuffer:b1 destinationOffset:24 size:80];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3392_blit_buf_fill_copy_03", b1, 48);
    }
    // 3393: blit_buf_fill_copy_04
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 7u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(16, 16) value:0x3d];
        [be copyFromBuffer:b0 sourceOffset:16 toBuffer:b1 destinationOffset:28 size:32];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3393_blit_buf_fill_copy_04", b1, 48);
    }
    // 3394: blit_buf_fill_copy_05
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 8u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(20, 16) value:0x48];
        [be copyFromBuffer:b0 sourceOffset:20 toBuffer:b1 destinationOffset:32 size:48];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3394_blit_buf_fill_copy_05", b1, 48);
    }
    // 3395: blit_buf_fill_copy_06
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 9u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(24, 16) value:0x53];
        [be copyFromBuffer:b0 sourceOffset:24 toBuffer:b1 destinationOffset:36 size:64];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3395_blit_buf_fill_copy_06", b1, 48);
    }
    // 3396: blit_buf_fill_copy_07
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 10u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(28, 16) value:0x5e];
        [be copyFromBuffer:b0 sourceOffset:28 toBuffer:b1 destinationOffset:40 size:80];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3396_blit_buf_fill_copy_07", b1, 48);
    }
    // 3397: blit_buf_fill_copy_08
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 11u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(32, 16) value:0x69];
        [be copyFromBuffer:b0 sourceOffset:32 toBuffer:b1 destinationOffset:44 size:32];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3397_blit_buf_fill_copy_08", b1, 48);
    }
    // 3398: blit_buf_fill_copy_09
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 12u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(36, 16) value:0x74];
        [be copyFromBuffer:b0 sourceOffset:36 toBuffer:b1 destinationOffset:48 size:48];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3398_blit_buf_fill_copy_09", b1, 48);
    }
    // 3399: blit_buf_fill_copy_10
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 13u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(40, 16) value:0x7f];
        [be copyFromBuffer:b0 sourceOffset:40 toBuffer:b1 destinationOffset:52 size:64];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3399_blit_buf_fill_copy_10", b1, 48);
    }
    // 3400: blit_buf_fill_copy_11
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 14u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(44, 16) value:0x8a];
        [be copyFromBuffer:b0 sourceOffset:44 toBuffer:b1 destinationOffset:56 size:80];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3400_blit_buf_fill_copy_11", b1, 48);
    }
    // 3401: blit_buf_fill_copy_12
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 15u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(48, 16) value:0x95];
        [be copyFromBuffer:b0 sourceOffset:48 toBuffer:b1 destinationOffset:60 size:32];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3401_blit_buf_fill_copy_12", b1, 48);
    }
    // 3402: blit_buf_fill_copy_13
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 16u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(52, 16) value:0xa0];
        [be copyFromBuffer:b0 sourceOffset:52 toBuffer:b1 destinationOffset:0 size:48];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3402_blit_buf_fill_copy_13", b1, 48);
    }
    // 3403: blit_buf_fill_copy_14
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 17u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(56, 16) value:0xab];
        [be copyFromBuffer:b0 sourceOffset:56 toBuffer:b1 destinationOffset:4 size:64];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3403_blit_buf_fill_copy_14", b1, 48);
    }
    // 3404: blit_buf_fill_copy_15
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 18u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(60, 16) value:0xb6];
        [be copyFromBuffer:b0 sourceOffset:60 toBuffer:b1 destinationOffset:8 size:80];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3404_blit_buf_fill_copy_15", b1, 48);
    }
    // 3405: blit_buf_fill_copy_16
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 19u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(0, 16) value:0xc1];
        [be copyFromBuffer:b0 sourceOffset:0 toBuffer:b1 destinationOffset:12 size:32];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3405_blit_buf_fill_copy_16", b1, 48);
    }
    // 3406: blit_buf_fill_copy_17
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 20u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(4, 16) value:0xcc];
        [be copyFromBuffer:b0 sourceOffset:4 toBuffer:b1 destinationOffset:16 size:48];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3406_blit_buf_fill_copy_17", b1, 48);
    }
    // 3407: blit_buf_fill_copy_18
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 21u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(8, 16) value:0xd7];
        [be copyFromBuffer:b0 sourceOffset:8 toBuffer:b1 destinationOffset:20 size:64];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3407_blit_buf_fill_copy_18", b1, 48);
    }
    // 3408: blit_buf_fill_copy_19
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *p = (uint32_t *)b0.contents;
        for (uint32_t i=0;i<64;++i) p[i] = 0x10000000u + i * 22u;
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(12, 16) value:0xe2];
        [be copyFromBuffer:b0 sourceOffset:12 toBuffer:b1 destinationOffset:24 size:80];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3408_blit_buf_fill_copy_19", b1, 48);
    }
    // 3409: blit_buf_tex_r8_full_0
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 0) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:8];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:8 sourceBytesPerImage:64 sourceSize:MTLSizeMake(8,8,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:8 destinationBytesPerImage:64];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3409_blit_buf_tex_r8_full_0", db, 16);
    }
    // 3410: blit_buf_tex_rg8_full_1
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 13) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:16];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:16 sourceBytesPerImage:128 sourceSize:MTLSizeMake(8,8,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3410_blit_buf_tex_rg8_full_1", db, 32);
    }
    // 3411: blit_buf_tex_rgba8_full_2
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 26) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:32];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:32 sourceBytesPerImage:256 sourceSize:MTLSizeMake(8,8,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:256];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3411_blit_buf_tex_rgba8_full_2", db, 64);
    }
    // 3412: blit_buf_tex_bgra8_full_3
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 39) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:32];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:32 sourceBytesPerImage:256 sourceSize:MTLSizeMake(8,8,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:256];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3412_blit_buf_tex_bgra8_full_3", db, 64);
    }
    // 3413: blit_buf_tex_r16u_full_4
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 52) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Uint width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:16];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:16 sourceBytesPerImage:128 sourceSize:MTLSizeMake(8,8,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3413_blit_buf_tex_r16u_full_4", db, 32);
    }
    // 3414: blit_buf_tex_rg16u_full_5
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 65) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Uint width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:32];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:32 sourceBytesPerImage:256 sourceSize:MTLSizeMake(8,8,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:256];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3414_blit_buf_tex_rg16u_full_5", db, 64);
    }
    // 3415: blit_buf_tex_rgba16u_full_6
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 78) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Uint width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:64];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:64 sourceBytesPerImage:512 sourceSize:MTLSizeMake(8,8,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:64 destinationBytesPerImage:512];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3415_blit_buf_tex_rgba16u_full_6", db, 128);
    }
    // 3416: blit_buf_tex_r32u_full_7
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 91) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:32];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:32 sourceBytesPerImage:256 sourceSize:MTLSizeMake(8,8,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:256];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3416_blit_buf_tex_r32u_full_7", db, 64);
    }
    // 3417: blit_buf_tex_rg32u_full_8
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 104) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG32Uint width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:64];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:64 sourceBytesPerImage:512 sourceSize:MTLSizeMake(8,8,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:64 destinationBytesPerImage:512];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3417_blit_buf_tex_rg32u_full_8", db, 128);
    }
    // 3418: blit_buf_tex_rgba32u_full_9
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 117) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Uint width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:128];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:1024 sourceSize:MTLSizeMake(8,8,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:128 destinationBytesPerImage:1024];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3418_blit_buf_tex_rgba32u_full_9", db, 256);
    }
    // 3419: blit_buf_tex_r8_sub_10
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 130) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:8];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:4 sourceBytesPerImage:16 sourceSize:MTLSizeMake(4,4,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,2,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:8 destinationBytesPerImage:64];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3419_blit_buf_tex_r8_sub_10", db, 16);
    }
    // 3420: blit_buf_tex_rg8_sub_11
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 143) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:16];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:8 sourceBytesPerImage:32 sourceSize:MTLSizeMake(4,4,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,2,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3420_blit_buf_tex_rg8_sub_11", db, 32);
    }
    // 3421: blit_buf_tex_rgba8_sub_12
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 156) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:32];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:16 sourceBytesPerImage:64 sourceSize:MTLSizeMake(4,4,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,2,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:256];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3421_blit_buf_tex_rgba8_sub_12", db, 64);
    }
    // 3422: blit_buf_tex_bgra8_sub_13
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 169) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:32];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:16 sourceBytesPerImage:64 sourceSize:MTLSizeMake(4,4,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,2,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:256];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3422_blit_buf_tex_bgra8_sub_13", db, 64);
    }
    // 3423: blit_buf_tex_r16u_sub_14
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 182) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Uint width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:16];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:8 sourceBytesPerImage:32 sourceSize:MTLSizeMake(4,4,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,2,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3423_blit_buf_tex_r16u_sub_14", db, 32);
    }
    // 3424: blit_buf_tex_rg16u_sub_15
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 195) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Uint width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:32];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:16 sourceBytesPerImage:64 sourceSize:MTLSizeMake(4,4,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,2,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:256];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3424_blit_buf_tex_rg16u_sub_15", db, 64);
    }
    // 3425: blit_buf_tex_rgba16u_sub_16
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 208) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Uint width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:64];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:32 sourceBytesPerImage:128 sourceSize:MTLSizeMake(4,4,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,2,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:64 destinationBytesPerImage:512];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3425_blit_buf_tex_rgba16u_sub_16", db, 128);
    }
    // 3426: blit_buf_tex_r32u_sub_17
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 221) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:32];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:16 sourceBytesPerImage:64 sourceSize:MTLSizeMake(4,4,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,2,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:256];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3426_blit_buf_tex_r32u_sub_17", db, 64);
    }
    // 3427: blit_buf_tex_rg32u_sub_18
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 234) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG32Uint width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:64];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:32 sourceBytesPerImage:128 sourceSize:MTLSizeMake(4,4,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,2,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:64 destinationBytesPerImage:512];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3427_blit_buf_tex_rg32u_sub_18", db, 128);
    }
    // 3428: blit_buf_tex_rgba32u_sub_19
    {
        uint8_t src[8*8*16]; for (int i=0;i<8*8*16;++i) src[i] = (uint8_t)((i * 7 + 247) & 255);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:8*8*16 options:MTLResourceStorageModeShared]; memset(db.contents, 0, 8*8*16);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Uint width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*16]; memset(z, 0x44, sizeof(z));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:128];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:64 sourceBytesPerImage:256 sourceSize:MTLSizeMake(4,4,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,2,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:0 destinationBytesPerRow:128 destinationBytesPerImage:1024];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3428_blit_buf_tex_rgba32u_sub_19", db, 256);
    }
    // 3429: blit_tex2d_subcopy_00
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(8,8,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3429_blit_tex2d_subcopy_00", 4);
    }
    // 3430: blit_tex2d_subcopy_01
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(2,0,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(6,8,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3430_blit_tex2d_subcopy_01", 4);
    }
    // 3431: blit_tex2d_subcopy_02
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4,0,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(4,8,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3431_blit_tex2d_subcopy_02", 4);
    }
    // 3432: blit_tex2d_subcopy_03
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(6,0,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,8,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3432_blit_tex2d_subcopy_03", 4);
    }
    // 3433: blit_tex2d_subcopy_04
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,2,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(8,6,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3433_blit_tex2d_subcopy_04", 4);
    }
    // 3434: blit_tex2d_subcopy_05
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(2,2,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(6,6,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3434_blit_tex2d_subcopy_05", 4);
    }
    // 3435: blit_tex2d_subcopy_06
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4,2,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(4,6,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3435_blit_tex2d_subcopy_06", 4);
    }
    // 3436: blit_tex2d_subcopy_07
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(6,2,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,6,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3436_blit_tex2d_subcopy_07", 4);
    }
    // 3437: blit_tex2d_subcopy_08
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,4,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(8,4,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3437_blit_tex2d_subcopy_08", 4);
    }
    // 3438: blit_tex2d_subcopy_09
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(2,4,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(6,4,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3438_blit_tex2d_subcopy_09", 4);
    }
    // 3439: blit_tex2d_subcopy_10
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4,4,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(4,4,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3439_blit_tex2d_subcopy_10", 4);
    }
    // 3440: blit_tex2d_subcopy_11
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(6,4,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,4,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3440_blit_tex2d_subcopy_11", 4);
    }
    // 3441: blit_tex2d_subcopy_12
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,6,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(8,2,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3441_blit_tex2d_subcopy_12", 4);
    }
    // 3442: blit_tex2d_subcopy_13
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(2,6,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(6,2,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3442_blit_tex2d_subcopy_13", 4);
    }
    // 3443: blit_tex2d_subcopy_14
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4,6,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(4,2,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3443_blit_tex2d_subcopy_14", 4);
    }
    // 3444: blit_tex2d_subcopy_15
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(6,6,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,2,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3444_blit_tex2d_subcopy_15", 4);
    }
    // 3445: blit_tex2d_subcopy_16
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(8,8,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3445_blit_tex2d_subcopy_16", 4);
    }
    // 3446: blit_tex2d_subcopy_17
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(2,0,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(6,8,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3446_blit_tex2d_subcopy_17", 4);
    }
    // 3447: blit_tex2d_subcopy_18
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4,0,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(4,8,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3447_blit_tex2d_subcopy_18", 4);
    }
    // 3448: blit_tex2d_subcopy_19
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td], t1 = [dev newTextureWithDescriptor:td];
        uint8_t p0[16*16*4], p1[16*16*4];
        for (int i=0;i<256;++i){p0[i*4]=(uint8_t)(i);p0[i*4+1]=(uint8_t)(255-i);p0[i*4+2]=(uint8_t)((i*3)&255);p0[i*4+3]=255;
                                p1[i*4]=30;p1[i*4+1]=50;p1[i*4+2]=90;p1[i*4+3]=255;}
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:64];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(6,0,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,8,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3448_blit_tex2d_subcopy_19", 4);
    }
    // 3449: comp_buf_offsets_0_32_128_0
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 0u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3449_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:0 atIndex:0]; [ce setBuffer:b1 offset:32 atIndex:1]; [ce setBuffer:ob offset:128 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 128 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3449_comp_buf_offsets_0_32_128_0", sl, 16);
    }
    // 3450: comp_buf_offsets_16_64_192_1
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 1u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3450_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:16 atIndex:0]; [ce setBuffer:b1 offset:64 atIndex:1]; [ce setBuffer:ob offset:192 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 192 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3450_comp_buf_offsets_16_64_192_1", sl, 16);
    }
    // 3451: comp_buf_offsets_32_96_0_2
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 2u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3451_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:32 atIndex:0]; [ce setBuffer:b1 offset:96 atIndex:1]; [ce setBuffer:ob offset:0 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 0 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3451_comp_buf_offsets_32_96_0_2", sl, 16);
    }
    // 3452: comp_buf_offsets_48_0_64_3
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 3u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3452_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:48 atIndex:0]; [ce setBuffer:b1 offset:0 atIndex:1]; [ce setBuffer:ob offset:64 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 64 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3452_comp_buf_offsets_48_0_64_3", sl, 16);
    }
    // 3453: comp_buf_offsets_0_32_128_4
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 4u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3453_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:0 atIndex:0]; [ce setBuffer:b1 offset:32 atIndex:1]; [ce setBuffer:ob offset:128 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 128 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3453_comp_buf_offsets_0_32_128_4", sl, 16);
    }
    // 3454: comp_buf_offsets_16_64_192_5
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 5u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3454_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:16 atIndex:0]; [ce setBuffer:b1 offset:64 atIndex:1]; [ce setBuffer:ob offset:192 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 192 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3454_comp_buf_offsets_16_64_192_5", sl, 16);
    }
    // 3455: comp_buf_offsets_32_96_0_6
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 6u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3455_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:32 atIndex:0]; [ce setBuffer:b1 offset:96 atIndex:1]; [ce setBuffer:ob offset:0 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 0 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3455_comp_buf_offsets_32_96_0_6", sl, 16);
    }
    // 3456: comp_buf_offsets_48_0_64_7
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 7u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3456_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:48 atIndex:0]; [ce setBuffer:b1 offset:0 atIndex:1]; [ce setBuffer:ob offset:64 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 64 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3456_comp_buf_offsets_48_0_64_7", sl, 16);
    }
    // 3457: comp_buf_offsets_0_32_128_8
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 8u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3457_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:0 atIndex:0]; [ce setBuffer:b1 offset:32 atIndex:1]; [ce setBuffer:ob offset:128 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 128 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3457_comp_buf_offsets_0_32_128_8", sl, 16);
    }
    // 3458: comp_buf_offsets_16_64_192_9
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 9u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3458_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:16 atIndex:0]; [ce setBuffer:b1 offset:64 atIndex:1]; [ce setBuffer:ob offset:192 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 192 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3458_comp_buf_offsets_16_64_192_9", sl, 16);
    }
    // 3459: comp_buf_offsets_32_96_0_10
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 10u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3459_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:32 atIndex:0]; [ce setBuffer:b1 offset:96 atIndex:1]; [ce setBuffer:ob offset:0 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 0 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3459_comp_buf_offsets_32_96_0_10", sl, 16);
    }
    // 3460: comp_buf_offsets_48_0_64_11
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 11u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3460_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:48 atIndex:0]; [ce setBuffer:b1 offset:0 atIndex:1]; [ce setBuffer:ob offset:64 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 64 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3460_comp_buf_offsets_48_0_64_11", sl, 16);
    }
    // 3461: comp_buf_offsets_0_32_128_12
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 12u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3461_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:0 atIndex:0]; [ce setBuffer:b1 offset:32 atIndex:1]; [ce setBuffer:ob offset:128 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 128 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3461_comp_buf_offsets_0_32_128_12", sl, 16);
    }
    // 3462: comp_buf_offsets_16_64_192_13
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 13u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3462_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:16 atIndex:0]; [ce setBuffer:b1 offset:64 atIndex:1]; [ce setBuffer:ob offset:192 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 192 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3462_comp_buf_offsets_16_64_192_13", sl, 16);
    }
    // 3463: comp_buf_offsets_32_96_0_14
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 14u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3463_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:32 atIndex:0]; [ce setBuffer:b1 offset:96 atIndex:1]; [ce setBuffer:ob offset:0 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 0 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3463_comp_buf_offsets_32_96_0_14", sl, 16);
    }
    // 3464: comp_buf_offsets_48_0_64_15
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 15u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3464_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:48 atIndex:0]; [ce setBuffer:b1 offset:0 atIndex:1]; [ce setBuffer:ob offset:64 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 64 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3464_comp_buf_offsets_48_0_64_15", sl, 16);
    }
    // 3465: comp_buf_offsets_0_32_128_16
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 16u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3465_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:0 atIndex:0]; [ce setBuffer:b1 offset:32 atIndex:1]; [ce setBuffer:ob offset:128 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 128 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3465_comp_buf_offsets_0_32_128_16", sl, 16);
    }
    // 3466: comp_buf_offsets_16_64_192_17
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 17u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3466_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:16 atIndex:0]; [ce setBuffer:b1 offset:64 atIndex:1]; [ce setBuffer:ob offset:192 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 192 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3466_comp_buf_offsets_16_64_192_17", sl, 16);
    }
    // 3467: comp_buf_offsets_32_96_0_18
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 18u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3467_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:32 atIndex:0]; [ce setBuffer:b1 offset:96 atIndex:1]; [ce setBuffer:ob offset:0 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 0 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3467_comp_buf_offsets_32_96_0_18", sl, 16);
    }
    // 3468: comp_buf_offsets_48_0_64_19
    {
        uint32_t d0[128], d1[128];
        for (uint32_t i=0;i<128;++i) { d0[i] = i*7u + 19u; d1[i] = i*11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared]; memset(ob.contents,0,512);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3468_w74");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:48 atIndex:0]; [ce setBuffer:b1 offset:0 atIndex:1]; [ce setBuffer:ob offset:64 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> sl = [dev newBufferWithBytes:(uint8_t *)ob.contents + 64 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "3468_comp_buf_offsets_48_0_64_19", sl, 16);
    }
    // 3469: e2e_pingpong_comp_filter_2pass_0
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td], tb = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p_init = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3469_w74");
        id<MTLRenderPipelineState> p_rd = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(ta, MTLClearColorMake(0,0,0,1))];
        [r0 setRenderPipelineState:p_init]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLTexture> cur_s = ta, cur_d = tb;
        for (int p = 0; p < 2; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:cur_s atIndex:0]; [ce setTexture:cur_d atIndex:1];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
            id<MTLTexture> tmp = cur_s; cur_s = cur_d; cur_d = tmp;
        }
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_rd]; [r1 setFragmentTexture:cur_s atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3469_e2e_pingpong_comp_filter_2pass_0", 4);
    }
    // 3470: e2e_pingpong_comp_filter_3pass_1
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td], tb = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p_init = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3470_w74");
        id<MTLRenderPipelineState> p_rd = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(ta, MTLClearColorMake(0,0,0,1))];
        [r0 setRenderPipelineState:p_init]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLTexture> cur_s = ta, cur_d = tb;
        for (int p = 0; p < 3; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:cur_s atIndex:0]; [ce setTexture:cur_d atIndex:1];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
            id<MTLTexture> tmp = cur_s; cur_s = cur_d; cur_d = tmp;
        }
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_rd]; [r1 setFragmentTexture:cur_s atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3470_e2e_pingpong_comp_filter_3pass_1", 4);
    }
    // 3471: e2e_pingpong_comp_filter_4pass_2
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td], tb = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p_init = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3471_w74");
        id<MTLRenderPipelineState> p_rd = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(ta, MTLClearColorMake(0,0,0,1))];
        [r0 setRenderPipelineState:p_init]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLTexture> cur_s = ta, cur_d = tb;
        for (int p = 0; p < 4; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:cur_s atIndex:0]; [ce setTexture:cur_d atIndex:1];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
            id<MTLTexture> tmp = cur_s; cur_s = cur_d; cur_d = tmp;
        }
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_rd]; [r1 setFragmentTexture:cur_s atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3471_e2e_pingpong_comp_filter_4pass_2", 4);
    }
    // 3472: e2e_pingpong_comp_filter_5pass_3
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td], tb = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p_init = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3472_w74");
        id<MTLRenderPipelineState> p_rd = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(ta, MTLClearColorMake(0,0,0,1))];
        [r0 setRenderPipelineState:p_init]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLTexture> cur_s = ta, cur_d = tb;
        for (int p = 0; p < 5; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:cur_s atIndex:0]; [ce setTexture:cur_d atIndex:1];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
            id<MTLTexture> tmp = cur_s; cur_s = cur_d; cur_d = tmp;
        }
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_rd]; [r1 setFragmentTexture:cur_s atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3472_e2e_pingpong_comp_filter_5pass_3", 4);
    }
    // 3473: e2e_pingpong_comp_filter_2pass_4
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td], tb = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p_init = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3473_w74");
        id<MTLRenderPipelineState> p_rd = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(ta, MTLClearColorMake(0,0,0,1))];
        [r0 setRenderPipelineState:p_init]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLTexture> cur_s = ta, cur_d = tb;
        for (int p = 0; p < 2; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:cur_s atIndex:0]; [ce setTexture:cur_d atIndex:1];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
            id<MTLTexture> tmp = cur_s; cur_s = cur_d; cur_d = tmp;
        }
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_rd]; [r1 setFragmentTexture:cur_s atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3473_e2e_pingpong_comp_filter_2pass_4", 4);
    }
    // 3474: e2e_pingpong_comp_filter_3pass_5
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td], tb = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p_init = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3474_w74");
        id<MTLRenderPipelineState> p_rd = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(ta, MTLClearColorMake(0,0,0,1))];
        [r0 setRenderPipelineState:p_init]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLTexture> cur_s = ta, cur_d = tb;
        for (int p = 0; p < 3; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:cur_s atIndex:0]; [ce setTexture:cur_d atIndex:1];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
            id<MTLTexture> tmp = cur_s; cur_s = cur_d; cur_d = tmp;
        }
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_rd]; [r1 setFragmentTexture:cur_s atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3474_e2e_pingpong_comp_filter_3pass_5", 4);
    }
    // 3475: e2e_pingpong_comp_filter_4pass_6
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td], tb = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p_init = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3475_w74");
        id<MTLRenderPipelineState> p_rd = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(ta, MTLClearColorMake(0,0,0,1))];
        [r0 setRenderPipelineState:p_init]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLTexture> cur_s = ta, cur_d = tb;
        for (int p = 0; p < 4; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:cur_s atIndex:0]; [ce setTexture:cur_d atIndex:1];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
            id<MTLTexture> tmp = cur_s; cur_s = cur_d; cur_d = tmp;
        }
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_rd]; [r1 setFragmentTexture:cur_s atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3475_e2e_pingpong_comp_filter_4pass_6", 4);
    }
    // 3476: e2e_pingpong_comp_filter_5pass_7
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td], tb = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p_init = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3476_w74");
        id<MTLRenderPipelineState> p_rd = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(ta, MTLClearColorMake(0,0,0,1))];
        [r0 setRenderPipelineState:p_init]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLTexture> cur_s = ta, cur_d = tb;
        for (int p = 0; p < 5; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:cur_s atIndex:0]; [ce setTexture:cur_d atIndex:1];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
            id<MTLTexture> tmp = cur_s; cur_s = cur_d; cur_d = tmp;
        }
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_rd]; [r1 setFragmentTexture:cur_s atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3476_e2e_pingpong_comp_filter_5pass_7", 4);
    }
    // 3477: e2e_pingpong_comp_filter_2pass_8
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td], tb = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p_init = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3477_w74");
        id<MTLRenderPipelineState> p_rd = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(ta, MTLClearColorMake(0,0,0,1))];
        [r0 setRenderPipelineState:p_init]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLTexture> cur_s = ta, cur_d = tb;
        for (int p = 0; p < 2; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:cur_s atIndex:0]; [ce setTexture:cur_d atIndex:1];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
            id<MTLTexture> tmp = cur_s; cur_s = cur_d; cur_d = tmp;
        }
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_rd]; [r1 setFragmentTexture:cur_s atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3477_e2e_pingpong_comp_filter_2pass_8", 4);
    }
    // 3478: e2e_pingpong_comp_filter_3pass_9
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td], tb = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p_init = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLComputePipelineState> cps = make_cps_w74(dev, lib, @"cs_t3478_w74");
        id<MTLRenderPipelineState> p_rd = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(ta, MTLClearColorMake(0,0,0,1))];
        [r0 setRenderPipelineState:p_init]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLTexture> cur_s = ta, cur_d = tb;
        for (int p = 0; p < 3; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:cur_s atIndex:0]; [ce setTexture:cur_d atIndex:1];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
            id<MTLTexture> tmp = cur_s; cur_s = cur_d; cur_d = tmp;
        }
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_rd]; [r1 setFragmentTexture:cur_s atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3478_e2e_pingpong_comp_filter_3pass_9", 4);
    }
    // 3479: e2e_multipass_scene_00
    {
        id<MTLTexture> alb = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> nrm = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> rt  = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp0.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp0.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3479_w74", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.colorAttachments[0].texture = alb; rpd0.colorAttachments[0].loadAction = MTLLoadActionClear; rpd0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd0.colorAttachments[1].texture = nrm; rpd0.colorAttachments[1].loadAction = MTLLoadActionClear; rpd0.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:alb atIndex:0]; [r1 setFragmentTexture:nrm atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3479_e2e_multipass_scene_00", 4);
    }
    // 3480: e2e_multipass_scene_01
    {
        id<MTLTexture> alb = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> nrm = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> rt  = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp0.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp0.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3480_w74", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.colorAttachments[0].texture = alb; rpd0.colorAttachments[0].loadAction = MTLLoadActionClear; rpd0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd0.colorAttachments[1].texture = nrm; rpd0.colorAttachments[1].loadAction = MTLLoadActionClear; rpd0.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:alb atIndex:0]; [r1 setFragmentTexture:nrm atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3480_e2e_multipass_scene_01", 4);
    }
    // 3481: e2e_multipass_scene_02
    {
        id<MTLTexture> alb = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> nrm = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> rt  = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp0.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp0.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3481_w74", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.colorAttachments[0].texture = alb; rpd0.colorAttachments[0].loadAction = MTLLoadActionClear; rpd0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd0.colorAttachments[1].texture = nrm; rpd0.colorAttachments[1].loadAction = MTLLoadActionClear; rpd0.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:alb atIndex:0]; [r1 setFragmentTexture:nrm atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3481_e2e_multipass_scene_02", 4);
    }
    // 3482: e2e_multipass_scene_03
    {
        id<MTLTexture> alb = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> nrm = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> rt  = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp0.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp0.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3482_w74", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.colorAttachments[0].texture = alb; rpd0.colorAttachments[0].loadAction = MTLLoadActionClear; rpd0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd0.colorAttachments[1].texture = nrm; rpd0.colorAttachments[1].loadAction = MTLLoadActionClear; rpd0.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:alb atIndex:0]; [r1 setFragmentTexture:nrm atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3482_e2e_multipass_scene_03", 4);
    }
    // 3483: e2e_multipass_scene_04
    {
        id<MTLTexture> alb = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> nrm = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> rt  = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp0.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp0.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3483_w74", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.colorAttachments[0].texture = alb; rpd0.colorAttachments[0].loadAction = MTLLoadActionClear; rpd0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd0.colorAttachments[1].texture = nrm; rpd0.colorAttachments[1].loadAction = MTLLoadActionClear; rpd0.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:alb atIndex:0]; [r1 setFragmentTexture:nrm atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3483_e2e_multipass_scene_04", 4);
    }
    // 3484: e2e_multipass_scene_05
    {
        id<MTLTexture> alb = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> nrm = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> rt  = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp0.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp0.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3484_w74", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.colorAttachments[0].texture = alb; rpd0.colorAttachments[0].loadAction = MTLLoadActionClear; rpd0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd0.colorAttachments[1].texture = nrm; rpd0.colorAttachments[1].loadAction = MTLLoadActionClear; rpd0.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:alb atIndex:0]; [r1 setFragmentTexture:nrm atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3484_e2e_multipass_scene_05", 4);
    }
    // 3485: e2e_multipass_scene_06
    {
        id<MTLTexture> alb = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> nrm = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> rt  = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp0.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp0.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3485_w74", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.colorAttachments[0].texture = alb; rpd0.colorAttachments[0].loadAction = MTLLoadActionClear; rpd0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd0.colorAttachments[1].texture = nrm; rpd0.colorAttachments[1].loadAction = MTLLoadActionClear; rpd0.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:alb atIndex:0]; [r1 setFragmentTexture:nrm atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3485_e2e_multipass_scene_06", 4);
    }
    // 3486: e2e_multipass_scene_07
    {
        id<MTLTexture> alb = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> nrm = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> rt  = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp0.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp0.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3486_w74", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.colorAttachments[0].texture = alb; rpd0.colorAttachments[0].loadAction = MTLLoadActionClear; rpd0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd0.colorAttachments[1].texture = nrm; rpd0.colorAttachments[1].loadAction = MTLLoadActionClear; rpd0.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:alb atIndex:0]; [r1 setFragmentTexture:nrm atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3486_e2e_multipass_scene_07", 4);
    }
    // 3487: e2e_multipass_scene_08
    {
        id<MTLTexture> alb = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> nrm = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> rt  = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp0.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp0.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3487_w74", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.colorAttachments[0].texture = alb; rpd0.colorAttachments[0].loadAction = MTLLoadActionClear; rpd0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd0.colorAttachments[1].texture = nrm; rpd0.colorAttachments[1].loadAction = MTLLoadActionClear; rpd0.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:alb atIndex:0]; [r1 setFragmentTexture:nrm atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3487_e2e_multipass_scene_08", 4);
    }
    // 3488: e2e_3500th_milestone_full_pbr_deferred
    {
        id<MTLTexture> alb = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> nrm = make_rt_w74(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> rt  = make_rt_w74(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp0.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp0.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3488_w74", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.colorAttachments[0].texture = alb; rpd0.colorAttachments[0].loadAction = MTLLoadActionClear; rpd0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd0.colorAttachments[1].texture = nrm; rpd0.colorAttachments[1].loadAction = MTLLoadActionClear; rpd0.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w74(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:alb atIndex:0]; [r1 setFragmentTexture:nrm atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3488_e2e_3500th_milestone_full_pbr_deferred", 4);
    }
}
