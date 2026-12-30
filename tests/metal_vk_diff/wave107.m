// Wave 107: Atomic SSBO Mixed-Type Compute, GPU Bitonic Sort/Stream Compaction, WBOIT, ACES Bloom & Anaglyph (+12 tests)

static void run_wave107_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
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

    id<MTLDepthStencilState> dss_less    = w96_make_dss(dev, MTLCompareFunctionLessEqual, YES);
    id<MTLDepthStencilState> dss_less_ro = w96_make_dss(dev, MTLCompareFunctionLessEqual, NO);

    MTLSamplerDescriptor *sd_cl = [MTLSamplerDescriptor new];
    sd_cl.minFilter = MTLSamplerMinMagFilterLinear; sd_cl.magFilter = MTLSamplerMinMagFilterLinear;
    sd_cl.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_cl.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_cl = [dev newSamplerStateWithDescriptor:sd_cl];

    MTLSamplerDescriptor *sd_cmp = [MTLSamplerDescriptor new];
    sd_cmp.minFilter = MTLSamplerMinMagFilterLinear; sd_cmp.magFilter = MTLSamplerMinMagFilterLinear;
    sd_cmp.compareFunction = MTLCompareFunctionLessEqual;
    sd_cmp.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_cmp.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_cmp = [dev newSamplerStateWithDescriptor:sd_cmp];

    id<MTLRenderPipelineState> pso_lit = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

    // ---- 01: Atomic SSBO Mixed-Type Compute (atomic_uint + ulong load + half4/short4 store) ----
    {
        struct { uint32_t cnt, pad0; uint64_t seed; uint16_t hcol[4]; int16_t scol[4]; } initB = {
            0, 0, 0x0040B8F0ull, {0,0,0,0}, {0,0,0,0}
        };
        id<MTLBuffer> mBuf = [dev newBufferWithBytes:&initB length:sizeof(initB) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w107_atomic_mixed"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w107_mixed_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:mBuf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(1.55f, 1.55f, 1.55f)), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBuffer:mBuf offset:0 atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w107_01_atomic_ssbo_mixed_u64_half4_short4_3d", rt, W, H);
    }

    // ---- 02: GPU Bitonic Sort (16 Translucent 3D Cubes Sorted Back-to-Front) ----
    {
        struct { float pos_dist[4]; float color[4]; } items[16];
        const float cols[4][3] = {{0.95f,0.28f,0.22f},{0.22f,0.85f,0.38f},{0.25f,0.55f,0.98f},{0.96f,0.82f,0.20f}};
        for (int i = 0; i < 16; ++i) {
            float a = (float)i * 0.7854f;
            float x = cosf(a) * 0.95f, y = ((i & 3) - 1.5f) * 0.48f, z = sinf(a) * 0.95f;
            float dx = x - 2.7f, dy = y - 2.2f, dz = z - 3.4f;
            items[i].pos_dist[0]=x; items[i].pos_dist[1]=y; items[i].pos_dist[2]=z;
            items[i].pos_dist[3]=dx*dx + dy*dy + dz*dz;
            items[i].color[0]=cols[i&3][0]; items[i].color[1]=cols[i&3][1]; items[i].color[2]=cols[i&3][2]; items[i].color[3]=0.55f;
        }
        id<MTLBuffer> sBuf = [dev newBufferWithBytes:items length:sizeof(items) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w107_bitonic_sort"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w107_sorted_cube", @"fs_w107_alpha_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, YES);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:sBuf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less_ro];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_ident(), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setVertexBuffer:sBuf offset:0 atIndex:2];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:16];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w107_02_compute_bitonic_sort_3d_depth", rt, W, H);
    }

    // ---- 03: GPU Parallel Prefix Sum + Stream Compaction -> Indirect Draw ----
    {
        float inP[16][4];
        for (int i = 0; i < 16; ++i) {
            int gx = (i % 4) - 1, gz = (i / 4) - 1;
            inP[i][0] = gx * 0.85f - 0.4f; inP[i][1] = ((i & 1) ? 0.25f : -0.25f); inP[i][2] = gz * 0.85f - 0.4f;
            inP[i][3] = ((i % 3) != 0) ? 0.35f : 0.0f; // keep 10 of 16 (non-overlapping 0.35 cubes)
        }
        id<MTLBuffer> bIn  = [dev newBufferWithBytes:inP length:sizeof(inP) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:sizeof(inP) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bInd = [dev newBufferWithLength:20 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w107_stream_compact"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w106_vortex_inst", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:bIn offset:0 atIndex:0]; [ce setBuffer:bOut offset:0 atIndex:1]; [ce setBuffer:bInd offset:0 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_ident(), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e setVertexBuffer:bOut offset:0 atIndex:2];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 indirectBuffer:bInd indirectBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w107_03_compute_prefix_sum_stream_compaction_3d", rt, W, H);
    }

    // ---- 04: 3D Raymarched CSG Fractal + 4-Tap SDF Ambient Occlusion ----
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_w107_raymarch_csg_ao", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w107_04_3d_raymarched_menger_sponge_ao", rt, W, H);
    }

    // ---- 05: 2-Pass HDR RGBA16F Emissive Scene -> Bloom + ACES Filmic Tone Mapping ----
    {
        id<MTLTexture> hdr = w96_make_tex(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt  = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLTexture> rt  = w98_mk_rt(dev, W, H);
        id<MTLRenderPipelineState> pso_em = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w107_emissive_hdr", MTLPixelFormatRGBA16Float, MTLPixelFormatDepth32Float, NO);
        id<MTLRenderPipelineState> pso_bl = make_pso(dev, lib, @"vs_fullscreen", @"fs_w107_bloom_aces", MTLPixelFormatRGBA8Unorm, nil, nil);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = hdr; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.03, 0.04, 0.07, 1);
        rp0.depthAttachment.texture = dt; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionDontCare; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_em]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vp, w96_mat_trans(-0.85f, 0.25f, 0), 1.0f, 0.35f, 0.12f, 4.5f);
        W96MVPHost u2 = w98_mk_mvp(vp, w96_mat_trans( 0.85f,-0.15f, 0), 0.22f, 0.78f, 1.0f, 3.8f);
        [e0 setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e0 setVertexBytes:&u2 length:sizeof(u2) atIndex:1]; [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_bl]; [e1 setFragmentTexture:hdr atIndex:0]; [e1 setFragmentSamplerState:smp_cl atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w107_05_3d_bloom_threshold_blur_aces", rt, W, H);
    }

    // ---- 06: 3D Procedural Brick Wall with Analytical Tangent-Space Normal Map ----
    {
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w107_brick_normal", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(1.55f, 1.55f, 1.55f)), 1,1,1,1);
        float cam[4] = {2.7f, 2.2f, 3.4f, 0};
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w107_06_3d_normal_map_parallax_brick_cube", rt, W, H);
    }

    // ---- 07: 3D CAD Cross-Section Clip Plane ([[clip_distance]]) + Two-Sided Interior ----
    {
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w107_clip_section", @"fs_w107_clip_section", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less]; [e setCullMode:MTLCullModeNone];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.65f, 1.65f, 1.65f), 0.28f, 0.68f, 0.90f, 1);
        u.clip_plane0[0] = -0.6f; u.clip_plane0[1] = -0.8f; u.clip_plane0[2] = 0.0f; u.clip_plane0[3] = 0.25f;
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w107_07_3d_clip_plane_cross_section_cap", rt, W, H);
    }

    // ---- 08: 3D Spotlight Cone Penumbra + Shadow Map ----
    {
        id<MTLTexture> smap = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        MTLRenderPipelineDescriptor *pdD = [MTLRenderPipelineDescriptor new];
        pdD.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pdD.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso_d = [dev newRenderPipelineStateWithDescriptor:pdD error:nil];
        id<MTLRenderPipelineState> pso_sp = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w107_spotlight_shadow", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        W96Mat4 lView = w96_mat_lookat(1.8f, 3.2f, 1.4f, 0, -0.3f, 0, 0, 1, 0);
        W96Mat4 lProj = w96_mat_persp(0.95f, 1.0f, 0.4f, 12.0f, 0);
        W96Mat4 lVP   = w96_mat_mul(lProj, lView);
        W96Mat4 mBlk  = w96_mat_mul(w96_mat_trans(0.25f, 0.15f, 0.15f), w96_mat_scale(0.85f, 0.85f, 0.85f));
        W96Mat4 mFlr  = w96_mat_mul(w96_mat_trans(0.0f, -0.65f, 0.0f), w96_mat_scale(4.8f, 0.12f, 4.8f));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.depthAttachment.texture = smap; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionStore; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_d]; [e0 setDepthStencilState:dss_less]; [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost ud1 = w98_mk_mvp(lVP, mBlk, 1,1,1,1), ud2 = w98_mk_mvp(lVP, mFlr, 1,1,1,1);
        [e0 setVertexBytes:&ud1 length:sizeof(ud1) atIndex:1]; [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 setVertexBytes:&ud2 length:sizeof(ud2) atIndex:1]; [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.04, 0.05, 0.09, 1);
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_sp]; [e1 setDepthStencilState:dss_less]; [e1 setVertexBuffer:vbCube offset:0 atIndex:0];
        [e1 setFragmentTexture:smap atIndex:0]; [e1 setFragmentSamplerState:smp_cmp atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vp, mBlk, 0.92f, 0.48f, 0.25f, 1), u2 = w98_mk_mvp(vp, mFlr, 0.72f, 0.76f, 0.82f, 1);
        u1.light_vp = lVP; u2.light_vp = lVP;
        u1.cam_pos[0]=1.8f; u1.cam_pos[1]=3.2f; u1.cam_pos[2]=1.4f;
        u2.cam_pos[0]=1.8f; u2.cam_pos[1]=3.2f; u2.cam_pos[2]=1.4f;
        [e1 setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e1 setFragmentBytes:&u1 length:sizeof(u1) atIndex:0]; [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 setVertexBytes:&u2 length:sizeof(u2) atIndex:1]; [e1 setFragmentBytes:&u2 length:sizeof(u2) atIndex:0]; [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w107_08_3d_spot_light_cone_shadow", rt, W, H);
    }

    // ---- 09: 3D Exponential Height + Distance Fog over 16 Instanced City Towers ----
    {
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w107_city_tower", @"fs_w107_height_fog", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.45, 0.58, 0.74, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_ident(), 1,1,1,1);
        float cam[4] = {2.7f, 2.2f, 3.4f, 0};
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:16];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w107_09_3d_fog_height_and_distance", rt, W, H);
    }

    // ---- 10: 3D Dual-Paraboloid Environment Mapping ----
    {
        id<MTLTexture> fP = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead);
        id<MTLTexture> bP = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead);
        uint8_t pxF[32*32*4], pxB[32*32*4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            float u = (float)x / 31.0f, v = (float)y / 31.0f;
            int i = (y*32 + x)*4;
            pxF[i+0]=(uint8_t)(220*u+30); pxF[i+1]=(uint8_t)(180*v+50); pxF[i+2]=75;  pxF[i+3]=255;
            pxB[i+0]=55; pxB[i+1]=(uint8_t)(160*v+60); pxB[i+2]=(uint8_t)(210*u+40); pxB[i+3]=255;
        }
        [fP replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:pxF bytesPerRow:32*4];
        [bP replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:pxB bytesPerRow:32*4];

        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w107_dual_paraboloid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setFragmentTexture:fP atIndex:0]; [e setFragmentTexture:bP atIndex:1]; [e setFragmentSamplerState:smp_cl atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.60f, 1.60f, 1.60f), 1,1,1,1);
        float cam[4] = {2.7f, 2.2f, 3.4f, 0};
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w107_10_3d_dual_paraboloid_env_map", rt, W, H);
    }

    // ---- 11: 3D Red-Cyan Anaglyph Stereo (MTLColorWriteMask Red vs Green|Blue) ----
    {
        MTLRenderPipelineDescriptor *pdL = [MTLRenderPipelineDescriptor new];
        pdL.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pdL.fragmentFunction = [lib newFunctionWithName:@"fs_w96_lit3d"];
        pdL.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdL.colorAttachments[0].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskAlpha;
        pdL.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso_L = [dev newRenderPipelineStateWithDescriptor:pdL error:nil];
        pdL.colorAttachments[0].writeMask = MTLColorWriteMaskGreen | MTLColorWriteMaskBlue | MTLColorWriteMaskAlpha;
        id<MTLRenderPipelineState> pso_R = [dev newRenderPipelineStateWithDescriptor:pdL error:nil];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        W96Mat4 vL = w96_mat_lookat(-0.45f, 1.8f, 3.4f, 0, 0, 0, 0, 1, 0);
        W96Mat4 vR = w96_mat_lookat( 0.45f, 1.8f, 3.4f, 0, 0, 0, 0, 1, 0);
        W96Mat4 m  = w96_mat_mul(w96_mat_roty(0.50f), w96_mat_scale(1.50f, 1.50f, 1.50f));
        W96MVPHost uL = w98_mk_mvp(w96_mat_mul(proj, vL), m, 0.92f, 0.92f, 0.92f, 1);
        W96MVPHost uR = w98_mk_mvp(w96_mat_mul(proj, vR), m, 0.92f, 0.92f, 0.92f, 1);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = rt; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.09, 1);
        rp0.depthAttachment.texture = dt; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionDontCare; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_L]; [e0 setDepthStencilState:dss_less]; [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        [e0 setVertexBytes:&uL length:sizeof(uL) atIndex:1]; [e0 setFragmentBytes:&uL length:sizeof(uL) atIndex:0];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionLoad; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_R]; [e1 setDepthStencilState:dss_less]; [e1 setVertexBuffer:vbCube offset:0 atIndex:0];
        [e1 setVertexBytes:&uR length:sizeof(uR) atIndex:1]; [e1 setFragmentBytes:&uR length:sizeof(uR) atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w107_11_3d_anaglyph_red_cyan_stereo", rt, W, H);
    }

    // ---- 12: Weighted Blended Order-Independent Transparency (WBOIT) MRT + Independent Blend ----
    {
        id<MTLTexture> accTex = w96_make_tex(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> revTex = w96_make_tex(dev, MTLPixelFormatR16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> rt     = w98_mk_rt(dev, W, H);

        MTLRenderPipelineDescriptor *pdW = [MTLRenderPipelineDescriptor new];
        pdW.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pdW.fragmentFunction = [lib newFunctionWithName:@"fs_w107_wboit_accum"];
        pdW.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
        pdW.colorAttachments[0].blendingEnabled = YES;
        pdW.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        pdW.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        pdW.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        pdW.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        pdW.colorAttachments[1].pixelFormat = MTLPixelFormatR16Float;
        pdW.colorAttachments[1].blendingEnabled = YES;
        pdW.colorAttachments[1].sourceRGBBlendFactor = MTLBlendFactorZero;
        pdW.colorAttachments[1].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceColor;
        pdW.colorAttachments[1].sourceAlphaBlendFactor = MTLBlendFactorZero;
        pdW.colorAttachments[1].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> pso_w = [dev newRenderPipelineStateWithDescriptor:pdW error:nil];
        id<MTLRenderPipelineState> pso_c = make_pso(dev, lib, @"vs_fullscreen", @"fs_w107_wboit_composite", MTLPixelFormatRGBA8Unorm, nil, nil);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = accTex; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
        rp0.colorAttachments[1].texture = revTex; rp0.colorAttachments[1].loadAction = MTLLoadActionClear; rp0.colorAttachments[1].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[1].clearColor = MTLClearColorMake(1, 1, 1, 1);
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_w]; [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        float pos[4][3] = {{-0.55f,0.15f,-0.55f},{0.55f,-0.10f,-0.25f},{-0.25f,-0.20f,0.35f},{0.35f,0.20f,0.55f}};
        float col[4][4] = {{0.95f,0.22f,0.22f,0.52f},{0.22f,0.88f,0.35f,0.52f},{0.25f,0.52f,0.96f,0.52f},{0.96f,0.82f,0.18f,0.52f}};
        for (int i = 0; i < 4; ++i) {
            W96Mat4 m = w96_mat_mul(w96_mat_trans(pos[i][0], pos[i][1], pos[i][2]), w96_mat_scale(1.1f, 1.1f, 1.1f));
            W96MVPHost u = w98_mk_mvp(vp, m, col[i][0], col[i][1], col[i][2], col[i][3]);
            [e0 setVertexBytes:&u length:sizeof(u) atIndex:1];
            [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        }
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_c]; [e1 setFragmentTexture:accTex atIndex:0]; [e1 setFragmentTexture:revTex atIndex:1];
        [e1 setFragmentSamplerState:smp_cl atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w107_12_3d_order_independent_wboit", rt, W, H);
    }
    }
}
