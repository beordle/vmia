// Wave 104: Omnidirectional Point-Light CubeMap Shadows (depthcube & depthcube_array),
// Separate Front/Back Stencil Ref, Blit/Compute 3D, Cube 2D-View RT, Deferred & SSR (+12 tests)

static void w104_render_depth_cube_face(id<MTLCommandBuffer> cb, id<MTLRenderPipelineState> pso_dep,
                                        id<MTLDepthStencilState> dss, id<MTLTexture> depthTex,
                                        NSUInteger slice, W96Mat4 lightVP,
                                        id<MTLBuffer> vbCube, id<MTLBuffer> ibCube,
                                        W96Mat4 mBlocker, W96Mat4 mFloor) {
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.depthAttachment.texture = depthTex;
    rp.depthAttachment.slice = slice;
    rp.depthAttachment.loadAction = MTLLoadActionClear;
    rp.depthAttachment.storeAction = MTLStoreActionStore;
    rp.depthAttachment.clearDepth = 1.0;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    [e setRenderPipelineState:pso_dep];
    [e setDepthStencilState:dss];
    [e setVertexBuffer:vbCube offset:0 atIndex:0];
    W96MVPHost u1 = w98_mk_mvp(lightVP, mBlocker, 1,1,1,1);
    W96MVPHost u2 = w98_mk_mvp(lightVP, mFloor,   1,1,1,1);
    [e setVertexBytes:&u1 length:sizeof(u1) atIndex:1];
    [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
    [e setVertexBytes:&u2 length:sizeof(u2) atIndex:1];
    [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
    [e endEncoding];
}

static W96Mat4 w104_cube_face_vp(float lx, float ly, float lz, int face) {
    const float dirs[6][3] = {{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
    const float ups[6][3]  = {{0,-1,0},{0,-1,0},{0,0,1},{0,0,-1},{0,-1,0},{0,-1,0}};
    W96Mat4 v = w96_mat_lookat(lx, ly, lz, lx + dirs[face][0], ly + dirs[face][1], lz + dirs[face][2],
                               ups[face][0], ups[face][1], ups[face][2]);
    W96Mat4 p = w96_mat_persp(1.5707963f, 1.0f, 0.2f, 12.0f, 0);
    return w96_mat_mul(p, v);
}

static void run_wave104_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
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

    W96Mat4 view = w96_mat_lookat(2.8f, 2.4f, 3.6f, 0, -0.1f, 0, 0, 1, 0);
    W96Mat4 proj = w96_mat_persp(0.92f, 1.0f, 0.2f, 30.0f, 0);
    W96Mat4 vp = w96_mat_mul(proj, view);

    id<MTLDepthStencilState> dss_less    = w96_make_dss(dev, MTLCompareFunctionLessEqual, YES);
    id<MTLDepthStencilState> dss_less_ro = w96_make_dss(dev, MTLCompareFunctionLessEqual, NO);

    MTLSamplerDescriptor *sd_lin = [MTLSamplerDescriptor new];
    sd_lin.minFilter = MTLSamplerMinMagFilterLinear; sd_lin.magFilter = MTLSamplerMinMagFilterLinear;
    sd_lin.mipFilter = MTLSamplerMipFilterLinear;
    sd_lin.sAddressMode = MTLSamplerAddressModeRepeat; sd_lin.tAddressMode = MTLSamplerAddressModeRepeat;
    id<MTLSamplerState> smp_rep = [dev newSamplerStateWithDescriptor:sd_lin];

    MTLSamplerDescriptor *sd_cl = [MTLSamplerDescriptor new];
    sd_cl.minFilter = MTLSamplerMinMagFilterLinear; sd_cl.magFilter = MTLSamplerMinMagFilterLinear;
    sd_cl.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_cl.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_cl = [dev newSamplerStateWithDescriptor:sd_cl];

    MTLSamplerDescriptor *sd_cmp = [MTLSamplerDescriptor new];
    sd_cmp.minFilter = MTLSamplerMinMagFilterLinear; sd_cmp.magFilter = MTLSamplerMinMagFilterLinear;
    sd_cmp.compareFunction = MTLCompareFunctionLessEqual;
    sd_cmp.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_cmp.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_cmp = [dev newSamplerStateWithDescriptor:sd_cmp];

    MTLRenderPipelineDescriptor *pdDep = [MTLRenderPipelineDescriptor new];
    pdDep.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
    pdDep.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    id<MTLRenderPipelineState> pso_dep = [dev newRenderPipelineStateWithDescriptor:pdDep error:nil];
    id<MTLRenderPipelineState> pso_lit = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

    // ---- 01: Omnidirectional Point-Light CubeMap Shadow (depthcube<float> + sample_compare) ----
    {
        MTLTextureDescriptor *dc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:32 mipmapped:NO];
        dc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> sCube = [dev newTextureWithDescriptor:dc];
        id<MTLRenderPipelineState> pso_dc = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w104_depthcube_shadow", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        W96Mat4 mBlk = w96_mat_mul(w96_mat_trans(0.2f, 0.25f, 0.0f), w96_mat_scale(0.85f, 0.85f, 0.85f));
        W96Mat4 mFlr = w96_mat_mul(w96_mat_trans(0.0f, -0.75f, 0.0f), w96_mat_scale(4.8f, 0.12f, 4.8f));
        float lp[4] = {1.35f, 1.45f, 0.85f, 0};

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int f = 0; f < 6; ++f) {
            w104_render_depth_cube_face(cb, pso_dep, dss_less, sCube, (NSUInteger)f,
                                        w104_cube_face_vp(lp[0], lp[1], lp[2], f), vbCube, ibCube, mBlk, mFlr);
        }
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_dc]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        [e setFragmentTexture:sCube atIndex:0]; [e setFragmentSamplerState:smp_cmp atIndex:0];
        [e setFragmentBytes:lp length:sizeof(lp) atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vp, mBlk, 0.90f, 0.42f, 0.30f, 1), u2 = w98_mk_mvp(vp, mFlr, 0.72f, 0.74f, 0.78f, 1);
        [e setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e setVertexBytes:&u2 length:sizeof(u2) atIndex:1]; [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w104_01_pointlight_depthcube_shadow_3d", rt, W, H);
    }

    // ---- 02 & 03: Dual Point-Light CubeMap Shadow Array (sample_compare & gather_compare on depthcube_array) ----
    {
        MTLTextureDescriptor *dca = [MTLTextureDescriptor new];
        dca.textureType = MTLTextureTypeCubeArray; dca.pixelFormat = MTLPixelFormatDepth32Float;
        dca.width = 32; dca.height = 32; dca.arrayLength = 2; dca.mipmapLevelCount = 1;
        dca.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> sCubeArr = [dev newTextureWithDescriptor:dca];

        W96Mat4 mBlk = w96_mat_mul(w96_mat_trans(0.0f, 0.25f, 0.0f), w96_mat_scale(0.85f, 0.85f, 0.85f));
        W96Mat4 mFlr = w96_mat_mul(w96_mat_trans(0.0f, -0.75f, 0.0f), w96_mat_scale(4.8f, 0.12f, 4.8f));
        struct { float p0[4], c0[4], p1[4], c1[4]; } dl = {
            { 1.45f, 1.45f, 0.75f, 0}, {1.00f, 0.58f, 0.28f, 1},
            {-1.45f, 1.35f, 0.65f, 0}, {0.28f, 0.78f, 1.00f, 1},
        };

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int f = 0; f < 6; ++f) {
            w104_render_depth_cube_face(cb, pso_dep, dss_less, sCubeArr, (NSUInteger)f,
                                        w104_cube_face_vp(dl.p0[0], dl.p0[1], dl.p0[2], f), vbCube, ibCube, mBlk, mFlr);
            w104_render_depth_cube_face(cb, pso_dep, dss_less, sCubeArr, (NSUInteger)(6 + f),
                                        w104_cube_face_vp(dl.p1[0], dl.p1[1], dl.p1[2], f), vbCube, ibCube, mBlk, mFlr);
        }

        // 02: sample_compare
        id<MTLRenderPipelineState> pso_ca = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w104_depthcube_array", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt0 = w98_mk_rt(dev, W, H), dt0 = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = rt0; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp0.depthAttachment.texture = dt0; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionDontCare; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_ca]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        [e0 setFragmentTexture:sCubeArr atIndex:0]; [e0 setFragmentSamplerState:smp_cmp atIndex:0];
        [e0 setFragmentBytes:&dl length:sizeof(dl) atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vp, mBlk, 0.85f, 0.82f, 0.78f, 1), u2 = w98_mk_mvp(vp, mFlr, 0.75f, 0.76f, 0.80f, 1);
        [e0 setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 setVertexBytes:&u2 length:sizeof(u2) atIndex:1]; [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        // 03: gather_compare
        id<MTLRenderPipelineState> pso_cg = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w104_depthcube_array_gather", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt1 = w98_mk_rt(dev, W, H), dt1 = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt1; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp1.depthAttachment.texture = dt1; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_cg]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0];
        [e1 setFragmentTexture:sCubeArr atIndex:0]; [e1 setFragmentSamplerState:smp_cmp atIndex:0];
        [e1 setFragmentBytes:&dl length:sizeof(dl) atIndex:0];
        [e1 setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 setVertexBytes:&u2 length:sizeof(u2) atIndex:1]; [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 endEncoding];

        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w104_02_depthcube_array_dual_pointlights", rt0, W, H);
        dump_tex2d_rgba8(out_dir, "w104_03_depthcube_array_gather_compare", rt1, W, H);
    }

    // ---- 04: Separate Front/Back Stencil Reference Values (setStencilFrontReferenceValue:backReferenceValue:) ----
    {
        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLTexture> ds = w96_make_tex(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w96_lit3d"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso_s = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

        MTLDepthStencilDescriptor *ddW = [MTLDepthStencilDescriptor new];
        ddW.depthCompareFunction = MTLCompareFunctionAlways; ddW.depthWriteEnabled = NO;
        ddW.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        ddW.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        ddW.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        ddW.backFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        id<MTLDepthStencilState> dss_w = [dev newDepthStencilStateWithDescriptor:ddW];

        MTLDepthStencilDescriptor *ddEq = [MTLDepthStencilDescriptor new];
        ddEq.depthCompareFunction = MTLCompareFunctionAlways; ddEq.depthWriteEnabled = NO;
        ddEq.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        ddEq.backFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        id<MTLDepthStencilState> dss_eq = [dev newDepthStencilStateWithDescriptor:ddEq];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.09, 0.14, 1);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;

        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_s]; [e setVertexBuffer:vbCube offset:0 atIndex:0];
        // Write front=1 on left cube (CCW front), back=2 on right cube (inverted X scale flips winding to back)
        [e setDepthStencilState:dss_w];
        [e setStencilFrontReferenceValue:1 backReferenceValue:2];
        [e setCullMode:MTLCullModeNone]; [e setFrontFacingWinding:MTLWindingCounterClockwise];
        W96Mat4 mL = w96_mat_mul(w96_mat_trans(-0.9f, 0, 0), w96_mat_scale(0.95f, 0.95f, 0.95f));
        W96Mat4 mR = w96_mat_mul(w96_mat_trans( 0.9f, 0, 0), w96_mat_scale(-0.95f, 0.95f, 0.95f));
        W96MVPHost uL = w98_mk_mvp(vp, mL, 0.2f, 0.2f, 0.2f, 1), uR = w98_mk_mvp(vp, mR, 0.2f, 0.2f, 0.2f, 1);
        [e setVertexBytes:&uL length:sizeof(uL) atIndex:1]; [e setFragmentBytes:&uL length:sizeof(uL) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e setVertexBytes:&uR length:sizeof(uR) atIndex:1]; [e setFragmentBytes:&uR length:sizeof(uR) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];

        // Now paint stencil==1 orange and stencil==2 cyan
        [e setDepthStencilState:dss_eq];
        W96Mat4 mBig = w96_mat_scale(3.8f, 3.8f, 0.2f);
        W96MVPHost uO = w98_mk_mvp(vp, mBig, 1.0f, 0.55f, 0.18f, 1), uC = w98_mk_mvp(vp, mBig, 0.20f, 0.85f, 0.95f, 1);
        [e setStencilReferenceValue:1];
        [e setVertexBytes:&uO length:sizeof(uO) atIndex:1]; [e setFragmentBytes:&uO length:sizeof(uO) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e setStencilReferenceValue:2];
        [e setVertexBytes:&uC length:sizeof(uC) atIndex:1]; [e setFragmentBytes:&uC length:sizeof(uC) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w104_04_stencil_separate_front_back_ref", rt, W, H);
    }

    // ---- 05: Blit fillBuffer + Compute Procedural Buffer -> copyFromBuffer:toTexture: -> 3D Textured Cube ----
    {
        id<MTLBuffer> pixBuf = [dev newBufferWithLength:32*32*4 options:MTLResourceStorageModeShared];
        id<MTLTexture> tex = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w104_gen_tex_buf"] error:nil];
        id<MTLRenderPipelineState> pso_t = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w104_tex3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> b0 = [cb blitCommandEncoder];
        [b0 fillBuffer:pixBuf range:NSMakeRange(0, 32*32*4) value:0];
        [b0 endEncoding];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:pixBuf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromBuffer:pixBuf sourceOffset:0 sourceBytesPerRow:32*4 sourceBytesPerImage:32*32*4
                sourceSize:MTLSizeMake(32, 32, 1) toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b1 endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.07, 0.09, 0.14, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_t]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        [e setFragmentTexture:tex atIndex:0]; [e setFragmentSamplerState:smp_cl atIndex:0];
        W96Mat4 m = w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(1.55f, 1.55f, 1.55f));
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w104_05_blit_fill_and_buf_to_tex_3d", rt, W, H);
    }

    // ---- 06: CubeMap Face 2D Texture Views as Render Targets -> Reflective 3D Sphere ----
    {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> env = [dev newTextureWithDescriptor:cd];
        id<MTLRenderPipelineState> pso_fg = make_pso(dev, lib, @"vs_fullscreen", @"fs_w104_face_grad", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> pso_cr = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w104_cube_reflect", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        const float fc[6][4] = {{0.95f,0.35f,0.25f,1},{0.25f,0.55f,0.95f,1},{0.98f,0.92f,0.65f,1},
                                {0.25f,0.30f,0.40f,1},{0.88f,0.32f,0.82f,1},{0.28f,0.88f,0.82f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int f = 0; f < 6; ++f) {
            id<MTLTexture> fv = [env newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                       textureType:MTLTextureType2D
                                                            levels:NSMakeRange(0, 1)
                                                            slices:NSMakeRange((NSUInteger)f, 1)];
            MTLRenderPassDescriptor *rpf = [MTLRenderPassDescriptor renderPassDescriptor];
            rpf.colorAttachments[0].texture = fv; rpf.colorAttachments[0].loadAction = MTLLoadActionClear; rpf.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> ef = [cb renderCommandEncoderWithDescriptor:rpf];
            [ef setRenderPipelineState:pso_fg];
            [ef setFragmentBytes:fc[f] length:16 atIndex:0];
            [ef drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [ef endEncoding];
        }
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_cr]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setFragmentTexture:env atIndex:0]; [e setFragmentSamplerState:smp_cl atIndex:0];
        W96Mat4 m = w96_mat_scale(1.55f, 1.55f, 1.55f);
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        float cam[4] = {2.8f, 2.4f, 3.6f, 0};
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w104_06_tex_view_cube_face_as_2d_rt", rt, W, H);
    }

    // ---- 07: Non-Uniform dispatchThreads (50x50 with 12x12 TG) -> 3D Cube ----
    {
        id<MTLTexture> tex = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 50, 50, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w104_nonuniform_tex"] error:nil];
        id<MTLRenderPipelineState> pso_t = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w104_tex3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreads:MTLSizeMake(50, 50, 1) threadsPerThreadgroup:MTLSizeMake(12, 12, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.09, 0.14, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_t]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        [e setFragmentTexture:tex atIndex:0]; [e setFragmentSamplerState:smp_cl atIndex:0];
        W96Mat4 m = w96_mat_mul(w96_mat_roty(0.45f), w96_mat_scale(1.55f, 1.55f, 1.55f));
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w104_07_compute_dispatch_threads_nonuniform", rt, W, H);
    }

    // ---- 08: Sampler bias() + min_lod_clamp() on Mipmapped 3D Perspective Floor ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        const uint8_t mcol[6][3] = {{240,60,60},{60,220,80},{60,130,245},{245,210,50},{220,70,220},{70,225,225}};
        for (int lv = 0; lv < 6; ++lv) {
            int sz = 32 >> lv; if (sz < 1) sz = 1;
            uint8_t px[32*32*4];
            for (int i = 0; i < sz*sz; ++i) { px[i*4+0]=mcol[lv][0]; px[i*4+1]=mcol[lv][1]; px[i*4+2]=mcol[lv][2]; px[i*4+3]=255; }
            [tex replaceRegion:MTLRegionMake2D(0,0,(NSUInteger)sz,(NSUInteger)sz) mipmapLevel:(NSUInteger)lv withBytes:px bytesPerRow:(NSUInteger)(sz*4)];
        }
        id<MTLRenderPipelineState> pso_bm = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w104_bias_minlod", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_bm]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        [e setFragmentTexture:tex atIndex:0]; [e setFragmentSamplerState:smp_rep atIndex:0];
        W96Mat4 m = w96_mat_mul(w96_mat_trans(0, -0.35f, 0), w96_mat_scale(4.6f, 0.06f, 4.6f));
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        float prm[4] = {1.5f, 2.5f, 0, 0};
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:prm length:sizeof(prm) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w104_08_sampler_bias_and_min_lod_clamp_3d", rt, W, H);
    }

    // ---- 09: 3D Triplanar World-Space Texture Mapping ----
    {
        id<MTLTexture> tex = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead);
        uint8_t px[16*16*4];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int brk = ((y % 8 == 0) || ((x + (y / 8) * 4) % 8 == 0)) ? 65 : 220;
            int i = (y*16 + x)*4;
            px[i+0] = (uint8_t)(brk); px[i+1] = (uint8_t)(brk * 0.72f); px[i+2] = (uint8_t)(brk * 0.48f); px[i+3] = 255;
        }
        [tex replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];

        id<MTLRenderPipelineState> pso_tp = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w104_triplanar", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_tp]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setFragmentTexture:tex atIndex:0]; [e setFragmentSamplerState:smp_rep atIndex:0];
        W96Mat4 m = w96_mat_scale(1.55f, 1.55f, 1.55f);
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w104_09_triplanar_worldspace_mapping_3d", rt, W, H);
    }

    // ---- 10: 3-Attachment Deferred G-Buffer + 3-Point-Light Fullscreen Lighting ----
    {
        id<MTLTexture> gAlb = w98_mk_rt(dev, W, H);
        id<MTLTexture> gNrm = w98_mk_rt(dev, W, H);
        id<MTLTexture> gPos = w96_make_tex(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt   = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLTexture> rt   = w98_mk_rt(dev, W, H);

        MTLRenderPipelineDescriptor *pdG = [MTLRenderPipelineDescriptor new];
        pdG.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pdG.fragmentFunction = [lib newFunctionWithName:@"fs_w104_gbuffer"];
        pdG.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdG.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdG.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA16Float;
        pdG.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso_g = [dev newRenderPipelineStateWithDescriptor:pdG error:nil];
        id<MTLRenderPipelineState> pso_l = make_pso(dev, lib, @"vs_fullscreen", @"fs_w104_deferred_light", MTLPixelFormatRGBA8Unorm, nil, nil);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = gAlb; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[1].texture = gNrm; rp0.colorAttachments[1].loadAction = MTLLoadActionClear; rp0.colorAttachments[1].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[2].texture = gPos; rp0.colorAttachments[2].loadAction = MTLLoadActionClear; rp0.colorAttachments[2].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[2].clearColor = MTLClearColorMake(0, 0, 0, 0);
        rp0.depthAttachment.texture = dt; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionDontCare; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_g]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost uS = w98_mk_mvp(vp, w96_mat_trans(0, 0.25f, 0), 0.90f, 0.88f, 0.85f, 1);
        [e0 setVertexBytes:&uS length:sizeof(uS) atIndex:1];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost uF = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(0, -0.75f, 0), w96_mat_scale(4.6f, 0.12f, 4.6f)), 0.72f, 0.72f, 0.76f, 1);
        [e0 setVertexBytes:&uF length:sizeof(uF) atIndex:1];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_l];
        [e1 setFragmentTexture:gAlb atIndex:0]; [e1 setFragmentTexture:gNrm atIndex:1]; [e1 setFragmentTexture:gPos atIndex:2];
        [e1 setFragmentSamplerState:smp_cl atIndex:0];
        float cam[4] = {2.8f, 2.4f, 3.6f, 0};
        [e1 setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w104_10_deferred_gbuffer_3_pointlights_3d", rt, W, H);
    }

    // ---- 11: Screen-Space Reflections (SSR) Glossy Floor ----
    {
        id<MTLTexture> sCol = w98_mk_rt(dev, W, H);
        id<MTLTexture> sDep = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> rt   = w98_mk_rt(dev, W, H);
        id<MTLRenderPipelineState> pso_ssr = make_pso(dev, lib, @"vs_fullscreen", @"fs_w104_ssr", MTLPixelFormatRGBA8Unorm, nil, nil);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = sCol; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.11, 0.18, 1);
        rp0.depthAttachment.texture = sDep; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionStore; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_lit]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost uC1 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(-0.55f, 0.35f, 0), w96_mat_scale(0.85f, 1.05f, 0.85f)), 0.96f, 0.35f, 0.25f, 1);
        W96MVPHost uC2 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans( 0.65f, 0.25f, 0), w96_mat_scale(0.75f, 0.85f, 0.75f)), 0.25f, 0.85f, 0.55f, 1);
        W96MVPHost uFl = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans( 0.0f, -0.35f, 0), w96_mat_scale(5.2f, 0.08f, 5.2f)), 0.16f, 0.20f, 0.28f, 1);
        [e0 setVertexBytes:&uC1 length:sizeof(uC1) atIndex:1]; [e0 setFragmentBytes:&uC1 length:sizeof(uC1) atIndex:0]; [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 setVertexBytes:&uC2 length:sizeof(uC2) atIndex:1]; [e0 setFragmentBytes:&uC2 length:sizeof(uC2) atIndex:0]; [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 setVertexBytes:&uFl length:sizeof(uFl) atIndex:1]; [e0 setFragmentBytes:&uFl length:sizeof(uFl) atIndex:0]; [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_ssr];
        [e1 setFragmentTexture:sCol atIndex:0]; [e1 setFragmentTexture:sDep atIndex:1];
        [e1 setFragmentSamplerState:smp_cl atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w104_11_screenspace_reflections_ssr_3d", rt, W, H);
    }

    // ---- 12: Camera-Facing 3D Volumetric Fire Billboards (8 Instanced Additive Quads) ----
    {
        const float qv[6][4] = {
            {-1,-1,0,0},{1,-1,1,0},{1,1,1,1},
            {-1,-1,0,0},{1,1,1,1},{-1,1,0,1},
        };
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:qv length:sizeof(qv) options:MTLResourceStorageModeShared];
        MTLRenderPipelineDescriptor *pdF = [MTLRenderPipelineDescriptor new];
        pdF.vertexFunction = [lib newFunctionWithName:@"vs_w104_billboard"];
        pdF.fragmentFunction = [lib newFunctionWithName:@"fs_w104_fire_billboard"];
        pdF.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdF.colorAttachments[0].blendingEnabled = YES;
        pdF.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pdF.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        pdF.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        pdF.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        pdF.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso_f = [dev newRenderPipelineStateWithDescriptor:pdF error:nil];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.04, 0.05, 0.09, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_f]; [e setDepthStencilState:dss_less_ro];
        [e setVertexBuffer:vbQ offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_ident(), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:8];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w104_12_billboard_volumetric_fire_3d", rt, W, H);
    }
    }
}
