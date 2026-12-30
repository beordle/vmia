// Wave 80 (+100 tests; Texture Sampling, Gather, LOD, Grad, Compare & Views)

static id<MTLTexture> make_rt_w80(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w80(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w80(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w80] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w80] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave80_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w80(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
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

    id<MTLTexture> mip_tex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, 4, 1);
    {
        uint8_t px[32 * 32 * 4];
        for (uint32_t lv = 0; lv < 4; ++lv) {
            uint32_t s = 32 >> lv;
            for (uint32_t y = 0; y < s; ++y) for (uint32_t x = 0; x < s; ++x) {
                uint32_t o = (y * s + x) * 4;
                px[o+0] = (uint8_t)((x * 255 / s) ^ (lv * 40));
                px[o+1] = (uint8_t)((y * 255 / s) ^ (lv * 60));
                px[o+2] = (uint8_t)(lv * 70 + 30);
                px[o+3] = 255;
            }
            [mip_tex replaceRegion:MTLRegionMake2D(0, 0, s, s) mipmapLevel:lv withBytes:px bytesPerRow:s * 4];
        }
    }
    id<MTLTexture> utex = make_tex2d(dev, MTLPixelFormatRGBA8Uint, 16, 16, MTLTextureUsageShaderRead, 1, 1);
    id<MTLTexture> stex = make_tex2d(dev, MTLPixelFormatRGBA8Sint, 16, 16, MTLTextureUsageShaderRead, 1, 1);
    {
        uint8_t upx[16*16*4]; int8_t spx[16*16*4];
        for (int i = 0; i < 16*16*4; ++i) { upx[i] = (uint8_t)((i * 19) & 255); spx[i] = (int8_t)(((i * 13) & 127) - 64); }
        [utex replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:upx bytesPerRow:64];
        [stex replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:spx bytesPerRow:64];
    }
    id<MTLTexture> dtex = make_tex2d(dev, MTLPixelFormatDepth32Float, 16, 16, MTLTextureUsageShaderRead, 1, 1);
    {
        float dpx[16*16];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) dpx[y*16+x] = (float)(x + y) / 30.0f;
        [dtex replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:dpx bytesPerRow:64];
    }

    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.5f, 0.1f, 0.2f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3989_tex_lod_0_clamp_00", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_bias_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.70f, 2.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterLinear, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3990_tex_bias_1_repeat_01", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_grad_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.080f, 0.080f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeMirrorRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3991_tex_grad_2_mirror_02", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_off_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToZero) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3992_tex_offset_zero_03", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_gather_f_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3993_tex_gather_f_clamp_04", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {1.0f, 1.5f, 0.1f, 0.2f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3994_tex_lod_1_repeat_05", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_bias_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.00f, 2.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeMirrorRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3995_tex_bias_0_mirror_06", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_grad_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.125f, 0.125f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToZero) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3996_tex_grad_3_zero_07", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_off_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3997_tex_offset_clamp_08", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_gather_f_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterLinear, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3998_tex_gather_f_repeat_09", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {2.0f, 1.5f, 0.1f, 0.2f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeMirrorRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3999_tex_lod_2_mirror_10", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_bias_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {1.40f, 2.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToZero) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4000_tex_bias_2_zero_11", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_grad_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.020f, 0.020f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4001_tex_grad_0_clamp_12", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_off_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4002_tex_offset_repeat_13", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_gather_f_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeMirrorRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4003_tex_gather_f_mirror_14", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {3.0f, 1.5f, 0.1f, 0.2f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToZero) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4004_tex_lod_3_zero_15", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_bias_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.70f, 2.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4005_tex_bias_1_clamp_16", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_grad_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.040f, 0.040f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterLinear, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4006_tex_grad_1_repeat_17", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_off_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeMirrorRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4007_tex_offset_mirror_18", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_gather_f_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToZero) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4008_tex_gather_f_zero_19", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.5f, 0.1f, 0.2f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4009_tex_lod_0_clamp_20", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_bias_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.00f, 2.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4010_tex_bias_0_repeat_21", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_grad_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.080f, 0.080f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeMirrorRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4011_tex_grad_2_mirror_22", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_off_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToZero) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4012_tex_offset_zero_23", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_gather_f_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4013_tex_gather_f_clamp_24", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {1.0f, 1.5f, 0.1f, 0.2f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterLinear, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4014_tex_lod_1_repeat_25", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_bias_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {1.40f, 2.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeMirrorRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4015_tex_bias_2_mirror_26", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_grad_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.125f, 0.125f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToZero) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4016_tex_grad_3_zero_27", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_off_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4017_tex_offset_clamp_28", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_gather_f_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4018_tex_gather_f_repeat_29", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {2.0f, 1.5f, 0.1f, 0.2f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeMirrorRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4019_tex_lod_2_mirror_30", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_bias_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.70f, 2.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToZero) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4020_tex_bias_1_zero_31", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_grad_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.020f, 0.020f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4021_tex_grad_0_clamp_32", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_off_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterLinear, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4022_tex_offset_repeat_33", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_gather_f_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, MTLSamplerAddressModeMirrorRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4023_tex_gather_f_mirror_34", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {3.0f, 1.5f, 0.1f, 0.2f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterLinear, MTLSamplerAddressModeClampToZero) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4024_tex_lod_3_zero_35", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_bias_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.00f, 2.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4025_tex_bias_0_clamp_36", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_grad_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.040f, 0.040f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4026_tex_grad_1_repeat_37", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_off_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeMirrorRepeat) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4027_tex_offset_mirror_38", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_gather_f_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:mip_tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToZero) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4028_tex_gather_f_zero_39", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_gather_u_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:utex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4029_tex_gather_u_clamp", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_gather_s_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:stex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4030_tex_gather_s_repeat", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_gather_u_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:utex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeMirrorRepeat) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4031_tex_gather_u_mirror", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_gather_s_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:stex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToZero) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4032_tex_gather_s_zero", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_gather_u_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:utex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4033_tex_gather_u_clamp", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_gather_s_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:stex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4034_tex_gather_s_repeat", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_gather_u_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:utex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeMirrorRepeat) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4035_tex_gather_u_mirror", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_gather_s_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:stex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToZero) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4036_tex_gather_s_zero", 4);
    }
    {
        id<MTLTexture> vw = [mip_tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4037_tex_view_unorm_mip0_0", 4);
    }
    {
        id<MTLTexture> vw = [mip_tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(1, 1) slices:NSMakeRange(0, 1)];
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4038_tex_view_unorm_mip1_1", 4);
    }
    {
        id<MTLTexture> vw = [mip_tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(2, 1) slices:NSMakeRange(0, 1)];
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4039_tex_view_unorm_mip2_2", 4);
    }
    {
        id<MTLTexture> vw = [mip_tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(3, 1) slices:NSMakeRange(0, 1)];
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4040_tex_view_unorm_mip3_3", 4);
    }
    {
        id<MTLTexture> vw = [mip_tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4041_tex_view_unorm_mip0_4", 4);
    }
    {
        id<MTLTexture> vw = [mip_tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(1, 1) slices:NSMakeRange(0, 1)];
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4042_tex_view_unorm_mip1_5", 4);
    }
    {
        id<MTLTexture> vw = [mip_tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB textureType:MTLTextureType2D levels:NSMakeRange(2, 1) slices:NSMakeRange(0, 1)];
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4043_tex_view_srgb_mip2_6", 4);
    }
    {
        id<MTLTexture> vw = [mip_tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB textureType:MTLTextureType2D levels:NSMakeRange(3, 1) slices:NSMakeRange(0, 1)];
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4044_tex_view_srgb_mip3_7", 4);
    }
    {
        id<MTLTexture> vw = [mip_tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4045_tex_view_srgb_mip0_8", 4);
    }
    {
        id<MTLTexture> vw = [mip_tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB textureType:MTLTextureType2D levels:NSMakeRange(1, 1) slices:NSMakeRange(0, 1)];
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4046_tex_view_srgb_mip1_9", 4);
    }
    {
        id<MTLTexture> vw = [mip_tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB textureType:MTLTextureType2D levels:NSMakeRange(2, 1) slices:NSMakeRange(0, 1)];
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4047_tex_view_srgb_mip2_10", 4);
    }
    {
        id<MTLTexture> vw = [mip_tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB textureType:MTLTextureType2D levels:NSMakeRange(3, 1) slices:NSMakeRange(0, 1)];
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4048_tex_view_srgb_mip3_11", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionNever;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.25f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4049_tex_dcmp_never_0", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.25f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4050_tex_dcmp_less_0", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.25f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4051_tex_dcmp_equal_0", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.25f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4052_tex_dcmp_lequal_0", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionGreater;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.25f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4053_tex_dcmp_greater_0", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionNotEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.25f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4054_tex_dcmp_nequal_0", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionGreaterEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.25f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4055_tex_dcmp_gequal_0", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionAlways;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.25f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4056_tex_dcmp_always_0", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionNever;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.50f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4057_tex_dcmp_never_1", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.50f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4058_tex_dcmp_less_1", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.50f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4059_tex_dcmp_equal_1", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.50f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4060_tex_dcmp_lequal_1", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionGreater;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.50f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4061_tex_dcmp_greater_1", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionNotEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.50f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4062_tex_dcmp_nequal_1", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionGreaterEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.50f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4063_tex_dcmp_gequal_1", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionAlways;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.50f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4064_tex_dcmp_always_1", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionNever;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.75f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4065_tex_dcmp_never_2", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.75f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4066_tex_dcmp_less_2", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.75f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4067_tex_dcmp_equal_2", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.75f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4068_tex_dcmp_lequal_2", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionGreater;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.75f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4069_tex_dcmp_greater_2", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionNotEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.75f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4070_tex_dcmp_nequal_2", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionGreaterEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.75f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4071_tex_dcmp_gequal_2", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionAlways;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        float p[4] = {0.75f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dtex atIndex:0];
        [re setFragmentSamplerState:csmp atIndex:0]; [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4072_tex_dcmp_always_2", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            for (int i = 0; i < 16*16; ++i) { px[i*4]=sl*60+20; px[i*4+1]=(i&15)*16; px[i*4+2]=(i>>4)*16; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4073_tex_2da_smp_sl0_0", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            for (int i = 0; i < 16*16; ++i) { px[i*4]=sl*60+20; px[i*4+1]=(i&15)*16; px[i*4+2]=(i>>4)*16; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {1.0f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4074_tex_2da_smp_sl1_1", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            for (int i = 0; i < 16*16; ++i) { px[i*4]=sl*60+20; px[i*4+1]=(i&15)*16; px[i*4+2]=(i>>4)*16; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {2.0f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4075_tex_2da_smp_sl2_2", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            for (int i = 0; i < 16*16; ++i) { px[i*4]=sl*60+20; px[i*4+1]=(i&15)*16; px[i*4+2]=(i>>4)*16; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {3.0f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4076_tex_2da_smp_sl3_3", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            for (int i = 0; i < 16*16; ++i) { px[i*4]=sl*60+20; px[i*4+1]=(i&15)*16; px[i*4+2]=(i>>4)*16; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4077_tex_2da_smp_sl0_4", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            for (int i = 0; i < 16*16; ++i) { px[i*4]=sl*60+20; px[i*4+1]=(i&15)*16; px[i*4+2]=(i>>4)*16; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {1.0f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4078_tex_2da_smp_sl1_5", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        uint8_t px[8*8*8*4];
        for (int zz=0; zz<8; ++zz) for (int yy=0; yy<8; ++yy) for (int xx=0; xx<8; ++xx) {
            int o = ((zz*8+yy)*8+xx)*4; px[o]=xx*32; px[o+1]=yy*32; px[o+2]=zz*32; px[o+3]=255;
        }
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:32 bytesPerImage:256];
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_3d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.10f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t3 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4079_tex_3d_smp_6", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        uint8_t px[8*8*8*4];
        for (int zz=0; zz<8; ++zz) for (int yy=0; yy<8; ++yy) for (int xx=0; xx<8; ++xx) {
            int o = ((zz*8+yy)*8+xx)*4; px[o]=xx*32; px[o+1]=yy*32; px[o+2]=zz*32; px[o+3]=255;
        }
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:32 bytesPerImage:256];
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_3d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.30f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t3 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4080_tex_3d_smp_7", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        uint8_t px[8*8*8*4];
        for (int zz=0; zz<8; ++zz) for (int yy=0; yy<8; ++yy) for (int xx=0; xx<8; ++xx) {
            int o = ((zz*8+yy)*8+xx)*4; px[o]=xx*32; px[o+1]=yy*32; px[o+2]=zz*32; px[o+3]=255;
        }
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:32 bytesPerImage:256];
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_3d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.50f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t3 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4081_tex_3d_smp_8", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        uint8_t px[8*8*8*4];
        for (int zz=0; zz<8; ++zz) for (int yy=0; yy<8; ++yy) for (int xx=0; xx<8; ++xx) {
            int o = ((zz*8+yy)*8+xx)*4; px[o]=xx*32; px[o+1]=yy*32; px[o+2]=zz*32; px[o+3]=255;
        }
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:32 bytesPerImage:256];
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_3d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.70f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t3 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4082_tex_3d_smp_9", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        uint8_t px[8*8*8*4];
        for (int zz=0; zz<8; ++zz) for (int yy=0; yy<8; ++yy) for (int xx=0; xx<8; ++xx) {
            int o = ((zz*8+yy)*8+xx)*4; px[o]=xx*32; px[o+1]=yy*32; px[o+2]=zz*32; px[o+3]=255;
        }
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:32 bytesPerImage:256];
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_3d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        float p[4] = {0.90f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t3 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re setFragmentBytes:p length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4083_tex_3d_smp_10", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[8*8*4];
        for (uint32_t f = 0; f < 6; ++f) {
            for (int i = 0; i < 64; ++i) { px[i*4]=f*40+20; px[i*4+1]=(i&7)*32; px[i*4+2]=(i>>3)*32; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:f withBytes:px bytesPerRow:32 bytesPerImage:256];
        }
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4084_tex_cube_smp_11", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[8*8*4];
        for (uint32_t f = 0; f < 6; ++f) {
            for (int i = 0; i < 64; ++i) { px[i*4]=f*40+20; px[i*4+1]=(i&7)*32; px[i*4+2]=(i>>3)*32; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:f withBytes:px bytesPerRow:32 bytesPerImage:256];
        }
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4085_tex_cube_smp_12", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[8*8*4];
        for (uint32_t f = 0; f < 6; ++f) {
            for (int i = 0; i < 64; ++i) { px[i*4]=f*40+20; px[i*4+1]=(i&7)*32; px[i*4+2]=(i>>3)*32; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:f withBytes:px bytesPerRow:32 bytesPerImage:256];
        }
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4086_tex_cube_smp_13", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[8*8*4];
        for (uint32_t f = 0; f < 6; ++f) {
            for (int i = 0; i < 64; ++i) { px[i*4]=f*40+20; px[i*4+1]=(i&7)*32; px[i*4+2]=(i>>3)*32; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:f withBytes:px bytesPerRow:32 bytesPerImage:256];
        }
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4087_tex_cube_smp_14", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[8*8*4];
        for (uint32_t f = 0; f < 6; ++f) {
            for (int i = 0; i < 64; ++i) { px[i*4]=f*40+20; px[i*4+1]=(i&7)*32; px[i*4+2]=(i>>3)*32; px[i*4+3]=255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:f withBytes:px bytesPerRow:32 bytesPerImage:256];
        }
        id<MTLTexture> rt = make_rt_w80(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_cube_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w80(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4088_tex_cube_smp_15", 4);
    }
    }
}
