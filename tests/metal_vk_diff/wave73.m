// Wave 73 (+100 tests; Waves 65..74 = +1,000 -> 3,500 TOTAL)

static id<MTLTexture> make_rt_w73(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w73(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w73(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w73] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w73] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave73_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w73(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0,0,0,1))];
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


    // 3289: rp_writemask_0x0
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].writeMask = (MTLColorWriteMask)0;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.2,0.4,0.6,0.8))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3289_rp_writemask_0x0", 4);
    }
    // 3290: rp_writemask_0x1
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].writeMask = (MTLColorWriteMask)1;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.2,0.4,0.6,0.8))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3290_rp_writemask_0x1", 4);
    }
    // 3291: rp_writemask_0x2
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].writeMask = (MTLColorWriteMask)2;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.2,0.4,0.6,0.8))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3291_rp_writemask_0x2", 4);
    }
    // 3292: rp_writemask_0x3
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].writeMask = (MTLColorWriteMask)3;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.2,0.4,0.6,0.8))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3292_rp_writemask_0x3", 4);
    }
    // 3293: rp_writemask_0x4
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].writeMask = (MTLColorWriteMask)4;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.2,0.4,0.6,0.8))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3293_rp_writemask_0x4", 4);
    }
    // 3294: rp_writemask_0x5
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].writeMask = (MTLColorWriteMask)5;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.2,0.4,0.6,0.8))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3294_rp_writemask_0x5", 4);
    }
    // 3295: rp_writemask_0x6
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].writeMask = (MTLColorWriteMask)6;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.2,0.4,0.6,0.8))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3295_rp_writemask_0x6", 4);
    }
    // 3296: rp_writemask_0x7
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].writeMask = (MTLColorWriteMask)7;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.2,0.4,0.6,0.8))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3296_rp_writemask_0x7", 4);
    }
    // 3297: rp_writemask_0x8
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].writeMask = (MTLColorWriteMask)8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.2,0.4,0.6,0.8))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3297_rp_writemask_0x8", 4);
    }
    // 3298: rp_writemask_0x9
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].writeMask = (MTLColorWriteMask)9;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.2,0.4,0.6,0.8))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3298_rp_writemask_0x9", 4);
    }
    // 3299: rp_writemask_0xa
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].writeMask = (MTLColorWriteMask)10;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.2,0.4,0.6,0.8))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3299_rp_writemask_0xa", 4);
    }
    // 3300: rp_writemask_0xb
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].writeMask = (MTLColorWriteMask)11;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.2,0.4,0.6,0.8))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3300_rp_writemask_0xb", 4);
    }
    // 3301: rp_writemask_0xc
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].writeMask = (MTLColorWriteMask)12;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.2,0.4,0.6,0.8))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3301_rp_writemask_0xc", 4);
    }
    // 3302: rp_writemask_0xd
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].writeMask = (MTLColorWriteMask)13;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.2,0.4,0.6,0.8))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3302_rp_writemask_0xd", 4);
    }
    // 3303: rp_writemask_0xe
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].writeMask = (MTLColorWriteMask)14;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.2,0.4,0.6,0.8))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3303_rp_writemask_0xe", 4);
    }
    // 3304: rp_writemask_0xf
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].writeMask = (MTLColorWriteMask)15;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.2,0.4,0.6,0.8))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3304_rp_writemask_0xf", 4);
    }
    // 3305: rp_blend_combo_00
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3305_rp_blend_combo_00", 4);
    }
    // 3306: rp_blend_combo_01
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationSubtract;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3306_rp_blend_combo_01", 4);
    }
    // 3307: rp_blend_combo_02
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationReverseSubtract;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceColor; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceColor;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3307_rp_blend_combo_02", 4);
    }
    // 3308: rp_blend_combo_03
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMin;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorDestinationColor; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusDestinationColor;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3308_rp_blend_combo_03", 4);
    }
    // 3309: rp_blend_combo_04
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMax;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorDestinationAlpha; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusDestinationAlpha;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3309_rp_blend_combo_04", 4);
    }
    // 3310: rp_blend_combo_05
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationSubtract; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorSourceAlpha;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3310_rp_blend_combo_05", 4);
    }
    // 3311: rp_blend_combo_06
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationSubtract; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationReverseSubtract;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorDestinationAlpha;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorSourceAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3311_rp_blend_combo_06", 4);
    }
    // 3312: rp_blend_combo_07
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationReverseSubtract; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3312_rp_blend_combo_07", 4);
    }
    // 3313: rp_blend_combo_08
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationReverseSubtract; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMin;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3313_rp_blend_combo_08", 4);
    }
    // 3314: rp_blend_combo_09
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationMin; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMax;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3314_rp_blend_combo_09", 4);
    }
    // 3315: rp_blend_combo_10
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationMax; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMin;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3315_rp_blend_combo_10", 4);
    }
    // 3316: rp_blend_combo_11
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorBlendAlpha; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3316_rp_blend_combo_11", 4);
    }
    // 3317: rp_blend_combo_12
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOneMinusBlendColor; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorBlendColor;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOneMinusBlendAlpha; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorBlendAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3317_rp_blend_combo_12", 4);
    }
    // 3318: rp_blend_combo_13
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlphaSaturated; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3318_rp_blend_combo_13", 4);
    }
    // 3319: rp_blend_combo_14
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorZero; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorDestinationColor;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorZero; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorDestinationAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3319_rp_blend_combo_14", 4);
    }
    // 3320: rp_blend_combo_15
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorZero;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3320_rp_blend_combo_15", 4);
    }
    // 3321: rp_blend_combo_16
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorZero; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorZero; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3321_rp_blend_combo_16", 4);
    }
    // 3322: rp_blend_combo_17
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorDestinationColor; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorSourceColor;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorDestinationAlpha; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorSourceAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3322_rp_blend_combo_17", 4);
    }
    // 3323: rp_blend_combo_18
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOneMinusSourceColor; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusDestinationColor;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusDestinationAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3323_rp_blend_combo_18", 4);
    }
    // 3324: rp_blend_combo_19
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationSubtract; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationSubtract;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorSourceColor;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorBlendAlpha; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorSourceAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3324_rp_blend_combo_19", 4);
    }
    // 3325: rp_blend_combo_20
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationReverseSubtract; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationReverseSubtract;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorBlendAlpha;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3325_rp_blend_combo_20", 4);
    }
    // 3326: rp_blend_combo_21
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMax;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendAlpha; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3326_rp_blend_combo_21", 4);
    }
    // 3327: rp_blend_combo_22
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationMin; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorSourceAlpha; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3327_rp_blend_combo_22", 4);
    }
    // 3328: rp_blend_combo_23
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationMax; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationSubtract;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorSourceAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.3,0.5,0.7,0.6))];
        [re setBlendColorRed:0.4f green:0.8f blue:0.3f alpha:0.5f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3328_rp_blend_combo_23", 4);
    }
    // 3329: rp_stencil_cmp_never_m0
    {
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.frontFaceStencil.writeMask = 255; dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNever;
        dt.frontFaceStencil.readMask = 255; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], st_s = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1,
                                 -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.5f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 3;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:st_s]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3329_rp_stencil_cmp_never_m0", 4);
    }
    // 3330: rp_stencil_cmp_never_m1
    {
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.frontFaceStencil.writeMask = 7; dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNever;
        dt.frontFaceStencil.readMask = 15; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], st_s = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1,
                                 -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.5f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 3;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:st_s]; [re setStencilReferenceValue:245]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3330_rp_stencil_cmp_never_m1", 4);
    }
    // 3331: rp_stencil_cmp_less_m0
    {
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.frontFaceStencil.writeMask = 255; dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionLess;
        dt.frontFaceStencil.readMask = 255; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], st_s = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1,
                                 -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.5f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 3;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:st_s]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3331_rp_stencil_cmp_less_m0", 4);
    }
    // 3332: rp_stencil_cmp_less_m1
    {
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.frontFaceStencil.writeMask = 7; dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionLess;
        dt.frontFaceStencil.readMask = 15; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], st_s = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1,
                                 -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.5f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 3;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:st_s]; [re setStencilReferenceValue:245]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3332_rp_stencil_cmp_less_m1", 4);
    }
    // 3333: rp_stencil_cmp_equal_m0
    {
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.frontFaceStencil.writeMask = 255; dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dt.frontFaceStencil.readMask = 255; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], st_s = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1,
                                 -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.5f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 3;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:st_s]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3333_rp_stencil_cmp_equal_m0", 4);
    }
    // 3334: rp_stencil_cmp_equal_m1
    {
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.frontFaceStencil.writeMask = 7; dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dt.frontFaceStencil.readMask = 15; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], st_s = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1,
                                 -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.5f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 3;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:st_s]; [re setStencilReferenceValue:245]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3334_rp_stencil_cmp_equal_m1", 4);
    }
    // 3335: rp_stencil_cmp_lessequal_m0
    {
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.frontFaceStencil.writeMask = 255; dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionLessEqual;
        dt.frontFaceStencil.readMask = 255; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], st_s = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1,
                                 -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.5f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 3;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:st_s]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3335_rp_stencil_cmp_lessequal_m0", 4);
    }
    // 3336: rp_stencil_cmp_lessequal_m1
    {
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.frontFaceStencil.writeMask = 7; dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionLessEqual;
        dt.frontFaceStencil.readMask = 15; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], st_s = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1,
                                 -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.5f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 3;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:st_s]; [re setStencilReferenceValue:245]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3336_rp_stencil_cmp_lessequal_m1", 4);
    }
    // 3337: rp_stencil_cmp_greater_m0
    {
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.frontFaceStencil.writeMask = 255; dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionGreater;
        dt.frontFaceStencil.readMask = 255; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], st_s = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1,
                                 -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.5f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 3;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:st_s]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3337_rp_stencil_cmp_greater_m0", 4);
    }
    // 3338: rp_stencil_cmp_greater_m1
    {
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.frontFaceStencil.writeMask = 7; dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionGreater;
        dt.frontFaceStencil.readMask = 15; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], st_s = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1,
                                 -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.5f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 3;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:st_s]; [re setStencilReferenceValue:245]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3338_rp_stencil_cmp_greater_m1", 4);
    }
    // 3339: rp_stencil_cmp_notequal_m0
    {
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.frontFaceStencil.writeMask = 255; dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        dt.frontFaceStencil.readMask = 255; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], st_s = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1,
                                 -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.5f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 3;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:st_s]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3339_rp_stencil_cmp_notequal_m0", 4);
    }
    // 3340: rp_stencil_cmp_notequal_m1
    {
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.frontFaceStencil.writeMask = 7; dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        dt.frontFaceStencil.readMask = 15; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], st_s = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1,
                                 -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.5f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 3;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:st_s]; [re setStencilReferenceValue:245]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3340_rp_stencil_cmp_notequal_m1", 4);
    }
    // 3341: rp_stencil_cmp_greaterequal_m0
    {
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.frontFaceStencil.writeMask = 255; dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionGreaterEqual;
        dt.frontFaceStencil.readMask = 255; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], st_s = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1,
                                 -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.5f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 3;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:st_s]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3341_rp_stencil_cmp_greaterequal_m0", 4);
    }
    // 3342: rp_stencil_cmp_greaterequal_m1
    {
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.frontFaceStencil.writeMask = 7; dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionGreaterEqual;
        dt.frontFaceStencil.readMask = 15; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], st_s = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1,
                                 -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.5f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 3;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:st_s]; [re setStencilReferenceValue:245]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3342_rp_stencil_cmp_greaterequal_m1", 4);
    }
    // 3343: rp_stencil_cmp_always_m0
    {
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.frontFaceStencil.writeMask = 255; dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dt.frontFaceStencil.readMask = 255; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], st_s = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1,
                                 -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.5f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 3;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:st_s]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3343_rp_stencil_cmp_always_m0", 4);
    }
    // 3344: rp_stencil_cmp_always_m1
    {
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.frontFaceStencil.writeMask = 7; dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dt.frontFaceStencil.readMask = 15; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], st_s = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1,
                                 -0.8f,-0.8f,0,1, 0.9f,0.5f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.5f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.5f,0.2f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 3;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:5]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:st_s]; [re setStencilReferenceValue:245]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3344_rp_stencil_cmp_always_m1", 4);
    }
    // 3345: rp_cull_none_wind_ccw
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        const float ccw[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.2f,0.2f,1,
                                  -0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.2f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.2f,0.2f,1 };
        const float cw[6*8]  = { -0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1,
                                  -0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1,-0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:ccw length:sizeof(ccw) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:cw  length:sizeof(cw)  options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3345_rp_cull_none_wind_ccw", 4);
    }
    // 3346: rp_cull_none_wind_cw
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        const float ccw[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.2f,0.2f,1,
                                  -0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.2f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.2f,0.2f,1 };
        const float cw[6*8]  = { -0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1,
                                  -0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1,-0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:ccw length:sizeof(ccw) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:cw  length:sizeof(cw)  options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3346_rp_cull_none_wind_cw", 4);
    }
    // 3347: rp_cull_front_wind_ccw
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        const float ccw[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.2f,0.2f,1,
                                  -0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.2f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.2f,0.2f,1 };
        const float cw[6*8]  = { -0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1,
                                  -0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1,-0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:ccw length:sizeof(ccw) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:cw  length:sizeof(cw)  options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeFront];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3347_rp_cull_front_wind_ccw", 4);
    }
    // 3348: rp_cull_front_wind_cw
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        const float ccw[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.2f,0.2f,1,
                                  -0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.2f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.2f,0.2f,1 };
        const float cw[6*8]  = { -0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1,
                                  -0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1,-0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:ccw length:sizeof(ccw) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:cw  length:sizeof(cw)  options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeFront];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3348_rp_cull_front_wind_cw", 4);
    }
    // 3349: rp_cull_back_wind_ccw
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        const float ccw[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.2f,0.2f,1,
                                  -0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.2f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.2f,0.2f,1 };
        const float cw[6*8]  = { -0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1,
                                  -0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1,-0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:ccw length:sizeof(ccw) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:cw  length:sizeof(cw)  options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeBack];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3349_rp_cull_back_wind_ccw", 4);
    }
    // 3350: rp_cull_back_wind_cw
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        const float ccw[6*8] = { -0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f,0.8f,0,1, 0.9f,0.2f,0.2f,1,
                                  -0.8f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, 0.8f, 0.8f,0,1, 0.9f,0.2f,0.2f,1,-0.8f,0.8f,0,1, 0.9f,0.2f,0.2f,1 };
        const float cw[6*8]  = { -0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1,
                                  -0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1,-0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:ccw length:sizeof(ccw) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:cw  length:sizeof(cw)  options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeBack];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3350_rp_cull_back_wind_cw", 4);
    }
    // 3351: rp_scissor_0_0_32x32
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.08,0.08,0.12,1))];
        [re setRenderPipelineState:pso]; [re setScissorRect:(MTLScissorRect){0,0,32,32}];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3351_rp_scissor_0_0_32x32", 4);
    }
    // 3352: rp_scissor_32_0_32x32
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.08,0.08,0.12,1))];
        [re setRenderPipelineState:pso]; [re setScissorRect:(MTLScissorRect){32,0,32,32}];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3352_rp_scissor_32_0_32x32", 4);
    }
    // 3353: rp_scissor_0_32_32x32
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.08,0.08,0.12,1))];
        [re setRenderPipelineState:pso]; [re setScissorRect:(MTLScissorRect){0,32,32,32}];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3353_rp_scissor_0_32_32x32", 4);
    }
    // 3354: rp_scissor_32_32_32x32
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.08,0.08,0.12,1))];
        [re setRenderPipelineState:pso]; [re setScissorRect:(MTLScissorRect){32,32,32,32}];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3354_rp_scissor_32_32_32x32", 4);
    }
    // 3355: rp_scissor_16_16_32x32
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.08,0.08,0.12,1))];
        [re setRenderPipelineState:pso]; [re setScissorRect:(MTLScissorRect){16,16,32,32}];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3355_rp_scissor_16_16_32x32", 4);
    }
    // 3356: rp_scissor_8_24_48x16
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.08,0.08,0.12,1))];
        [re setRenderPipelineState:pso]; [re setScissorRect:(MTLScissorRect){8,24,48,16}];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3356_rp_scissor_8_24_48x16", 4);
    }
    // 3357: rp_viewport_0_0_32x64
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.08,0.08,0.12,1))];
        [re setRenderPipelineState:pso]; [re setViewport:(MTLViewport){0,0,32,64,0,1}];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3357_rp_viewport_0_0_32x64", 4);
    }
    // 3358: rp_viewport_32_0_32x64
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.08,0.08,0.12,1))];
        [re setRenderPipelineState:pso]; [re setViewport:(MTLViewport){32,0,32,64,0,1}];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3358_rp_viewport_32_0_32x64", 4);
    }
    // 3359: rp_viewport_0_0_64x32
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.08,0.08,0.12,1))];
        [re setRenderPipelineState:pso]; [re setViewport:(MTLViewport){0,0,64,32,0,1}];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3359_rp_viewport_0_0_64x32", 4);
    }
    // 3360: rp_viewport_0_32_64x32
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.08,0.08,0.12,1))];
        [re setRenderPipelineState:pso]; [re setViewport:(MTLViewport){0,32,64,32,0,1}];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3360_rp_viewport_0_32_64x32", 4);
    }
    // 3361: rp_viewport_16_16_32x32
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.08,0.08,0.12,1))];
        [re setRenderPipelineState:pso]; [re setViewport:(MTLViewport){16,16,32,32,0,1}];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3361_rp_viewport_16_16_32x32", 4);
    }
    // 3362: rp_viewport_8_8_48x48
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.08,0.08,0.12,1))];
        [re setRenderPipelineState:pso]; [re setViewport:(MTLViewport){8,8,48,48,0,1}];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3362_rp_viewport_8_8_48x48", 4);
    }
    // 3363: rp_inst_ic4_bi0_sr1
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_inst_steprate2_w59"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1 };
        const float cols[8][4] = { {0.9f,0.1f,0.1f,1},{0.1f,0.9f,0.2f,1},{0.2f,0.4f,0.95f,1},{0.95f,0.8f,0.1f,1},{0.8f,0.2f,0.9f,1},{0.2f,0.9f,0.9f,1},{0.9f,0.5f,0.2f,1},{0.7f,0.7f,0.7f,1} };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4 baseInstance:0]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3363_rp_inst_ic4_bi0_sr1", 4);
    }
    // 3364: rp_inst_ic6_bi1_sr1
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_inst_steprate2_w59"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1 };
        const float cols[8][4] = { {0.9f,0.1f,0.1f,1},{0.1f,0.9f,0.2f,1},{0.2f,0.4f,0.95f,1},{0.95f,0.8f,0.1f,1},{0.8f,0.2f,0.9f,1},{0.2f,0.9f,0.9f,1},{0.9f,0.5f,0.2f,1},{0.7f,0.7f,0.7f,1} };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:6 baseInstance:1]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3364_rp_inst_ic6_bi1_sr1", 4);
    }
    // 3365: rp_inst_ic4_bi2_sr1
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_inst_steprate2_w59"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1 };
        const float cols[8][4] = { {0.9f,0.1f,0.1f,1},{0.1f,0.9f,0.2f,1},{0.2f,0.4f,0.95f,1},{0.95f,0.8f,0.1f,1},{0.8f,0.2f,0.9f,1},{0.2f,0.9f,0.9f,1},{0.9f,0.5f,0.2f,1},{0.7f,0.7f,0.7f,1} };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4 baseInstance:2]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3365_rp_inst_ic4_bi2_sr1", 4);
    }
    // 3366: rp_inst_ic6_bi0_sr2
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 2;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_inst_steprate2_w59"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1 };
        const float cols[8][4] = { {0.9f,0.1f,0.1f,1},{0.1f,0.9f,0.2f,1},{0.2f,0.4f,0.95f,1},{0.95f,0.8f,0.1f,1},{0.8f,0.2f,0.9f,1},{0.2f,0.9f,0.9f,1},{0.9f,0.5f,0.2f,1},{0.7f,0.7f,0.7f,1} };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:6 baseInstance:0]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3366_rp_inst_ic6_bi0_sr2", 4);
    }
    // 3367: rp_inst_ic6_bi1_sr2
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 2;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_inst_steprate2_w59"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1 };
        const float cols[8][4] = { {0.9f,0.1f,0.1f,1},{0.1f,0.9f,0.2f,1},{0.2f,0.4f,0.95f,1},{0.95f,0.8f,0.1f,1},{0.8f,0.2f,0.9f,1},{0.2f,0.9f,0.9f,1},{0.9f,0.5f,0.2f,1},{0.7f,0.7f,0.7f,1} };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:6 baseInstance:1]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3367_rp_inst_ic6_bi1_sr2", 4);
    }
    // 3368: rp_inst_ic4_bi2_sr2
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 2;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_inst_steprate2_w59"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1 };
        const float cols[8][4] = { {0.9f,0.1f,0.1f,1},{0.1f,0.9f,0.2f,1},{0.2f,0.4f,0.95f,1},{0.95f,0.8f,0.1f,1},{0.8f,0.2f,0.9f,1},{0.2f,0.9f,0.9f,1},{0.9f,0.5f,0.2f,1},{0.7f,0.7f,0.7f,1} };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4 baseInstance:2]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3368_rp_inst_ic4_bi2_sr2", 4);
    }
    // 3369: vert_fmt_float
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 4; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3369_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        float v[6]={0.2f,0.8f,0.5f,0.2f,0.5f,0.9f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3369_vert_fmt_float", 4);
    }
    // 3370: vert_fmt_float2
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3370_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        float v[12]={0.2f,0.8f, 0.8f,0.2f, 0.5f,0.9f, 0.2f,0.8f, 0.5f,0.9f, 0.9f,0.5f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3370_vert_fmt_float2", 4);
    }
    // 3371: vert_fmt_float3
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat3; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 12; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3371_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        float v[18]={0.9f,0.2f,0.2f, 0.2f,0.9f,0.2f, 0.2f,0.2f,0.9f, 0.9f,0.2f,0.2f, 0.2f,0.2f,0.9f, 0.9f,0.9f,0.2f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3371_vert_fmt_float3", 4);
    }
    // 3372: vert_fmt_float4
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3372_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        float v[24]={0.9f,0.2f,0.2f,1, 0.2f,0.9f,0.2f,1, 0.2f,0.2f,0.9f,1, 0.9f,0.2f,0.2f,1, 0.2f,0.2f,0.9f,1, 0.9f,0.9f,0.2f,1};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3372_vert_fmt_float4", 4);
    }
    // 3373: vert_fmt_half2
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatHalf2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 4; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3373_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        uint16_t v[12]={0x3C00,0x3400, 0x3400,0x3C00, 0x3800,0x3800, 0x3C00,0x3400, 0x3800,0x3800, 0x3C00,0x3C00};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3373_vert_fmt_half2", 4);
    }
    // 3374: vert_fmt_half4
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatHalf4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3374_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        uint16_t v[24]={0x3C00,0x3400,0x3400,0x3C00, 0x3400,0x3C00,0x3400,0x3C00, 0x3400,0x3400,0x3C00,0x3C00, 0x3C00,0x3400,0x3400,0x3C00, 0x3400,0x3400,0x3C00,0x3C00, 0x3C00,0x3C00,0x3400,0x3C00};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3374_vert_fmt_half4", 4);
    }
    // 3375: vert_fmt_uchar4norm
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 4; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3375_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        uint8_t v[24]={240,40,40,255, 40,240,40,255, 40,40,240,255, 240,40,40,255, 40,40,240,255, 240,240,40,255};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3375_vert_fmt_uchar4norm", 4);
    }
    // 3376: vert_fmt_char4norm
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 4; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3376_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        int8_t v[24]={100,-100,0,127, -100,100,0,127, 0,-100,100,127, 100,-100,0,127, 0,-100,100,127, 80,80,-80,127};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3376_vert_fmt_char4norm", 4);
    }
    // 3377: vert_fmt_ushort2norm
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatUShort2Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 4; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3377_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        uint16_t v[12]={60000,10000, 10000,60000, 40000,40000, 60000,10000, 40000,40000, 50000,20000};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3377_vert_fmt_ushort2norm", 4);
    }
    // 3378: vert_fmt_short2norm
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatShort2Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 4; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3378_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        int16_t v[12]={28000,-20000, -20000,28000, 10000,10000, 28000,-20000, 10000,10000, -10000,25000};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3378_vert_fmt_short2norm", 4);
    }
    // 3379: vert_fmt_ushort4norm
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatUShort4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3379_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        uint16_t v[24]={60000,10000,10000,65535, 10000,60000,10000,65535, 10000,10000,60000,65535, 60000,10000,10000,65535, 10000,10000,60000,65535, 50000,50000,10000,65535};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3379_vert_fmt_ushort4norm", 4);
    }
    // 3380: vert_fmt_short4norm
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatShort4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3380_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        int16_t v[24]={25000,-25000,0,32767, -25000,25000,0,32767, 0,-25000,25000,32767, 25000,-25000,0,32767, 0,-25000,25000,32767, 20000,20000,-20000,32767};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3380_vert_fmt_short4norm", 4);
    }
    // 3381: vert_fmt_int
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatInt; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 4; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3381_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        int32_t v[6]={-80, 80, 20, -80, 20, 60};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3381_vert_fmt_int", 4);
    }
    // 3382: vert_fmt_uint
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatUInt; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 4; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3382_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        uint32_t v[6]={30, 230, 120, 30, 120, 200};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3382_vert_fmt_uint", 4);
    }
    // 3383: vert_fmt_int2
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatInt2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3383_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        int32_t v[12]={-80,80, 80,-80, 20,40, -80,80, 20,40, 60,60};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3383_vert_fmt_int2", 4);
    }
    // 3384: vert_fmt_uint2
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatUInt2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3384_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        uint32_t v[12]={30,220, 220,30, 120,180, 30,220, 120,180, 200,100};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3384_vert_fmt_uint2", 4);
    }
    // 3385: vert_fmt_uchar4
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatUChar4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 4; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3385_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        uint8_t v[24]={230,40,40,255, 40,230,40,255, 40,40,230,255, 230,40,40,255, 40,40,230,255, 220,220,40,255};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3385_vert_fmt_uchar4", 4);
    }
    // 3386: vert_fmt_char4
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatChar4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 4; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3386_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        int8_t v[24]={100,-100,0,127, -100,100,0,127, 0,-100,100,127, 100,-100,0,127, 0,-100,100,127, 80,80,-80,127};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3386_vert_fmt_char4", 4);
    }
    // 3387: vert_fmt_ushort2
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatUShort2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 4; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3387_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        uint16_t v[12]={900,100, 100,900, 500,500, 900,100, 500,500, 800,300};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3387_vert_fmt_ushort2", 4);
    }
    // 3388: vert_fmt_short2
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatShort2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 4; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_t3388_w73"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -0.75f,-0.75f, 0.75f,-0.75f, 0.75f,0.75f, -0.75f,-0.75f, 0.75f,0.75f, -0.75f,0.75f };
        int16_t v[12]={400,-400, -400,400, 100,200, 400,-400, 100,200, -200,300};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w73(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w73(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3388_vert_fmt_short2", 4);
    }
}
