// Wave 101: Advanced Compute-for-3D & Pipeline Completeness Suite (+12 tests)
// Covers: Compute Hi-Z Depth Pyramid, Threadgroup Shared-Memory Separable Gaussian Blur,
// Compute Bitonic Sort for Back-to-Front 3D Alpha Blending, Compute Luminance Histogram + Auto-Exposure,
// Cross-Block SSBO Load+Bitcast+Store Stress Test, Depth16Unorm 3D Shadow+Depth,
// All 4 Winding x CullMode Combinations, 3D Editor Line/LineStrip Gizmo,
// Packed HDR RG11B10Float RT + RGB9E5Float IBL, Blit Sub-Region Texture Atlas -> 3D Cube,
// Procedural Analytical-Tangent 3D Torus Normal Mapping, and Depth-Aware Bilateral SSAO Denoise.

static uint32_t w101_pack_rgb9e5(float r, float g, float b) {
    float mx = fmaxf(fmaxf(r, g), b);
    if (mx < 1e-6f) return 0u;
    int exp_s = (int)floorf(log2f(mx)) + 16;
    if (exp_s < 0) exp_s = 0; if (exp_s > 31) exp_s = 31;
    float denom = ldexpf(1.0f, exp_s - 24);
    uint32_t rm = (uint32_t)fminf(floorf(r / denom + 0.5f), 511.0f);
    uint32_t gm = (uint32_t)fminf(floorf(g / denom + 0.5f), 511.0f);
    uint32_t bm = (uint32_t)fminf(floorf(b / denom + 0.5f), 511.0f);
    return rm | (gm << 9) | (bm << 18) | ((uint32_t)exp_s << 27);
}

