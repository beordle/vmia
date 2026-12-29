// Wave 71 (+100 tests; Waves 65..74 = +1,000 -> 3,500 TOTAL)

static id<MTLTexture> make_rt_w71(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w71(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w71(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w71] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w71] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave71_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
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


    // 3089: fmt_rt_2pass_r8unorm
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatR8Unorm);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatR8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_r_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];

        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3089_fmt_rt_2pass_r8unorm", 4);
    }
    // 3090: fmt_rt_2pass_rg8unorm
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRG8Unorm);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRG8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rg_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];

        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3090_fmt_rt_2pass_rg8unorm", 4);
    }
    // 3091: fmt_rt_2pass_rgba8unorm
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];

        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3091_fmt_rt_2pass_rgba8unorm", 4);
    }
    // 3092: fmt_rt_2pass_bgra8unorm
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatBGRA8Unorm);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatBGRA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];

        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3092_fmt_rt_2pass_bgra8unorm", 4);
    }
    // 3093: fmt_rt_2pass_rgba8unorm_srgb
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm_sRGB);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm_sRGB, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];

        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3093_fmt_rt_2pass_rgba8unorm_srgb", 4);
    }
    // 3094: fmt_rt_2pass_bgra8unorm_srgb
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatBGRA8Unorm_sRGB);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatBGRA8Unorm_sRGB, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];

        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3094_fmt_rt_2pass_bgra8unorm_srgb", 4);
    }
    // 3095: fmt_rt_2pass_r16unorm
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatR16Unorm);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatR16Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_r_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];

        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3095_fmt_rt_2pass_r16unorm", 4);
    }
    // 3096: fmt_rt_2pass_rg16unorm
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRG16Unorm);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRG16Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rg_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];

        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3096_fmt_rt_2pass_rg16unorm", 4);
    }
    // 3097: fmt_rt_2pass_rgba16unorm
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA16Unorm);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA16Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];

        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3097_fmt_rt_2pass_rgba16unorm", 4);
    }
    // 3098: fmt_rt_2pass_r16float
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatR16Float);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatR16Float, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_r_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];

        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3098_fmt_rt_2pass_r16float", 4);
    }
    // 3099: fmt_rt_2pass_rg16float
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRG16Float);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRG16Float, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rg_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];

        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3099_fmt_rt_2pass_rg16float", 4);
    }
    // 3100: fmt_rt_2pass_rgba16float
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA16Float, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];

        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3100_fmt_rt_2pass_rgba16float", 4);
    }
    // 3101: fmt_rt_2pass_r32float
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatR32Float);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatR32Float, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_r_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];

        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3101_fmt_rt_2pass_r32float", 4);
    }
    // 3102: fmt_rt_2pass_rg32float
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRG32Float);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRG32Float, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rg_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];

        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3102_fmt_rt_2pass_rg32float", 4);
    }
    // 3103: fmt_rt_2pass_rgba32float
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA32Float);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA32Float, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];

        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3103_fmt_rt_2pass_rgba32float", 4);
    }
    // 3104: fmt_rt_2pass_rgb10a2unorm
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRGB10A2Unorm);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGB10A2Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];

        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3104_fmt_rt_2pass_rgb10a2unorm", 4);
    }
    // 3105: fmt_rt_2pass_rg11b10float
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRG11B10Float);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRG11B10Float, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];

        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3105_fmt_rt_2pass_rg11b10float", 4);
    }
    // 3106: fmt_rt_2pass_rgba8unorm_ld
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        MTLRenderPassDescriptor *rpd_ld = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd_ld.colorAttachments[0].texture = mid; rpd_ld.colorAttachments[0].loadAction = MTLLoadActionLoad; rpd_ld.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> rl = [cb renderCommandEncoderWithDescriptor:rpd_ld];
        [rl setViewport:(MTLViewport){8,8,16,16,0,1}]; [rl setRenderPipelineState:p0];
        [rl drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [rl endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3106_fmt_rt_2pass_rgba8unorm_ld", 4);
    }
    // 3107: fmt_rt_2pass_rgba16float_ld
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA16Float, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        MTLRenderPassDescriptor *rpd_ld = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd_ld.colorAttachments[0].texture = mid; rpd_ld.colorAttachments[0].loadAction = MTLLoadActionLoad; rpd_ld.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> rl = [cb renderCommandEncoderWithDescriptor:rpd_ld];
        [rl setViewport:(MTLViewport){8,8,16,16,0,1}]; [rl setRenderPipelineState:p0];
        [rl drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [rl endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3107_fmt_rt_2pass_rgba16float_ld", 4);
    }
    // 3108: fmt_rt_2pass_rgba32float_ld
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA32Float);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA32Float, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0.1,0.2,0.3,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        MTLRenderPassDescriptor *rpd_ld = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd_ld.colorAttachments[0].texture = mid; rpd_ld.colorAttachments[0].loadAction = MTLLoadActionLoad; rpd_ld.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> rl = [cb renderCommandEncoderWithDescriptor:rpd_ld];
        [rl setViewport:(MTLViewport){8,8,16,16,0,1}]; [rl setRenderPipelineState:p0];
        [rl drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [rl endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3108_fmt_rt_2pass_rgba32float_ld", 4);
    }
    // 3109: fmt_int_rt_r8uint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatR8Uint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3109_w71", MTLPixelFormatR8Uint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3109_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3109_fmt_int_rt_r8uint", 4);
    }
    // 3110: fmt_int_rt_r8sint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatR8Sint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3110_w71", MTLPixelFormatR8Sint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3110_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3110_fmt_int_rt_r8sint", 4);
    }
    // 3111: fmt_int_rt_rg8uint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRG8Uint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3111_w71", MTLPixelFormatRG8Uint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3111_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3111_fmt_int_rt_rg8uint", 4);
    }
    // 3112: fmt_int_rt_rg8sint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRG8Sint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3112_w71", MTLPixelFormatRG8Sint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3112_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3112_fmt_int_rt_rg8sint", 4);
    }
    // 3113: fmt_int_rt_rgba8uint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Uint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3113_w71", MTLPixelFormatRGBA8Uint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3113_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3113_fmt_int_rt_rgba8uint", 4);
    }
    // 3114: fmt_int_rt_rgba8sint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Sint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3114_w71", MTLPixelFormatRGBA8Sint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3114_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3114_fmt_int_rt_rgba8sint", 4);
    }
    // 3115: fmt_int_rt_r16uint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatR16Uint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3115_w71", MTLPixelFormatR16Uint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3115_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3115_fmt_int_rt_r16uint", 4);
    }
    // 3116: fmt_int_rt_r16sint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatR16Sint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3116_w71", MTLPixelFormatR16Sint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3116_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3116_fmt_int_rt_r16sint", 4);
    }
    // 3117: fmt_int_rt_rg16uint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRG16Uint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3117_w71", MTLPixelFormatRG16Uint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3117_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3117_fmt_int_rt_rg16uint", 4);
    }
    // 3118: fmt_int_rt_rg16sint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRG16Sint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3118_w71", MTLPixelFormatRG16Sint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3118_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3118_fmt_int_rt_rg16sint", 4);
    }
    // 3119: fmt_int_rt_rgba16uint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA16Uint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3119_w71", MTLPixelFormatRGBA16Uint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3119_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3119_fmt_int_rt_rgba16uint", 4);
    }
    // 3120: fmt_int_rt_rgba16sint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA16Sint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3120_w71", MTLPixelFormatRGBA16Sint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3120_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3120_fmt_int_rt_rgba16sint", 4);
    }
    // 3121: fmt_int_rt_r32uint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatR32Uint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3121_w71", MTLPixelFormatR32Uint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3121_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3121_fmt_int_rt_r32uint", 4);
    }
    // 3122: fmt_int_rt_r32sint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatR32Sint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3122_w71", MTLPixelFormatR32Sint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3122_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3122_fmt_int_rt_r32sint", 4);
    }
    // 3123: fmt_int_rt_rg32uint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRG32Uint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3123_w71", MTLPixelFormatRG32Uint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3123_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3123_fmt_int_rt_rg32uint", 4);
    }
    // 3124: fmt_int_rt_rg32sint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRG32Sint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3124_w71", MTLPixelFormatRG32Sint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3124_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3124_fmt_int_rt_rg32sint", 4);
    }
    // 3125: fmt_int_rt_rgba32uint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA32Uint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3125_w71", MTLPixelFormatRGBA32Uint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3125_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3125_fmt_int_rt_rgba32uint", 4);
    }
    // 3126: fmt_int_rt_rgba32sint
    {
        id<MTLTexture> mid = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA32Sint);
        id<MTLTexture> rt  = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_wr_t3126_w71", MTLPixelFormatRGBA32Sint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t3126_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(mid, MTLClearColorMake(0,0,0,0))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mid atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3126_fmt_int_rt_rgba32sint", 4);
    }
    // 3127: comp_stimg_rgba8unorm
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3127_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3127_comp_stimg_rgba8unorm", 4);
    }
    // 3128: comp_stimg_rgba16float
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3128_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3128_comp_stimg_rgba16float", 4);
    }
    // 3129: comp_stimg_rgba32float
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3129_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3129_comp_stimg_rgba32float", 4);
    }
    // 3130: comp_stimg_r16float
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3130_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_r_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3130_comp_stimg_r16float", 4);
    }
    // 3131: comp_stimg_rg16float
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3131_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rg_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3131_comp_stimg_rg16float", 4);
    }
    // 3132: comp_stimg_r32float
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3132_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_r_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3132_comp_stimg_r32float", 4);
    }
    // 3133: comp_stimg_rg32float
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG32Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3133_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rg_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3133_comp_stimg_rg32float", 4);
    }
    // 3134: comp_stimg_r8unorm
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3134_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_r_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3134_comp_stimg_r8unorm", 4);
    }
    // 3135: comp_stimg_rg8unorm
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3135_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rg_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3135_comp_stimg_rg8unorm", 4);
    }
    // 3136: comp_stimg_r16unorm
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3136_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_r_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3136_comp_stimg_r16unorm", 4);
    }
    // 3137: comp_stimg_rg16unorm
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3137_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rg_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3137_comp_stimg_rg16unorm", 4);
    }
    // 3138: comp_stimg_rgba16unorm
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3138_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3138_comp_stimg_rgba16unorm", 4);
    }
    // 3139: comp_stimg_r8uint
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Uint width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3139_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3139_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; 
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3139_comp_stimg_r8uint", 4);
    }
    // 3140: comp_stimg_rgba8uint
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Uint width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3140_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3140_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; 
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3140_comp_stimg_rgba8uint", 4);
    }
    // 3141: comp_stimg_rgba8sint
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Sint width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3141_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3141_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; 
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3141_comp_stimg_rgba8sint", 4);
    }
    // 3142: comp_stimg_r16uint
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Uint width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3142_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3142_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; 
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3142_comp_stimg_r16uint", 4);
    }
    // 3143: comp_stimg_rgba16uint
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Uint width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3143_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3143_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; 
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3143_comp_stimg_rgba16uint", 4);
    }
    // 3144: comp_stimg_rgba16sint
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Sint width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3144_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3144_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; 
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3144_comp_stimg_rgba16sint", 4);
    }
    // 3145: comp_stimg_r32uint
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3145_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3145_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; 
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3145_comp_stimg_r32uint", 4);
    }
    // 3146: comp_stimg_r32sint
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Sint width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3146_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3146_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; 
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3146_comp_stimg_r32sint", 4);
    }
    // 3147: comp_stimg_rgba32uint
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Uint width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3147_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3147_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; 
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3147_comp_stimg_rgba32uint", 4);
    }
    // 3148: comp_stimg_rgba32sint
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Sint width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3148_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3148_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; 
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3148_comp_stimg_rgba32sint", 4);
    }
    // 3149: mrt_rgba8_rgba16f
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA16Float);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3149_mrt_rgba8_rgba16f", 4);
    }
    // 3150: mrt_rgba16f_r32f
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatR32Float);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatR32Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3150_mrt_rgba16f_r32f", 4);
    }
    // 3151: mrt_r16u_rg16u
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatR16Unorm);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRG16Unorm);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatR16Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRG16Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3151_mrt_r16u_rg16u", 4);
    }
    // 3152: mrt_bgra8_rgba8srgb
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatBGRA8Unorm);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm_sRGB);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm_sRGB;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3152_mrt_bgra8_rgba8srgb", 4);
    }
    // 3153: mrt_rgb10a2_rg11b10f
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGB10A2Unorm);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRG11B10Float);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGB10A2Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRG11B10Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3153_mrt_rgb10a2_rg11b10f", 4);
    }
    // 3154: mrt_rg8_rgba16unorm
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatRG8Unorm);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA16Unorm);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRG8Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3154_mrt_rg8_rgba16unorm", 4);
    }
    // 3155: mrt_r8_rg16f
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatR8Unorm);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRG16Float);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatR8Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRG16Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3155_mrt_r8_rg16f", 4);
    }
    // 3156: mrt_r32f_rg32f
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatR32Float);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRG32Float);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatR32Float;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRG32Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3156_mrt_r32f_rg32f", 4);
    }
    // 3157: mrt_rgba8_rgba8_rgba8
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> m2 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w71"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_mrt3_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        rpd.colorAttachments[2].texture = m2; rpd.colorAttachments[2].loadAction = MTLLoadActionClear; rpd.colorAttachments[2].storeAction = MTLStoreActionStore; rpd.colorAttachments[2].clearColor = MTLClearColorMake(0.5,0.50,0.50,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1]; [r1 setFragmentTexture:m2 atIndex:2];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3157_mrt_rgba8_rgba8_rgba8", 4);
    }
    // 3158: mrt_r8_rg8_rgba16f
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatR8Unorm);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRG8Unorm);
        id<MTLTexture> m2 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA16Float);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w71"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatR8Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRG8Unorm;
        rp.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_mrt3_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        rpd.colorAttachments[2].texture = m2; rpd.colorAttachments[2].loadAction = MTLLoadActionClear; rpd.colorAttachments[2].storeAction = MTLStoreActionStore; rpd.colorAttachments[2].clearColor = MTLClearColorMake(0.5,0.50,0.50,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1]; [r1 setFragmentTexture:m2 atIndex:2];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3158_mrt_r8_rg8_rgba16f", 4);
    }
    // 3159: mrt_r16f_rg16f_rgba32f
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatR16Float);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRG16Float);
        id<MTLTexture> m2 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA32Float);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w71"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatR16Float;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRG16Float;
        rp.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA32Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_mrt3_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        rpd.colorAttachments[2].texture = m2; rpd.colorAttachments[2].loadAction = MTLLoadActionClear; rpd.colorAttachments[2].storeAction = MTLStoreActionStore; rpd.colorAttachments[2].clearColor = MTLClearColorMake(0.5,0.50,0.50,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1]; [r1 setFragmentTexture:m2 atIndex:2];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3159_mrt_r16f_rg16f_rgba32f", 4);
    }
    // 3160: mrt_bgra8_rgb10a2_r32f
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatBGRA8Unorm);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGB10A2Unorm);
        id<MTLTexture> m2 = make_rt_w71(dev, 32, 32, MTLPixelFormatR32Float);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w71"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRGB10A2Unorm;
        rp.colorAttachments[2].pixelFormat = MTLPixelFormatR32Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_mrt3_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        rpd.colorAttachments[2].texture = m2; rpd.colorAttachments[2].loadAction = MTLLoadActionClear; rpd.colorAttachments[2].storeAction = MTLStoreActionStore; rpd.colorAttachments[2].clearColor = MTLClearColorMake(0.5,0.50,0.50,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1]; [r1 setFragmentTexture:m2 atIndex:2];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3160_mrt_bgra8_rgb10a2_r32f", 4);
    }
    // 3161: mrt_rgba8x4
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> m2 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> m3 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_w71"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[3].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_mrt4_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        rpd.colorAttachments[2].texture = m2; rpd.colorAttachments[2].loadAction = MTLLoadActionClear; rpd.colorAttachments[2].storeAction = MTLStoreActionStore; rpd.colorAttachments[2].clearColor = MTLClearColorMake(0.5,0.50,0.50,1);
        rpd.colorAttachments[3].texture = m3; rpd.colorAttachments[3].loadAction = MTLLoadActionClear; rpd.colorAttachments[3].storeAction = MTLStoreActionStore; rpd.colorAttachments[3].clearColor = MTLClearColorMake(0.7,0.65,0.35,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1]; [r1 setFragmentTexture:m2 atIndex:2]; [r1 setFragmentTexture:m3 atIndex:3];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3161_mrt_rgba8x4", 4);
    }
    // 3162: mrt_r8_rg8_rgba8_rgba16f
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatR8Unorm);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRG8Unorm);
        id<MTLTexture> m2 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> m3 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA16Float);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_w71"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatR8Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRG8Unorm;
        rp.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[3].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_mrt4_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        rpd.colorAttachments[2].texture = m2; rpd.colorAttachments[2].loadAction = MTLLoadActionClear; rpd.colorAttachments[2].storeAction = MTLStoreActionStore; rpd.colorAttachments[2].clearColor = MTLClearColorMake(0.5,0.50,0.50,1);
        rpd.colorAttachments[3].texture = m3; rpd.colorAttachments[3].loadAction = MTLLoadActionClear; rpd.colorAttachments[3].storeAction = MTLStoreActionStore; rpd.colorAttachments[3].clearColor = MTLClearColorMake(0.7,0.65,0.35,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1]; [r1 setFragmentTexture:m2 atIndex:2]; [r1 setFragmentTexture:m3 atIndex:3];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3162_mrt_r8_rg8_rgba8_rgba16f", 4);
    }
    // 3163: mrt_r16f_rg16f_rgba16f_r32f
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatR16Float);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRG16Float);
        id<MTLTexture> m2 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> m3 = make_rt_w71(dev, 32, 32, MTLPixelFormatR32Float);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_w71"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatR16Float;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRG16Float;
        rp.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA16Float;
        rp.colorAttachments[3].pixelFormat = MTLPixelFormatR32Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_mrt4_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        rpd.colorAttachments[2].texture = m2; rpd.colorAttachments[2].loadAction = MTLLoadActionClear; rpd.colorAttachments[2].storeAction = MTLStoreActionStore; rpd.colorAttachments[2].clearColor = MTLClearColorMake(0.5,0.50,0.50,1);
        rpd.colorAttachments[3].texture = m3; rpd.colorAttachments[3].loadAction = MTLLoadActionClear; rpd.colorAttachments[3].storeAction = MTLStoreActionStore; rpd.colorAttachments[3].clearColor = MTLClearColorMake(0.7,0.65,0.35,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1]; [r1 setFragmentTexture:m2 atIndex:2]; [r1 setFragmentTexture:m3 atIndex:3];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3163_mrt_r16f_rg16f_rgba16f_r32f", 4);
    }
    // 3164: mrt_partial_out_1of2
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3164_mrt_partial_out_1of2", 4);
    }
    // 3165: mrt_partial_out_1of3
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> m2 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_mrt3_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        rpd.colorAttachments[2].texture = m2; rpd.colorAttachments[2].loadAction = MTLLoadActionClear; rpd.colorAttachments[2].storeAction = MTLStoreActionStore; rpd.colorAttachments[2].clearColor = MTLClearColorMake(0.5,0.50,0.50,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1]; [r1 setFragmentTexture:m2 atIndex:2];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3165_mrt_partial_out_1of3", 4);
    }
    // 3166: mrt_partial_out_1of4
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> m2 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> m3 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[3].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_mrt4_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        rpd.colorAttachments[2].texture = m2; rpd.colorAttachments[2].loadAction = MTLLoadActionClear; rpd.colorAttachments[2].storeAction = MTLStoreActionStore; rpd.colorAttachments[2].clearColor = MTLClearColorMake(0.5,0.50,0.50,1);
        rpd.colorAttachments[3].texture = m3; rpd.colorAttachments[3].loadAction = MTLLoadActionClear; rpd.colorAttachments[3].storeAction = MTLStoreActionStore; rpd.colorAttachments[3].clearColor = MTLClearColorMake(0.7,0.65,0.35,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1]; [r1 setFragmentTexture:m2 atIndex:2]; [r1 setFragmentTexture:m3 atIndex:3];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3166_mrt_partial_out_1of4", 4);
    }
    // 3167: mrt_mixed_clear_load_2a
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA16Float);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3167_mrt_mixed_clear_load_2a", 4);
    }
    // 3168: mrt_mixed_clear_load_2b
    {
        id<MTLTexture> m0 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> m1 = make_rt_w71(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_w71"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.20,0.80,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.3,0.35,0.65,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3168_mrt_mixed_clear_load_2b", 4);
    }
    // 3169: comp_rmw_r32f_1pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3169_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_r_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 1; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3169_comp_rmw_r32f_1pass", 4);
    }
    // 3170: comp_rmw_rg32f_1pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG32Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3170_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rg_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 1; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3170_comp_rmw_rg32f_1pass", 4);
    }
    // 3171: comp_rmw_rgba32f_1pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3171_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 1; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3171_comp_rmw_rgba32f_1pass", 4);
    }
    // 3172: comp_rmw_rgba16f_1pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3172_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 1; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3172_comp_rmw_rgba16f_1pass", 4);
    }
    // 3173: comp_rmw_rgba8_1pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3173_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 1; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3173_comp_rmw_rgba8_1pass", 4);
    }
    // 3174: comp_rmw_r32f_2pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3174_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_r_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 2; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3174_comp_rmw_r32f_2pass", 4);
    }
    // 3175: comp_rmw_rg32f_2pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG32Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3175_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rg_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 2; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3175_comp_rmw_rg32f_2pass", 4);
    }
    // 3176: comp_rmw_rgba32f_2pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3176_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 2; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3176_comp_rmw_rgba32f_2pass", 4);
    }
    // 3177: comp_rmw_rgba16f_2pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3177_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 2; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3177_comp_rmw_rgba16f_2pass", 4);
    }
    // 3178: comp_rmw_rgba8_2pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3178_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 2; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3178_comp_rmw_rgba8_2pass", 4);
    }
    // 3179: comp_rmw_r32f_3pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3179_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_r_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 3; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3179_comp_rmw_r32f_3pass", 4);
    }
    // 3180: comp_rmw_rg32f_3pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG32Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3180_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rg_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 3; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3180_comp_rmw_rg32f_3pass", 4);
    }
    // 3181: comp_rmw_rgba32f_3pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3181_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 3; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3181_comp_rmw_rgba32f_3pass", 4);
    }
    // 3182: comp_rmw_rgba16f_3pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3182_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 3; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3182_comp_rmw_rgba16f_3pass", 4);
    }
    // 3183: comp_rmw_rgba8_3pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3183_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 3; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3183_comp_rmw_rgba8_3pass", 4);
    }
    // 3184: comp_rmw_r32f_4pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3184_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_r_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 4; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3184_comp_rmw_r32f_4pass", 4);
    }
    // 3185: comp_rmw_rg32f_4pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG32Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3185_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rg_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 4; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3185_comp_rmw_rg32f_4pass", 4);
    }
    // 3186: comp_rmw_rgba32f_4pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3186_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 4; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3186_comp_rmw_rgba32f_4pass", 4);
    }
    // 3187: comp_rmw_rgba16f_4pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3187_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 4; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3187_comp_rmw_rgba16f_4pass", 4);
    }
    // 3188: comp_rmw_rgba8_4pass
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w71(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLComputePipelineState> cps = make_cps_w71(dev, lib, @"cs_t3188_w71");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_rgba_w71", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:make_rpd_w71(tex, MTLClearColorMake(0.1,0.15,0.2,1))] endEncoding];
        for (int p = 0; p < 4; ++p) {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w71(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3188_comp_rmw_rgba8_4pass", 4);
    }
}
