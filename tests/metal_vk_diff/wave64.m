// Wave 64 (auto-generated high-coverage Metal-vs-Vulkan differential tests)

static id<MTLTexture> make_rt_w64(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w64(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w64(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w64] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w64] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave64_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w64(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0,0,0,1))];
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


    // 2429: rp_blend_add_srca_invsrca
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorSourceAlpha; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.3,0.6,0.8,0.7))];
        [re setBlendColorRed:0.4f green:0.7f blue:0.2f alpha:0.6f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2429_rp_blend_add_srca_invsrca", 4);
    }
    // 2430: rp_blend_add_one_one
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.3,0.6,0.8,0.7))];
        [re setBlendColorRed:0.4f green:0.7f blue:0.2f alpha:0.6f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2430_rp_blend_add_one_one", 4);
    }
    // 2431: rp_blend_add_dstc_zero
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorDestinationColor; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorZero;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorDestinationColor; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.3,0.6,0.8,0.7))];
        [re setBlendColorRed:0.4f green:0.7f blue:0.2f alpha:0.6f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2431_rp_blend_add_dstc_zero", 4);
    }
    // 2432: rp_blend_add_invdstc_srcc
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOneMinusDestinationColor; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorSourceColor;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOneMinusDestinationColor; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorSourceColor;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.3,0.6,0.8,0.7))];
        [re setBlendColorRed:0.4f green:0.7f blue:0.2f alpha:0.6f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2432_rp_blend_add_invdstc_srcc", 4);
    }
    // 2433: rp_blend_add_dsta_invdsta
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorDestinationAlpha; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusDestinationAlpha;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorDestinationAlpha; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusDestinationAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.3,0.6,0.8,0.7))];
        [re setBlendColorRed:0.4f green:0.7f blue:0.2f alpha:0.6f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2433_rp_blend_add_dsta_invdsta", 4);
    }
    // 2434: rp_blend_add_invsrcc_srca
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOneMinusSourceColor; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorSourceAlpha;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOneMinusSourceColor; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorSourceAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.3,0.6,0.8,0.7))];
        [re setBlendColorRed:0.4f green:0.7f blue:0.2f alpha:0.6f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2434_rp_blend_add_invsrcc_srca", 4);
    }
    // 2435: rp_blend_add_srcasat_one
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlphaSaturated; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorSourceAlphaSaturated; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.3,0.6,0.8,0.7))];
        [re setBlendColorRed:0.4f green:0.7f blue:0.2f alpha:0.6f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2435_rp_blend_add_srcasat_one", 4);
    }
    // 2436: rp_blend_add_blendc_invblendc
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorBlendColor; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusBlendColor;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.3,0.6,0.8,0.7))];
        [re setBlendColorRed:0.4f green:0.7f blue:0.2f alpha:0.6f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2436_rp_blend_add_blendc_invblendc", 4);
    }
    // 2437: rp_blend_add_blenda_invblenda
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendAlpha; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorBlendAlpha; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.3,0.6,0.8,0.7))];
        [re setBlendColorRed:0.4f green:0.7f blue:0.2f alpha:0.6f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2437_rp_blend_add_blenda_invblenda", 4);
    }
    // 2438: rp_blend_sub_one_one
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationSubtract; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationSubtract;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.3,0.6,0.8,0.7))];
        [re setBlendColorRed:0.4f green:0.7f blue:0.2f alpha:0.6f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2438_rp_blend_sub_one_one", 4);
    }
    // 2439: rp_blend_sub_srca_dsta
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationSubtract; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationSubtract;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorDestinationAlpha;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorSourceAlpha; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorDestinationAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.3,0.6,0.8,0.7))];
        [re setBlendColorRed:0.4f green:0.7f blue:0.2f alpha:0.6f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2439_rp_blend_sub_srca_dsta", 4);
    }
    // 2440: rp_blend_revsub_one_one
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationReverseSubtract; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationReverseSubtract;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.3,0.6,0.8,0.7))];
        [re setBlendColorRed:0.4f green:0.7f blue:0.2f alpha:0.6f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2440_rp_blend_revsub_one_one", 4);
    }
    // 2441: rp_blend_revsub_invsrca_one
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationReverseSubtract; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationReverseSubtract;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.3,0.6,0.8,0.7))];
        [re setBlendColorRed:0.4f green:0.7f blue:0.2f alpha:0.6f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2441_rp_blend_revsub_invsrca_one", 4);
    }
    // 2442: rp_blend_min_one_one
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationMin; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMin;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.3,0.6,0.8,0.7))];
        [re setBlendColorRed:0.4f green:0.7f blue:0.2f alpha:0.6f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2442_rp_blend_min_one_one", 4);
    }
    // 2443: rp_blend_max_one_one
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationMax; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMax;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.3,0.6,0.8,0.7))];
        [re setBlendColorRed:0.4f green:0.7f blue:0.2f alpha:0.6f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2443_rp_blend_max_one_one", 4);
    }
    // 2444: rp_blend_add_zero_srcc
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd; rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorZero; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorSourceColor;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorZero; rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorSourceColor;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.3,0.6,0.8,0.7))];
        [re setBlendColorRed:0.4f green:0.7f blue:0.2f alpha:0.6f];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2444_rp_blend_add_zero_srcc", 4);
    }
    // 2445: rp_depth_cmp_never
    {
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *d0 = [MTLDepthStencilDescriptor new]; d0.depthCompareFunction = MTLCompareFunctionAlways; d0.depthWriteEnabled = YES;
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new]; d1.depthCompareFunction = MTLCompareFunctionNever; d1.depthWriteEnabled = YES;
        id<MTLDepthStencilState> s0 = [dev newDepthStencilStateWithDescriptor:d0], s1 = [dev newDepthStencilStateWithDescriptor:d1];
        const float q0[6*8] = { -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.8f,1,
                                 -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f, 0.8f,0.5f,1, 0.2f,0.3f,0.8f,1,-0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.8f,1 };
        const float q1[6*8] = { -0.6f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f,0.6f,0.3f,1, 0.9f,0.2f,0.2f,1,
                                 -0.6f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f, 0.6f,0.3f,1, 0.9f,0.2f,0.2f,1,-0.6f,0.6f,0.3f,1, 0.9f,0.2f,0.2f,1 };
        const float q2[6*8] = {  0.0f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f,0.6f,0.5f,1, 0.2f,0.9f,0.3f,1,
                                  0.0f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f, 0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.0f,0.6f,0.5f,1, 0.2f,0.9f,0.3f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:s0]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s1]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setVertexBuffer:b2 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2445_rp_depth_cmp_never", 4);
    }
    // 2446: rp_depth_cmp_less
    {
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *d0 = [MTLDepthStencilDescriptor new]; d0.depthCompareFunction = MTLCompareFunctionAlways; d0.depthWriteEnabled = YES;
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new]; d1.depthCompareFunction = MTLCompareFunctionLess; d1.depthWriteEnabled = YES;
        id<MTLDepthStencilState> s0 = [dev newDepthStencilStateWithDescriptor:d0], s1 = [dev newDepthStencilStateWithDescriptor:d1];
        const float q0[6*8] = { -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.8f,1,
                                 -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f, 0.8f,0.5f,1, 0.2f,0.3f,0.8f,1,-0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.8f,1 };
        const float q1[6*8] = { -0.6f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f,0.6f,0.3f,1, 0.9f,0.2f,0.2f,1,
                                 -0.6f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f, 0.6f,0.3f,1, 0.9f,0.2f,0.2f,1,-0.6f,0.6f,0.3f,1, 0.9f,0.2f,0.2f,1 };
        const float q2[6*8] = {  0.0f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f,0.6f,0.5f,1, 0.2f,0.9f,0.3f,1,
                                  0.0f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f, 0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.0f,0.6f,0.5f,1, 0.2f,0.9f,0.3f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:s0]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s1]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setVertexBuffer:b2 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2446_rp_depth_cmp_less", 4);
    }
    // 2447: rp_depth_cmp_equal
    {
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *d0 = [MTLDepthStencilDescriptor new]; d0.depthCompareFunction = MTLCompareFunctionAlways; d0.depthWriteEnabled = YES;
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new]; d1.depthCompareFunction = MTLCompareFunctionEqual; d1.depthWriteEnabled = YES;
        id<MTLDepthStencilState> s0 = [dev newDepthStencilStateWithDescriptor:d0], s1 = [dev newDepthStencilStateWithDescriptor:d1];
        const float q0[6*8] = { -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.8f,1,
                                 -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f, 0.8f,0.5f,1, 0.2f,0.3f,0.8f,1,-0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.8f,1 };
        const float q1[6*8] = { -0.6f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f,0.6f,0.3f,1, 0.9f,0.2f,0.2f,1,
                                 -0.6f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f, 0.6f,0.3f,1, 0.9f,0.2f,0.2f,1,-0.6f,0.6f,0.3f,1, 0.9f,0.2f,0.2f,1 };
        const float q2[6*8] = {  0.0f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f,0.6f,0.5f,1, 0.2f,0.9f,0.3f,1,
                                  0.0f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f, 0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.0f,0.6f,0.5f,1, 0.2f,0.9f,0.3f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:s0]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s1]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setVertexBuffer:b2 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2447_rp_depth_cmp_equal", 4);
    }
    // 2448: rp_depth_cmp_lessequal
    {
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *d0 = [MTLDepthStencilDescriptor new]; d0.depthCompareFunction = MTLCompareFunctionAlways; d0.depthWriteEnabled = YES;
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new]; d1.depthCompareFunction = MTLCompareFunctionLessEqual; d1.depthWriteEnabled = YES;
        id<MTLDepthStencilState> s0 = [dev newDepthStencilStateWithDescriptor:d0], s1 = [dev newDepthStencilStateWithDescriptor:d1];
        const float q0[6*8] = { -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.8f,1,
                                 -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f, 0.8f,0.5f,1, 0.2f,0.3f,0.8f,1,-0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.8f,1 };
        const float q1[6*8] = { -0.6f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f,0.6f,0.3f,1, 0.9f,0.2f,0.2f,1,
                                 -0.6f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f, 0.6f,0.3f,1, 0.9f,0.2f,0.2f,1,-0.6f,0.6f,0.3f,1, 0.9f,0.2f,0.2f,1 };
        const float q2[6*8] = {  0.0f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f,0.6f,0.5f,1, 0.2f,0.9f,0.3f,1,
                                  0.0f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f, 0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.0f,0.6f,0.5f,1, 0.2f,0.9f,0.3f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:s0]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s1]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setVertexBuffer:b2 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2448_rp_depth_cmp_lessequal", 4);
    }
    // 2449: rp_depth_cmp_greater
    {
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *d0 = [MTLDepthStencilDescriptor new]; d0.depthCompareFunction = MTLCompareFunctionAlways; d0.depthWriteEnabled = YES;
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new]; d1.depthCompareFunction = MTLCompareFunctionGreater; d1.depthWriteEnabled = YES;
        id<MTLDepthStencilState> s0 = [dev newDepthStencilStateWithDescriptor:d0], s1 = [dev newDepthStencilStateWithDescriptor:d1];
        const float q0[6*8] = { -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.8f,1,
                                 -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f, 0.8f,0.5f,1, 0.2f,0.3f,0.8f,1,-0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.8f,1 };
        const float q1[6*8] = { -0.6f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f,0.6f,0.3f,1, 0.9f,0.2f,0.2f,1,
                                 -0.6f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f, 0.6f,0.3f,1, 0.9f,0.2f,0.2f,1,-0.6f,0.6f,0.3f,1, 0.9f,0.2f,0.2f,1 };
        const float q2[6*8] = {  0.0f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f,0.6f,0.5f,1, 0.2f,0.9f,0.3f,1,
                                  0.0f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f, 0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.0f,0.6f,0.5f,1, 0.2f,0.9f,0.3f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:s0]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s1]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setVertexBuffer:b2 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2449_rp_depth_cmp_greater", 4);
    }
    // 2450: rp_depth_cmp_notequal
    {
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *d0 = [MTLDepthStencilDescriptor new]; d0.depthCompareFunction = MTLCompareFunctionAlways; d0.depthWriteEnabled = YES;
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new]; d1.depthCompareFunction = MTLCompareFunctionNotEqual; d1.depthWriteEnabled = YES;
        id<MTLDepthStencilState> s0 = [dev newDepthStencilStateWithDescriptor:d0], s1 = [dev newDepthStencilStateWithDescriptor:d1];
        const float q0[6*8] = { -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.8f,1,
                                 -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f, 0.8f,0.5f,1, 0.2f,0.3f,0.8f,1,-0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.8f,1 };
        const float q1[6*8] = { -0.6f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f,0.6f,0.3f,1, 0.9f,0.2f,0.2f,1,
                                 -0.6f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f, 0.6f,0.3f,1, 0.9f,0.2f,0.2f,1,-0.6f,0.6f,0.3f,1, 0.9f,0.2f,0.2f,1 };
        const float q2[6*8] = {  0.0f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f,0.6f,0.5f,1, 0.2f,0.9f,0.3f,1,
                                  0.0f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f, 0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.0f,0.6f,0.5f,1, 0.2f,0.9f,0.3f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:s0]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s1]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setVertexBuffer:b2 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2450_rp_depth_cmp_notequal", 4);
    }
    // 2451: rp_depth_cmp_greaterequal
    {
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *d0 = [MTLDepthStencilDescriptor new]; d0.depthCompareFunction = MTLCompareFunctionAlways; d0.depthWriteEnabled = YES;
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new]; d1.depthCompareFunction = MTLCompareFunctionGreaterEqual; d1.depthWriteEnabled = YES;
        id<MTLDepthStencilState> s0 = [dev newDepthStencilStateWithDescriptor:d0], s1 = [dev newDepthStencilStateWithDescriptor:d1];
        const float q0[6*8] = { -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.8f,1,
                                 -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f, 0.8f,0.5f,1, 0.2f,0.3f,0.8f,1,-0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.8f,1 };
        const float q1[6*8] = { -0.6f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f,0.6f,0.3f,1, 0.9f,0.2f,0.2f,1,
                                 -0.6f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f, 0.6f,0.3f,1, 0.9f,0.2f,0.2f,1,-0.6f,0.6f,0.3f,1, 0.9f,0.2f,0.2f,1 };
        const float q2[6*8] = {  0.0f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f,0.6f,0.5f,1, 0.2f,0.9f,0.3f,1,
                                  0.0f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f, 0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.0f,0.6f,0.5f,1, 0.2f,0.9f,0.3f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:s0]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s1]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setVertexBuffer:b2 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2451_rp_depth_cmp_greaterequal", 4);
    }
    // 2452: rp_depth_cmp_always
    {
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *d0 = [MTLDepthStencilDescriptor new]; d0.depthCompareFunction = MTLCompareFunctionAlways; d0.depthWriteEnabled = YES;
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new]; d1.depthCompareFunction = MTLCompareFunctionAlways; d1.depthWriteEnabled = YES;
        id<MTLDepthStencilState> s0 = [dev newDepthStencilStateWithDescriptor:d0], s1 = [dev newDepthStencilStateWithDescriptor:d1];
        const float q0[6*8] = { -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.8f,1,
                                 -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.8f,1, 0.8f, 0.8f,0.5f,1, 0.2f,0.3f,0.8f,1,-0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.8f,1 };
        const float q1[6*8] = { -0.6f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f,0.6f,0.3f,1, 0.9f,0.2f,0.2f,1,
                                 -0.6f,-0.6f,0.3f,1, 0.9f,0.2f,0.2f,1, 0.0f, 0.6f,0.3f,1, 0.9f,0.2f,0.2f,1,-0.6f,0.6f,0.3f,1, 0.9f,0.2f,0.2f,1 };
        const float q2[6*8] = {  0.0f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f,0.6f,0.5f,1, 0.2f,0.9f,0.3f,1,
                                  0.0f,-0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.6f, 0.6f,0.5f,1, 0.2f,0.9f,0.3f,1, 0.0f,0.6f,0.5f,1, 0.2f,0.9f,0.3f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:s0]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s1]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setVertexBuffer:b2 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2452_rp_depth_cmp_always", 4);
    }
    // 2453: rp_stencil_op_keep
    {
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], s_t = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f,0.8f,0,1, 0.2f,0.9f,0.5f,1,
                                 -0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f, 0.8f,0,1, 0.2f,0.9f,0.5f,1,-0.8f,0.8f,0,1, 0.2f,0.9f,0.5f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 2;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:7]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s_t]; [re setStencilReferenceValue:2]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2453_rp_stencil_op_keep", 4);
    }
    // 2454: rp_stencil_op_zero
    {
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationZero;
        dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], s_t = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f,0.8f,0,1, 0.2f,0.9f,0.5f,1,
                                 -0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f, 0.8f,0,1, 0.2f,0.9f,0.5f,1,-0.8f,0.8f,0,1, 0.2f,0.9f,0.5f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 5;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:7]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s_t]; [re setStencilReferenceValue:0]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2454_rp_stencil_op_zero", 4);
    }
    // 2455: rp_stencil_op_replace
    {
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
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
        dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], s_t = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f,0.8f,0,1, 0.2f,0.9f,0.5f,1,
                                 -0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f, 0.8f,0,1, 0.2f,0.9f,0.5f,1,-0.8f,0.8f,0,1, 0.2f,0.9f,0.5f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 1;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:7]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s_t]; [re setStencilReferenceValue:7]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2455_rp_stencil_op_replace", 4);
    }
    // 2456: rp_stencil_op_incrementclamp
    {
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
        dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], s_t = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f,0.8f,0,1, 0.2f,0.9f,0.5f,1,
                                 -0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f, 0.8f,0,1, 0.2f,0.9f,0.5f,1,-0.8f,0.8f,0,1, 0.2f,0.9f,0.5f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 254;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:7]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s_t]; [re setStencilReferenceValue:255]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2456_rp_stencil_op_incrementclamp", 4);
    }
    // 2457: rp_stencil_op_decrementclamp
    {
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationDecrementClamp;
        dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], s_t = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f,0.8f,0,1, 0.2f,0.9f,0.5f,1,
                                 -0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f, 0.8f,0,1, 0.2f,0.9f,0.5f,1,-0.8f,0.8f,0,1, 0.2f,0.9f,0.5f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:7]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s_t]; [re setStencilReferenceValue:0]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2457_rp_stencil_op_decrementclamp", 4);
    }
    // 2458: rp_stencil_op_invert
    {
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationInvert;
        dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], s_t = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f,0.8f,0,1, 0.2f,0.9f,0.5f,1,
                                 -0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f, 0.8f,0,1, 0.2f,0.9f,0.5f,1,-0.8f,0.8f,0,1, 0.2f,0.9f,0.5f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 15;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:7]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s_t]; [re setStencilReferenceValue:240]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2458_rp_stencil_op_invert", 4);
    }
    // 2459: rp_stencil_op_incrementwrap
    {
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], s_t = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f,0.8f,0,1, 0.2f,0.9f,0.5f,1,
                                 -0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f, 0.8f,0,1, 0.2f,0.9f,0.5f,1,-0.8f,0.8f,0,1, 0.2f,0.9f,0.5f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 255;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:7]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s_t]; [re setStencilReferenceValue:0]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2459_rp_stencil_op_incrementwrap", 4);
    }
    // 2460: rp_stencil_op_decrementwrap
    {
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationDecrementWrap;
        dw.backFaceStencil = dw.frontFaceStencil;
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> sw = [dev newDepthStencilStateWithDescriptor:dw], s_t = [dev newDepthStencilStateWithDescriptor:dt];
        const float q0[6*8] = { -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1,
                                 -0.5f,-0.5f,0,1, 0.2f,0.2f,0.3f,1, 0.5f, 0.5f,0,1, 0.2f,0.2f,0.3f,1,-0.5f,0.5f,0,1, 0.2f,0.2f,0.3f,1 };
        const float q1[6*8] = { -0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f,0.8f,0,1, 0.2f,0.9f,0.5f,1,
                                 -0.8f,-0.8f,0,1, 0.2f,0.9f,0.5f,1, 0.8f, 0.8f,0,1, 0.2f,0.9f,0.5f,1,-0.8f,0.8f,0,1, 0.2f,0.9f,0.5f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:sw]; [re setStencilReferenceValue:7]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s_t]; [re setStencilReferenceValue:255]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2460_rp_stencil_op_decrementwrap", 4);
    }
    run_comp_u32("cs_t2461_w64", 16, 16, 16, "2461_comp_cfg_switch16_fallthrough");
    run_comp_u32("cs_t2462_w64", 16, 16, 16, "2462_comp_cfg_nested_3loops_break_continue");
    run_comp_u32("cs_t2463_w64", 16, 16, 16, "2463_comp_cfg_early_return_branches");
    run_comp_u32("cs_t2464_w64", 16, 16, 16, "2464_comp_cfg_deep_if_else_ladder_10");
    run_comp_u32("cs_t2465_w64", 16, 16, 16, "2465_comp_cfg_loop_carried_phi_vec4_i64");
    run_fs("fs_t2466_w64", "2466_frag_cfg_switch16_grad");
    run_fs("fs_t2467_w64", "2467_frag_cfg_nested_while_dowhile_discard");
    run_fs("fs_t2468_w64", "2468_frag_cfg_4_noinline_helpers_chain");
    run_fs("fs_t2469_w64", "2469_frag_cfg_negative_switch_cases");
    run_fs("fs_t2470_w64", "2470_frag_cfg_short_circuit_and_or");
    // 2471: comp_func_const_bool_int_uint_float
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool fb = true; int32_t fi = -37; uint32_t fu = 13u; float ff = 1.75f;
        [fcv setConstantValue:&fb type:MTLDataTypeBool atIndex:600];
        [fcv setConstantValue:&fi type:MTLDataTypeInt atIndex:601];
        [fcv setConstantValue:&fu type:MTLDataTypeUInt atIndex:602];
        [fcv setConstantValue:&ff type:MTLDataTypeFloat atIndex:603];
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_t2471_w64" constantValues:fcv error:nil];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:nil];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2471_comp_func_const_bool_int_uint_float", ob, 16);
    }
    // 2472: frag_func_const_dead_branch_and_vec4
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool en = true; float col[4] = { 0.8f, 0.6f, 0.9f, 1.0f };
        [fcv setConstantValue:&en type:MTLDataTypeBool atIndex:604];
        [fcv setConstantValue:col type:MTLDataTypeFloat4 atIndex:605];
        id<MTLFunction> ff = [lib newFunctionWithName:@"fs_t2472_w64" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = ff;
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2472_frag_func_const_dead_branch_and_vec4", 4);
    }
    // 2473: rp_topo_points_with_point_size
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_t2473_w64", @"fs_t2473_w64", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:16]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2473_rp_topo_points_with_point_size", 4);
    }
    // 2474: rp_topo_triangle_strip_4_quads
    {
        const float strip[4*8] = {
            -0.75f,-0.75f,0,1, 0.9f,0.2f,0.2f,1,  0.75f,-0.75f,0,1, 0.2f,0.9f,0.2f,1,
            -0.75f, 0.75f,0,1, 0.2f,0.3f,0.9f,1,  0.75f, 0.75f,0,1, 0.9f,0.8f,0.2f,1,
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:strip length:sizeof(strip) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2474_rp_topo_triangle_strip_4_quads", 4);
    }
    // 2475: rp_mrt3_per_att_blend_and_writemask
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_t2475_w64"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha; rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[1].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskBlue;
        rp.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.colorAttachments[2].blendingEnabled = YES;
        rp.colorAttachments[2].rgbBlendOperation = MTLBlendOperationMax; rp.colorAttachments[2].sourceRGBBlendFactor = MTLBlendFactorOne; rp.colorAttachments[2].destinationRGBBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rd_t2475_w64", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> m0 = make_rt_w64(dev,32,32,MTLPixelFormatRGBA8Unorm), m1 = make_rt_w64(dev,32,32,MTLPixelFormatRGBA8Unorm), m2 = make_rt_w64(dev,32,32,MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w64(dev,64,64,MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.2,0.4,0.6,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.1,0.8,0.1,1);
        rpd.colorAttachments[2].texture = m2; rpd.colorAttachments[2].loadAction = MTLLoadActionClear; rpd.colorAttachments[2].storeAction = MTLStoreActionStore; rpd.colorAttachments[2].clearColor = MTLClearColorMake(0.5,0.2,0.5,1);
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:m0 atIndex:0]; [r1 setFragmentTexture:m1 atIndex:1]; [r1 setFragmentTexture:m2 atIndex:2];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2475_rp_mrt3_per_att_blend_and_writemask", 4);
    }
    // 2476: blit_fill_and_copy_buf_slices
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 256); memset(b1.contents, 0, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(0, 64) value:0x11];
        [be fillBuffer:b0 range:NSMakeRange(64, 64) value:0x5A];
        [be fillBuffer:b0 range:NSMakeRange(128, 64) value:0xA5];
        [be fillBuffer:b0 range:NSMakeRange(192, 64) value:0xEE];
        [be copyFromBuffer:b0 sourceOffset:16 toBuffer:b1 destinationOffset:0 size:96];
        [be copyFromBuffer:b0 sourceOffset:144 toBuffer:b1 destinationOffset:96 size:96];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2476_blit_fill_and_copy_buf_slices", b1, 48);
    }
    // 2477: blit_copy_tex2d_subregion_to_2darray_slice1
    {
        MTLTextureDescriptor *ds = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        ds.usage = MTLTextureUsageShaderRead; id<MTLTexture> src = [dev newTextureWithDescriptor:ds];
        uint8_t px[64*4]; for (int i=0;i<64;++i){px[i*4]=(uint8_t)(i*4); px[i*4+1]=(uint8_t)(255-i*4); px[i*4+2]=180; px[i*4+3]=255;}
        [src replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];
        MTLTextureDescriptor *da = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        da.textureType = MTLTextureType2DArray; da.arrayLength = 2; da.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:da];
        uint8_t bg[64*4]; for (int i=0;i<64;++i){bg[i*4]=30;bg[i*4+1]=60;bg[i*4+2]=120;bg[i*4+3]=255;}
        for (int s=0;s<2;++s) [arr replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:(NSUInteger)s withBytes:bg bytesPerRow:32 bytesPerImage:256];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2da_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(2,2,0) sourceSize:MTLSizeMake(4,4,1)
                  toTexture:arr destinationSlice:1 destinationLevel:0 destinationOrigin:MTLOriginMake(1,1,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:arr atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2477_blit_copy_tex2d_subregion_to_2darray_slice1", 4);
    }
    // 2478: blit_copy_tex2d_mip0_to_mip1_cross_level
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t m0[16*16*4], m1[8*8*4], m2[4*4*4];
        for (int i=0;i<256;++i){m0[i*4]=220;m0[i*4+1]=40;m0[i*4+2]=40;m0[i*4+3]=255;}
        for (int i=0;i<64;++i){m1[i*4]=40;m1[i*4+1]=220;m1[i*4+2]=40;m1[i*4+3]=255;}
        for (int i=0;i<16;++i){m2[i*4]=40;m2[i*4+1]=60;m2[i*4+2]=230;m2[i*4+3]=255;}
        [tex replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:m0 bytesPerRow:64];
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:1 withBytes:m1 bytesPerRow:32];
        [tex replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:2 withBytes:m2 bytesPerRow:16];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_mip_4quad_w59", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,4,1)
                  toTexture:tex destinationSlice:0 destinationLevel:1 destinationOrigin:MTLOriginMake(2,2,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2478_blit_copy_tex2d_mip0_to_mip1_cross_level", 4);
    }
    // 2479: blit_copy_buf_to_3d_tex_and_sample
    {
        uint8_t src[4*4*4*4];
        for (int z=0;z<4;++z) for (int y=0;y<4;++y) for (int x=0;x<4;++x) {
            int i = ((z*4+y)*4+x)*4;
            src[i]= (uint8_t)(x*64); src[i+1]=(uint8_t)(y*64); src[i+2]=(uint8_t)(z*80); src[i+3]=255;
        }
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3.width = 4; d3.height = 4; d3.depth = 4; d3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t2479_w64", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:16 sourceBytesPerImage:64 sourceSize:MTLSizeMake(4,4,4)
                 toTexture:t3 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t3 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2479_blit_copy_buf_to_3d_tex_and_sample", 4);
    }
    // 2480: e2e_comp_gen_vbo_and_ibo_then_draw_indexed
    {
        id<MTLBuffer> vb = [dev newBufferWithLength:4*32 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithLength:6*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w64(dev, lib, @"cs_t2480_w64");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:vb offset:0 atIndex:0]; [ce setBuffer:ib offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(4,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2480_e2e_comp_gen_vbo_and_ibo_then_draw_indexed", 4);
    }
    // 2481: e2e_render_to_tex_comp_blur_then_present
    {
        id<MTLTexture> t0 = make_rt_w64(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        d1.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:d1];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLComputePipelineState> cps = make_cps_w64(dev, lib, @"cs_t2481_w64");
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(t0, MTLClearColorMake(0,0,0,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2481_e2e_render_to_tex_comp_blur_then_present", 4);
    }
    // 2482: e2e_multi_cmdbuf_chained_compute_to_render
    {
        float init_v[8*4]; for (int i=0;i<8;++i){init_v[i*4]=i/8.0f; init_v[i*4+1]=1.0f-i/8.0f; init_v[i*4+2]=0.2f; init_v[i*4+3]=1.0f;}
        id<MTLBuffer> buf = [dev newBufferWithBytes:init_v length:sizeof(init_v) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w64(dev, lib, @"cs_t2482_w64");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t2482_w64", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        // 3 separate command buffers chained
        id<MTLCommandBuffer> cbs[2];
        for (int pass = 0; pass < 2; ++pass) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:buf offset:0 atIndex:0];
            [ce dispatchThreads:MTLSizeMake(8,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)]; [ce endEncoding]; [cb commit];
            cbs[pass] = cb;
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentBuffer:buf offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        [cbs[0] waitUntilCompleted]; [cbs[1] waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2482_e2e_multi_cmdbuf_chained_compute_to_render", 4);
    }
    // 2483: e2e_render_msaa4_depth_resolve_and_sample
    {
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample; md.sampleCount = 4; md.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:md];
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.textureType = MTLTextureType2DMultisample; dd.sampleCount = 4; dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> md_dep = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"]; rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; rp.rasterSampleCount = 4;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        const float q0[6*8] = { -0.75f,-0.75f,0.6f,1, 0.2f,0.4f,0.9f,1, 0.75f,-0.75f,0.6f,1, 0.2f,0.4f,0.9f,1, 0.75f,0.75f,0.6f,1, 0.2f,0.4f,0.9f,1,
                                -0.75f,-0.75f,0.6f,1, 0.2f,0.4f,0.9f,1, 0.75f, 0.75f,0.6f,1, 0.2f,0.4f,0.9f,1,-0.75f,0.75f,0.6f,1, 0.2f,0.4f,0.9f,1 };
        const float q1[6*8] = { -0.5f,-0.5f,0.3f,1, 0.9f,0.6f,0.2f,1, 0.5f,-0.5f,0.3f,1, 0.9f,0.6f,0.2f,1, 0.5f,0.5f,0.3f,1, 0.9f,0.6f,0.2f,1,
                                -0.5f,-0.5f,0.3f,1, 0.9f,0.6f,0.2f,1, 0.5f, 0.5f,0.3f,1, 0.9f,0.6f,0.2f,1,-0.5f,0.5f,0.3f,1, 0.9f,0.6f,0.2f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = ms; rpd.colorAttachments[0].resolveTexture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.05,0.05,0.08,1);
        rpd.depthAttachment.texture = md_dep; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setDepthStencilState:dss];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2483_e2e_render_msaa4_depth_resolve_and_sample", 4);
    }
    // 2484: e2e_vertex_setbytes_and_frag_setbytes_multi_draws
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_t2484_w64", @"fs_t2484_w64", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso];
        for (int i = 0; i < 4; ++i) {
            float prm[8] = { -0.8f + (i & 1) * 0.85f, -0.8f + (i >> 1) * 0.85f, 0.75f, 0.75f,
                             0.2f + i * 0.25f, 0.9f - i * 0.2f, 0.5f, 1.0f };
            float tint[4] = { 1.0f, 0.8f + (i & 1) * 0.2f, 0.9f, 1.0f };
            [re setVertexBytes:prm length:sizeof(prm) atIndex:0];
            [re setFragmentBytes:tint length:sizeof(tint) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2484_e2e_vertex_setbytes_and_frag_setbytes_multi_draws", 4);
    }
    // 2485: e2e_comp_setbytes_and_indirect_like_chain
    {
        uint32_t cfg[4] = { 29u, 17u, 0xA5A5u, 1u };
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLComputePipelineState> cps = make_cps_w64(dev, lib, @"cs_t2485_w64");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBytes:cfg length:sizeof(cfg) atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2485_e2e_comp_setbytes_and_indirect_like_chain", ob, 16);
    }
    // 2486: e2e_comp_particle_sim_to_instanced_render
    {
        typedef struct { float pos[2]; float vel[2]; float col[4]; } PW64;
        PW64 ps[9];
        for (int i=0;i<9;++i) {
            ps[i] = (PW64){{-0.6f + (i%3)*0.6f, -0.5f + (i/3)*0.5f}, {(i%3 - 1)*0.2f, 0.3f}, {0.2f+0.1f*i, 0.9f-0.08f*i, 0.4f, 1.0f}};
        }
        id<MTLBuffer> pb = [dev newBufferWithBytes:ps length:sizeof(ps) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w64(dev, lib, @"cs_t2486_w64");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_t2486_w64", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:pb offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(9,1,1) threadsPerThreadgroup:MTLSizeMake(9,1,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:pb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:9]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2486_e2e_comp_particle_sim_to_instanced_render", 4);
    }
    // 2487: e2e_hdr_bloom_threshold_blur_composite
    {
        id<MTLTexture> hdr = make_rt_w64(dev, 32, 32, MTLPixelFormatRGBA16Float);
        MTLTextureDescriptor *bd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:32 height:32 mipmapped:NO];
        bd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> bloom = [dev newTextureWithDescriptor:bd];
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_hdr_scene_w58", MTLPixelFormatRGBA16Float, nil, nil);
        id<MTLComputePipelineState> cps = make_cps_w64(dev, lib, @"cs_t2487_w64");
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_t2487_w64", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(hdr, MTLClearColorMake(0,0,0,1))];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:hdr atIndex:0]; [ce setTexture:bloom atIndex:1];
        [ce dispatchThreads:MTLSizeMake(32,32,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:hdr atIndex:0]; [r1 setFragmentTexture:bloom atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2487_e2e_hdr_bloom_threshold_blur_composite", 4);
    }
    // 2488: e2e_2500th_milestone_pbr_shadow_cubemap_post
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:16 height:16 mipmapped:NO];
        dd.usage = MTLTextureUsageShaderRead; id<MTLTexture> sh = [dev newTextureWithDescriptor:dd];
        float dp[256]; for (int y=0;y<16;++y) for (int x=0;x<16;++x) dp[y*16+x] = ((x > 4 && x < 12 && y > 4 && y < 12) ? 0.3f : 0.8f);
        [sh replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:dp bytesPerRow:64];
        MTLTextureDescriptor *dc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:4 mipmapped:NO];
        dc.usage = MTLTextureUsageShaderRead; id<MTLTexture> env = [dev newTextureWithDescriptor:dc];
        for (int f=0;f<6;++f) {
            uint8_t px[64]; for (int i=0;i<16;++i){px[i*4]=(uint8_t)(60+f*30);px[i*4+1]=(uint8_t)(200-f*25);px[i*4+2]=220;px[i*4+3]=255;}
            [env replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 slice:(NSUInteger)f withBytes:px bytesPerRow:16 bytesPerImage:64];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t2488_w64", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w64(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w64(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:sh atIndex:0]; [re setFragmentTexture:env atIndex:1];
        [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2488_e2e_2500th_milestone_pbr_shadow_cubemap_post", 4);
    }
}