static void run_wave101_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    W96VertHost cubeV[24]; uint16_t cubeI[36];
    w96_make_cube(cubeV, cubeI);
    id<MTLBuffer> vbCube = [dev newBufferWithBytes:cubeV length:sizeof(cubeV) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibCube = [dev newBufferWithBytes:cubeI length:sizeof(cubeI) options:MTLResourceStorageModeShared];

    W96VertHost sphV[256]; uint16_t sphI[1024]; int sphNv = 0, sphNi = 0;
    w98_make_sphere(sphV, sphI, &sphNv, &sphNi, 10, 14, 0.85f);
    id<MTLBuffer> vbSph = [dev newBufferWithBytes:sphV length:(size_t)sphNv * sizeof(W96VertHost) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibSph = [dev newBufferWithBytes:sphI length:(size_t)sphNi * sizeof(uint16_t) options:MTLResourceStorageModeShared];

    W96Mat4 view = w96_mat_lookat(2.8f, 2.3f, 3.6f, 0, 0.0f, 0, 0, 1, 0);
    W96Mat4 proj = w96_mat_persp(0.92f, 1.0f, 0.2f, 30.0f, 0);
    W96Mat4 vp = w96_mat_mul(proj, view);

    id<MTLDepthStencilState> dss_less    = w96_make_dss(dev, MTLCompareFunctionLessEqual, YES);
    id<MTLDepthStencilState> dss_less_ro = w96_make_dss(dev, MTLCompareFunctionLessEqual, NO);

    MTLSamplerDescriptor *sd_lin = [MTLSamplerDescriptor new];
    sd_lin.minFilter = MTLSamplerMinMagFilterLinear; sd_lin.magFilter = MTLSamplerMinMagFilterLinear;
    sd_lin.mipFilter = MTLSamplerMipFilterNearest;
    sd_lin.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_lin.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_lin = [dev newSamplerStateWithDescriptor:sd_lin];

    MTLSamplerDescriptor *sd_near = [MTLSamplerDescriptor new];
    sd_near.minFilter = MTLSamplerMinMagFilterNearest; sd_near.magFilter = MTLSamplerMinMagFilterNearest;
    sd_near.mipFilter = MTLSamplerMipFilterNearest;
    sd_near.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_near.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_near = [dev newSamplerStateWithDescriptor:sd_near];

    id<MTLRenderPipelineState> pso_lit = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

    // ---- 01: Compute Hi-Z Depth Pyramid (3-Level Max-Depth Mip Chain) ----
    {
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        MTLTextureDescriptor *hd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:64 height:64 mipmapped:YES];
        hd.mipmapLevelCount = 3; hd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        hd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> hiz = [dev newTextureWithDescriptor:hd];
        id<MTLTexture> hiz0 = [hiz newTextureViewWithPixelFormat:MTLPixelFormatR32Float textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)];
        id<MTLTexture> hiz1 = [hiz newTextureViewWithPixelFormat:MTLPixelFormatR32Float textureType:MTLTextureType2D levels:NSMakeRange(1,1) slices:NSMakeRange(0,1)];
        id<MTLTexture> hiz2 = [hiz newTextureViewWithPixelFormat:MTLPixelFormatR32Float textureType:MTLTextureType2D levels:NSMakeRange(2,1) slices:NSMakeRange(0,1)];

        id<MTLRenderPipelineState> pso_d = w96_make_pso(dev, lib, @"vs_w96_mesh3d", nil, MTLPixelFormatInvalid, MTLPixelFormatDepth32Float, NO);
        id<MTLComputePipelineState> cpCopy = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w101_hiz_copy"] error:nil];
        id<MTLComputePipelineState> cpRed  = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w101_hiz_reduce"] error:nil];
        id<MTLRenderPipelineState> pso_v   = w98_mk_pso(dev, lib, @"vs_fullscreen", @"fs_w101_hiz_vis");

        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.depthAttachment.texture = dt; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionStore; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_d]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 m0 = w96_mat_mul(w96_mat_trans(-0.55f, 0.1f, 0.5f), w96_mat_scale(0.9f, 1.3f, 0.9f));
        W96Mat4 m1 = w96_mat_mul(w96_mat_trans( 0.75f,-0.2f,-0.5f), w96_mat_scale(1.1f, 1.0f, 1.1f));
        W96MVPHost u0 = w98_mk_mvp(vp, m0, 1,1,1,1), u1 = w98_mk_mvp(vp, m1, 1,1,1,1);
        [e0 setVertexBytes:&u0 length:sizeof(u0) atIndex:1]; [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpCopy]; [ce setTexture:dt atIndex:0]; [ce setTexture:hiz0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce setComputePipelineState:cpRed];
        uint32_t d32[4] = {32, 32, 0, 0}; [ce setBytes:d32 length:sizeof(d32) atIndex:0];
        [ce setTexture:hiz0 atIndex:0]; [ce setTexture:hiz1 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(32, 32, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        uint32_t d16[4] = {16, 16, 0, 0}; [ce setBytes:d16 length:sizeof(d16) atIndex:0];
        [ce setTexture:hiz1 atIndex:0]; [ce setTexture:hiz2 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(16, 16, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_v]; [e1 setFragmentTexture:hiz atIndex:0]; [e1 setFragmentSamplerState:smp_near atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w101_01_compute_hiz_depth_pyramid", rt, W, H);
    }

    // ---- 02: Compute Shared-Memory 2-Pass Separable Gaussian Blur ----
    {
        id<MTLTexture> sc = w98_mk_rt(dev, W, H);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> mid = [dev newTextureWithDescriptor:td];
        id<MTLTexture> outT = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cpH = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w101_blur_h"] error:nil];
        id<MTLComputePipelineState> cpV = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w101_blur_v"] error:nil];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = sc; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.14, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_lit]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 m = w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(1.45f, 1.45f, 1.45f));
        W96MVPHost u = w98_mk_mvp(vp, m, 0.98f, 0.42f, 0.18f, 1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];

        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpH]; [ce setTexture:sc atIndex:0]; [ce setTexture:mid atIndex:1];
        [ce dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce setComputePipelineState:cpV]; [ce setTexture:mid atIndex:0]; [ce setTexture:outT atIndex:1];
        [ce dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(1, 16, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w101_02_compute_separable_gaussian_blur", outT, W, H);
    }

    // ---- 03: Compute Bitonic Sort for Back-to-Front 3D Alpha Blending ----
    {
        W96VertHost triCube[36];
        for (int i = 0; i < 36; ++i) triCube[i] = cubeV[cubeI[i]];
        id<MTLBuffer> vbTri = [dev newBufferWithBytes:triCube length:sizeof(triCube) options:MTLResourceStorageModeShared];

        struct { float ps[4]; float col[4]; } quads[16];
        for (int i = 0; i < 16; ++i) {
            int perm = (i * 7 + 3) & 15; // scrambled order!
            float z = -1.5f + (float)perm * 0.20f;
            float x = -0.6f + (float)(perm % 4) * 0.42f;
            float y = -0.45f + (float)(perm / 4) * 0.32f;
            quads[i].ps[0] = x; quads[i].ps[1] = y; quads[i].ps[2] = z; quads[i].ps[3] = 0.55f;
            quads[i].col[0] = (perm & 1) ? 0.95f : 0.20f;
            quads[i].col[1] = (perm & 2) ? 0.85f : 0.25f;
            quads[i].col[2] = (perm & 4) ? 0.95f : 0.30f;
            quads[i].col[3] = 0.42f;
        }
        id<MTLBuffer> bIn = [dev newBufferWithBytes:quads length:sizeof(quads) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:sizeof(quads) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpSort = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w101_bitonic_sort"] error:nil];
        id<MTLRenderPipelineState> pso_bl = w96_make_pso(dev, lib, @"vs_w98_ind_cubes", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, YES);

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        float cam[4] = {2.8f, 2.3f, 3.6f, 0};
        [ce setComputePipelineState:cpSort];
        [ce setBuffer:bIn offset:0 atIndex:0]; [ce setBuffer:bOut offset:0 atIndex:1];
        [ce setBytes:cam length:sizeof(cam) atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_bl]; [e setDepthStencilState:dss_less_ro];
        [e setVertexBuffer:vbTri offset:0 atIndex:0]; [e setVertexBuffer:bOut offset:0 atIndex:1];
        [e setVertexBytes:&vp length:sizeof(vp) atIndex:2];
        W96MVPHost uLit = w98_mk_mvp(vp, w96_mat_ident(), 1,1,1,1);
        [e setFragmentBytes:&uLit length:sizeof(uLit) atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:36 instanceCount:16];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w101_03_compute_bitonic_depth_sort_3d", rt, W, H);
    }

    // ---- 04: Compute Luminance Histogram + Auto-Exposure Tone-Mapping ----
    {
        id<MTLTexture> hdr = w96_make_tex(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLBuffer> bBins = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        memset(bBins.contents, 0, 16 * 4);
        id<MTLRenderPipelineState> pso_hdr = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA16Float, MTLPixelFormatDepth32Float, NO);
        id<MTLComputePipelineState> cpHist = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w101_histogram"] error:nil];
        id<MTLRenderPipelineState> pso_exp = w98_mk_pso(dev, lib, @"vs_fullscreen", @"fs_w101_auto_expose");

        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = hdr; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.45, 0.55, 0.85, 1);
        rp0.depthAttachment.texture = dt; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionDontCare; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_hdr]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 m = w96_mat_scale(1.45f, 1.45f, 1.45f);
        W96MVPHost u = w98_mk_mvp(vp, m, 2.8f, 1.9f, 0.9f, 1);
        [e0 setVertexBytes:&u length:sizeof(u) atIndex:1]; [e0 setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e0 endEncoding];

        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpHist]; [ce setTexture:hdr atIndex:0]; [ce setBuffer:bBins offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_exp];
        [e1 setFragmentTexture:hdr atIndex:0]; [e1 setFragmentBuffer:bBins offset:0 atIndex:0];
        [e1 setFragmentSamplerState:smp_lin atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w101_04_compute_histogram_auto_exposure", rt, W, H);
    }

    // ---- 05: Cross-Block SSBO Load + Store Stress Test ----
    {
        W96VertHost triCube[36];
        for (int i = 0; i < 36; ++i) triCube[i] = cubeV[cubeI[i]];
        id<MTLBuffer> vbTri = [dev newBufferWithBytes:triCube length:sizeof(triCube) options:MTLResourceStorageModeShared];
        struct { float ps[4]; float col[4]; } insts[4] = {
            {{-1.2f, 0.0f, 0.0f, 0.48f}, {0.90f, 0.30f, 0.25f, 1}},
            {{-0.4f, 0.0f, 0.2f, 0.48f}, {0.25f, 0.85f, 0.40f, 1}},
            {{ 0.4f, 0.0f,-0.2f, 0.48f}, {0.25f, 0.52f, 0.92f, 1}},
            {{ 1.2f, 0.0f, 0.0f, 0.48f}, {0.92f, 0.80f, 0.20f, 1}},
        };
        id<MTLBuffer> bInst = [dev newBufferWithBytes:insts length:sizeof(insts) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpRW = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w101_cross_block_rw"] error:nil];
        id<MTLRenderPipelineState> pso_i = w96_make_pso(dev, lib, @"vs_w98_ind_cubes", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        float ctrl[4] = {0.55f, 0, 0, 0};
        [ce setComputePipelineState:cpRW]; [ce setBuffer:bInst offset:0 atIndex:0]; [ce setBytes:ctrl length:sizeof(ctrl) atIndex:1];
        [ce dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_i]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbTri offset:0 atIndex:0]; [e setVertexBuffer:bInst offset:0 atIndex:1]; [e setVertexBytes:&vp length:sizeof(vp) atIndex:2];
        W96MVPHost uLit = w98_mk_mvp(vp, w96_mat_ident(), 1,1,1,1);
        [e setFragmentBytes:&uLit length:sizeof(uLit) atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:36 instanceCount:4];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w101_05_cross_block_ssbo_load_store_3d", rt, W, H);
    }

    // ---- 06: Depth16Unorm 3D Depth Buffer ----
    {
        id<MTLRenderPipelineState> pso_d16 = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth16Unorm, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth16Unorm, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.12, 0.18, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_d16]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 m0 = w96_mat_mul(w96_mat_trans(-0.35f, 0.0f,  0.35f), w96_mat_scale(1.1f, 1.1f, 1.1f));
        W96Mat4 m1 = w96_mat_mul(w96_mat_trans( 0.35f, 0.18f,-0.35f), w96_mat_scale(1.1f, 1.1f, 1.1f));
        W96MVPHost u0 = w98_mk_mvp(vp, m0, 0.90f, 0.32f, 0.28f, 1), u1 = w98_mk_mvp(vp, m1, 0.28f, 0.72f, 0.95f, 1);
        [e setVertexBytes:&u0 length:sizeof(u0) atIndex:1]; [e setFragmentBytes:&u0 length:sizeof(u0) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e setFragmentBytes:&u1 length:sizeof(u1) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w101_06_depth16unorm_3d_scene", rt, W, H);
    }

    // ---- 07: All 4 Winding (CW/CCW) x CullMode (Front/Back) Combinations ----
    {
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_lit]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        MTLWinding winds[4] = {MTLWindingCounterClockwise, MTLWindingCounterClockwise, MTLWindingClockwise, MTLWindingClockwise};
        MTLCullMode culls[4] = {MTLCullModeBack, MTLCullModeFront, MTLCullModeBack, MTLCullModeFront};
        float cols[4][3] = {{0.92f,0.32f,0.28f},{0.28f,0.88f,0.42f},{0.28f,0.58f,0.95f},{0.95f,0.82f,0.22f}};
        for (int q = 0; q < 4; ++q) {
            MTLViewport v = {(double)((q & 1) * 32), (double)((q >> 1) * 32), 32.0, 32.0, 0.0, 1.0};
            [e setViewport:v];
            [e setFrontFacingWinding:winds[q]];
            [e setCullMode:culls[q]];
            W96Mat4 m = w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(1.45f, 1.45f, 1.45f));
            W96MVPHost u = w98_mk_mvp(vp, m, cols[q][0], cols[q][1], cols[q][2], 1);
            [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        }
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w101_07_winding_and_cull_modes_3d", rt, W, H);
    }

    // ---- 08: 3D Editor Axis Gizmo + Orbit Ring (Line + LineStrip with Depth Test) ----
    {
        struct { float pos[4]; float col[4]; } axes[6] = {
            {{0,0,0,1},{1,0.15f,0.15f,1}}, {{2.0f,0,0,1},{1,0.15f,0.15f,1}},
            {{0,0,0,1},{0.15f,1,0.2f,1}},  {{0,2.0f,0,1},{0.15f,1,0.2f,1}},
            {{0,0,0,1},{0.2f,0.45f,1,1}},  {{0,0,2.0f,1},{0.2f,0.45f,1,1}},
        };
        struct { float pos[4]; float col[4]; } ring[25];
        for (int i = 0; i < 25; ++i) {
            float a = (float)i * (6.2831853f / 24.0f);
            ring[i].pos[0] = cosf(a) * 1.65f; ring[i].pos[1] = 0.0f; ring[i].pos[2] = sinf(a) * 1.65f; ring[i].pos[3] = 1.0f;
            ring[i].col[0] = 0.98f; ring[i].col[1] = 0.85f; ring[i].col[2] = 0.20f; ring[i].col[3] = 1.0f;
        }
        id<MTLBuffer> bAx = [dev newBufferWithBytes:axes length:sizeof(axes) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bRg = [dev newBufferWithBytes:ring length:sizeof(ring) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso_ln = w96_make_pso(dev, lib, @"vs_w101_line3d", @"fs_w101_line3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.07, 0.09, 0.14, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setDepthStencilState:dss_less];
        [e setRenderPipelineState:pso_lit]; [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 m = w96_mat_scale(0.85f, 0.85f, 0.85f);
        W96MVPHost u = w98_mk_mvp(vp, m, 0.55f, 0.58f, 0.65f, 1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];

        [e setRenderPipelineState:pso_ln];
        [e setVertexBytes:&vp length:sizeof(vp) atIndex:1];
        [e setVertexBuffer:bAx offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:6];
        [e setVertexBuffer:bRg offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:25];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w101_08_3d_lines_and_linestrip_gizmo", rt, W, H);
    }

    // ---- 09: Packed HDR Formats (RG11B10Float RT + RGB9E5Float Environment) ----
    {
        MTLTextureDescriptor *ed = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGB9E5Float width:16 height:16 mipmapped:NO];
        ed.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> envE5 = [dev newTextureWithDescriptor:ed];
        uint32_t e5px[16 * 16];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            float u = (float)x / 15.0f, v = (float)y / 15.0f;
            float sun = (abs(x - 10) <= 2 && abs(y - 4) <= 2) ? 6.0f : 0.0f;
            e5px[y * 16 + x] = w101_pack_rgb9e5(0.2f + 1.2f * u + sun, 0.3f + 0.9f * (1.0f - v) + sun * 0.8f, 0.5f + 1.1f * v + sun * 0.4f);
        }
        [envE5 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:e5px bytesPerRow:16 * 4];

        id<MTLTexture> hdr11 = w96_make_tex(dev, MTLPixelFormatRG11B10Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLRenderPipelineState> pso_e5 = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w101_hdr_env", MTLPixelFormatRG11B10Float, MTLPixelFormatDepth32Float, NO);
        id<MTLRenderPipelineState> pso_tm = w98_mk_pso(dev, lib, @"vs_fullscreen", @"fs_w100_grand_tonemap");

        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = hdr11; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.14, 0.24, 1);
        rp0.depthAttachment.texture = dt; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionDontCare; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_e5]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 m = w96_mat_scale(1.45f, 1.45f, 1.45f);
        W96MVPHost u = w98_mk_mvp(vp, m, 0.9f, 0.85f, 0.8f, 1);
        float cam[4] = {2.8f, 2.3f, 3.6f, 0};
        [e0 setVertexBytes:&u length:sizeof(u) atIndex:1]; [e0 setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e0 setFragmentTexture:envE5 atIndex:0]; [e0 setFragmentSamplerState:smp_lin atIndex:0];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_tm]; [e1 setFragmentTexture:hdr11 atIndex:0]; [e1 setFragmentSamplerState:smp_lin atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w101_09_rg11b10f_and_rgb9e5_hdr_3d", rt, W, H);
    }

    // ---- 10: Blit Sub-Region Texture Atlas -> 3D Cube ----
    {
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        sd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> srcs[4];
        const uint8_t scols[4][3] = {{235,65,55},{55,215,85},{55,125,240},{245,205,45}};
        for (int q = 0; q < 4; ++q) {
            srcs[q] = [dev newTextureWithDescriptor:sd];
            uint8_t p[16*16*4];
            for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                int chk = ((x/4 + y/4) & 1) ? 255 : 150;
                int i = (y * 16 + x) * 4;
                p[i+0] = (uint8_t)((scols[q][0] * chk) / 255);
                p[i+1] = (uint8_t)((scols[q][1] * chk) / 255);
                p[i+2] = (uint8_t)((scols[q][2] * chk) / 255);
                p[i+3] = 255;
            }
            [srcs[q] replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p bytesPerRow:64];
        }
        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        ad.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> atlas = [dev newTextureWithDescriptor:ad];
        id<MTLRenderPipelineState> pso_ts = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w99_tex_simple", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        for (int q = 0; q < 4; ++q) {
            [bl copyFromTexture:srcs[q] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(16, 16, 1)
                      toTexture:atlas destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake((NSUInteger)((q & 1) * 16), (NSUInteger)((q >> 1) * 16), 0)];
        }
        [bl endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_ts]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 m = w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(1.55f, 1.55f, 1.55f));
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e setFragmentTexture:atlas atIndex:0]; [e setFragmentSamplerState:smp_lin atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w101_10_blit_3d_subregion_copy", rt, W, H);
    }

    // ---- 11: Procedural 3D Torus with Analytical Tangents + Normal Mapping ----
    {
        const int U = 18, V = 12;
        W96VertHost torV[(U + 1) * (V + 1)];
        uint16_t torI[U * V * 6];
        int nv = 0, ni = 0;
        float R = 1.05f, r = 0.42f;
        for (int i = 0; i <= U; ++i) {
            float u = (float)i / (float)U, phi = u * 6.2831853f;
            float cp = cosf(phi), sp = sinf(phi);
            for (int j = 0; j <= V; ++j) {
                float v = (float)j / (float)V, th = v * 6.2831853f;
                float ct = cosf(th), st = sinf(th);
                W96VertHost vt; memset(&vt, 0, sizeof(vt));
                vt.pos[0] = (R + r * ct) * cp; vt.pos[1] = r * st; vt.pos[2] = (R + r * ct) * sp;
                vt.nrm[0] = ct * cp; vt.nrm[1] = st; vt.nrm[2] = ct * sp;
                vt.uv[0] = u; vt.uv[1] = v;
                vt.tan[0] = -sp; vt.tan[1] = 0.0f; vt.tan[2] = cp; vt.tan[3] = 1.0f;
                torV[nv++] = vt;
            }
        }
        int st = V + 1;
        for (int i = 0; i < U; ++i) for (int j = 0; j < V; ++j) {
            uint16_t a = (uint16_t)(i * st + j), b = (uint16_t)(a + st);
            torI[ni++] = a; torI[ni++] = b; torI[ni++] = (uint16_t)(a + 1);
            torI[ni++] = (uint16_t)(a + 1); torI[ni++] = b; torI[ni++] = (uint16_t)(b + 1);
        }
        id<MTLBuffer> vbT = [dev newBufferWithBytes:torV length:sizeof(torV) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ibT = [dev newBufferWithBytes:torI length:sizeof(torI) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso_tn = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w101_torus_nrm", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_tn]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbT offset:0 atIndex:0];
        W96Mat4 m = w96_mat_rotx(0.55f);
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        float cam[4] = {2.8f, 2.3f, 3.6f, 0};
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)ni indexType:MTLIndexTypeUInt16 indexBuffer:ibT indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w101_11_normal_map_tangent_bitangent_3d", rt, W, H);
    }

    // ---- 12: 2-Pass SSAO + Depth-Aware Bilateral Blur ----
    {
        id<MTLTexture> gPos = w96_make_tex(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> gNrm = w96_make_tex(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> gAlb = w98_mk_rt(dev, W, H);
        id<MTLTexture> gRgh = w96_make_tex(dev, MTLPixelFormatR16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt   = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> rawAo = w98_mk_rt(dev, W, H);
        id<MTLTexture> rt    = w98_mk_rt(dev, W, H);

        MTLRenderPipelineDescriptor *gd = [MTLRenderPipelineDescriptor new];
        gd.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        gd.fragmentFunction = [lib newFunctionWithName:@"fs_w97_gbuffer"];
        gd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        gd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
        gd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        gd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        gd.colorAttachments[3].pixelFormat = MTLPixelFormatR16Float;
        id<MTLRenderPipelineState> pso_g = [dev newRenderPipelineStateWithDescriptor:gd error:nil];
        id<MTLRenderPipelineState> pso_ao = w98_mk_pso(dev, lib, @"vs_fullscreen", @"fs_w97_ssao");
        id<MTLRenderPipelineState> pso_bi = w98_mk_pso(dev, lib, @"vs_fullscreen", @"fs_w101_bilateral_ao");

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = gPos; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[1].texture = gNrm; rp0.colorAttachments[1].loadAction = MTLLoadActionClear; rp0.colorAttachments[1].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[2].texture = gAlb; rp0.colorAttachments[2].loadAction = MTLLoadActionClear; rp0.colorAttachments[2].storeAction = MTLStoreActionDontCare;
        rp0.colorAttachments[3].texture = gRgh; rp0.colorAttachments[3].loadAction = MTLLoadActionClear; rp0.colorAttachments[3].storeAction = MTLStoreActionDontCare;
        rp0.depthAttachment.texture = dt; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionStore; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_g]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mFl = w96_mat_mul(w96_mat_trans(0, -0.75f, 0), w96_mat_scale(4.5f, 0.12f, 4.5f));
        W96Mat4 mBx = w96_mat_mul(w96_mat_trans(0, 0.05f, 0), w96_mat_scale(1.1f, 1.1f, 1.1f));
        W96MVPHost uFl = w98_mk_mvp(vp, mFl, 0.7f,0.7f,0.7f,1), uBx = w98_mk_mvp(vp, mBx, 0.8f,0.5f,0.3f,1);
        [e0 setVertexBytes:&uFl length:sizeof(uFl) atIndex:1]; [e0 setFragmentBytes:&uFl length:sizeof(uFl) atIndex:0];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 setVertexBytes:&uBx length:sizeof(uBx) atIndex:1]; [e0 setFragmentBytes:&uBx length:sizeof(uBx) atIndex:0];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rawAo; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_ao];
        [e1 setFragmentTexture:gPos atIndex:0]; [e1 setFragmentTexture:gNrm atIndex:1]; [e1 setFragmentSamplerState:smp_lin atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso_bi];
        [e2 setFragmentTexture:rawAo atIndex:0]; [e2 setFragmentTexture:dt atIndex:1]; [e2 setFragmentSamplerState:smp_lin atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w101_12_screen_space_ao_bilateral_3d", rt, W, H);
    }

    } // @autoreleasepool
}
