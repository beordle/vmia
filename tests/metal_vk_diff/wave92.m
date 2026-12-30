// Wave 92 (+100 tests; Stencil Algorithms, Render-to-Mip, Render-to-2DArray/3D & Depth Shadow Pass)

static id<MTLTexture> make_rt_w92(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w92(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w92(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w92] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w92] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave92_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w92(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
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
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:1u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5189_rp_stencil_replace_eq_00", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:2u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5190_rp_stencil_replace_neq_01", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionGreater;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:3u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5191_rp_stencil_incwrap_gt_02", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationInvert;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:1u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5192_rp_stencil_invert_neq_03", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionGreaterEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:2u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5193_rp_stencil_incclamp_ge_04", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:3u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5194_rp_stencil_replace_eq_05", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:1u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5195_rp_stencil_replace_neq_06", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionGreater;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:2u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5196_rp_stencil_incwrap_gt_07", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationInvert;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:3u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5197_rp_stencil_invert_neq_08", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionGreaterEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:1u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5198_rp_stencil_incclamp_ge_09", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:2u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5199_rp_stencil_replace_eq_10", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:3u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5200_rp_stencil_replace_neq_11", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionGreater;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:1u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5201_rp_stencil_incwrap_gt_12", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationInvert;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:2u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5202_rp_stencil_invert_neq_13", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionGreaterEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:3u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5203_rp_stencil_incclamp_ge_14", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:1u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5204_rp_stencil_replace_eq_15", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:2u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5205_rp_stencil_replace_neq_16", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionGreater;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:3u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5206_rp_stencil_incwrap_gt_17", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationInvert;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:1u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5207_rp_stencil_invert_neq_18", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionGreaterEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:2u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5208_rp_stencil_incclamp_ge_19", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:3u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5209_rp_stencil_replace_eq_20", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:1u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5210_rp_stencil_replace_neq_21", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionGreater;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:2u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5211_rp_stencil_incwrap_gt_22", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationInvert;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:3u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5212_rp_stencil_invert_neq_23", 4);
    }
    {
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionGreaterEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rpd = make_rpd_w92(rt, MTLClearColorMake(0.1,0.1,0.15,1));
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        float z1[4] = {0.0f, 0.0f, 0.5f, 0.5f}, z2[4] = {0.0f, 0.0f, 0.9f, 0.9f};
        float c1[4] = {0.2f, 0.3f, 0.8f, 1.0f}, c2[4] = {0.95f, 0.5f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setStencilReferenceValue:1u];
        [re setDepthStencilState:s1]; [re setVertexBytes:z1 length:16 atIndex:0]; [re setFragmentBytes:c1 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s2]; [re setVertexBytes:z2 length:16 atIndex:0]; [re setFragmentBytes:c2 length:16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5213_rp_stencil_incclamp_ge_24", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5214_rp_render_mip0_00", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5215_rp_render_mip1_01", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {2.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5216_rp_render_mip2_02", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5217_rp_render_mip0_03", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5218_rp_render_mip1_04", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {2.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5219_rp_render_mip2_05", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5220_rp_render_mip0_06", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5221_rp_render_mip1_07", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {2.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5222_rp_render_mip2_08", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5223_rp_render_mip0_09", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5224_rp_render_mip1_10", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {2.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5225_rp_render_mip2_11", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5226_rp_render_mip0_12", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5227_rp_render_mip1_13", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {2.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5228_rp_render_mip2_14", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5229_rp_render_mip0_15", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5230_rp_render_mip1_16", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {2.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5231_rp_render_mip2_17", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5232_rp_render_mip0_18", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5233_rp_render_mip1_19", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {2.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5234_rp_render_mip2_20", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5235_rp_render_mip0_21", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5236_rp_render_mip1_22", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {2.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5237_rp_render_mip2_23", 4);
    }
    {
        id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_lod_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t l = 0; l < 3; ++l) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(mt, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].level = l;
            float col[4] = {l==0?0.9f:0.2f, l==1?0.9f:0.2f, l==2?0.9f:0.2f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.0f, 1.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:mt atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5238_rp_render_mip0_24", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.arrayLength = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 4; ++s) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(ta, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].slice = s;
            float col[4] = {(s&1)?0.85f:0.2f, (s&2)?0.85f:0.2f, 0.25f*s, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:ta atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5239_rp_render_2da_s0_00", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.arrayLength = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 4; ++s) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(ta, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].slice = s;
            float col[4] = {(s&1)?0.85f:0.2f, (s&2)?0.85f:0.2f, 0.25f*s, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {1.0f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:ta atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5240_rp_render_2da_s1_01", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.arrayLength = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 4; ++s) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(ta, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].slice = s;
            float col[4] = {(s&1)?0.85f:0.2f, (s&2)?0.85f:0.2f, 0.25f*s, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {2.0f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:ta atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5241_rp_render_2da_s2_02", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.arrayLength = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 4; ++s) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(ta, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].slice = s;
            float col[4] = {(s&1)?0.85f:0.2f, (s&2)?0.85f:0.2f, 0.25f*s, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {3.0f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:ta atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5242_rp_render_2da_s3_03", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.arrayLength = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 4; ++s) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(ta, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].slice = s;
            float col[4] = {(s&1)?0.85f:0.2f, (s&2)?0.85f:0.2f, 0.25f*s, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:ta atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5243_rp_render_2da_s0_04", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.arrayLength = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 4; ++s) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(ta, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].slice = s;
            float col[4] = {(s&1)?0.85f:0.2f, (s&2)?0.85f:0.2f, 0.25f*s, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {1.0f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:ta atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5244_rp_render_2da_s1_05", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.arrayLength = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 4; ++s) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(ta, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].slice = s;
            float col[4] = {(s&1)?0.85f:0.2f, (s&2)?0.85f:0.2f, 0.25f*s, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {2.0f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:ta atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5245_rp_render_2da_s2_06", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.arrayLength = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 4; ++s) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(ta, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].slice = s;
            float col[4] = {(s&1)?0.85f:0.2f, (s&2)?0.85f:0.2f, 0.25f*s, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {3.0f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:ta atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5246_rp_render_2da_s3_07", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.arrayLength = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 4; ++s) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(ta, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].slice = s;
            float col[4] = {(s&1)?0.85f:0.2f, (s&2)?0.85f:0.2f, 0.25f*s, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:ta atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5247_rp_render_2da_s0_08", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.arrayLength = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 4; ++s) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(ta, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].slice = s;
            float col[4] = {(s&1)?0.85f:0.2f, (s&2)?0.85f:0.2f, 0.25f*s, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {1.0f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:ta atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5248_rp_render_2da_s1_09", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.arrayLength = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 4; ++s) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(ta, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].slice = s;
            float col[4] = {(s&1)?0.85f:0.2f, (s&2)?0.85f:0.2f, 0.25f*s, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {2.0f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:ta atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5249_rp_render_2da_s2_10", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.arrayLength = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 4; ++s) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(ta, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].slice = s;
            float col[4] = {(s&1)?0.85f:0.2f, (s&2)?0.85f:0.2f, 0.25f*s, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {3.0f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:ta atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5250_rp_render_2da_s3_11", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.arrayLength = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_2da_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 4; ++s) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(ta, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].slice = s;
            float col[4] = {(s&1)?0.85f:0.2f, (s&2)?0.85f:0.2f, 0.25f*s, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:ta atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5251_rp_render_2da_s0_12", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_3d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t dp = 0; dp < 4; ++dp) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(t3, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].depthPlane = dp;
            float col[4] = {0.2f + dp*0.2f, 0.9f - dp*0.2f, 0.5f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.125f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t3 atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5252_rp_render_3d_dp_13", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_3d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t dp = 0; dp < 4; ++dp) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(t3, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].depthPlane = dp;
            float col[4] = {0.2f + dp*0.2f, 0.9f - dp*0.2f, 0.5f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.375f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t3 atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5253_rp_render_3d_dp_14", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_3d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t dp = 0; dp < 4; ++dp) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(t3, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].depthPlane = dp;
            float col[4] = {0.2f + dp*0.2f, 0.9f - dp*0.2f, 0.5f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.625f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t3 atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5254_rp_render_3d_dp_15", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_3d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t dp = 0; dp < 4; ++dp) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(t3, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].depthPlane = dp;
            float col[4] = {0.2f + dp*0.2f, 0.9f - dp*0.2f, 0.5f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.875f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t3 atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5255_rp_render_3d_dp_16", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_3d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t dp = 0; dp < 4; ++dp) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(t3, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].depthPlane = dp;
            float col[4] = {0.2f + dp*0.2f, 0.9f - dp*0.2f, 0.5f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.125f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t3 atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5256_rp_render_3d_dp_17", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_3d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t dp = 0; dp < 4; ++dp) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(t3, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].depthPlane = dp;
            float col[4] = {0.2f + dp*0.2f, 0.9f - dp*0.2f, 0.5f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.375f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t3 atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5257_rp_render_3d_dp_18", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_3d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t dp = 0; dp < 4; ++dp) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(t3, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].depthPlane = dp;
            float col[4] = {0.2f + dp*0.2f, 0.9f - dp*0.2f, 0.5f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.625f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t3 atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5258_rp_render_3d_dp_19", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_3d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t dp = 0; dp < 4; ++dp) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(t3, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].depthPlane = dp;
            float col[4] = {0.2f + dp*0.2f, 0.9f - dp*0.2f, 0.5f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.875f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t3 atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5259_rp_render_3d_dp_20", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_3d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t dp = 0; dp < 4; ++dp) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(t3, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].depthPlane = dp;
            float col[4] = {0.2f + dp*0.2f, 0.9f - dp*0.2f, 0.5f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.125f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t3 atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5260_rp_render_3d_dp_21", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_3d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t dp = 0; dp < 4; ++dp) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(t3, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].depthPlane = dp;
            float col[4] = {0.2f + dp*0.2f, 0.9f - dp*0.2f, 0.5f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.375f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t3 atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5261_rp_render_3d_dp_22", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_3d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t dp = 0; dp < 4; ++dp) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(t3, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].depthPlane = dp;
            float col[4] = {0.2f + dp*0.2f, 0.9f - dp*0.2f, 0.5f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.625f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t3 atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5262_rp_render_3d_dp_23", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 4; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_3d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t dp = 0; dp < 4; ++dp) {
            MTLRenderPassDescriptor *rpd = make_rpd_w92(t3, MTLClearColorMake(0,0,0,1));
            rpd.colorAttachments[0].depthPlane = dp;
            float col[4] = {0.2f + dp*0.2f, 0.9f - dp*0.2f, 0.5f, 1.0f};
            id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd];
            [r0 setRenderPipelineState:p0]; [r0 setFragmentBytes:col length:16 atIndex:0];
            [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        }
        float sp[4] = {0.875f, 0.0f, 0.0f, 0.0f};
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t3 atIndex:0];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5263_rp_render_3d_dp_24", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {-0.10f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.25f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5264_rp_shadow_pass_00", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {-0.02f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.37f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5265_rp_shadow_pass_01", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {0.06f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.49f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5266_rp_shadow_pass_02", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {0.14f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.61f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5267_rp_shadow_pass_03", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {-0.10f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.73f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5268_rp_shadow_pass_04", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {-0.02f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.25f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5269_rp_shadow_pass_05", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {0.06f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.37f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5270_rp_shadow_pass_06", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {0.14f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.49f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5271_rp_shadow_pass_07", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {-0.10f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.61f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5272_rp_shadow_pass_08", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {-0.02f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.73f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5273_rp_shadow_pass_09", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {0.06f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.25f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5274_rp_shadow_pass_10", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {0.14f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.37f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5275_rp_shadow_pass_11", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {-0.10f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.49f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5276_rp_shadow_pass_12", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {-0.02f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.61f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5277_rp_shadow_pass_13", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {0.06f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.73f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5278_rp_shadow_pass_14", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {0.14f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.25f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5279_rp_shadow_pass_15", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {-0.10f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.37f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5280_rp_shadow_pass_16", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {-0.02f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.49f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5281_rp_shadow_pass_17", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {0.06f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.61f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5282_rp_shadow_pass_18", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {0.14f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.73f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5283_rp_shadow_pass_19", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {-0.10f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.25f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5284_rp_shadow_pass_20", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {-0.02f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.37f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5285_rp_shadow_pass_21", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {0.06f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.49f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5286_rp_shadow_pass_22", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {0.14f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.61f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5287_rp_shadow_pass_23", 4);
    }
    {
        id<MTLTexture> sh = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_rt_w92(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_zquad_w82"]; dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p_sh = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_dcmp_2d_w80", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        float zq[4] = {-0.10f, 0.0f, 0.6f, 0.6f};
        float sp[4] = {0.73f, 0.0f, 0.0f, 0.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p_sh]; [r0 setDepthStencilState:dss]; [r0 setVertexBytes:zq length:16 atIndex:0];
        [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w92(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p_lit]; [r1 setFragmentTexture:sh atIndex:0]; [r1 setFragmentSamplerState:csmp atIndex:0]; [r1 setFragmentBytes:sp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5288_rp_shadow_pass_24", 4);
    }
    }
}
