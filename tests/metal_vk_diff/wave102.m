// Wave 102: Packed AAA 3D Vertex Formats, SH9 IBL & Stylized/PBR 3D Suite (+12 tests)
// Covers: Packed 20B Vertex (Half4 + Int1010102Norm + UShort2Norm + UChar4Norm_BGRA),
// L2 Spherical Harmonics (SH9) Diffuse IBL, Multi-Mip Roughness CubeMap IBL,
// Stylized Cel-Shading + Cross-Hatching, 3D Water Fresnel + Depth Absorption + Caustics,
// 3D MatCap Sphere Mapping, 3D Noise Dissolve + Burn Edge, 64-Instance Wind-Bent 3D Grass,
// 3D Sci-Fi Hologram Additive Pass, 9-Tap Poisson Soft Shadows (PCF),
// 3D Stencil Portal Window, and Depth-of-Field (CoC) + Radial Chromatic Aberration.

static uint16_t w102_f32_to_f16(float f) {
    uint32_t x; memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000u;
    int exp = (int)((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;
    if (exp <= 0) return (uint16_t)sign;
    if (exp >= 31) return (uint16_t)(sign | 0x7C00u);
    return (uint16_t)(sign | ((uint32_t)exp << 10) | (mant >> 13));
}

static uint32_t w102_pack_snorm1010102(float x, float y, float z, float w) {
    int ix = (int)roundf(fminf(fmaxf(x, -1.0f), 1.0f) * 511.0f);
    int iy = (int)roundf(fminf(fmaxf(y, -1.0f), 1.0f) * 511.0f);
    int iz = (int)roundf(fminf(fmaxf(z, -1.0f), 1.0f) * 511.0f);
    int iw = (int)roundf(fminf(fmaxf(w, -1.0f), 1.0f));
    return ((uint32_t)(ix & 0x3FF)) | (((uint32_t)(iy & 0x3FF)) << 10) |
           (((uint32_t)(iz & 0x3FF)) << 20) | (((uint32_t)(iw & 0x3)) << 30);
}

static void run_wave102_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    W96VertHost cubeV[24]; uint16_t cubeI[36];
    w96_make_cube(cubeV, cubeI);
    id<MTLBuffer> vbCube = [dev newBufferWithBytes:cubeV length:sizeof(cubeV) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibCube = [dev newBufferWithBytes:cubeI length:sizeof(cubeI) options:MTLResourceStorageModeShared];

    W96VertHost sphV[256]; uint16_t sphI[1024]; int sphNv = 0, sphNi = 0;
    w98_make_sphere(sphV, sphI, &sphNv, &sphNi, 10, 14, 0.72f);
    id<MTLBuffer> vbSph = [dev newBufferWithBytes:sphV length:(size_t)sphNv * sizeof(W96VertHost) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibSph = [dev newBufferWithBytes:sphI length:(size_t)sphNi * sizeof(uint16_t) options:MTLResourceStorageModeShared];

    W96Mat4 view = w96_mat_lookat(2.8f, 2.3f, 3.6f, 0, 0.0f, 0, 0, 1, 0);
    W96Mat4 proj = w96_mat_persp(0.92f, 1.0f, 0.2f, 30.0f, 0);
    W96Mat4 vp = w96_mat_mul(proj, view);

    id<MTLDepthStencilState> dss_less    = w96_make_dss(dev, MTLCompareFunctionLessEqual, YES);
    id<MTLDepthStencilState> dss_less_ro = w96_make_dss(dev, MTLCompareFunctionLessEqual, NO);

    MTLSamplerDescriptor *sd_lin = [MTLSamplerDescriptor new];
    sd_lin.minFilter = MTLSamplerMinMagFilterLinear; sd_lin.magFilter = MTLSamplerMinMagFilterLinear;
    sd_lin.mipFilter = MTLSamplerMipFilterLinear;
    sd_lin.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_lin.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_lin = [dev newSamplerStateWithDescriptor:sd_lin];

    MTLSamplerDescriptor *sd_cmp = [MTLSamplerDescriptor new];
    sd_cmp.minFilter = MTLSamplerMinMagFilterLinear; sd_cmp.magFilter = MTLSamplerMinMagFilterLinear;
    sd_cmp.compareFunction = MTLCompareFunctionLessEqual;
    sd_cmp.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_cmp.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_cmp = [dev newSamplerStateWithDescriptor:sd_cmp];

    id<MTLRenderPipelineState> pso_lit = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

    // ---- 01: AAA Packed 20-Byte 3D Vertex Formats (Half4 + Int1010102Norm + UShort2Norm + UChar4Norm_BGRA) ----
    {
        typedef struct {
            uint16_t pos[4];     // offset 0:  Half4
            uint32_t nrm1010102; // offset 8:  Int1010102Normalized
            uint16_t uv[2];      // offset 12: UShort2Normalized
            uint8_t  bgra[4];    // offset 16: UChar4Normalized_BGRA
        } PackedV;
        PackedV pv[24];
        const uint8_t fcol[6][3] = {{230,70,60},{60,210,80},{60,120,235},{240,200,50},{210,70,220},{60,215,215}};
        for (int i = 0; i < 24; ++i) {
            pv[i].pos[0] = w102_f32_to_f16(cubeV[i].pos[0]);
            pv[i].pos[1] = w102_f32_to_f16(cubeV[i].pos[1]);
            pv[i].pos[2] = w102_f32_to_f16(cubeV[i].pos[2]);
            pv[i].pos[3] = w102_f32_to_f16(1.0f);
            pv[i].nrm1010102 = w102_pack_snorm1010102(cubeV[i].nrm[0], cubeV[i].nrm[1], cubeV[i].nrm[2], 0.0f);
            pv[i].uv[0] = (uint16_t)(cubeV[i].uv[0] * 65535.0f);
            pv[i].uv[1] = (uint16_t)(cubeV[i].uv[1] * 65535.0f);
            int f = i / 4;
            pv[i].bgra[0] = fcol[f][2]; pv[i].bgra[1] = fcol[f][1]; pv[i].bgra[2] = fcol[f][0]; pv[i].bgra[3] = 255;
        }
        id<MTLBuffer> vbP = [dev newBufferWithBytes:pv length:sizeof(pv) options:MTLResourceStorageModeShared];

        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatHalf4;                  vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatInt1010102Normalized;   vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUShort2Normalized;      vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUChar4Normalized_BGRA;  vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(PackedV);

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w102_packed_vtx"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w96_lit3d"];
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso_pk = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_pk]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbP offset:0 atIndex:0];
        W96Mat4 m = w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(1.55f, 1.55f, 1.55f));
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w102_01_packed_3d_vertex_formats", rt, W, H);
    }

    // ---- 02: L2 Spherical Harmonics (SH9) Diffuse Irradiance IBL ----
    {
        float sh[9][4] = {
            {1.40f, 1.35f, 1.55f, 0}, {0.45f, 0.55f, 0.75f, 0}, {0.35f, 0.20f, 0.10f, 0},
            {0.60f, 0.45f, 0.25f, 0}, {0.15f, 0.10f, 0.05f, 0}, {-0.10f, 0.15f, 0.20f, 0},
            {0.18f, 0.16f, 0.14f, 0}, {0.22f, 0.12f, 0.08f, 0}, {0.25f, 0.18f, 0.10f, 0},
        };
        id<MTLRenderPipelineState> pso_sh = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w102_sh9_ibl", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.15, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_sh]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0]; [e setFragmentBytes:sh length:sizeof(sh) atIndex:0];
        W96Mat4 m = w96_mat_scale(1.65f, 1.65f, 1.65f);
        W96MVPHost u = w98_mk_mvp(vp, m, 0.88f, 0.84f, 0.80f, 1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w102_02_sh9_irradiance_ibl_3d", rt, W, H);
    }

    // ---- 03: Multi-Mip Roughness-Controlled CubeMap Specular IBL ----
    {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:32 mipmapped:YES];
        cd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> env = [dev newTextureWithDescriptor:cd];
        uint8_t px[32*32*4];
        const uint8_t fc[6][3] = {{255,110,70},{70,130,255},{255,240,180},{50,55,70},{230,80,180},{70,220,210}};
        for (int f = 0; f < 6; ++f) {
            for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
                int chk = ((x/4 + y/4) & 1) ? 255 : 55;
                int i = (y*32 + x)*4;
                px[i+0] = (uint8_t)((fc[f][0]*chk)/255); px[i+1] = (uint8_t)((fc[f][1]*chk)/255);
                px[i+2] = (uint8_t)((fc[f][2]*chk)/255); px[i+3] = 255;
            }
            [env replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 slice:(NSUInteger)f withBytes:px bytesPerRow:32*4 bytesPerImage:32*32*4];
        }
        id<MTLRenderPipelineState> pso_ri = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w102_rough_ibl", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:env];
        [bl endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_ri]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setFragmentTexture:env atIndex:0]; [e setFragmentSamplerState:smp_lin atIndex:0];
        float pos[4][2] = {{-0.95f,0.75f},{0.95f,0.75f},{-0.95f,-0.75f},{0.95f,-0.75f}};
        float roughs[4] = {0.0f, 0.33f, 0.66f, 1.0f};
        for (int i = 0; i < 4; ++i) {
            W96Mat4 m = w96_mat_trans(pos[i][0], pos[i][1], 0);
            W96MVPHost u = w98_mk_mvp(vp, m, 0.85f, 0.85f, 0.90f, 1);
            float cr[4] = {2.8f, 2.3f, 3.6f, roughs[i]};
            [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cr length:sizeof(cr) atIndex:0];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        }
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w102_03_cubemap_specular_prefilter_ibl", rt, W, H);
    }

    // ---- 04: Stylized 3D Cel-Shading + Screen-Space Cross-Hatching ----
    {
        id<MTLRenderPipelineState> pso_cel = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w102_cel_hatch", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.88, 0.90, 0.94, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_cel]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 m = w96_mat_scale(1.65f, 1.65f, 1.65f);
        W96MVPHost u = w98_mk_mvp(vp, m, 0.92f, 0.36f, 0.28f, 1);
        float cam[4] = {2.8f, 2.3f, 3.6f, 0};
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w102_04_3d_cel_shading_and_hatch", rt, W, H);
    }

    // ---- 05: 3D Water Surface (Fresnel + Depth Absorption + Caustics) ----
    {
        id<MTLTexture> bgCol = w98_mk_rt(dev, W, H);
        id<MTLTexture> bgDep = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> rt    = w98_mk_rt(dev, W, H);
        id<MTLRenderPipelineState> pso_wat = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w102_water", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = bgCol; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.45, 0.68, 0.92, 1);
        rp0.depthAttachment.texture = bgDep; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionStore; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_lit]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mBed = w96_mat_mul(w96_mat_trans(0, -0.85f, 0), w96_mat_scale(5.0f, 0.12f, 5.0f));
        W96Mat4 mRk  = w96_mat_mul(w96_mat_trans(0.2f, -0.25f, 0.1f), w96_mat_scale(0.95f, 1.15f, 0.95f));
        W96MVPHost uBed = w98_mk_mvp(vp, mBed, 0.78f, 0.70f, 0.48f, 1), uRk = w98_mk_mvp(vp, mRk, 0.55f, 0.50f, 0.46f, 1);
        [e0 setVertexBytes:&uBed length:sizeof(uBed) atIndex:1]; [e0 setFragmentBytes:&uBed length:sizeof(uBed) atIndex:0];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 setVertexBytes:&uRk length:sizeof(uRk) atIndex:1]; [e0 setFragmentBytes:&uRk length:sizeof(uRk) atIndex:0];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        // Copy bgCol -> rt via blit, then render water surface over rt using bgDep for depth test + absorption
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:bgCol sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(W,H,1)
                  toTexture:rt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding];

        id<MTLTexture> dt2 = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionLoad; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp1.depthAttachment.texture = dt2; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_wat]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mW = w96_mat_mul(w96_mat_trans(0, -0.10f, 0), w96_mat_scale(4.6f, 0.04f, 4.6f));
        W96MVPHost uW = w98_mk_mvp(vp, mW, 1,1,1,1);
        float cam[4] = {2.8f, 2.3f, 3.6f, 0};
        [e1 setVertexBytes:&uW length:sizeof(uW) atIndex:1]; [e1 setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e1 setFragmentTexture:bgCol atIndex:0]; [e1 setFragmentTexture:bgDep atIndex:1]; [e1 setFragmentSamplerState:smp_lin atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w102_05_3d_water_fresnel_caustics", rt, W, H);
    }

    // ---- 06: 3D MatCap Sphere Mapping ----
    {
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        md.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> mc = [dev newTextureWithDescriptor:md];
        uint8_t px[32*32*4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            float u = ((float)x + 0.5f) / 16.0f - 1.0f, v = 1.0f - ((float)y + 0.5f) / 16.0f;
            float z = sqrtf(fmaxf(1.0f - u*u - v*v, 0.0f));
            float hi = powf(fmaxf(0.45f * u + 0.65f * v + 0.61f * z, 0.0f), 14.0f);
            float rim = powf(1.0f - z, 2.5f);
            int i = (y*32 + x)*4;
            px[i+0] = (uint8_t)(fminf(0.18f + 0.55f * z + hi * 0.95f + rim * 0.25f, 1.0f) * 255.0f);
            px[i+1] = (uint8_t)(fminf(0.24f + 0.42f * z + hi * 0.90f + rim * 0.55f, 1.0f) * 255.0f);
            px[i+2] = (uint8_t)(fminf(0.38f + 0.35f * z + hi * 0.85f + rim * 0.85f, 1.0f) * 255.0f);
            px[i+3] = 255;
        }
        [mc replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:px bytesPerRow:32*4];

        id<MTLRenderPipelineState> pso_mc = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w102_matcap", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_mc]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 m = w96_mat_scale(1.65f, 1.65f, 1.65f);
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:&view length:sizeof(view) atIndex:0];
        [e setFragmentTexture:mc atIndex:0]; [e setFragmentSamplerState:smp_lin atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w102_06_3d_matcap_and_rim_studio", rt, W, H);
    }

    // ---- 07: 3D Procedural Dissolve + Emissive Burn Edge ----
    {
        id<MTLRenderPipelineState> pso_dis = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w102_dissolve", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_dis]; [e setDepthStencilState:dss_less]; [e setCullMode:MTLCullModeNone];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 m = w96_mat_scale(1.65f, 1.65f, 1.65f);
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w102_07_3d_dissolve_burn_edge", rt, W, H);
    }

    // ---- 08: GPU-Instanced 64 Wind-Bent 3D Grass Blades ----
    {
        float blade[6][4] = {
            {-0.08f, 0.00f, 0.0f, 0.0f}, { 0.08f, 0.00f, 0.0f, 0.0f}, { 0.05f, 0.45f, 0.0f, 0.5f},
            {-0.08f, 0.00f, 0.0f, 0.0f}, { 0.05f, 0.45f, 0.0f, 0.5f}, { 0.00f, 0.95f, 0.0f, 1.0f},
        };
        id<MTLBuffer> vbB = [dev newBufferWithBytes:blade length:sizeof(blade) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso_gr = w96_make_pso(dev, lib, @"vs_w102_grass", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.42, 0.68, 0.94, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setDepthStencilState:dss_less];
        // Ground
        [e setRenderPipelineState:pso_lit]; [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mG = w96_mat_mul(w96_mat_trans(0, -0.82f, 0), w96_mat_scale(4.2f, 0.12f, 4.2f));
        W96MVPHost uG = w98_mk_mvp(vp, mG, 0.28f, 0.22f, 0.16f, 1);
        [e setVertexBytes:&uG length:sizeof(uG) atIndex:1]; [e setFragmentBytes:&uG length:sizeof(uG) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        // 64 Grass Blades
        [e setRenderPipelineState:pso_gr]; [e setCullMode:MTLCullModeNone];
        [e setVertexBuffer:vbB offset:0 atIndex:0]; [e setVertexBytes:&vp length:sizeof(vp) atIndex:1];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:64];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w102_08_3d_instanced_grass_wind", rt, W, H);
    }

    // ---- 09: 3D Sci-Fi Hologram (Pedestal + Additive Fresnel Scanlines) ----
    {
        MTLRenderPipelineDescriptor *hd = [MTLRenderPipelineDescriptor new];
        hd.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        hd.fragmentFunction = [lib newFunctionWithName:@"fs_w102_hologram"];
        hd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        hd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        hd.colorAttachments[0].blendingEnabled = YES;
        hd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        hd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        hd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        hd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso_holo = [dev newRenderPipelineStateWithDescriptor:hd error:nil];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.03, 0.05, 0.10, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_lit]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mP = w96_mat_mul(w96_mat_trans(0, -0.85f, 0), w96_mat_scale(1.8f, 0.35f, 1.8f));
        W96MVPHost uP = w98_mk_mvp(vp, mP, 0.28f, 0.32f, 0.40f, 1);
        [e setVertexBytes:&uP length:sizeof(uP) atIndex:1]; [e setFragmentBytes:&uP length:sizeof(uP) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];

        [e setRenderPipelineState:pso_holo]; [e setDepthStencilState:dss_less_ro];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 mH = w96_mat_mul(w96_mat_trans(0, 0.35f, 0), w96_mat_scale(1.35f, 1.35f, 1.35f));
        W96MVPHost uH = w98_mk_mvp(vp, mH, 1,1,1,1);
        float cam[4] = {2.8f, 2.3f, 3.6f, 0};
        [e setVertexBytes:&uH length:sizeof(uH) atIndex:1]; [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w102_09_3d_hologram_scanlines_additive", rt, W, H);
    }

    // ---- 10: 9-Tap Poisson Disk Soft Shadows (PCF) ----
    {
        id<MTLTexture> shMap = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLRenderPipelineState> pso_sh = w96_make_pso(dev, lib, @"vs_w96_mesh3d", nil, MTLPixelFormatInvalid, MTLPixelFormatDepth32Float, NO);
        id<MTLRenderPipelineState> pso_pcf = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w102_poisson_pcf", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

        W96Mat4 lv = w96_mat_lookat(3.0f, 4.5f, 2.5f, 0, 0, 0, 0, 1, 0);
        W96Mat4 lvp = w96_mat_mul(w96_mat_ortho(-3.2f, 3.2f, -3.2f, 3.2f, 0.5f, 15.0f), lv);
        W96Mat4 mFl = w96_mat_mul(w96_mat_trans(0, -0.75f, 0), w96_mat_scale(4.8f, 0.12f, 4.8f));
        W96Mat4 mPl = w96_mat_mul(w96_mat_trans(0.2f, 0.25f, 0.15f), w96_mat_scale(0.75f, 1.35f, 0.75f));
        W96MVPHost uSh = w98_mk_mvp(lvp, mPl, 1,1,1,1);
        W96MVPHost uFl = w98_mk_mvp(vp, mFl, 0.78f, 0.76f, 0.72f, 1); uFl.light_vp = lvp;
        W96MVPHost uPl = w98_mk_mvp(vp, mPl, 0.88f, 0.36f, 0.28f, 1); uPl.light_vp = lvp;

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.depthAttachment.texture = shMap; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionStore; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_sh]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0]; [e0 setVertexBytes:&uSh length:sizeof(uSh) atIndex:1];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.14, 0.22, 1);
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_pcf]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0];
        [e1 setFragmentTexture:shMap atIndex:0]; [e1 setFragmentSamplerState:smp_cmp atIndex:0];
        [e1 setVertexBytes:&uFl length:sizeof(uFl) atIndex:1]; [e1 setFragmentBytes:&uFl length:sizeof(uFl) atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 setVertexBytes:&uPl length:sizeof(uPl) atIndex:1]; [e1 setFragmentBytes:&uPl length:sizeof(uPl) atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w102_10_3d_shadow_contact_hardening_pcss", rt, W, H);
    }

    // ---- 11: 3D Portal / Magic Window via Stencil Masking ----
    {
        id<MTLTexture> ds = w96_make_tex(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget);
        MTLRenderPipelineDescriptor *dMask = [MTLRenderPipelineDescriptor new];
        dMask.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"]; dMask.fragmentFunction = [lib newFunctionWithName:@"fs_w96_solid_wire"];
        dMask.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; dMask.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
        dMask.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8; dMask.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso_mask = [dev newRenderPipelineStateWithDescriptor:dMask error:nil];

        MTLRenderPipelineDescriptor *dLit = [MTLRenderPipelineDescriptor new];
        dLit.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"]; dLit.fragmentFunction = [lib newFunctionWithName:@"fs_w96_lit3d"];
        dLit.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        dLit.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8; dLit.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso_ds_lit = [dev newRenderPipelineStateWithDescriptor:dLit error:nil];

        MTLDepthStencilDescriptor *s0 = [MTLDepthStencilDescriptor new];
        s0.depthCompareFunction = MTLCompareFunctionAlways; s0.depthWriteEnabled = NO;
        s0.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways; s0.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        s0.backFaceStencil = s0.frontFaceStencil;
        id<MTLDepthStencilState> dss_mask = [dev newDepthStencilStateWithDescriptor:s0];

        MTLDepthStencilDescriptor *s1 = [MTLDepthStencilDescriptor new];
        s1.depthCompareFunction = MTLCompareFunctionLessEqual; s1.depthWriteEnabled = YES;
        s1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual; s1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        s1.backFaceStencil = s1.frontFaceStencil;
        id<MTLDepthStencilState> dss_in = [dev newDepthStencilStateWithDescriptor:s1];

        MTLDepthStencilDescriptor *s2 = [MTLDepthStencilDescriptor new];
        s2.depthCompareFunction = MTLCompareFunctionLessEqual; s2.depthWriteEnabled = YES;
        s2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual; s2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        s2.backFaceStencil = s2.frontFaceStencil;
        id<MTLDepthStencilState> dss_out = [dev newDepthStencilStateWithDescriptor:s2];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        // Write portal window stencil = 1
        [e setRenderPipelineState:pso_mask]; [e setDepthStencilState:dss_mask]; [e setStencilReferenceValue:1];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mWin = w96_mat_scale(1.15f, 1.35f, 0.08f);
        W96MVPHost uWin = w98_mk_mvp(vp, mWin, 1,1,1,1);
        [e setVertexBytes:&uWin length:sizeof(uWin) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        // Inside portal (stencil == 1): golden sphere
        [e setRenderPipelineState:pso_ds_lit]; [e setDepthStencilState:dss_in]; [e setStencilReferenceValue:1];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 mIn = w96_mat_scale(1.55f, 1.55f, 1.55f);
        W96MVPHost uIn = w98_mk_mvp(vp, mIn, 0.98f, 0.72f, 0.18f, 1);
        [e setVertexBytes:&uIn length:sizeof(uIn) atIndex:1]; [e setFragmentBytes:&uIn length:sizeof(uIn) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        // Outside portal (stencil != 1): blue cube
        [e setDepthStencilState:dss_out]; [e setStencilReferenceValue:1];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mOut = w96_mat_mul(w96_mat_roty(0.45f), w96_mat_scale(2.0f, 2.0f, 2.0f));
        W96MVPHost uOut = w98_mk_mvp(vp, mOut, 0.25f, 0.55f, 0.92f, 1);
        [e setVertexBytes:&uOut length:sizeof(uOut) atIndex:1]; [e setFragmentBytes:&uOut length:sizeof(uOut) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w102_11_3d_portal_stencil_window", rt, W, H);
    }

    // ---- 12: Depth-of-Field (CoC Blur) + Radial Chromatic Aberration ----
    {
        id<MTLTexture> sc = w98_mk_rt(dev, W, H);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLRenderPipelineState> pso_dof = w98_mk_pso(dev, lib, @"vs_fullscreen", @"fs_w102_dof_ca");

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = sc; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp0.depthAttachment.texture = dt; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionStore; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_lit]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mN = w96_mat_mul(w96_mat_trans(-0.9f, -0.2f,  1.4f), w96_mat_scale(0.65f, 0.65f, 0.65f));
        W96Mat4 mM = w96_mat_mul(w96_mat_trans( 0.0f,  0.0f,  0.0f), w96_mat_scale(0.85f, 0.85f, 0.85f));
        W96Mat4 mF = w96_mat_mul(w96_mat_trans( 1.0f,  0.3f, -2.2f), w96_mat_scale(1.15f, 1.15f, 1.15f));
        W96MVPHost uN = w98_mk_mvp(vp, mN, 0.95f, 0.30f, 0.25f, 1);
        W96MVPHost uM = w98_mk_mvp(vp, mM, 0.30f, 0.88f, 0.42f, 1);
        W96MVPHost uF = w98_mk_mvp(vp, mF, 0.30f, 0.55f, 0.96f, 1);
        [e0 setVertexBytes:&uN length:sizeof(uN) atIndex:1]; [e0 setFragmentBytes:&uN length:sizeof(uN) atIndex:0];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 setVertexBytes:&uM length:sizeof(uM) atIndex:1]; [e0 setFragmentBytes:&uM length:sizeof(uM) atIndex:0];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 setVertexBytes:&uF length:sizeof(uF) atIndex:1]; [e0 setFragmentBytes:&uF length:sizeof(uF) atIndex:0];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_dof];
        [e1 setFragmentTexture:sc atIndex:0]; [e1 setFragmentTexture:dt atIndex:1]; [e1 setFragmentSamplerState:smp_lin atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w102_12_3d_chromatic_aberration_dof", rt, W, H);
    }

    } // @autoreleasepool
}
