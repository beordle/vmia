// Wave 93 (+100 tests; Blit Subregions, 2DArray/Cube Mips & 5-Encoder Sync Chains)

static id<MTLTexture> make_rt_w93(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w93(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w93(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w93] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w93] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave93_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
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
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+0)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5289_blit_sub_b2t_0_0_00", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+13)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(8,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5290_blit_sub_b2t_8_0_01", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+26)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5291_blit_sub_b2t_16_0_02", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+39)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(24,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5292_blit_sub_b2t_24_0_03", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+52)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,8,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5293_blit_sub_b2t_0_8_04", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+65)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(8,8,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5294_blit_sub_b2t_8_8_05", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+78)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,8,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5295_blit_sub_b2t_16_8_06", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+91)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(24,8,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5296_blit_sub_b2t_24_8_07", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+104)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,16,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5297_blit_sub_b2t_0_16_08", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+117)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(8,16,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5298_blit_sub_b2t_8_16_09", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+130)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,16,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5299_blit_sub_b2t_16_16_10", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+143)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(24,16,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5300_blit_sub_b2t_24_16_11", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+156)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,24,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5301_blit_sub_b2t_0_24_12", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+169)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(8,24,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5302_blit_sub_b2t_8_24_13", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+182)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,24,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5303_blit_sub_b2t_16_24_14", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+195)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(24,24,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5304_blit_sub_b2t_24_24_15", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+208)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5305_blit_sub_b2t_0_0_16", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+221)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(8,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5306_blit_sub_b2t_8_0_17", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+234)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5307_blit_sub_b2t_16_0_18", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+247)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(24,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5308_blit_sub_b2t_24_0_19", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+260)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,8,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5309_blit_sub_b2t_0_8_20", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+273)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(8,8,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5310_blit_sub_b2t_8_8_21", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+286)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,8,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5311_blit_sub_b2t_16_8_22", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+299)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(24,8,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5312_blit_sub_b2t_24_8_23", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+312)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,16,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5313_blit_sub_b2t_0_16_24", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+325)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(8,16,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5314_blit_sub_b2t_8_16_25", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+338)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,16,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5315_blit_sub_b2t_16_16_26", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+351)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(24,16,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5316_blit_sub_b2t_24_16_27", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+364)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,24,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5317_blit_sub_b2t_0_24_28", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+377)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(8,24,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5318_blit_sub_b2t_8_24_29", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+390)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,24,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5319_blit_sub_b2t_16_24_30", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+403)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(24,24,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5320_blit_sub_b2t_24_24_31", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+416)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5321_blit_sub_b2t_0_0_32", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+429)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(8,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5322_blit_sub_b2t_8_0_33", 4);
    }
    {
        id<MTLBuffer> sb = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)sb.contents;
        for (int i=0;i<1024;++i) { p[i*4]=(i*7+442)&255; p[i*4+1]=(i*11)&255; p[i*4+2]=210; p[i*4+3]=255; }
        id<MTLTexture> dt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint8_t bg[64*64*4]; memset(bg, 32, sizeof(bg)); for (int i=0;i<4096;++i) bg[i*4+3]=255;
        [dt replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bg bytesPerRow:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(32,32,1) toTexture:dt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,0,0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(dt, out_dir, "5323_blit_sub_b2t_16_0_34", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+0)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5324_blit_genmip_2da_s0_l1", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+9)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {1.0f, 2.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5325_blit_genmip_2da_s1_l2", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+18)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {2.0f, 3.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5326_blit_genmip_2da_s2_l3", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+27)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {3.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5327_blit_genmip_2da_s3_l1", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+36)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {0.0f, 2.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5328_blit_genmip_2da_s0_l2", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+45)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {1.0f, 3.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5329_blit_genmip_2da_s1_l3", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+54)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {2.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5330_blit_genmip_2da_s2_l1", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+63)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {3.0f, 2.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5331_blit_genmip_2da_s3_l2", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+72)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {0.0f, 3.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5332_blit_genmip_2da_s0_l3", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+81)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5333_blit_genmip_2da_s1_l1", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+90)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {2.0f, 2.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5334_blit_genmip_2da_s2_l2", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+99)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {3.0f, 3.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5335_blit_genmip_2da_s3_l3", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+108)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5336_blit_genmip_2da_s0_l1", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+117)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {1.0f, 2.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5337_blit_genmip_2da_s1_l2", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+126)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {2.0f, 3.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5338_blit_genmip_2da_s2_l3", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+135)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {3.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5339_blit_genmip_2da_s3_l1", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+144)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {0.0f, 2.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5340_blit_genmip_2da_s0_l2", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+153)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {1.0f, 3.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5341_blit_genmip_2da_s1_l3", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+162)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {2.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5342_blit_genmip_2da_s2_l1", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int y=0;y<32;++y) for (int x=0;x<32;++x) { int o=(y*32+x)*4; px[o]=(x*8+s*40)&255; px[o+1]=(y*8+171)&255; px[o+2]=s*60+20; px[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:128 bytesPerImage:4096];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float sp[4] = {3.0f, 2.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:ta]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:sp length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5343_blit_genmip_2da_s3_l2", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t f=0; f<6; ++f) {
            for (int i=0;i<256;++i) { px[i*4]=f*40+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+140)&255; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:tc]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5344_blit_genmip_cube_20", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t f=0; f<6; ++f) {
            for (int i=0;i<256;++i) { px[i*4]=f*40+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+147)&255; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:tc]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5345_blit_genmip_cube_21", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t f=0; f<6; ++f) {
            for (int i=0;i<256;++i) { px[i*4]=f*40+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+154)&255; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:tc]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5346_blit_genmip_cube_22", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t f=0; f<6; ++f) {
            for (int i=0;i<256;++i) { px[i*4]=f*40+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+161)&255; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:tc]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5347_blit_genmip_cube_23", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t f=0; f<6; ++f) {
            for (int i=0;i<256;++i) { px[i*4]=f*40+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+168)&255; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:tc]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5348_blit_genmip_cube_24", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t f=0; f<6; ++f) {
            for (int i=0;i<256;++i) { px[i*4]=f*40+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+175)&255; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:tc]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5349_blit_genmip_cube_25", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t f=0; f<6; ++f) {
            for (int i=0;i<256;++i) { px[i*4]=f*40+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+182)&255; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:tc]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5350_blit_genmip_cube_26", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t f=0; f<6; ++f) {
            for (int i=0;i<256;++i) { px[i*4]=f*40+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+189)&255; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:tc]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5351_blit_genmip_cube_27", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t f=0; f<6; ++f) {
            for (int i=0;i<256;++i) { px[i*4]=f*40+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+196)&255; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:tc]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5352_blit_genmip_cube_28", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t f=0; f<6; ++f) {
            for (int i=0;i<256;++i) { px[i*4]=f*40+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+203)&255; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:tc]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5353_blit_genmip_cube_29", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t f=0; f<6; ++f) {
            for (int i=0;i<256;++i) { px[i*4]=f*40+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+210)&255; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:tc]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5354_blit_genmip_cube_30", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t f=0; f<6; ++f) {
            for (int i=0;i<256;++i) { px[i*4]=f*40+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+217)&255; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:tc]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5355_blit_genmip_cube_31", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t f=0; f<6; ++f) {
            for (int i=0;i<256;++i) { px[i*4]=f*40+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+224)&255; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:tc]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5356_blit_genmip_cube_32", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t f=0; f<6; ++f) {
            for (int i=0;i<256;++i) { px[i*4]=f*40+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+231)&255; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:tc]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5357_blit_genmip_cube_33", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t f=0; f<6; ++f) {
            for (int i=0;i<256;++i) { px[i*4]=f*40+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+238)&255; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be generateMipmapsForTexture:tc]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5358_blit_genmip_cube_34", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {1u, 0u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5359_blit_5enc_chain_00", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {2u, 5u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5360_blit_5enc_chain_01", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {3u, 10u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5361_blit_5enc_chain_02", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {4u, 15u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5362_blit_5enc_chain_03", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {5u, 20u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5363_blit_5enc_chain_04", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {6u, 25u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5364_blit_5enc_chain_05", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {7u, 30u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5365_blit_5enc_chain_06", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {8u, 35u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5366_blit_5enc_chain_07", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {9u, 40u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5367_blit_5enc_chain_08", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {10u, 45u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5368_blit_5enc_chain_09", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {11u, 50u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5369_blit_5enc_chain_10", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {12u, 55u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5370_blit_5enc_chain_11", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {13u, 60u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5371_blit_5enc_chain_12", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {14u, 65u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5372_blit_5enc_chain_13", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {15u, 70u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5373_blit_5enc_chain_14", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {16u, 75u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5374_blit_5enc_chain_15", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {17u, 80u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5375_blit_5enc_chain_16", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {18u, 85u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5376_blit_5enc_chain_17", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {19u, 90u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5377_blit_5enc_chain_18", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {20u, 95u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5378_blit_5enc_chain_19", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {21u, 100u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5379_blit_5enc_chain_20", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {22u, 105u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5380_blit_5enc_chain_21", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {23u, 110u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5381_blit_5enc_chain_22", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {24u, 115u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5382_blit_5enc_chain_23", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {25u, 120u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5383_blit_5enc_chain_24", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {26u, 125u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5384_blit_5enc_chain_25", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {27u, 130u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5385_blit_5enc_chain_26", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {28u, 135u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5386_blit_5enc_chain_27", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {29u, 140u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5387_blit_5enc_chain_28", 4);
    }
    {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t2 = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w93(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        uint32_t params[4] = {30u, 145u, 0u, 0u};
        id<MTLComputePipelineState> cps = make_cps_w93(dev, lib, @"cs_stimg_w2d_f_w76");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cps]; [c1 setTexture:t0 atIndex:0]; [c1 setBytes:params length:16 atIndex:0];
        [c1 dispatchThreads:MTLSizeMake(64,64,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [c1 endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(t2, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:pso]; [r1 setFragmentTexture:t1 atIndex:0]; [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1) toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(32,32,0)];
        [b2 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w93(rt, MTLClearColorMake(0,0,0,1))];
        [r2 setRenderPipelineState:pso]; [r2 setFragmentTexture:t1 atIndex:0]; [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5388_blit_5enc_chain_29", 4);
    }
    }
}
