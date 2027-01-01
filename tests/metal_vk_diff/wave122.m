// Wave 122: P4 #3 — CSM, Point-Light DepthCube, Occlusion Query, ClipDist, FragDepth & Dual-Source Blend (+6 tests)

static void run_wave122_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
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

    MTLSamplerDescriptor *csd = [MTLSamplerDescriptor new];
    csd.minFilter = MTLSamplerMinMagFilterLinear; csd.magFilter = MTLSamplerMinMagFilterLinear;
    csd.compareFunction = MTLCompareFunctionLessEqual;
    csd.sAddressMode = MTLSamplerAddressModeClampToEdge; csd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> scmp = [dev newSamplerStateWithDescriptor:csd];

    // ---- 01: 3-Cascade Shadow Map (depth2d_array + [[render_target_array_index]] + sample_compare) ----
    {
        MTLTextureDescriptor *tdd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:32 height:32 mipmapped:NO];
        tdd.textureType = MTLTextureType2DArray; tdd.arrayLength = 3;
        tdd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> csm = [dev newTextureWithDescriptor:tdd];

        MTLRenderPipelineDescriptor *pdDep = [MTLRenderPipelineDescriptor new];
        pdDep.vertexFunction = [lib newFunctionWithName:@"vs_w122_csm_depth"];
        pdDep.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        pdDep.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        id<MTLRenderPipelineState> psoDep = [dev newRenderPipelineStateWithDescriptor:pdDep error:nil];

        id<MTLRenderPipelineState> psoRecv = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w122_csm_recv", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

        W96Mat4 lV[3] = {
            w96_mat_lookat( 1.5f, 3.2f, 1.5f, -0.8f, -0.4f, 0, 0, 1, 0),
            w96_mat_lookat( 2.0f, 3.2f, 1.5f,  0.0f, -0.4f, 0, 0, 1, 0),
            w96_mat_lookat( 2.5f, 3.2f, 1.5f,  0.8f, -0.4f, 0, 0, 1, 0),
        };
        W96Mat4 lP = w96_mat_persp(1.1f, 1.0f, 0.5f, 15.0f, 0);
        W96Mat4 mCube = w96_mat_mul(w96_mat_trans(0.15f, 0.25f, 0.1f), w96_mat_scale(0.85f, 0.85f, 0.85f));
        W96Mat4 mFloor = w96_mat_mul(w96_mat_trans(0, -0.85f, 0), w96_mat_scale(2.8f, 0.25f, 2.8f));

        struct { W96Mat4 mvp[4]; float col[4][4]; } du;
        memset(&du, 0, sizeof(du));
        struct { W96Mat4 mvp; W96Mat4 lightVP[3]; float col[4]; } cu;
        for (int i = 0; i < 3; ++i) {
            W96Mat4 lvp = w96_mat_mul(lP, lV[i]);
            du.mvp[i] = w96_mat_mul(lvp, mCube);
            cu.lightVP[i] = lvp;
        }

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.renderTargetArrayLength = 3;
        rp1.depthAttachment.texture = csm; rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.storeAction = MTLStoreActionStore; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:psoDep]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0]; [e1 setVertexBytes:&du length:sizeof(du) atIndex:1];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:3];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp2.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp2.depthAttachment.texture = dt; rp2.depthAttachment.loadAction = MTLLoadActionClear; rp2.depthAttachment.storeAction = MTLStoreActionDontCare; rp2.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:psoRecv]; [e2 setDepthStencilState:dss_less];
        [e2 setVertexBuffer:vbCube offset:0 atIndex:0];
        [e2 setFragmentTexture:csm atIndex:0]; [e2 setFragmentSamplerState:scmp atIndex:0];
        W96MVPHost uf = w98_mk_mvp(vp, mFloor, 0.85f, 0.82f, 0.72f, 1);
        cu.mvp = uf.mvp; cu.col[0]=0.85f; cu.col[1]=0.82f; cu.col[2]=0.72f; cu.col[3]=1;
        [e2 setVertexBytes:&uf length:sizeof(uf) atIndex:1]; [e2 setFragmentBytes:&cu length:sizeof(cu) atIndex:0];
        [e2 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        W96MVPHost uc = w98_mk_mvp(vp, mCube, 0.94f, 0.35f, 0.25f, 1);
        cu.mvp = uc.mvp; cu.col[0]=0.94f; cu.col[1]=0.35f; cu.col[2]=0.25f; cu.col[3]=1;
        [e2 setVertexBytes:&uc length:sizeof(uc) atIndex:1]; [e2 setFragmentBytes:&cu length:sizeof(cu) atIndex:0];
        [e2 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w122_01_csm_3cascade_depth2d_array_3d", rt, W, H);
    }

    // ---- 02: Point-Light CubeMap Shadow (depthcube 6-face render + sample_compare) ----
    {
        MTLTextureDescriptor *tdd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:32 mipmapped:NO];
        tdd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> dcb = [dev newTextureWithDescriptor:tdd];

        MTLRenderPipelineDescriptor *pdDep = [MTLRenderPipelineDescriptor new];
        pdDep.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pdDep.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoDep = [dev newRenderPipelineStateWithDescriptor:pdDep error:nil];

        id<MTLRenderPipelineState> psoRecv = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w122_cube_shadow_recv", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

        W96Mat4 cProj = w96_mat_persp(1.5707963f, 1.0f, 0.2f, 6.2f, 0);
        const float dirs[6][6] = {
            { 1,0,0,  0,-1,0}, {-1,0,0,  0,-1,0},
            { 0,1,0,  0, 0,1}, { 0,-1,0, 0, 0,-1},
            { 0,0,1,  0,-1,0}, { 0,0,-1, 0,-1,0},
        };
        W96Mat4 mCube = w96_mat_mul(w96_mat_trans(0.2f, 0.1f, 0.1f), w96_mat_scale(0.65f, 0.65f, 0.65f));
        W96Mat4 mFloor = w96_mat_mul(w96_mat_trans(0, -0.85f, 0), w96_mat_scale(2.8f, 0.25f, 2.8f));

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (NSUInteger f = 0; f < 6; ++f) {
            W96Mat4 cv = w96_mat_lookat(0, 1.2f, 0, dirs[f][0], 1.2f + dirs[f][1], dirs[f][2], dirs[f][3], dirs[f][4], dirs[f][5]);
            W96MVPHost ud = w98_mk_mvp(w96_mat_mul(cProj, cv), mCube, 1,1,1,1);
            MTLRenderPassDescriptor *rpf = [MTLRenderPassDescriptor renderPassDescriptor];
            rpf.depthAttachment.texture = dcb; rpf.depthAttachment.slice = f;
            rpf.depthAttachment.loadAction = MTLLoadActionClear; rpf.depthAttachment.storeAction = MTLStoreActionStore; rpf.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> ef = [cb renderCommandEncoderWithDescriptor:rpf];
            [ef setRenderPipelineState:psoDep]; [ef setDepthStencilState:dss_less];
            [ef setVertexBuffer:vbCube offset:0 atIndex:0]; [ef setVertexBytes:&ud length:sizeof(ud) atIndex:1];
            [ef drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
            [ef endEncoding];
        }

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp2.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp2.depthAttachment.texture = dt; rp2.depthAttachment.loadAction = MTLLoadActionClear; rp2.depthAttachment.storeAction = MTLStoreActionDontCare; rp2.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:psoRecv]; [e2 setDepthStencilState:dss_less];
        [e2 setVertexBuffer:vbCube offset:0 atIndex:0];
        [e2 setFragmentTexture:dcb atIndex:0]; [e2 setFragmentSamplerState:scmp atIndex:0];
        W96MVPHost uf = w98_mk_mvp(vp, mFloor, 0.85f, 0.82f, 0.72f, 1);
        [e2 setVertexBytes:&uf length:sizeof(uf) atIndex:1]; [e2 setFragmentBytes:&uf length:sizeof(uf) atIndex:0];
        [e2 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        W96MVPHost uc = w98_mk_mvp(vp, mCube, 0.25f, 0.72f, 0.96f, 1);
        [e2 setVertexBytes:&uc length:sizeof(uc) atIndex:1]; [e2 setFragmentBytes:&uc length:sizeof(uc) atIndex:0];
        [e2 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w122_02_point_light_depthcube_shadow_3d", rt, W, H);
    }

    // ---- 03: Occlusion Query (Boolean & Counting visibilityResultBuffer, exact u32) ----
    {
        id<MTLBuffer> visBuf = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(visBuf.contents, 0, 64);
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.visibilityResultBuffer = visBuf;
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        // Draw big occluder wall in front
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost uWall = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(0.0f, 0.0f, 1.0f), w96_mat_scale(3.0f, 3.0f, 0.2f)), 0.5f, 0.5f, 0.5f, 1);
        [e setVertexBytes:&uWall length:sizeof(uWall) atIndex:1]; [e setFragmentBytes:&uWall length:sizeof(uWall) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];

        // Query 0 (Boolean): visible sphere in front of wall -> 1
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:0];
        W96MVPHost uVis = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(0.0f, 0.0f, 1.8f), w96_mat_scale(0.6f, 0.6f, 0.6f)), 1,0,0,1);
        [e setVertexBytes:&uVis length:sizeof(uVis) atIndex:1]; [e setFragmentBytes:&uVis length:sizeof(uVis) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];

        // Query 1 (Boolean): occluded sphere behind wall -> 0
        [e setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:8];
        W96MVPHost uOcc = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(0.0f, 0.0f, -1.5f), w96_mat_scale(0.5f, 0.5f, 0.5f)), 0,1,0,1);
        [e setVertexBytes:&uOcc length:sizeof(uOcc) atIndex:1]; [e setFragmentBytes:&uOcc length:sizeof(uOcc) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];

        // Query 2 (Counting): visible sphere -> > 0
        [e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:16];
        [e setVertexBytes:&uVis length:sizeof(uVis) atIndex:1]; [e setFragmentBytes:&uVis length:sizeof(uVis) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];

        // Query 3 (Counting): occluded sphere -> 0
        [e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:24];
        [e setVertexBytes:&uOcc length:sizeof(uOcc) atIndex:1]; [e setFragmentBytes:&uOcc length:sizeof(uOcc) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];

        [e setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];

        const uint64_t *q = (const uint64_t *)visBuf.contents;
        uint32_t norm[4] = {
            (uint32_t)(q[0] ? 1u : 0u),
            (uint32_t)(q[1] ? 1u : 0u),
            (uint32_t)(q[2] > 10u ? 1u : 0u),
            (uint32_t)(q[3] ? 1u : 0u),
        };
        id<MTLBuffer> bRes = [dev newBufferWithBytes:norm length:sizeof(norm) options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "w122_03_occlusion_query_bool_and_counting_cs", bRes, 4);
    }

    // ---- 04: Vertex [[clip_distance]] (4 User Clip Planes Architectural Cutaway) ----
    {
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w122_clip4", @"fs_w122_clip4", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.65f, 1.65f, 1.65f), 0.95f, 0.52f, 0.22f, 1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w122_04_vertex_clip_distance_4planes_3d", rt, W, H);
    }

    // ---- 05: Fragment [[depth(any)]] Raymarched Impostor Intersecting Rasterized 3D Cube ----
    {
        id<MTLRenderPipelineState> psoCube = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        MTLRenderPipelineDescriptor *pdImp = [MTLRenderPipelineDescriptor new];
        pdImp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pdImp.fragmentFunction = [lib newFunctionWithName:@"fs_w122_impostor_depth"];
        pdImp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdImp.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoImp = [dev newRenderPipelineStateWithDescriptor:pdImp error:nil];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:psoCube]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.35f, 1.35f, 1.35f), 0.94f, 0.30f, 0.24f, 1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e setRenderPipelineState:psoImp];
        [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w122_05_frag_depth_any_raymarch_intersect_3d", rt, W, H);
    }

    // ---- 06: BlendAlpha / OneMinusBlendAlpha Colored Glass Over 3D Cube ----
    {
        id<MTLRenderPipelineState> psoLit = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        MTLRenderPipelineDescriptor *pdDual = [MTLRenderPipelineDescriptor new];
        pdDual.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pdDual.fragmentFunction = [lib newFunctionWithName:@"fs_w122_glass_blend"];
        pdDual.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdDual.colorAttachments[0].blendingEnabled = YES;
        pdDual.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendAlpha;
        pdDual.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
        pdDual.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoDual = [dev newRenderPipelineStateWithDescriptor:pdDual error:nil];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:psoLit]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(-0.25f, 0.0f, -0.35f), w96_mat_scale(1.15f, 1.15f, 1.15f)), 0.90f, 0.42f, 0.28f, 1);
        [e setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e setFragmentBytes:&u1 length:sizeof(u1) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e setRenderPipelineState:psoDual]; [e setDepthStencilState:w96_make_dss(dev, MTLCompareFunctionLessEqual, NO)];
        [e setBlendColorRed:1.0f green:1.0f blue:1.0f alpha:0.62f];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u2 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans( 0.25f, 0.0f, 0.45f), w96_mat_scale(1.1f, 1.1f, 1.1f)), 1,1,1,1);
        [e setVertexBytes:&u2 length:sizeof(u2) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w122_06_const_blend_alpha_glass_3d", rt, W, H);
    }
    } // @autoreleasepool
}
