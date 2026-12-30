// Wave 97: Advanced 3D Engine Pipeline Suite (+12 tests)
// Covers: 4-MRT Mixed-Format Deferred PBR G-Buffer, Depth+Normal SSAO, 3D LUT Color Grading,
// Volumetric 3D Cloud Raymarching, 4x MSAA 3D Resolve, 4x MSAA Alpha-to-Coverage,
// Two-Sided Stencil Shadow Volume, Depth32Float_Stencil8 + X32_Stencil8 Dual-Aspect Sampling,
// AAA Mega-Buffer Batching (baseVertex + baseInstance + indexOffset),
// Per-Instance Vertex Attribute stepRate=2, Split-Screen 4-Camera Viewports+Scissors,
// and Full Deferred HDR + Bloom + ACES Tone-Mapping.

static void run_wave97_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    W96VertHost cubeV[24]; uint16_t cubeI[36];
    w96_make_cube(cubeV, cubeI);
    id<MTLBuffer> vbCube = [dev newBufferWithBytes:cubeV length:sizeof(cubeV) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibCube = [dev newBufferWithBytes:cubeI length:sizeof(cubeI) options:MTLResourceStorageModeShared];

    W96Mat4 view = w96_mat_lookat(2.6f, 2.1f, 3.2f, 0, 0, 0, 0, 1, 0);
    W96Mat4 proj = w96_mat_persp(0.95f, 1.0f, 0.2f, 25.0f, 0);
    W96Mat4 vp = w96_mat_mul(proj, view);

    id<MTLDepthStencilState> dss_less    = w96_make_dss(dev, MTLCompareFunctionLessEqual, YES);
    id<MTLDepthStencilState> dss_less_ro = w96_make_dss(dev, MTLCompareFunctionLessEqual, NO);

    MTLSamplerDescriptor *sd_lin = [MTLSamplerDescriptor new];
    sd_lin.minFilter = MTLSamplerMinMagFilterLinear; sd_lin.magFilter = MTLSamplerMinMagFilterLinear;
    sd_lin.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_lin.tAddressMode = MTLSamplerAddressModeClampToEdge; sd_lin.rAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_lin = [dev newSamplerStateWithDescriptor:sd_lin];

    MTLSamplerDescriptor *sd_near = [MTLSamplerDescriptor new];
    sd_near.minFilter = MTLSamplerMinMagFilterNearest; sd_near.magFilter = MTLSamplerMinMagFilterNearest;
    sd_near.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_near.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_near = [dev newSamplerStateWithDescriptor:sd_near];

    id<MTLRenderPipelineState> pso_lit = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

    // ---- 01 & 02 & 12: 4-MRT Mixed-Format Deferred G-Buffer + PBR + SSAO + HDR Bloom ----
    {
        MTLRenderPipelineDescriptor *gd = [MTLRenderPipelineDescriptor new];
        gd.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        gd.fragmentFunction = [lib newFunctionWithName:@"fs_w97_gbuffer"];
        gd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
        gd.colorAttachments[1].pixelFormat = MTLPixelFormatRGB10A2Unorm;
        gd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        gd.colorAttachments[3].pixelFormat = MTLPixelFormatR16Float;
        gd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso_gb = [dev newRenderPipelineStateWithDescriptor:gd error:&err];
        id<MTLRenderPipelineState> pso_pbr = w96_make_pso(dev, lib, @"vs_fullscreen", @"fs_w97_deferred_pbr", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, NO);
        id<MTLRenderPipelineState> pso_pbr_hdr = w96_make_pso(dev, lib, @"vs_fullscreen", @"fs_w97_deferred_pbr", MTLPixelFormatRGBA16Float, MTLPixelFormatInvalid, NO);
        id<MTLRenderPipelineState> pso_ssao = w96_make_pso(dev, lib, @"vs_fullscreen", @"fs_w97_ssao", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, NO);
        id<MTLRenderPipelineState> pso_bloom = w96_make_pso(dev, lib, @"vs_fullscreen", @"fs_w97_bloom_tonemap", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, NO);

        if (pso_gb && pso_pbr && pso_pbr_hdr && pso_ssao && pso_bloom) {
            id<MTLTexture> gPos = w96_make_tex(dev, MTLPixelFormatRGBA16Float, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> gNrm = w96_make_tex(dev, MTLPixelFormatRGB10A2Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> gAlb = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> gRgh = w96_make_tex(dev, MTLPixelFormatR16Float, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> gDep = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> outPbr = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> outSsao = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> hdrRt = w96_make_tex(dev, MTLPixelFormatRGBA16Float, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> outBloom = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

            W96MVPHost u1; memset(&u1, 0, sizeof(u1));
            u1.model = w96_mat_mul(w96_mat_trans(-0.55f, 0.25f, 0.1f), w96_mat_mul(w96_mat_roty(0.5f), w96_mat_scale(0.6f, 0.6f, 0.6f)));
            u1.mvp = w96_mat_mul(vp, u1.model); u1.color[0]=0.95f; u1.color[1]=0.75f; u1.color[2]=0.25f; u1.color[3]=1.0f;
            u1.clip_plane0[0] = 0.9f; u1.clip_plane0[1] = 0.22f; // gold metal
            W96MVPHost u2; memset(&u2, 0, sizeof(u2));
            u2.model = w96_mat_mul(w96_mat_trans(0.65f, 0.15f, -0.35f), w96_mat_scale(0.55f, 0.55f, 0.55f));
            u2.mvp = w96_mat_mul(vp, u2.model); u2.color[0]=0.2f; u2.color[1]=0.65f; u2.color[2]=0.95f; u2.color[3]=1.0f;
            u2.clip_plane0[0] = 0.05f; u2.clip_plane0[1] = 0.55f; // matte dielectric
            W96MVPHost uF; memset(&uF, 0, sizeof(uF));
            uF.model = w96_mat_mul(w96_mat_trans(0, -0.45f, 0), w96_mat_scale(2.5f, 0.1f, 2.5f));
            uF.mvp = w96_mat_mul(vp, uF.model); uF.color[0]=0.75f; uF.color[1]=0.75f; uF.color[2]=0.78f; uF.color[3]=1.0f;
            uF.clip_plane0[0] = 0.0f; uF.clip_plane0[1] = 0.75f;

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *grpd = [MTLRenderPassDescriptor renderPassDescriptor];
            id<MTLTexture> gts[4] = {gPos, gNrm, gAlb, gRgh};
            for (int i = 0; i < 4; ++i) {
                grpd.colorAttachments[i].texture = gts[i]; grpd.colorAttachments[i].loadAction = MTLLoadActionClear;
                grpd.colorAttachments[i].storeAction = MTLStoreActionStore; grpd.colorAttachments[i].clearColor = MTLClearColorMake(0,0,0,0);
            }
            grpd.depthAttachment.texture = gDep; grpd.depthAttachment.loadAction = MTLLoadActionClear; grpd.depthAttachment.storeAction = MTLStoreActionStore; grpd.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> ge = [cb renderCommandEncoderWithDescriptor:grpd];
            [ge setRenderPipelineState:pso_gb]; [ge setDepthStencilState:dss_less]; [ge setCullMode:MTLCullModeBack];
            [ge setVertexBuffer:vbCube offset:0 atIndex:0];
            W96MVPHost *objs[3] = {&uF, &u1, &u2};
            for (int oi = 0; oi < 3; ++oi) {
                [ge setVertexBytes:objs[oi] length:sizeof(W96MVPHost) atIndex:1];
                [ge setFragmentBytes:objs[oi] length:sizeof(W96MVPHost) atIndex:0];
                [ge drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
            }
            [ge endEncoding];

            // Deferred PBR -> RGBA8
            MTLRenderPassDescriptor *prpd = [MTLRenderPassDescriptor renderPassDescriptor];
            prpd.colorAttachments[0].texture = outPbr; prpd.colorAttachments[0].loadAction = MTLLoadActionClear; prpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> pe = [cb renderCommandEncoderWithDescriptor:prpd];
            [pe setRenderPipelineState:pso_pbr];
            [pe setFragmentTexture:gPos atIndex:0]; [pe setFragmentTexture:gNrm atIndex:1]; [pe setFragmentTexture:gAlb atIndex:2]; [pe setFragmentTexture:gRgh atIndex:3];
            [pe setFragmentSamplerState:smp_near atIndex:0];
            [pe drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [pe endEncoding];

            // SSAO from Depth + Normal
            MTLRenderPassDescriptor *srpd = [MTLRenderPassDescriptor renderPassDescriptor];
            srpd.colorAttachments[0].texture = outSsao; srpd.colorAttachments[0].loadAction = MTLLoadActionClear; srpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> se = [cb renderCommandEncoderWithDescriptor:srpd];
            [se setRenderPipelineState:pso_ssao];
            [se setFragmentTexture:gDep atIndex:0]; [se setFragmentTexture:gNrm atIndex:1]; [se setFragmentSamplerState:smp_near atIndex:0];
            [se drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [se endEncoding];

            // Deferred HDR -> Bloom + ACES
            MTLRenderPassDescriptor *hrpd = [MTLRenderPassDescriptor renderPassDescriptor];
            hrpd.colorAttachments[0].texture = hdrRt; hrpd.colorAttachments[0].loadAction = MTLLoadActionClear; hrpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> he = [cb renderCommandEncoderWithDescriptor:hrpd];
            [he setRenderPipelineState:pso_pbr_hdr];
            [he setFragmentTexture:gPos atIndex:0]; [he setFragmentTexture:gNrm atIndex:1]; [he setFragmentTexture:gAlb atIndex:2]; [he setFragmentTexture:gRgh atIndex:3];
            [he setFragmentSamplerState:smp_near atIndex:0];
            [he drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [he endEncoding];

            MTLRenderPassDescriptor *brpd = [MTLRenderPassDescriptor renderPassDescriptor];
            brpd.colorAttachments[0].texture = outBloom; brpd.colorAttachments[0].loadAction = MTLLoadActionClear; brpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> be = [cb renderCommandEncoderWithDescriptor:brpd];
            [be setRenderPipelineState:pso_bloom]; [be setFragmentTexture:hdrRt atIndex:0]; [be setFragmentSamplerState:smp_lin atIndex:0];
            [be drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [be endEncoding];

            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(outPbr, out_dir, "w97_01_deferred_gbuffer_4mrt_pbr", 4);
            dump_tex_rgba8(outSsao, out_dir, "w97_02_deferred_ssao_depth", 4);
            dump_tex_rgba8(outBloom, out_dir, "w97_12_deferred_hdr_bloom_aces", 4);
        }
    }

    // ---- 03: 3D Texture (texture3d) Color Grading LUT ----
    {
        id<MTLRenderPipelineState> pso_lut = w96_make_pso(dev, lib, @"vs_fullscreen", @"fs_w97_lut3d_grade", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, NO);
        if (pso_lit && pso_lut) {
            MTLTextureDescriptor *ltd = [MTLTextureDescriptor new];
            ltd.textureType = MTLTextureType3D; ltd.pixelFormat = MTLPixelFormatRGBA8Unorm;
            ltd.width = 16; ltd.height = 16; ltd.depth = 16; ltd.usage = MTLTextureUsageShaderRead; ltd.storageMode = MTLStorageModeShared;
            id<MTLTexture> lut = [dev newTextureWithDescriptor:ltd];
            uint8_t *lbuf = calloc(1, 16 * 16 * 16 * 4);
            for (int z = 0; z < 16; ++z)
                for (int y = 0; y < 16; ++y)
                    for (int x = 0; x < 16; ++x) {
                        uint8_t *p = lbuf + ((z * 16 + y) * 16 + x) * 4;
                        // Warm sepia/cinematic 3D LUT transform
                        float r = x / 15.0f, g = y / 15.0f, b = z / 15.0f;
                        p[0] = (uint8_t)(fminf(1.0f, r * 0.95f + g * 0.2f + 0.04f) * 255.0f);
                        p[1] = (uint8_t)(fminf(1.0f, g * 0.88f + r * 0.08f) * 255.0f);
                        p[2] = (uint8_t)(fminf(1.0f, b * 0.78f + 0.12f) * 255.0f);
                        p[3] = 255;
                    }
            [lut replaceRegion:MTLRegionMake3D(0, 0, 0, 16, 16, 16) mipmapLevel:0 slice:0 withBytes:lbuf bytesPerRow:16*4 bytesPerImage:16*16*4];
            free(lbuf);

            id<MTLTexture> scene = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
            id<MTLTexture> out = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            W96MVPHost u; memset(&u, 0, sizeof(u)); u.model = w96_mat_roty(0.6f); u.mvp = w96_mat_mul(vp, u.model);
            u.color[0]=0.85f; u.color[1]=0.45f; u.color[2]=0.25f; u.color[3]=1.0f; u.cam_pos[0]=2.6f; u.cam_pos[1]=2.1f; u.cam_pos[2]=3.2f;

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rpd1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd1.colorAttachments[0].texture = scene; rpd1.colorAttachments[0].loadAction = MTLLoadActionClear; rpd1.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd1.colorAttachments[0].clearColor = MTLClearColorMake(0.12, 0.22, 0.35, 1.0);
            rpd1.depthAttachment.texture = dt; rpd1.depthAttachment.loadAction = MTLLoadActionClear; rpd1.depthAttachment.storeAction = MTLStoreActionDontCare; rpd1.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:rpd1];
            [re1 setRenderPipelineState:pso_lit]; [re1 setDepthStencilState:dss_less];
            [re1 setVertexBuffer:vbCube offset:0 atIndex:0]; [re1 setVertexBytes:&u length:sizeof(u) atIndex:1]; [re1 setFragmentBytes:&u length:sizeof(u) atIndex:0];
            [re1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
            [re1 endEncoding];

            MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd2.colorAttachments[0].texture = out; rpd2.colorAttachments[0].loadAction = MTLLoadActionClear; rpd2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re2 = [cb renderCommandEncoderWithDescriptor:rpd2];
            [re2 setRenderPipelineState:pso_lut]; [re2 setFragmentTexture:scene atIndex:0]; [re2 setFragmentTexture:lut atIndex:1]; [re2 setFragmentSamplerState:smp_lin atIndex:0];
            [re2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w97_03_lut3d_color_grading", 4);
        }
    }

    // ---- 04: Volumetric 3D Density Raymarching (Compute 3D Write -> Fragment 3D Raymarch) ----
    {
        id<MTLFunction> cf = [lib newFunctionWithName:@"cs_w97_gen_vol3d"];
        NSError *err = nil;
        id<MTLComputePipelineState> cps = cf ? [dev newComputePipelineStateWithFunction:cf error:&err] : nil;
        id<MTLRenderPipelineState> pso_vol = w96_make_pso(dev, lib, @"vs_fullscreen", @"fs_w97_vol3d_raymarch", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, NO);
        if (cps && pso_vol) {
            MTLTextureDescriptor *vtd = [MTLTextureDescriptor new];
            vtd.textureType = MTLTextureType3D; vtd.pixelFormat = MTLPixelFormatR16Float;
            vtd.width = 16; vtd.height = 16; vtd.depth = 16;
            vtd.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead; vtd.storageMode = MTLStorageModePrivate;
            id<MTLTexture> vol = [dev newTextureWithDescriptor:vtd];
            id<MTLTexture> out = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:vol atIndex:0];
            [ce dispatchThreads:MTLSizeMake(16, 16, 16) threadsPerThreadgroup:MTLSizeMake(4, 4, 4)];
            [ce endEncoding];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = out; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
            [re setRenderPipelineState:pso_vol]; [re setFragmentTexture:vol atIndex:0]; [re setFragmentSamplerState:smp_lin atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w97_04_volumetric_3d_raymarch", 4);
        }
    }

    // ---- 05 & 06: 4x MSAA 3D Geometry Resolve & 4x MSAA Alpha-to-Coverage ----
    {
        for (int a2c = 0; a2c < 2; ++a2c) {
            MTLRenderPipelineDescriptor *md = [MTLRenderPipelineDescriptor new];
            md.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
            md.fragmentFunction = [lib newFunctionWithName:a2c ? @"fs_w97_alpha_cov" : @"fs_w96_lit3d"];
            md.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            md.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            md.rasterSampleCount = 4;
            md.alphaToCoverageEnabled = a2c ? YES : NO;
            NSError *err = nil;
            id<MTLRenderPipelineState> pso_ms = [dev newRenderPipelineStateWithDescriptor:md error:&err];
            if (!pso_ms) continue;

            MTLTextureDescriptor *ctd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
            ctd.textureType = MTLTextureType2DMultisample; ctd.sampleCount = 4;
            ctd.usage = MTLTextureUsageRenderTarget; ctd.storageMode = MTLStorageModePrivate;
            id<MTLTexture> msColor = [dev newTextureWithDescriptor:ctd];
            MTLTextureDescriptor *dtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
            dtd.textureType = MTLTextureType2DMultisample; dtd.sampleCount = 4;
            dtd.usage = MTLTextureUsageRenderTarget; dtd.storageMode = MTLStorageModePrivate;
            id<MTLTexture> msDepth = [dev newTextureWithDescriptor:dtd];
            id<MTLTexture> res = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

            W96MVPHost u; memset(&u, 0, sizeof(u)); u.model = w96_mat_roty(0.45f); u.mvp = w96_mat_mul(vp, u.model);
            u.color[0]=a2c ? 0.25f : 0.9f; u.color[1]=a2c ? 0.85f : 0.4f; u.color[2]=0.3f; u.color[3]=1.0f;
            u.cam_pos[0]=2.6f; u.cam_pos[1]=2.1f; u.cam_pos[2]=3.2f;

            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = msColor; rpd.colorAttachments[0].resolveTexture = res;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.1, 0.16, 1.0);
            rpd.depthAttachment.texture = msDepth; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
            [re setRenderPipelineState:pso_ms]; [re setDepthStencilState:dss_less];
            [re setVertexBuffer:vbCube offset:0 atIndex:0]; [re setVertexBytes:&u length:sizeof(u) atIndex:1]; [re setFragmentBytes:&u length:sizeof(u) atIndex:0];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(res, out_dir, a2c ? "w97_06_msaa4x_alpha_to_coverage" : "w97_05_msaa4x_3d_resolve", 4);
        }
    }

    // ---- 07: Two-Sided Stencil Shadow Volume (IncrementWrap / DecrementWrap) ----
    {
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        d.fragmentFunction = [lib newFunctionWithName:@"fs_w96_lit3d"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso_ds = [dev newRenderPipelineStateWithDescriptor:d error:&err];
        d.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
        id<MTLRenderPipelineState> pso_sv = [dev newRenderPipelineStateWithDescriptor:d error:&err];
        MTLRenderPipelineDescriptor *fd = [MTLRenderPipelineDescriptor new];
        fd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        fd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        fd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        fd.colorAttachments[0].blendingEnabled = YES;
        fd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        fd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        fd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        fd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso_sh = [dev newRenderPipelineStateWithDescriptor:fd error:&err];

        if (pso_ds && pso_sv && pso_sh) {
            MTLDepthStencilDescriptor *svD = [MTLDepthStencilDescriptor new];
            svD.depthCompareFunction = MTLCompareFunctionLess; svD.depthWriteEnabled = NO;
            svD.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
            svD.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
            svD.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
            svD.backFaceStencil.depthStencilPassOperation = MTLStencilOperationDecrementWrap;
            id<MTLDepthStencilState> dss_sv = [dev newDepthStencilStateWithDescriptor:svD];

            MTLDepthStencilDescriptor *shD = [MTLDepthStencilDescriptor new];
            shD.depthCompareFunction = MTLCompareFunctionAlways; shD.depthWriteEnabled = NO;
            shD.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
            shD.backFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
            id<MTLDepthStencilState> dss_sh = [dev newDepthStencilStateWithDescriptor:shD];

            id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> ds = w96_make_tex(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64, MTLTextureUsageRenderTarget);

            W96MVPHost uF; memset(&uF, 0, sizeof(uF)); uF.model = w96_mat_mul(w96_mat_trans(0, -0.4f, 0), w96_mat_scale(2.6f, 0.1f, 2.6f));
            uF.mvp = w96_mat_mul(vp, uF.model); uF.color[0]=0.8f; uF.color[1]=0.82f; uF.color[2]=0.75f; uF.color[3]=1.0f; uF.cam_pos[0]=2.6f; uF.cam_pos[1]=2.1f; uF.cam_pos[2]=3.2f;
            W96MVPHost uVol = uF; uVol.model = w96_mat_mul(w96_mat_trans(0.0f, 0.0f, 0.0f), w96_mat_scale(0.8f, 1.2f, 0.8f));
            uVol.mvp = w96_mat_mul(vp, uVol.model);

            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.15, 0.25, 1.0);
            rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
            rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
            [re setRenderPipelineState:pso_ds]; [re setDepthStencilState:dss_less]; [re setCullMode:MTLCullModeBack];
            [re setVertexBuffer:vbCube offset:0 atIndex:0]; [re setVertexBytes:&uF length:sizeof(uF) atIndex:1]; [re setFragmentBytes:&uF length:sizeof(uF) atIndex:0];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
            // Two-sided shadow volume pass (cull none!)
            [re setRenderPipelineState:pso_sv]; [re setDepthStencilState:dss_sv]; [re setCullMode:MTLCullModeNone];
            [re setVertexBytes:&uVol length:sizeof(uVol) atIndex:1];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
            // Darken where stencil != 0
            [re setRenderPipelineState:pso_sh]; [re setDepthStencilState:dss_sh]; [re setStencilReferenceValue:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "w97_07_two_sided_stencil_shadow_vol", 4);
        }
    }

    // ---- 08: Depth32Float_Stencil8 Dual-Aspect Sampling (depth2d + X32_Stencil8 texture2d<uint>) ----
    {
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        d.fragmentFunction = nil;
        d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso_dso = [dev newRenderPipelineStateWithDescriptor:d error:&err];
        id<MTLRenderPipelineState> pso_vis = w96_make_pso(dev, lib, @"vs_fullscreen", @"fs_w97_depth_and_stencil", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, NO);
        if (pso_dso && pso_vis) {
            MTLDepthStencilDescriptor *wd = [MTLDepthStencilDescriptor new];
            wd.depthCompareFunction = MTLCompareFunctionLessEqual; wd.depthWriteEnabled = YES;
            wd.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
            wd.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
            wd.backFaceStencil = wd.frontFaceStencil;
            id<MTLDepthStencilState> dss_w = [dev newDepthStencilStateWithDescriptor:wd];

            id<MTLTexture> ds = w96_make_tex(dev, MTLPixelFormatDepth32Float_Stencil8, 64, 64,
                                             MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView);
            id<MTLTexture> stView = [ds newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
            id<MTLTexture> out = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

            float xpos[3] = {-0.9f, 0.0f, 0.9f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rpd1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd1.depthAttachment.texture = ds; rpd1.depthAttachment.loadAction = MTLLoadActionClear; rpd1.depthAttachment.storeAction = MTLStoreActionStore; rpd1.depthAttachment.clearDepth = 1.0;
            rpd1.stencilAttachment.texture = ds; rpd1.stencilAttachment.loadAction = MTLLoadActionClear; rpd1.stencilAttachment.storeAction = MTLStoreActionStore; rpd1.stencilAttachment.clearStencil = 0;
            id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:rpd1];
            [re1 setRenderPipelineState:pso_dso]; [re1 setDepthStencilState:dss_w]; [re1 setVertexBuffer:vbCube offset:0 atIndex:0];
            for (int i = 0; i < 3; ++i) {
                W96MVPHost u; memset(&u, 0, sizeof(u));
                u.model = w96_mat_mul(w96_mat_trans(xpos[i], 0, (i - 1) * 0.4f), w96_mat_scale(0.55f, 0.55f, 0.55f));
                u.mvp = w96_mat_mul(vp, u.model);
                [re1 setStencilReferenceValue:(uint32_t)(i + 1)];
                [re1 setVertexBytes:&u length:sizeof(u) atIndex:1];
                [re1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
            }
            [re1 endEncoding];

            MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd2.colorAttachments[0].texture = out; rpd2.colorAttachments[0].loadAction = MTLLoadActionClear; rpd2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re2 = [cb renderCommandEncoderWithDescriptor:rpd2];
            [re2 setRenderPipelineState:pso_vis]; [re2 setFragmentTexture:ds atIndex:0]; [re2 setFragmentTexture:stView atIndex:1]; [re2 setFragmentSamplerState:smp_near atIndex:0];
            [re2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w97_08_depth_stencil_x32_view", 4);
        }
    }

    // ---- 09: AAA Mega-Buffer Multi-Mesh Batching (baseVertex + indexBufferOffset + baseInstance) ----
    {
        id<MTLRenderPipelineState> pso_mb = w96_make_pso(dev, lib, @"vs_w97_mega_batch", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        if (pso_mb) {
            // Pack 2 cubes into 1 mega VB (48 verts) and 1 mega IB (72 indices), second shifted
            W96VertHost megaV[48]; uint16_t megaI[72];
            memcpy(megaV, cubeV, sizeof(cubeV));
            for (int i = 0; i < 24; ++i) {
                megaV[24 + i] = cubeV[i];
                megaV[24 + i].pos[0] *= 0.6f; megaV[24 + i].pos[1] *= 1.3f; megaV[24 + i].pos[2] *= 0.6f;
            }
            memcpy(megaI, cubeI, sizeof(cubeI));
            memcpy(megaI + 36, cubeI, sizeof(cubeI)); // uses baseVertex=24!
            W96MVPHost draws[3]; memset(draws, 0, sizeof(draws));
            draws[0].model = w96_mat_mul(w96_mat_trans(-0.9f, 0, 0), w96_mat_scale(0.55f, 0.55f, 0.55f));
            draws[0].mvp = w96_mat_mul(vp, draws[0].model); draws[0].color[0]=0.9f; draws[0].color[1]=0.3f; draws[0].color[2]=0.2f; draws[0].color[3]=1;
            draws[1].model = w96_mat_trans(0.0f, 0, 0);
            draws[1].mvp = w96_mat_mul(vp, draws[1].model); draws[1].color[0]=0.25f; draws[1].color[1]=0.85f; draws[1].color[2]=0.4f; draws[1].color[3]=1;
            draws[2].model = w96_mat_mul(w96_mat_trans(0.95f, 0, 0), w96_mat_scale(0.55f, 0.55f, 0.55f));
            draws[2].mvp = w96_mat_mul(vp, draws[2].model); draws[2].color[0]=0.3f; draws[2].color[1]=0.5f; draws[2].color[2]=0.95f; draws[2].color[3]=1;
            for (int i = 0; i < 3; ++i) { draws[i].cam_pos[0]=2.6f; draws[i].cam_pos[1]=2.1f; draws[i].cam_pos[2]=3.2f; }

            id<MTLBuffer> bMV = [dev newBufferWithBytes:megaV length:sizeof(megaV) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bMI = [dev newBufferWithBytes:megaI length:sizeof(megaI) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bD  = [dev newBufferWithBytes:draws length:sizeof(draws) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.12, 1.0);
            rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
            [re setRenderPipelineState:pso_mb]; [re setDepthStencilState:dss_less];
            [re setVertexBuffer:bMV offset:0 atIndex:0]; [re setVertexBuffer:bD offset:0 atIndex:1]; [re setFragmentBytes:&draws[0] length:sizeof(W96MVPHost) atIndex:0];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:bMI indexBufferOffset:0 instanceCount:1 baseVertex:0 baseInstance:0];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:bMI indexBufferOffset:36*2 instanceCount:1 baseVertex:24 baseInstance:1];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:bMI indexBufferOffset:0 instanceCount:1 baseVertex:0 baseInstance:2];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "w97_09_mega_buffer_batching", 4);
        }
    }

    // ---- 10: Per-Instance Vertex Attribute with stepRate=2 ----
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat3; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(W96VertHost); vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0;  vd.attributes[2].bufferIndex = 1;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 2;

        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib newFunctionWithName:@"vs_w97_inst_steprate"];
        d.fragmentFunction = [lib newFunctionWithName:@"fs_w96_lit3d"];
        d.vertexDescriptor = vd;
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso_sr = [dev newRenderPipelineStateWithDescriptor:d error:&err];
        if (pso_sr) {
            float cols[3][4] = {{0.95f,0.25f,0.2f,1}, {0.2f,0.9f,0.35f,1}, {0.25f,0.45f,0.95f,1}};
            W96MVPHost mats[6]; memset(mats, 0, sizeof(mats));
            for (int i = 0; i < 6; ++i) {
                float x = ((i % 3) - 1) * 1.1f;
                float y = (i < 3) ? 0.65f : -0.65f;
                mats[i].model = w96_mat_mul(w96_mat_trans(x, y, 0), w96_mat_scale(0.38f, 0.38f, 0.38f));
                mats[i].mvp = w96_mat_mul(vp, mats[i].model);
                mats[i].cam_pos[0]=2.6f; mats[i].cam_pos[1]=2.1f; mats[i].cam_pos[2]=3.2f;
            }
            id<MTLBuffer> bCol = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bMat = [dev newBufferWithBytes:mats length:sizeof(mats) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.1, 1.0);
            rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
            [re setRenderPipelineState:pso_sr]; [re setDepthStencilState:dss_less];
            [re setVertexBuffer:vbCube offset:0 atIndex:0]; [re setVertexBuffer:bCol offset:0 atIndex:1]; [re setVertexBuffer:bMat offset:0 atIndex:2];
            [re setFragmentBytes:&mats[0] length:sizeof(W96MVPHost) atIndex:0];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:6];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "w97_10_inst_vtx_steprate2", 4);
        }
    }

    // ---- 11: Split-Screen 4-Camera 3D Rendering (setViewport + setScissorRect) ----
    if (pso_lit) {
        id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.09, 1.0);
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;

        float cams[4][3] = {{2.6f, 2.0f, 3.0f}, {0.1f, 4.0f, 0.2f}, {-3.2f, 0.8f, 1.5f}, {1.8f, -1.6f, 2.2f}};
        float cols[4][3] = {{0.95f, 0.35f, 0.25f}, {0.25f, 0.9f, 0.4f}, {0.25f, 0.55f, 0.95f}, {0.95f, 0.8f, 0.2f}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso_lit]; [re setDepthStencilState:dss_less]; [re setVertexBuffer:vbCube offset:0 atIndex:0];
        for (int q = 0; q < 4; ++q) {
            NSUInteger ox = (q & 1) ? 32 : 0;
            NSUInteger oy = (q >= 2) ? 32 : 0;
            [re setViewport:(MTLViewport){(double)ox, (double)oy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){ox, oy, 32, 32}];
            W96Mat4 cv = w96_mat_lookat(cams[q][0], cams[q][1], cams[q][2], 0, 0, 0, 0, 1, 0);
            W96MVPHost u; memset(&u, 0, sizeof(u));
            u.model = w96_mat_ident(); u.mvp = w96_mat_mul(proj, cv);
            u.color[0]=cols[q][0]; u.color[1]=cols[q][1]; u.color[2]=cols[q][2]; u.color[3]=1.0f;
            u.cam_pos[0]=cams[q][0]; u.cam_pos[1]=cams[q][1]; u.cam_pos[2]=cams[q][2];
            [re setVertexBytes:&u length:sizeof(u) atIndex:1]; [re setFragmentBytes:&u length:sizeof(u) atIndex:0];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w97_11_split_screen_4cam", 4);
    }
    }
}
