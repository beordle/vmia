// Wave 109: P0 #2 — 6/8-MRT PBR G-Buffer + Dynamic >16 PSO Variant Cache (+6 tests)

static void run_wave109_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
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

    MTLSamplerDescriptor *sd_cl = [MTLSamplerDescriptor new];
    sd_cl.minFilter = MTLSamplerMinMagFilterLinear; sd_cl.magFilter = MTLSamplerMinMagFilterLinear;
    sd_cl.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_cl.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_cl = [dev newSamplerStateWithDescriptor:sd_cl];

    // ---- 01: 6-attachment PBR G-Buffer -> Deferred Lighting Composite ----
    {
        MTLPixelFormat fmts[6] = {
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA16Float, MTLPixelFormatRGBA16Float,
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm,  MTLPixelFormatRGBA8Unorm
        };
        id<MTLTexture> gb[6];
        for (int i = 0; i < 6; ++i)
            gb[i] = w96_make_tex(dev, fmts[i], W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H);

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w109_mrt6_gbuf"];
        for (int i = 0; i < 6; ++i) pd.colorAttachments[i].pixelFormat = fmts[i];
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoG = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> psoC = make_pso(dev, lib, @"vs_fullscreen", @"fs_w109_mrt6_defer", MTLPixelFormatRGBA8Unorm, nil, nil);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        for (int i = 0; i < 6; ++i) {
            rp1.colorAttachments[i].texture = gb[i];
            rp1.colorAttachments[i].loadAction = MTLLoadActionClear;
            rp1.colorAttachments[i].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[i].clearColor = MTLClearColorMake(0, 0, 0, 0);
        }
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:psoG]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(-0.55f, 0.0f, 0.2f), w96_mat_scale(1.1f, 1.1f, 1.1f)), 0.92f, 0.38f, 0.24f, 1);
        [e1 setVertexBytes:&u1 length:sizeof(u1) atIndex:1];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u2 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(0.75f, -0.1f, -0.25f), w96_mat_roty(0.6f)), 0.26f, 0.72f, 0.95f, 1);
        [e1 setVertexBytes:&u2 length:sizeof(u2) atIndex:1];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = make_rpd_clear(rt, 0.05, 0.07, 0.12, 1.0);
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:psoC];
        for (int i = 0; i < 6; ++i) [e2 setFragmentTexture:gb[i] atIndex:i];
        [e2 setFragmentSamplerState:smp_cl atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w109_01_mrt6_pbr_gbuffer_3d", rt, W, H);
    }

    // ---- 02: Full 8-attachment MRT (mixed formats) -> 4x2 Mosaic ----
    {
        MTLPixelFormat fmts[8] = {
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA16Float, MTLPixelFormatRG16Float, MTLPixelFormatR32Float,
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm,  MTLPixelFormatRGBA16Float, MTLPixelFormatRGBA8Unorm
        };
        id<MTLTexture> gb[8];
        for (int i = 0; i < 8; ++i)
            gb[i] = w96_make_tex(dev, fmts[i], W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H);

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w109_mrt8_gbuf"];
        for (int i = 0; i < 8; ++i) pd.colorAttachments[i].pixelFormat = fmts[i];
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoG = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> psoM = make_pso(dev, lib, @"vs_fullscreen", @"fs_w109_mrt8_mosaic", MTLPixelFormatRGBA8Unorm, nil, nil);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        for (int i = 0; i < 8; ++i) {
            rp1.colorAttachments[i].texture = gb[i];
            rp1.colorAttachments[i].loadAction = MTLLoadActionClear;
            rp1.colorAttachments[i].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[i].clearColor = MTLClearColorMake(0.05, 0.06, 0.10, 1.0);
        }
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:psoG]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.45f, 1.45f, 1.45f), 1,1,1,1);
        [e1 setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = make_rpd_clear(rt, 0, 0, 0, 1);
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:psoM];
        for (int i = 0; i < 8; ++i) [e2 setFragmentTexture:gb[i] atIndex:i];
        [e2 setFragmentSamplerState:smp_cl atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w109_02_mrt8_full_gbuffer_3d", rt, W, H);
    }

    // ---- 03: Full 8-MRT Per-Attachment Blending & WriteMask (testing slots 4..7) ----
    {
        id<MTLTexture> gb[8];
        for (int i = 0; i < 8; ++i)
            gb[i] = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H);

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w109_mrt8_gbuf"];
        for (int i = 0; i < 8; ++i) {
            pd.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA8Unorm;
            if (i >= 4) {
                pd.colorAttachments[i].blendingEnabled = YES;
                pd.colorAttachments[i].sourceRGBBlendFactor = MTLBlendFactorOne;
                pd.colorAttachments[i].destinationRGBBlendFactor = MTLBlendFactorOne;
                pd.colorAttachments[i].rgbBlendOperation = MTLBlendOperationAdd;
            }
            if (i == 5) pd.colorAttachments[i].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskBlue;
            if (i == 7) pd.colorAttachments[i].writeMask = MTLColorWriteMaskGreen | MTLColorWriteMaskBlue;
        }
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoG = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> psoM = make_pso(dev, lib, @"vs_fullscreen", @"fs_w109_mrt8_mosaic", MTLPixelFormatRGBA8Unorm, nil, nil);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        for (int i = 0; i < 8; ++i) {
            rp1.colorAttachments[i].texture = gb[i];
            rp1.colorAttachments[i].loadAction = MTLLoadActionClear;
            rp1.colorAttachments[i].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[i].clearColor = MTLClearColorMake(0.15, 0.12, 0.18, 1.0);
        }
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:psoG]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_mul(w96_mat_roty(0.5f), w96_mat_scale(1.45f, 1.45f, 1.45f)), 1,1,1,1);
        [e1 setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = make_rpd_clear(rt, 0, 0, 0, 1);
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:psoM];
        for (int i = 0; i < 8; ++i) [e2 setFragmentTexture:gb[i] atIndex:i];
        [e2 setFragmentSamplerState:smp_cl atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w109_03_mrt8_per_attachment_blend_writemask", rt, W, H);
    }

    // ---- 04: 6-attachment MRT with R32Uint at color(5) + [[depth(any)]] ----
    {
        MTLPixelFormat fmts[6] = {
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm,
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm, MTLPixelFormatR32Uint
        };
        id<MTLTexture> gb[6];
        for (int i = 0; i < 6; ++i)
            gb[i] = w96_make_tex(dev, fmts[i], W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H);

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w109_mrt6_uint_depth"];
        for (int i = 0; i < 6; ++i) pd.colorAttachments[i].pixelFormat = fmts[i];
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoG = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> psoV = make_pso(dev, lib, @"vs_fullscreen", @"fs_w109_mrt6_uint_vis", MTLPixelFormatRGBA8Unorm, nil, nil);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        for (int i = 0; i < 6; ++i) {
            rp1.colorAttachments[i].texture = gb[i];
            rp1.colorAttachments[i].loadAction = MTLLoadActionClear;
            rp1.colorAttachments[i].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[i].clearColor = MTLClearColorMake(0, 0, 0, 0);
        }
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:psoG]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(-0.45f, 0.0f, 0.1f), w96_mat_scale(1.1f, 1.1f, 1.1f)), 0.85f, 0.35f, 0.25f, 1);
        float tag1[4] = {0.2f, 0.8f, 0.3f, 3.0f};
        [e1 setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e1 setFragmentBytes:tag1 length:sizeof(tag1) atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u2 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(0.65f, 0.0f, -0.1f), w96_mat_roty(0.55f)), 0.25f, 0.55f, 0.92f, 1);
        float tag2[4] = {0.9f, 0.6f, 0.2f, 6.0f};
        [e1 setVertexBytes:&u2 length:sizeof(u2) atIndex:1]; [e1 setFragmentBytes:tag2 length:sizeof(tag2) atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = make_rpd_clear(rt, 0.05, 0.07, 0.12, 1.0);
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:psoV];
        [e2 setFragmentTexture:gb[0] atIndex:0]; [e2 setFragmentTexture:gb[4] atIndex:1]; [e2 setFragmentTexture:gb[5] atIndex:2];
        [e2 setFragmentSamplerState:smp_cl atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w109_04_mrt6_with_uint_and_depth_out", rt, W, H);
    }

    // ---- 05: Single PSO with 24 distinct Depth/Stencil/Cull/FrontFace state variants ----
    {
        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLTexture> ds = w96_make_tex(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w109_tile"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w109_tile"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.10, 1);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 0.5;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;

        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso];
        // Draw 24 tiles (6x4 grid), each forcing a unique ds_variant key (varying depthCompare, depthWrite, stencil mask/op, cull, frontFace)
        const MTLCompareFunction cmps[6] = {
            MTLCompareFunctionLess, MTLCompareFunctionLessEqual, MTLCompareFunctionGreater,
            MTLCompareFunctionGreaterEqual, MTLCompareFunctionAlways, MTLCompareFunctionNotEqual
        };
        for (int i = 0; i < 24; ++i) {
            MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
            dsd.depthCompareFunction = cmps[i % 6];
            dsd.depthWriteEnabled = ((i / 6) & 1) ? YES : NO;
            dsd.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
            dsd.frontFaceStencil.readMask = (uint32_t)(0xF0u + (uint32_t)(i & 0xFu));
            dsd.frontFaceStencil.writeMask = (uint32_t)(0x01u + (uint32_t)(i & 0xFu));
            dsd.backFaceStencil = dsd.frontFaceStencil;
            id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
            [e setDepthStencilState:dss];
            [e setCullMode:((i >= 18) ? MTLCullModeFront : MTLCullModeNone)];
            [e setFrontFacingWinding:((i & 1) ? MTLWindingCounterClockwise : MTLWindingClockwise)];
            int gx = i % 6, gy = i / 6;
            float x0 = -1.0f + (float)gx * (2.0f / 6.0f) + 0.02f;
            float x1 = -1.0f + (float)(gx + 1) * (2.0f / 6.0f) - 0.02f;
            float y0 = -1.0f + (float)gy * (2.0f / 4.0f) + 0.03f;
            float y1 = -1.0f + (float)(gy + 1) * (2.0f / 4.0f) - 0.03f;
            // z = 0.25 (passes Less/LessEqual/Always/NotEqual vs clearDepth=0.5; fails Greater/GreaterEqual)
            struct { float rect[4]; float col[4]; } u = {
                {x0, y0, x1, y1},
                {0.25f + 0.12f * (float)gx, 0.22f + 0.20f * (float)gy, 0.85f - 0.10f * (float)gx, (i % 6 == 2 || i % 6 == 3) ? 0.75f : 0.25f}
            };
            [e setVertexBytes:&u length:sizeof(u) atIndex:0];
            [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w109_05_pso_24_ds_variants_dynamic", rt, W, H);
    }

    // ---- 06: Single Compute PSO with 20 distinct workgroup sizes (exact u32 check) ----
    {
        id<MTLBuffer> oBuf = [dev newBufferWithLength:80 options:MTLResourceStorageModeShared];
        memset(oBuf.contents, 0, 80);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w109_wg_variant"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:oBuf offset:0 atIndex:0];
        for (uint32_t i = 0; i < 20u; ++i) {
            uint32_t slot = i;
            [ce setBytes:&slot length:sizeof(slot) atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(i + 1u, 1, 1)];
        }
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w109_06_compute_20_wg_variants_dynamic", oBuf, 20);
    }
    } // @autoreleasepool
}
