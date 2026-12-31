// Wave 118: P3 #2 — Dual-Sided Stencil, Per-MRT Blend + Const Color, Swizzle Views, Depth-Bias PCF & Reverse-Z (+6 tests)

static void run_wave118_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    W96VertHost cubeV[24]; uint16_t cubeI[36];
    w96_make_cube(cubeV, cubeI);
    id<MTLBuffer> vbCube = [dev newBufferWithBytes:cubeV length:sizeof(cubeV) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibCube = [dev newBufferWithBytes:cubeI length:sizeof(cubeI) options:MTLResourceStorageModeShared];

    W96VertHost sphV[256]; uint16_t sphI[1024]; int sphNv = 0, sphNi = 0;
    w98_make_sphere(sphV, sphI, &sphNv, &sphNi, 10, 14, 0.78f);
    id<MTLBuffer> vbSph = [dev newBufferWithBytes:sphV length:(size_t)sphNv * sizeof(W96VertHost) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibSph = [dev newBufferWithBytes:sphI length:(size_t)sphNi * sizeof(uint16_t) options:MTLResourceStorageModeShared];

    W96Mat4 view = w96_mat_lookat(2.7f, 2.2f, 3.4f, 0, 0.0f, 0, 0, 1, 0);
    W96Mat4 proj = w96_mat_persp(0.92f, 1.0f, 0.2f, 30.0f, 0);
    W96Mat4 vp = w96_mat_mul(proj, view);
    id<MTLDepthStencilState> dss_less = w96_make_dss(dev, MTLCompareFunctionLessEqual, YES);

    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];

    // ---- 01: Dual-Sided Stencil Shadow Volume (IncrementWrap front / DecrementWrap back) ----
    {
        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLTexture> ds = w96_make_tex(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget);

        MTLRenderPipelineDescriptor *pdScene = [MTLRenderPipelineDescriptor new];
        pdScene.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pdScene.fragmentFunction = [lib newFunctionWithName:@"fs_w96_lit3d"];
        pdScene.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdScene.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pdScene.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> psoScene = [dev newRenderPipelineStateWithDescriptor:pdScene error:nil];

        MTLRenderPipelineDescriptor *pdVol = [MTLRenderPipelineDescriptor new];
        pdVol.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pdVol.fragmentFunction = [lib newFunctionWithName:@"fs_w96_lit3d"];
        pdVol.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdVol.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
        pdVol.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pdVol.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> psoVol = [dev newRenderPipelineStateWithDescriptor:pdVol error:nil];

        MTLRenderPipelineDescriptor *pdTint = [MTLRenderPipelineDescriptor new];
        pdTint.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pdTint.fragmentFunction = [lib newFunctionWithName:@"fs_w118_shadow_tint"];
        pdTint.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdTint.colorAttachments[0].blendingEnabled = YES;
        pdTint.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pdTint.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        pdTint.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pdTint.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> psoTint = [dev newRenderPipelineStateWithDescriptor:pdTint error:nil];

        MTLDepthStencilDescriptor *dsdScene = [MTLDepthStencilDescriptor new];
        dsdScene.depthCompareFunction = MTLCompareFunctionLessEqual; dsdScene.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dssScene = [dev newDepthStencilStateWithDescriptor:dsdScene];

        MTLDepthStencilDescriptor *dsdVol = [MTLDepthStencilDescriptor new];
        dsdVol.depthCompareFunction = MTLCompareFunctionLess; dsdVol.depthWriteEnabled = NO;
        dsdVol.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsdVol.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        dsdVol.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsdVol.backFaceStencil.depthStencilPassOperation = MTLStencilOperationDecrementWrap;
        id<MTLDepthStencilState> dssVol = [dev newDepthStencilStateWithDescriptor:dsdVol];

        MTLDepthStencilDescriptor *dsdTint = [MTLDepthStencilDescriptor new];
        dsdTint.depthCompareFunction = MTLCompareFunctionAlways; dsdTint.depthWriteEnabled = NO;
        dsdTint.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        dsdTint.backFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        id<MTLDepthStencilState> dssTint = [dev newDepthStencilStateWithDescriptor:dsdTint];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.18, 0.22, 0.28, 1);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];

        // 1) Draw background floor cube
        [e setRenderPipelineState:psoScene]; [e setDepthStencilState:dssScene];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost uFloor = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(0.0f, -0.8f, 0.0f), w96_mat_scale(2.8f, 0.3f, 2.8f)), 0.85f, 0.82f, 0.72f, 1);
        [e setVertexBytes:&uFloor length:sizeof(uFloor) atIndex:1]; [e setFragmentBytes:&uFloor length:sizeof(uFloor) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];

        // 2) Render shadow-volume sphere intersecting the floor (dual-sided stencil inc/dec)
        [e setRenderPipelineState:psoVol]; [e setDepthStencilState:dssVol];
        [e setCullMode:MTLCullModeNone];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost uVol = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(0.1f, -0.45f, 0.1f), w96_mat_scale(1.15f, 1.15f, 1.15f)), 1,1,1,1);
        [e setVertexBytes:&uVol length:sizeof(uVol) atIndex:1]; [e setFragmentBytes:&uVol length:sizeof(uVol) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];

        // 3) Tint pixels where stencil != 0
        [e setRenderPipelineState:psoTint]; [e setDepthStencilState:dssTint];
        [e setStencilFrontReferenceValue:0 backReferenceValue:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w118_01_dual_sided_stencil_shadow_vol_3d", rt, W, H);
    }

    // ---- 02: Per-Attachment Independent MRT Blend + Constant Blend Color ----
    {
        id<MTLTexture> m0 = w98_mk_rt(dev, W, H), m1 = w98_mk_rt(dev, W, H), m2 = w98_mk_rt(dev, W, H);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w118_mrt3_blend"];
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        // MRT0: BlendColor / OneMinusBlendColor
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        // MRT1: Max
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].blendingEnabled = YES;
        pd.colorAttachments[1].rgbBlendOperation = MTLBlendOperationMax;
        pd.colorAttachments[1].sourceRGBBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[1].destinationRGBBlendFactor = MTLBlendFactorOne;
        // MRT2: ReverseSubtract (dst - src)
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[2].blendingEnabled = YES;
        pd.colorAttachments[2].rgbBlendOperation = MTLBlendOperationReverseSubtract;
        pd.colorAttachments[2].sourceRGBBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[2].destinationRGBBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> psoMrt = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

        MTLRenderPipelineDescriptor *pdc = [MTLRenderPipelineDescriptor new];
        pdc.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pdc.fragmentFunction = [lib newFunctionWithName:@"fs_w118_mrt3_comp"];
        pdc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoComp = [dev newRenderPipelineStateWithDescriptor:pdc error:nil];

        id<MTLDepthStencilState> dssNoWrite = w96_make_dss(dev, MTLCompareFunctionLessEqual, NO);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = m0; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore; rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.15, 0.25, 0.40, 1);
        rp1.colorAttachments[1].texture = m1; rp1.colorAttachments[1].loadAction = MTLLoadActionClear; rp1.colorAttachments[1].storeAction = MTLStoreActionStore; rp1.colorAttachments[1].clearColor = MTLClearColorMake(0.10, 0.12, 0.18, 1);
        rp1.colorAttachments[2].texture = m2; rp1.colorAttachments[2].loadAction = MTLLoadActionClear; rp1.colorAttachments[2].storeAction = MTLStoreActionStore; rp1.colorAttachments[2].clearColor = MTLClearColorMake(0.75, 0.72, 0.80, 1);
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:psoMrt]; [e1 setDepthStencilState:dssNoWrite];
        [e1 setBlendColorRed:0.70f green:0.40f blue:0.85f alpha:1.0f];
        [e1 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(-0.55f, 0.0f, 0.0f), w96_mat_scale(1.15f, 1.15f, 1.15f)), 0.95f, 0.35f, 0.25f, 1);
        [e1 setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e1 setFragmentBytes:&u1 length:sizeof(u1) atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        W96MVPHost u2 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans( 0.55f, 0.0f, 0.2f), w96_mat_scale(1.15f, 1.15f, 1.15f)), 0.25f, 0.85f, 0.45f, 1);
        [e1 setVertexBytes:&u2 length:sizeof(u2) atIndex:1]; [e1 setFragmentBytes:&u2 length:sizeof(u2) atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:psoComp];
        [e2 setFragmentTexture:m0 atIndex:0]; [e2 setFragmentTexture:m1 atIndex:1]; [e2 setFragmentTexture:m2 atIndex:2];
        [e2 setFragmentSamplerState:smp atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w118_02_mrt_independent_blend_and_const_color_3d", rt, W, H);
    }

    // ---- 03: MTLTextureSwizzleChannels Views (R8 -> RRR1 + RGBA -> BGR1) on 3D Meshes ----
    {
        uint8_t r8[32 * 32];
        uint8_t rgba[32 * 32 * 4];
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                int ck = ((x / 4) ^ (y / 4)) & 1;
                r8[y * 32 + x] = ck ? 235 : 70;
                int i = (y * 32 + x) * 4;
                rgba[i+0] = ck ? 240 : 40; rgba[i+1] = ck ? 160 : 80; rgba[i+2] = ck ? 45 : 230; rgba[i+3] = 255;
            }
        id<MTLTexture> tR8 = w96_make_tex(dev, MTLPixelFormatR8Unorm, 32, 32, MTLTextureUsageShaderRead);
        [tR8 replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:r8 bytesPerRow:32];
        id<MTLTexture> tRgba = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead);
        [tRgba replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:rgba bytesPerRow:32 * 4];

        id<MTLTexture> vGray = [tR8 newTextureViewWithPixelFormat:MTLPixelFormatR8Unorm textureType:MTLTextureType2D
                                                           levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)
                                                          swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleOne)];
        id<MTLTexture> vBgr  = [tRgba newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                             levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)
                                                            swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleOne)];

        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w113_sample_tex2d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setFragmentSamplerState:smp atIndex:0];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(-0.85f, 0.0f, 0.0f), w96_mat_scale(1.0f, 1.0f, 1.0f)), 1,1,1,1);
        [e setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e setFragmentTexture:vGray atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u2 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans( 0.85f, 0.0f, 0.0f), w96_mat_scale(0.9f, 0.9f, 0.9f)), 1,1,1,1);
        [e setVertexBytes:&u2 length:sizeof(u2) atIndex:1]; [e setFragmentTexture:vBgr atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w118_03_texture_swizzle_views_r8_and_rgba_3d", rt, W, H);
    }

    // ---- 04: Depth-Bias Shadow Map + sample_compare & gather_compare 4-Tap PCF ----
    {
        id<MTLTexture> smap = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        MTLRenderPipelineDescriptor *pdDep = [MTLRenderPipelineDescriptor new];
        pdDep.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pdDep.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoDep = [dev newRenderPipelineStateWithDescriptor:pdDep error:nil];

        id<MTLRenderPipelineState> psoRecv = w96_make_pso(dev, lib, @"vs_w118_shadow_recv", @"fs_w118_shadow_recv", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

        MTLSamplerDescriptor *csd = [MTLSamplerDescriptor new];
        csd.minFilter = MTLSamplerMinMagFilterLinear; csd.magFilter = MTLSamplerMinMagFilterLinear;
        csd.compareFunction = MTLCompareFunctionLessEqual;
        csd.sAddressMode = MTLSamplerAddressModeClampToEdge; csd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> scmp = [dev newSamplerStateWithDescriptor:csd];

        W96Mat4 lView = w96_mat_lookat(2.2f, 3.6f, 1.8f, 0, -0.3f, 0, 0, 1, 0);
        W96Mat4 lProj = w96_mat_persp(1.1f, 1.0f, 0.5f, 15.0f, 0);
        W96Mat4 lVP = w96_mat_mul(lProj, lView);

        W96Mat4 mFloor = w96_mat_mul(w96_mat_trans(0, -0.85f, 0), w96_mat_scale(2.8f, 0.25f, 2.8f));
        W96Mat4 mCube  = w96_mat_mul(w96_mat_trans(0.2f, 0.25f, 0.1f), w96_mat_scale(0.85f, 0.85f, 0.85f));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        // Pass 1: Shadow depth map with depth bias
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.depthAttachment.texture = smap; rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.storeAction = MTLStoreActionStore; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:psoDep]; [e1 setDepthStencilState:dss_less];
        [e1 setDepthBias:2.0f slopeScale:2.0f clamp:0.0f];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost ud = w98_mk_mvp(lVP, mCube, 1,1,1,1);
        [e1 setVertexBytes:&ud length:sizeof(ud) atIndex:1];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 endEncoding];

        // Pass 2: Lit scene receiving PCF shadow
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp2.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp2.depthAttachment.texture = dt; rp2.depthAttachment.loadAction = MTLLoadActionClear; rp2.depthAttachment.storeAction = MTLStoreActionDontCare; rp2.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:psoRecv]; [e2 setDepthStencilState:dss_less];
        [e2 setVertexBuffer:vbCube offset:0 atIndex:0];
        [e2 setFragmentTexture:smap atIndex:0]; [e2 setFragmentSamplerState:scmp atIndex:0];
        struct { W96Mat4 mvp; W96Mat4 lightVP; float col[4]; } su;
        su.mvp = w96_mat_mul(vp, mFloor); su.lightVP = w96_mat_mul(lVP, mFloor);
        su.col[0]=0.86f; su.col[1]=0.82f; su.col[2]=0.74f; su.col[3]=1.0f;
        [e2 setVertexBytes:&su length:sizeof(su) atIndex:1];
        [e2 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        su.mvp = w96_mat_mul(vp, mCube); su.lightVP = w96_mat_mul(lVP, mCube);
        su.col[0]=0.94f; su.col[1]=0.38f; su.col[2]=0.26f; su.col[3]=1.0f;
        [e2 setVertexBytes:&su length:sizeof(su) atIndex:1];
        [e2 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w118_04_shadow_map_depth_bias_pcf_gather_3d", rt, W, H);
    }

    // ---- 05: Front-Facing Winding + CullMode + Per-Channel MTLColorWriteMask (R/G/B) ----
    {
        MTLColorWriteMask masks[3] = {MTLColorWriteMaskRed | MTLColorWriteMaskAlpha,
                                      MTLColorWriteMaskGreen | MTLColorWriteMaskAlpha,
                                      MTLColorWriteMaskBlue | MTLColorWriteMaskAlpha};
        id<MTLRenderPipelineState> psos[3];
        for (int i = 0; i < 3; ++i) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
            pd.fragmentFunction = [lib newFunctionWithName:@"fs_w96_lit3d"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pd.colorAttachments[0].writeMask = masks[i];
            pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            psos[i] = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        }
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setDepthStencilState:w96_make_dss(dev, MTLCompareFunctionLessEqual, NO)];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        for (int i = 0; i < 3; ++i) {
            [e setRenderPipelineState:psos[i]];
            [e setFrontFacingWinding:(i == 1 ? MTLWindingClockwise : MTLWindingCounterClockwise)];
            [e setCullMode:(i == 1 ? MTLCullModeFront : MTLCullModeBack)];
            W96MVPHost u = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(((float)i - 1.0f) * 0.65f, 0.0f, 0.0f), w96_mat_scale(1.1f, 1.1f, 1.1f)), 1.0f, 1.0f, 1.0f, 1.0f);
            [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        }
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w118_05_cull_winding_and_color_write_mask_3d", rt, W, H);
    }

    // ---- 06: Reverse-Z (GreaterEqual, clearDepth=0.0) + MTLDepthClipModeClamp ----
    {
        W96Mat4 projRev = w96_mat_persp(0.92f, 1.0f, 0.2f, 30.0f, 1); // reverse-Z!
        W96Mat4 vpRev = w96_mat_mul(projRev, view);
        id<MTLDepthStencilState> dssRev = w96_make_dss(dev, MTLCompareFunctionGreaterEqual, YES);
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 0.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dssRev];
        [e setDepthClipMode:MTLDepthClipModeClamp];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vpRev, w96_mat_mul(w96_mat_trans(-0.45f, 0.0f, 0.4f), w96_mat_scale(1.1f, 1.1f, 1.1f)), 0.95f, 0.30f, 0.24f, 1);
        [e setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e setFragmentBytes:&u1 length:sizeof(u1) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u2 = w98_mk_mvp(vpRev, w96_mat_mul(w96_mat_trans( 0.40f, 0.05f, -0.3f), w96_mat_scale(1.25f, 1.25f, 1.25f)), 0.24f, 0.68f, 0.96f, 1);
        [e setVertexBytes:&u2 length:sizeof(u2) atIndex:1]; [e setFragmentBytes:&u2 length:sizeof(u2) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w118_06_reverse_z_depth_clamp_3d", rt, W, H);
    }
    } // @autoreleasepool
}
