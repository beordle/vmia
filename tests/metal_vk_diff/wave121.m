// Wave 121: P4 #2 — Framebuffer Fetch Programmable Blend, Single-Pass Deferred & HDR/Int/Packed RTs (+6 tests)

static uint32_t w121_pack_rgb9e5(float r, float g, float b) {
    float mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
    int exp_s = 0;
    if (mx > 0.0f) {
        float fm = frexpf(mx, &exp_s);
        (void)fm;
    }
    int exp_biased = exp_s + 15;
    if (exp_biased < 0) exp_biased = 0;
    if (exp_biased > 31) exp_biased = 31;
    float scale = ldexpf(1.0f, 9 - (exp_biased - 15));
    uint32_t ir = (uint32_t)lroundf(r * scale); if (ir > 511u) ir = 511u;
    uint32_t ig = (uint32_t)lroundf(g * scale); if (ig > 511u) ig = 511u;
    uint32_t ib = (uint32_t)lroundf(b * scale); if (ib > 511u) ib = 511u;
    return ir | (ig << 9) | (ib << 18) | ((uint32_t)exp_biased << 27);
}

static void run_wave121_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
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

    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];

    // ---- 01: Framebuffer Fetch Programmable Blending ([[color(0)]] Screen Blend in Same RP) ----
    {
        id<MTLRenderPipelineState> psoLit = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLRenderPipelineState> psoFb  = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w121_fb_fetch_blend", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        // Draw opaque back cube
        [e setRenderPipelineState:psoLit]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(-0.3f, 0.0f, -0.35f), w96_mat_scale(1.1f, 1.1f, 1.1f)), 0.90f, 0.28f, 0.22f, 1);
        [e setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e setFragmentBytes:&u1 length:sizeof(u1) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        // Draw front sphere with programmable Screen blend reading [[color(0)]]
        [e setRenderPipelineState:psoFb]; [e setDepthStencilState:dss_less_ro];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u2 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(0.25f, 0.0f, 0.45f), w96_mat_scale(1.1f, 1.1f, 1.1f)), 0.22f, 0.72f, 0.96f, 1);
        [e setVertexBytes:&u2 length:sizeof(u2) atIndex:1]; [e setFragmentBytes:&u2 length:sizeof(u2) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w121_01_framebuffer_fetch_prog_blend_3d", rt, W, H);
    }

    // ---- 02: Single-Pass Tile-Style Deferred Lighting via [[color(0)]] + [[color(1)]] Fetch ----
    {
        id<MTLTexture> c0 = w98_mk_rt(dev, W, H), c1 = w98_mk_rt(dev, W, H);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        MTLRenderPipelineDescriptor *pdG = [MTLRenderPipelineDescriptor new];
        pdG.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pdG.fragmentFunction = [lib newFunctionWithName:@"fs_w121_tile_gbuf"];
        pdG.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdG.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdG.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoG = [dev newRenderPipelineStateWithDescriptor:pdG error:nil];

        MTLRenderPipelineDescriptor *pdL = [MTLRenderPipelineDescriptor new];
        pdL.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pdL.fragmentFunction = [lib newFunctionWithName:@"fs_w121_tile_light"];
        pdL.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdL.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdL.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoL = [dev newRenderPipelineStateWithDescriptor:pdL error:nil];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = c0; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,0);
        rp.colorAttachments[1].texture = c1; rp.colorAttachments[1].loadAction = MTLLoadActionClear; rp.colorAttachments[1].storeAction = MTLStoreActionDontCare; rp.colorAttachments[1].clearColor = MTLClearColorMake(0.5,0.5,1,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:psoG]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(-0.75f, 0.0f, 0.0f), w96_mat_scale(1.05f, 1.05f, 1.05f)), 0.95f, 0.35f, 0.25f, 1);
        [e setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e setFragmentBytes:&u1 length:sizeof(u1) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        W96MVPHost u2 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans( 0.75f, 0.0f, 0.0f), w96_mat_scale(1.05f, 1.05f, 1.05f)), 0.25f, 0.86f, 0.45f, 1);
        [e setVertexBytes:&u2 length:sizeof(u2) atIndex:1]; [e setFragmentBytes:&u2 length:sizeof(u2) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        // Same render pass lighting!
        [e setRenderPipelineState:psoL]; [e setDepthStencilState:w96_make_dss(dev, MTLCompareFunctionAlways, NO)];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w121_02_framebuffer_fetch_mrt2_gbuf_light_3d", c0, W, H);
    }

    // ---- 03: HDR Render Targets (RGBA32Float + RG11B10Float MRT) -> Reinhard Tonemap ----
    {
        id<MTLTexture> t32 = w96_make_tex(dev, MTLPixelFormatRGBA32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> t11 = w96_make_tex(dev, MTLPixelFormatRG11B10Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> rt  = w98_mk_rt(dev, W, H);
        id<MTLTexture> dt  = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        MTLRenderPipelineDescriptor *pdH = [MTLRenderPipelineDescriptor new];
        pdH.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pdH.fragmentFunction = [lib newFunctionWithName:@"fs_w121_hdr_write"];
        pdH.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
        pdH.colorAttachments[1].pixelFormat = MTLPixelFormatRG11B10Float;
        pdH.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoH = [dev newRenderPipelineStateWithDescriptor:pdH error:nil];

        MTLRenderPipelineDescriptor *pdR = [MTLRenderPipelineDescriptor new];
        pdR.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pdR.fragmentFunction = [lib newFunctionWithName:@"fs_w121_hdr_reinhard"];
        pdR.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoR = [dev newRenderPipelineStateWithDescriptor:pdR error:nil];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = t32; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore; rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.05,0.07,0.12,1);
        rp1.colorAttachments[1].texture = t11; rp1.colorAttachments[1].loadAction = MTLLoadActionClear; rp1.colorAttachments[1].storeAction = MTLStoreActionStore; rp1.colorAttachments[1].clearColor = MTLClearColorMake(0.05,0.07,0.12,1);
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:psoH]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.55f, 1.55f, 1.55f), 0.95f, 0.55f, 0.25f, 1);
        [e1 setVertexBytes:&u length:sizeof(u) atIndex:1]; [e1 setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:psoR];
        [e2 setFragmentTexture:t32 atIndex:0]; [e2 setFragmentTexture:t11 atIndex:1]; [e2 setFragmentSamplerState:smp atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w121_03_hdr_rt_rgba32f_and_rg11b10f_3d", rt, W, H);
    }

    // ---- 04: Integer RT RGBA16Uint Object-ID Picking + Visualization ----
    {
        id<MTLTexture> idTex = w96_make_tex(dev, MTLPixelFormatRGBA16Uint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> rt    = w98_mk_rt(dev, W, H);
        id<MTLTexture> dt    = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        MTLRenderPipelineDescriptor *pdId = [MTLRenderPipelineDescriptor new];
        pdId.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pdId.fragmentFunction = [lib newFunctionWithName:@"fs_w121_obj_id"];
        pdId.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Uint;
        pdId.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoId = [dev newRenderPipelineStateWithDescriptor:pdId error:nil];

        MTLRenderPipelineDescriptor *pdVis = [MTLRenderPipelineDescriptor new];
        pdVis.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pdVis.fragmentFunction = [lib newFunctionWithName:@"fs_w121_vis_obj_id"];
        pdVis.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoVis = [dev newRenderPipelineStateWithDescriptor:pdVis error:nil];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = idTex; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore; rp1.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,0);
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:psoId]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0];
        for (uint32_t i = 0; i < 3; ++i) {
            uint32_t oid = i + 1u;
            W96MVPHost u = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(((float)i - 1.0f) * 1.25f, 0.0f, 0.0f), w96_mat_scale(0.55f, 0.55f, 0.55f)), 1,1,1,1);
            [e1 setVertexBytes:&u length:sizeof(u) atIndex:1]; [e1 setFragmentBytes:&oid length:sizeof(oid) atIndex:0];
            [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        }
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:psoVis]; [e2 setFragmentTexture:idTex atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w121_04_integer_rt_rgba16uint_object_id_3d", rt, W, H);
    }

    // ---- 05: Packed RT RGB10A2Unorm + RGB9E5Float Texture Sampling on 3D Sphere ----
    {
        uint32_t e5px[16 * 16];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                float u = (float)x / 15.0f, v = (float)y / 15.0f;
                e5px[y * 16 + x] = w121_pack_rgb9e5(0.2f + 0.8f * u, 0.15f + 0.75f * v, 0.9f - 0.6f * u);
            }
        id<MTLTexture> tE5 = w96_make_tex(dev, MTLPixelFormatRGB9E5Float, 16, 16, MTLTextureUsageShaderRead);
        [tE5 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:e5px bytesPerRow:16 * 4];

        id<MTLTexture> rt10 = w96_make_tex(dev, MTLPixelFormatRGB10A2Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> rt   = w98_mk_rt(dev, W, H);
        id<MTLTexture> dt   = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLRenderPipelineState> pso10 = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w113_sample_tex2d", MTLPixelFormatRGB10A2Unorm, MTLPixelFormatDepth32Float, NO);
        MTLRenderPipelineDescriptor *pdc = [MTLRenderPipelineDescriptor new];
        pdc.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pdc.fragmentFunction = [lib newFunctionWithName:@"fs_sample_plain"];
        pdc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoCopy = [dev newRenderPipelineStateWithDescriptor:pdc error:nil];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt10; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore; rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.05,0.07,0.12,1);
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso10]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.55f, 1.55f, 1.55f), 1,1,1,1);
        [e1 setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e1 setFragmentTexture:tE5 atIndex:0]; [e1 setFragmentSamplerState:smp atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:psoCopy]; [e2 setFragmentTexture:rt10 atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w121_05_packed_rt_rgb10a2unorm_and_rgb9e5_3d", rt, W, H);
    }

    // ---- 06: RG16Float Depth Moments (z, z^2) Variance Map ----
    {
        id<MTLTexture> mom = w96_make_tex(dev, MTLPixelFormatRG16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> rt  = w98_mk_rt(dev, W, H);
        id<MTLTexture> dt  = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLRenderPipelineState> psoM = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w121_moments", MTLPixelFormatRG16Float, MTLPixelFormatDepth32Float, NO);
        MTLRenderPipelineDescriptor *pdV = [MTLRenderPipelineDescriptor new];
        pdV.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pdV.fragmentFunction = [lib newFunctionWithName:@"fs_w121_vis_moments"];
        pdV.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoV = [dev newRenderPipelineStateWithDescriptor:pdV error:nil];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = mom; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore; rp1.colorAttachments[0].clearColor = MTLClearColorMake(1,1,0,1);
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:psoM]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(-0.5f, 0.0f, 0.2f), w96_mat_scale(0.95f, 0.95f, 0.95f)), 1,1,1,1);
        [e1 setVertexBytes:&u1 length:sizeof(u1) atIndex:1];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u2 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans( 0.5f, 0.0f,-0.2f), w96_mat_scale(1.1f, 1.1f, 1.1f)), 1,1,1,1);
        [e1 setVertexBytes:&u2 length:sizeof(u2) atIndex:1];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:psoV]; [e2 setFragmentTexture:mom atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w121_06_r16f_rg16f_shadow_moments_vsm_3d", rt, W, H);
    }
    } // @autoreleasepool
}
