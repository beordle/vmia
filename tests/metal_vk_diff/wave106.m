// Wave 106: Vertex Texture Heightmap, Depth+Stencil Blit Copy, 3D Mipmaps, HDR RGB9E5/BGR10A2 & Shared-Mem Compute (+12 tests)

static uint32_t w106_pack_rgb9e5(float r, float g, float b) {
    float mx = fmaxf(fmaxf(r, g), b);
    if (mx <= 0.0f) return 0u;
    int exp_s = (int)floorf(log2f(mx)) + 16;
    if (exp_s < 0) exp_s = 0;
    if (exp_s > 31) exp_s = 31;
    float denom = ldexpf(1.0f, exp_s - 24);
    uint32_t ri = (uint32_t)fminf(fmaxf(roundf(r / denom), 0.0f), 511.0f);
    uint32_t gi = (uint32_t)fminf(fmaxf(roundf(g / denom), 0.0f), 511.0f);
    uint32_t bi = (uint32_t)fminf(fmaxf(roundf(b / denom), 0.0f), 511.0f);
    return ri | (gi << 9) | (bi << 18) | ((uint32_t)exp_s << 27);
}

static void run_wave106_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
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
    sd_cl.mipFilter = MTLSamplerMipFilterLinear;
    sd_cl.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_cl.tAddressMode = MTLSamplerAddressModeClampToEdge;
    sd_cl.rAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_cl = [dev newSamplerStateWithDescriptor:sd_cl];

    id<MTLRenderPipelineState> pso_lit = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

    // ---- 01: Vertex Shader Heightmap Texture Sampling (texture2d in VS) ----
    {
        id<MTLTexture> hmap = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead);
        uint8_t px[32*32*4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            float u = (float)x / 31.0f, v = (float)y / 31.0f;
            float dx = u - 0.5f, dy = v - 0.5f;
            float h = expf(-(dx*dx + dy*dy) * 10.0f) * 0.85f + 0.15f * (0.5f + 0.5f * sinf(u * 12.56f) * cosf(v * 12.56f));
            uint8_t b = (uint8_t)(fminf(fmaxf(h, 0), 1) * 255.0f);
            int i = (y*32 + x)*4;
            px[i+0]=b; px[i+1]=b; px[i+2]=b; px[i+3]=255;
        }
        [hmap replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:px bytesPerRow:32*4];

        const int N = 12;
        W96VertHost gv[169]; uint16_t gi[864]; int nv = 0, ni = 0;
        for (int z = 0; z <= N; ++z) for (int x = 0; x <= N; ++x) {
            memset(&gv[nv], 0, sizeof(W96VertHost));
            gv[nv].pos[0] = -1.7f + 3.4f * (float)x / N;
            gv[nv].pos[2] = -1.7f + 3.4f * (float)z / N;
            gv[nv]._p0 = 1; gv[nv].nrm[1] = 1;
            gv[nv].uv[0] = (float)x / N; gv[nv].uv[1] = (float)z / N;
            nv++;
        }
        for (int z = 0; z < N; ++z) for (int x = 0; x < N; ++x) {
            uint16_t a=(uint16_t)(z*(N+1)+x), b=a+1, c=(uint16_t)((z+1)*(N+1)+x), d=c+1;
            gi[ni++]=a; gi[ni++]=c; gi[ni++]=b; gi[ni++]=b; gi[ni++]=c; gi[ni++]=d;
        }
        id<MTLBuffer> vbG = [dev newBufferWithBytes:gv length:(size_t)nv*sizeof(W96VertHost) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ibG = [dev newBufferWithBytes:gi length:(size_t)ni*sizeof(uint16_t) options:MTLResourceStorageModeShared];

        id<MTLRenderPipelineState> pso_hm = w96_make_pso(dev, lib, @"vs_w106_heightmap", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.09, 0.15, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_hm]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbG offset:0 atIndex:0];
        [e setVertexTexture:hmap atIndex:0]; [e setVertexSamplerState:smp_cl atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_ident(), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)ni indexType:MTLIndexTypeUInt16 indexBuffer:ibG indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w106_01_vertex_texture_heightmap_terrain_3d", rt, W, H);
    }

    // ---- 02: Blit copyFromTexture:toTexture: Preserving Depth32Float_Stencil8 ----
    {
        id<MTLTexture> dsA = w96_make_tex(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget);
        id<MTLTexture> dsB = w96_make_tex(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget);
        id<MTLTexture> rt  = w98_mk_rt(dev, W, H);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w96_lit3d"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso_ds = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

        MTLDepthStencilDescriptor *ddW = [MTLDepthStencilDescriptor new];
        ddW.depthCompareFunction = MTLCompareFunctionLessEqual; ddW.depthWriteEnabled = YES;
        ddW.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        ddW.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        ddW.backFaceStencil = ddW.frontFaceStencil;
        id<MTLDepthStencilState> dss_w = [dev newDepthStencilStateWithDescriptor:ddW];

        MTLDepthStencilDescriptor *ddR = [MTLDepthStencilDescriptor new];
        ddR.depthCompareFunction = MTLCompareFunctionLessEqual; ddR.depthWriteEnabled = NO;
        ddR.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        ddR.backFaceStencil = ddR.frontFaceStencil;
        id<MTLDepthStencilState> dss_r = [dev newDepthStencilStateWithDescriptor:ddR];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        // Pass 1: write cube depth + stencil=7 into dsA
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = rt; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.14, 1);
        rp0.depthAttachment.texture = dsA; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionStore; rp0.depthAttachment.clearDepth = 1.0;
        rp0.stencilAttachment.texture = dsA; rp0.stencilAttachment.loadAction = MTLLoadActionClear; rp0.stencilAttachment.storeAction = MTLStoreActionStore; rp0.stencilAttachment.clearStencil = 0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_ds]; [e0 setDepthStencilState:dss_w]; [e0 setStencilReferenceValue:7];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(1.4f, 1.4f, 1.4f)), 0.25f, 0.35f, 0.65f, 1);
        [e0 setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e0 setFragmentBytes:&u1 length:sizeof(u1) atIndex:0];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        // Blit copy dsA -> dsB (must preserve BOTH depth & stencil!)
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:dsA sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(W,H,1)
                  toTexture:dsB destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding];

        // Pass 2: render orange sphere into dsB with stencil==7 AND depth<= (intersects cube!)
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionLoad; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp1.depthAttachment.texture = dsB; rp1.depthAttachment.loadAction = MTLLoadActionLoad; rp1.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp1.stencilAttachment.texture = dsB; rp1.stencilAttachment.loadAction = MTLLoadActionLoad; rp1.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_ds]; [e1 setDepthStencilState:dss_r]; [e1 setStencilReferenceValue:7];
        [e1 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u2 = w98_mk_mvp(vp, w96_mat_scale(1.15f, 1.15f, 1.15f), 0.98f, 0.52f, 0.18f, 1);
        [e1 setVertexBytes:&u2 length:sizeof(u2) atIndex:1]; [e1 setFragmentBytes:&u2 length:sizeof(u2) atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w106_02_blit_copy_depth_stencil_preserve_3d", rt, W, H);
    }

    // ---- 03: 3D Texture generateMipmapsForTexture: + Mip 0 vs Mip 2 Sampling ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 16; td.mipmapLevelCount = 5;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> vol = [dev newTextureWithDescriptor:td];
        uint8_t vx[16*16*16*4];
        for (int z = 0; z < 16; ++z) for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = ((z*16 + y)*16 + x)*4;
            int chk = (((x>>1)+(y>>1)+(z>>1)) & 1);
            vx[i+0] = chk ? (uint8_t)(x * 16) : 30;
            vx[i+1] = chk ? (uint8_t)(y * 16) : 180;
            vx[i+2] = chk ? (uint8_t)(z * 16) : 230;
            vx[i+3] = 255;
        }
        [vol replaceRegion:MTLRegionMake3D(0,0,0,16,16,16) mipmapLevel:0 slice:0 withBytes:vx bytesPerRow:16*4 bytesPerImage:16*16*4];

        id<MTLRenderPipelineState> pso_v = make_pso(dev, lib, @"vs_fullscreen", @"fs_w106_vol3d_mip", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:vol];
        [bl endEncoding];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_v]; [e setFragmentTexture:vol atIndex:0]; [e setFragmentSamplerState:smp_cl atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w106_03_3d_texture_generate_mipmaps_lod", rt, W, H);
    }

    // ---- 04: RGB9E5Float Shared-Exponent HDR CubeMap IBL + Reinhard Tone Map ----
    {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGB9E5Float size:16 mipmapped:NO];
        cd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> env = [dev newTextureWithDescriptor:cd];
        uint32_t px[16*16];
        const float fc[6][3] = {{4.5f,0.8f,0.3f},{0.3f,1.2f,4.0f},{6.0f,5.5f,3.0f},{0.15f,0.20f,0.30f},{3.2f,0.5f,2.8f},{0.4f,3.5f,3.2f}};
        for (int f = 0; f < 6; ++f) {
            for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                float g = 0.4f + 0.6f * (float)(x + y) / 30.0f;
                px[y*16 + x] = w106_pack_rgb9e5(fc[f][0]*g, fc[f][1]*g, fc[f][2]*g);
            }
            [env replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:(NSUInteger)f withBytes:px bytesPerRow:16*4 bytesPerImage:16*16*4];
        }
        id<MTLRenderPipelineState> pso_h = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w106_hdr_reinhard_ibl", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.10, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_h]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setFragmentTexture:env atIndex:0]; [e setFragmentSamplerState:smp_cl atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.60f, 1.60f, 1.60f), 1,1,1,1);
        float cam[4] = {2.7f, 2.2f, 3.4f, 0};
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w106_04_hdr_rgb9e5_shared_exponent_ibl", rt, W, H);
    }

    // ---- 05: BGR10A2Unorm 10-Bit Color Render Target -> Copy/Display ----
    {
        id<MTLTexture> rt10 = w96_make_tex(dev, MTLPixelFormatBGR10A2Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt   = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLTexture> rt   = w98_mk_rt(dev, W, H);
        id<MTLRenderPipelineState> pso10 = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatBGR10A2Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLRenderPipelineState> pso_cp = make_pso(dev, lib, @"vs_fullscreen", @"fs_w95_sample2d", MTLPixelFormatRGBA8Unorm, nil, nil);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = rt10; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.12, 0.22, 1);
        rp0.depthAttachment.texture = dt; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionDontCare; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso10]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.60f, 1.60f, 1.60f), 0.92f, 0.68f, 0.28f, 1);
        [e0 setVertexBytes:&u length:sizeof(u) atIndex:1]; [e0 setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_cp]; [e1 setFragmentTexture:rt10 atIndex:0]; [e1 setFragmentSamplerState:smp_cl atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w106_05_hdr_bgr10a2_render_target_3d", rt, W, H);
    }

    // ---- 06: Compute Threadgroup Shared-Memory 3x3 Tiled Blur of 3D Scene ----
    {
        id<MTLTexture> src = w98_mk_rt(dev, W, H);
        id<MTLTexture> dt  = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLTexture> dst = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w106_shared_blur"] error:nil];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = src; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.14, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_lit]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(1.55f, 1.55f, 1.55f)), 0.95f, 0.35f, 0.25f, 1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];

        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:src atIndex:0]; [ce setTexture:dst atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w106_06_compute_threadgroup_shared_tile_blur", dst, W, H);
    }

    // ---- 07: Render 3D -> Blit copyFromTexture:toBuffer: -> Compute Atomic Histogram -> Overlay ----
    {
        id<MTLTexture> scene = w98_mk_rt(dev, W, H);
        id<MTLTexture> dt    = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLTexture> rt    = w98_mk_rt(dev, W, H);
        id<MTLBuffer> pixBuf = [dev newBufferWithLength:W*H*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> binBuf = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w106_histogram"] error:nil];
        id<MTLRenderPipelineState> pso_ov = make_pso(dev, lib, @"vs_fullscreen", @"fs_w106_hist_overlay", MTLPixelFormatRGBA8Unorm, nil, nil);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = scene; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.14, 0.24, 1);
        rp0.depthAttachment.texture = dt; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionDontCare; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_lit]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.60f, 1.60f, 1.60f), 0.88f, 0.48f, 0.32f, 1);
        [e0 setVertexBytes:&u length:sizeof(u) atIndex:1]; [e0 setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e0 endEncoding];

        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl fillBuffer:binBuf range:NSMakeRange(0, 16*4) value:0];
        [bl copyFromTexture:scene sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(W,H,1)
                   toBuffer:pixBuf destinationOffset:0 destinationBytesPerRow:W*4 destinationBytesPerImage:W*H*4];
        [bl endEncoding];

        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:pixBuf offset:0 atIndex:0]; [ce setBuffer:binBuf offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_ov];
        [e1 setFragmentTexture:scene atIndex:0]; [e1 setFragmentSamplerState:smp_cl atIndex:0];
        [e1 setFragmentBuffer:binBuf offset:0 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w106_07_compute_blit_tex_to_buf_histogram_3d", rt, W, H);
    }

    // ---- 08: Single-Pass Barycentric Wireframe (fwidth anti-aliased edges) ----
    {
        W96VertHost expV[36];
        for (int i = 0; i < 36; ++i) expV[i] = cubeV[cubeI[i]];
        id<MTLBuffer> vbExp = [dev newBufferWithBytes:expV length:sizeof(expV) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso_bw = w96_make_pso(dev, lib, @"vs_w106_bary_wire", @"fs_w106_bary_wire", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_bw]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbExp offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(1.55f, 1.55f, 1.55f)), 0.25f, 0.32f, 0.48f, 1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:36];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w106_08_3d_vertex_pulling_barycentric_wireframe", rt, W, H);
    }

    // ---- 09: Equirectangular Panorama Environment Sphere ----
    {
        id<MTLTexture> pano = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 32, MTLTextureUsageShaderRead);
        uint8_t px[64*32*4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 64; ++x) {
            float u = (float)x / 63.0f, v = (float)y / 31.0f;
            float sun = expf(-((u - 0.35f)*(u - 0.35f) + (v - 0.72f)*(v - 0.72f)) * 45.0f);
            float r = fminf(1.0f, (v > 0.5f ? 0.22f + 0.45f*(1.0f-v) : 0.25f) + sun * 0.9f);
            float g = fminf(1.0f, (v > 0.5f ? 0.42f + 0.35f*(1.0f-v) : 0.22f) + sun * 0.75f);
            float b = fminf(1.0f, (v > 0.5f ? 0.78f : 0.18f) + sun * 0.4f);
            int i = (y*64 + x)*4;
            px[i+0]=(uint8_t)(r*255); px[i+1]=(uint8_t)(g*255); px[i+2]=(uint8_t)(b*255); px[i+3]=255;
        }
        [pano replaceRegion:MTLRegionMake2D(0,0,64,32) mipmapLevel:0 withBytes:px bytesPerRow:64*4];

        id<MTLRenderPipelineState> pso_eq = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w106_equirect_env", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.14, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_eq]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setFragmentTexture:pano atIndex:0]; [e setFragmentSamplerState:smp_cl atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.60f, 1.60f, 1.60f), 1,1,1,1);
        float cam[4] = {2.7f, 2.2f, 3.4f, 0};
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w106_09_3d_equirectangular_skydome_pbr", rt, W, H);
    }

    // ---- 10: 3D Projected Decal on Floor + Cube ----
    {
        id<MTLRenderPipelineState> pso_dc = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w106_decal", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.07, 0.09, 0.14, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_dc]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost uF = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(0, -0.55f, 0), w96_mat_scale(4.6f, 0.12f, 4.6f)), 0.58f, 0.62f, 0.68f, 1);
        W96MVPHost uC = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(0.25f, 0.05f, 0.15f), w96_mat_scale(0.95f, 0.95f, 0.95f)), 0.52f, 0.56f, 0.64f, 1);
        [e setVertexBytes:&uF length:sizeof(uF) atIndex:1]; [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e setVertexBytes:&uC length:sizeof(uC) atIndex:1]; [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w106_10_3d_screen_space_decals_projection", rt, W, H);
    }

    // ---- 11: 3D Chromatic Dispersion Glass Sphere ----
    {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        cd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> env = [dev newTextureWithDescriptor:cd];
        uint8_t px[16*16*4];
        const uint8_t fc[6][3] = {{255,90,60},{60,120,255},{255,245,190},{40,45,65},{230,70,210},{55,225,210}};
        for (int f = 0; f < 6; ++f) {
            for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                int i = (y*16 + x)*4;
                float g = 0.55f + 0.45f * sinf((float)(x+y) * 0.4f);
                px[i+0]=(uint8_t)(fc[f][0]*g); px[i+1]=(uint8_t)(fc[f][1]*g); px[i+2]=(uint8_t)(fc[f][2]*g); px[i+3]=255;
            }
            [env replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:(NSUInteger)f withBytes:px bytesPerRow:16*4 bytesPerImage:16*16*4];
        }
        id<MTLRenderPipelineState> pso_gl = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w106_chromatic_glass", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.11, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_gl]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setFragmentTexture:env atIndex:0]; [e setFragmentSamplerState:smp_cl atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.60f, 1.60f, 1.60f), 1,1,1,1);
        float cam[4] = {2.7f, 2.2f, 3.4f, 0};
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w106_11_3d_multi_bounce_refraction_glass", rt, W, H);
    }

    // ---- 12: Compute 3D Vortex Particle Advection -> 64 Instanced 3D Glow Cubes ----
    {
        id<MTLBuffer> pBuf = [dev newBufferWithLength:64*16 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w106_vortex_particles"] error:nil];
        id<MTLRenderPipelineState> pso_vp = w96_make_pso(dev, lib, @"vs_w106_vortex_inst", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, YES);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:pBuf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.04, 0.05, 0.10, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_vp]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_ident(), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e setVertexBuffer:pBuf offset:0 atIndex:2];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:64];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w106_12_3d_gpu_particle_curl_trails", rt, W, H);
    }
    }
}
