// Wave 152 (+900 tests): Complete 3D Pipeline, Camera/Clip/Point/Depth/Builtins, PBR/Shadows/Skinning,
// Deferred MRT/Programmable Blending/Post-FX & GPU-Driven Indirect/Layered/Occlusion Matrix

static void dump_tex_wh_w152(const char *dir, const char *name, id<MTLTexture> tex, uint32_t w, uint32_t h) {
    size_t sz = (size_t)w * h * 4u;
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    [tex getBytes:buf bytesPerRow:w * 4u fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    write_raw(dir, name, buf, sz, "u8x4");
    free(buf);
}

static void run_wave152_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    const NSUInteger S = 16;
    char tname[96];
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
    MTLTextureDescriptor *dsd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:S height:S mipmapped:NO];
    dsd.storageMode = MTLStorageModePrivate; dsd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> dtex = [dev newTextureWithDescriptor:dsd];

    MTLDepthStencilDescriptor *ddLess = [MTLDepthStencilDescriptor new];
    ddLess.depthCompareFunction = MTLCompareFunctionLess; ddLess.depthWriteEnabled = YES;
    id<MTLDepthStencilState> dssLess = [dev newDepthStencilStateWithDescriptor:ddLess];
    MTLDepthStencilDescriptor *ddGrtr = [MTLDepthStencilDescriptor new];
    ddGrtr.depthCompareFunction = MTLCompareFunctionGreater; ddGrtr.depthWriteEnabled = YES;
    id<MTLDepthStencilState> dssGrtr = [dev newDepthStencilStateWithDescriptor:ddGrtr];

    // =========================================================================
    // Section A: 3D Camera, Clip Distance, Point Size/Coord, Frag Depth, Builtins (240 tests)
    // =========================================================================
    {
        int idx = 0;
        // A1: 60 3D MVP perspective/ortho + standard-Z/reverse-Z tests
        id<MTLRenderPipelineState> p3d = make_pso(dev, lib, @"vs_w152_mvp", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; });
        for (int k = 0; k < 60; ++k) {
            int revZ = (k & 1);
            int ortho = ((k >> 1) & 1);
            float ang = 0.2f * (float)(k / 4);
            struct { float ang; float pitch; uint32_t ortho; uint32_t revz; } u = {ang, 0.35f + 0.05f * (k % 5), (uint32_t)ortho, (uint32_t)revZ};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.06, 0.08, 0.14, 1.0);
            rp.depthAttachment.texture = dtex; rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = revZ ? 0.0 : 1.0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:p3d];
            [enc setDepthStencilState:revZ ? dssGrtr : dssLess];
            [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w152_3d_%03d", idx++);
            dump_tex_wh_w152(out_dir, tname, rt, S, S);
        }

        // A2: 48 [[clip_distance]] tests (4 axis-aligned clip planes sweeping offsets)
        id<MTLRenderPipelineState> pClip = make_pso(dev, lib, @"vs_w152_clip4", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 48; ++k) {
            struct { float p0x, p0y, p0d, p1x, p1y, p1d, r0, r1; } cp = {
                1.0f, 0.0f, 0.1f + 0.08f * (k % 8),
                0.0f, 1.0f, 0.1f + 0.10f * ((k / 8) % 6),
                0.70f, 0.65f
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.1, 0.18, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pClip];
            [enc setVertexBytes:&cp length:sizeof(cp) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w152_3d_%03d", idx++);
            dump_tex_wh_w152(out_dir, tname, rt, S, S);
        }

        // A3: 48 [[point_size]] + [[point_coord]] tests
        id<MTLRenderPipelineState> pPt = make_pso(dev, lib, @"vs_w152_pts", @"fs_w152_ptcoord", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 48; ++k) {
            struct { float psize; uint32_t mode; float ox; float oy; } pp = {
                (float)(2 + (k % 4) * 2), (uint32_t)((k / 4) % 4),
                -0.2f + 0.2f * (float)((k / 16) % 3), 0.1f - 0.1f * (float)(k % 3)
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.04, 0.04, 0.08, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pPt];
            [enc setVertexBytes:&pp length:sizeof(pp) atIndex:0];
            [enc setFragmentBytes:&pp length:sizeof(pp) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w152_3d_%03d", idx++);
            dump_tex_wh_w152(out_dir, tname, rt, S, S);
        }

        // A4: 48 [[depth(any/less/greater)]] fragment depth write tests
        id<MTLRenderPipelineState> pBg = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; });
        id<MTLRenderPipelineState> pDAny = make_pso(dev, lib, @"vs_fullscreen", @"fs_w152_depth_any", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; });
        id<MTLRenderPipelineState> pDLess = make_pso(dev, lib, @"vs_fullscreen", @"fs_w152_depth_less", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; });
        id<MTLRenderPipelineState> pDGrtr = make_pso(dev, lib, @"vs_fullscreen", @"fs_w152_depth_grtr", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; });
        for (int k = 0; k < 48; ++k) {
            int dm = k % 3;
            float baseZ = 0.25f + 0.03f * (float)(k / 3);
            float bg[6 * 8] = {
                -1,-1,0.5f,1, 0.2f,0.3f,0.8f,1,  1,-1,0.5f,1, 0.2f,0.3f,0.8f,1,  1,1,0.5f,1, 0.2f,0.3f,0.8f,1,
                -1,-1,0.5f,1, 0.2f,0.3f,0.8f,1,  1, 1,0.5f,1, 0.2f,0.3f,0.8f,1, -1,1,0.5f,1, 0.2f,0.3f,0.8f,1,
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.05, 1.0);
            rp.depthAttachment.texture = dtex; rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setDepthStencilState:dssLess];
            [enc setRenderPipelineState:pBg];
            [enc setVertexBytes:bg length:sizeof(bg) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setRenderPipelineState:(dm == 0) ? pDAny : ((dm == 1) ? pDLess : pDGrtr)];
            [enc setFragmentBytes:&baseZ length:4 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w152_3d_%03d", idx++);
            dump_tex_wh_w152(out_dir, tname, rt, S, S);
        }

        // A5: 36 builtins tests (front_facing, barycentric, flat/nopersp, vertex/instance/base)
        id<MTLRenderPipelineState> pFF   = make_pso(dev, lib, @"vs_tri_list", @"fs_w152_ff", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> pBary = make_pso(dev, lib, @"vs_tri_list", @"fs_w152_bary", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> pFlat = make_pso(dev, lib, @"vs_w152_flat_np", @"fs_w152_flat_np", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 36; ++k) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            if (k < 12) {
                float q[6 * 8] = {
                    -0.9f,-0.9f,0,1, 1,0,0,1,  0.0f,-0.9f,0,1, 1,0,0,1,  0.0f, 0.9f,0,1, 1,0,0,1,
                     0.0f,-0.9f,0,1, 0,1,0,1,  0.9f, 0.9f,0,1, 0,1,0,1,  0.9f,-0.9f,0,1, 0,1,0,1,
                };
                [enc setRenderPipelineState:pFF];
                [enc setFrontFacingWinding:(k & 1) ? MTLWindingCounterClockwise : MTLWindingClockwise];
                [enc setCullMode:(k % 3 == 0) ? MTLCullModeNone : ((k % 3 == 1) ? MTLCullModeFront : MTLCullModeBack)];
                [enc setVertexBytes:q length:sizeof(q) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            } else if (k < 24) {
                float s = 0.5f + 0.0625f * (float)((k - 12) & 3);
                float t[6 * 8] = { -s,-s,0,1, 1,0,0,1,  s,-s,0,1, 0,1,0,1,  s,s,0,1, 0,0,1,1,
                                   -s,-s,0,1, 1,0,0,1,  s, s,0,1, 0,0,1,1, -s,s,0,1, 1,1,0,1 };
                [enc setRenderPipelineState:pBary];
                [enc setVertexBytes:t length:sizeof(t) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            } else {
                uint32_t m = (uint32_t)(k - 24);
                [enc setRenderPipelineState:pFlat];
                [enc setVertexBytes:&m length:4 atIndex:0];
                [enc setFragmentBytes:&m length:4 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2 baseInstance:(NSUInteger)(m & 3)];
            }
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w152_3d_%03d", idx++);
            dump_tex_wh_w152(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section B: PBR GGX, Shadows, TBN Normal Mapping & Skeletal Skinning (240 tests)
    // =========================================================================
    {
        int idx = 0;
        // B1: 90 Cook-Torrance GGX PBR tests
        id<MTLRenderPipelineState> pPbr = make_pso(dev, lib, @"vs_fullscreen", @"fs_w152_pbr", MTLPixelFormatRGBA8Unorm, nil, nil);
        float roughs[5] = {0.1f, 0.3f, 0.5f, 0.7f, 0.9f};
        float metals[3] = {0.0f, 0.5f, 1.0f};
        for (int ri = 0; ri < 5; ++ri) for (int mi = 0; mi < 3; ++mi) for (int li = 0; li < 3; ++li) for (int ti = 0; ti < 2; ++ti) {
            struct { float rough; float metal; float lx; float ly; float lz; float ar; float ag; float ab; } p = {
                roughs[ri], metals[mi],
                (li == 0) ? 0.5f : ((li == 1) ? -0.6f : 0.0f),
                (li == 2) ? 0.7f : 0.4f, 0.7f,
                ti ? 0.95f : 0.25f, ti ? 0.75f : 0.65f, ti ? 0.25f : 0.90f
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pPbr];
            [enc setFragmentBytes:&p length:sizeof(p) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w152_pbr_%03d", idx++);
            dump_tex_wh_w152(out_dir, tname, rt, S, S);
        }

        // B2: 60 Shadow Map PCF tests
        id<MTLRenderPipelineState> pShad = make_pso(dev, lib, @"vs_fullscreen", @"fs_w152_shadow_pcf", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> pDepth = make_pso(dev, lib, @"vs_tri_list", nil, MTLPixelFormatInvalid, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; });
        {
            float q[6 * 8] = {
                -0.5f,-0.5f,0.35f,1, 1,1,1,1,  0.5f,-0.5f,0.35f,1, 1,1,1,1,  0.5f, 0.5f,0.35f,1, 1,1,1,1,
                -0.5f,-0.5f,0.35f,1, 1,1,1,1,  0.5f, 0.5f,0.35f,1, 1,1,1,1, -0.5f, 0.5f,0.35f,1, 1,1,1,1,
            };
            id<MTLCommandBuffer> cb0 = [queue commandBuffer];
            MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp0.depthAttachment.texture = dtex; rp0.depthAttachment.loadAction = MTLLoadActionClear;
            rp0.depthAttachment.storeAction = MTLStoreActionStore; rp0.depthAttachment.clearDepth = 0.85;
            id<MTLRenderCommandEncoder> e0 = [cb0 renderCommandEncoderWithDescriptor:rp0];
            [e0 setRenderPipelineState:pDepth]; [e0 setDepthStencilState:dssLess];
            [e0 setVertexBytes:q length:sizeof(q) atIndex:0];
            [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e0 endEncoding]; [cb0 commit]; [cb0 waitUntilCompleted];
        }
        for (int k = 0; k < 60; ++k) {
            struct { float recvZ; float bias; uint32_t pcfMode; float uvScale; } sp = {
                0.20f + 0.04f * (float)(k % 15), 0.005f * (float)(1 + (k / 15)), (uint32_t)(k % 3), 0.8f + 0.1f * (float)((k / 20) % 3)
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pShad];
            [enc setFragmentTexture:dtex atIndex:0];
            [enc setFragmentBytes:&sp length:sizeof(sp) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w152_pbr_%03d", idx++);
            dump_tex_wh_w152(out_dir, tname, rt, S, S);
        }

        // B3: 45 TBN Normal Mapping + CubeMap IBL tests
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        cd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> envCube = [dev newTextureWithDescriptor:cd];
        for (NSUInteger f = 0; f < 6; ++f) {
            uint8_t px[8 * 8 * 4];
            for (int i = 0; i < 64; ++i) { px[i*4]=(uint8_t)(40+f*35); px[i*4+1]=(uint8_t)(210-f*28); px[i*4+2]=(uint8_t)(100+(i&7)*18); px[i*4+3]=255; }
            [envCube replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:f withBytes:px bytesPerRow:32 bytesPerImage:0];
        }
        id<MTLRenderPipelineState> pTbn = make_pso(dev, lib, @"vs_fullscreen", @"fs_w152_tbn_ibl", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 45; ++k) {
            struct { float nscale; float lx; float ly; float refl; } tp = {
                0.2f + 0.2f * (float)(k % 5), cosf(0.4f * (float)(k / 5)), sinf(0.4f * (float)(k / 5)), 0.2f + 0.25f * (float)((k / 15) % 3)
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pTbn];
            [enc setFragmentTexture:envCube atIndex:0];
            [enc setFragmentBytes:&tp length:sizeof(tp) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w152_pbr_%03d", idx++);
            dump_tex_wh_w152(out_dir, tname, rt, S, S);
        }

        // B4: 45 4-bone skeletal skinning tests
        id<MTLRenderPipelineState> pSkin = make_pso(dev, lib, @"vs_w152_skin", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 45; ++k) {
            float a = 0.14f * (float)k;
            struct { float ang0, ang1, tx, ty; } sp = {a, -a * 0.5f, 0.1f * sinf(a), 0.1f * cosf(a)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.08, 0.12, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pSkin];
            [enc setVertexBytes:&sp length:sizeof(sp) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w152_pbr_%03d", idx++);
            dump_tex_wh_w152(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section C: Deferred 4-RT MRT, Programmable Blending & Post-FX (220 tests)
    // =========================================================================
    {
        int idx = 0;
        // C1: 80 Deferred 4-RT G-Buffer -> Lighting tests
        id<MTLTexture> g0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> g1 = make_tex2d(dev, MTLPixelFormatRGBA16Float, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> g2 = make_tex2d(dev, MTLPixelFormatRG8Unorm, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> g3 = make_tex2d(dev, MTLPixelFormatR32Float, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pGBuf = make_pso(dev, lib, @"vs_fullscreen", @"fs_w152_gbuf4", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
                d.colorAttachments[2].pixelFormat = MTLPixelFormatRG8Unorm;
                d.colorAttachments[3].pixelFormat = MTLPixelFormatR32Float;
            });
        id<MTLRenderPipelineState> pLight = make_pso(dev, lib, @"vs_fullscreen", @"fs_w152_deferred", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 80; ++k) {
            struct { float lx; float ly; uint32_t viz; float tint; } dp = {
                cosf(0.3f * (float)(k / 4)), sinf(0.3f * (float)(k / 4)), (uint32_t)(k % 4), 0.2f + 0.04f * (float)(k / 4)
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = g0; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[1].texture = g1; rp1.colorAttachments[1].loadAction = MTLLoadActionClear; rp1.colorAttachments[1].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[2].texture = g2; rp1.colorAttachments[2].loadAction = MTLLoadActionClear; rp1.colorAttachments[2].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[3].texture = g3; rp1.colorAttachments[3].loadAction = MTLLoadActionClear; rp1.colorAttachments[3].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pGBuf];
            [e1 setFragmentBytes:&dp length:sizeof(dp) atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e1 endEncoding];

            MTLRenderPassDescriptor *rp2 = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:pLight];
            [e2 setFragmentTexture:g0 atIndex:0];
            [e2 setFragmentTexture:g1 atIndex:1];
            [e2 setFragmentTexture:g2 atIndex:2];
            [e2 setFragmentTexture:g3 atIndex:3];
            [e2 setFragmentBytes:&dp length:sizeof(dp) atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w152_mrt_%03d", idx++);
            dump_tex_wh_w152(out_dir, tname, rt, S, S);
        }

        // C2: 60 Programmable Blending ([[color(0)]]) tests
        id<MTLRenderPipelineState> pPB = make_pso(dev, lib, @"vs_fullscreen", @"fs_w152_prog_blend", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 60; ++k) {
            struct { uint32_t mode; float alpha; } bp = {(uint32_t)(k % 10), 0.15f + 0.15f * (float)(k / 10)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.35, 0.65, 0.45, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pPB];
            [enc setFragmentBytes:&bp length:sizeof(bp) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w152_mrt_%03d", idx++);
            dump_tex_wh_w152(out_dir, tname, rt, S, S);
        }

        // C3: 80 Post-FX tests (Tone-Mapping, Blur, Sobel, Vignette, Chromatic Aberration, Grading)
        id<MTLRenderPipelineState> pPost = make_pso(dev, lib, @"vs_fullscreen", @"fs_w152_postfx", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> hdr = make_tex2d(dev, MTLPixelFormatRGBA16Float, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pHdrSrc = make_pso(dev, lib, @"vs_fullscreen", @"fs_w152_hdr_scene", MTLPixelFormatRGBA16Float, nil, nil);
        {
            id<MTLCommandBuffer> cb0 = [queue commandBuffer];
            MTLRenderPassDescriptor *rp0 = make_rpd_clear(hdr, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> e0 = [cb0 renderCommandEncoderWithDescriptor:rp0];
            [e0 setRenderPipelineState:pHdrSrc];
            [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e0 endEncoding]; [cb0 commit]; [cb0 waitUntilCompleted];
        }
        for (int k = 0; k < 80; ++k) {
            struct { uint32_t fx; float strength; } fp = {(uint32_t)(k % 8), 0.3f + 0.2f * (float)(k / 8)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pPost];
            [enc setFragmentTexture:hdr atIndex:0];
            [enc setFragmentBytes:&fp length:sizeof(fp) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w152_mrt_%03d", idx++);
            dump_tex_wh_w152(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section D: Indirect Draw, Layered Rendering, Occlusion & Vertex Amp (200 tests)
    // =========================================================================
    {
        int idx = 0;
        // D1: 60 Indirect Draw & Indexed Indirect Draw tests
        id<MTLRenderPipelineState> pInd = make_pso(dev, lib, @"vs_w152_inst_tri", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLBuffer> indBuf = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint16_t idx16[6] = {0, 1, 2, 0, 2, 3};
        id<MTLBuffer> ibuf = [dev newBufferWithBytes:idx16 length:sizeof(idx16) options:MTLResourceStorageModeShared];
        for (int k = 0; k < 60; ++k) {
            int indexed = (k >= 30);
            NSUInteger ioff = (NSUInteger)((k % 5) * 32);
            if (!indexed) {
                uint32_t args[4] = {6u, (uint32_t)(1 + (k % 4)), 0u, (uint32_t)((k / 5) % 4)};
                memcpy((uint8_t *)indBuf.contents + ioff, args, 16);
            } else {
                uint32_t args[5] = {6u, (uint32_t)(1 + (k % 4)), 0u, 0u, (uint32_t)((k / 5) % 4)};
                memcpy((uint8_t *)indBuf.contents + ioff, args, 20);
            }
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.06, 0.06, 0.12, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pInd];
            if (!indexed) {
                [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:indBuf indirectBufferOffset:ioff];
            } else {
                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:ibuf indexBufferOffset:0
                            indirectBuffer:indBuf indirectBufferOffset:ioff];
            }
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w152_gpu_%03d", idx++);
            dump_tex_wh_w152(out_dir, tname, rt, S, S);
        }

        // D2: 60 Layered Rendering ([[render_target_array_index]]) into 4-layer 2DArray
        MTLTextureDescriptor *ld = [MTLTextureDescriptor new];
        ld.textureType = MTLTextureType2DArray; ld.pixelFormat = MTLPixelFormatRGBA8Unorm;
        ld.width = S; ld.height = S; ld.arrayLength = 4;
        ld.storageMode = MTLStorageModePrivate;
        ld.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> larr = [dev newTextureWithDescriptor:ld];
        id<MTLRenderPipelineState> pLay = make_pso(dev, lib, @"vs_w152_layered", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle; });
        id<MTLRenderPipelineState> pCompLay = make_pso(dev, lib, @"vs_fullscreen", @"fs_w152_vis_layers", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 60; ++k) {
            uint32_t seed = (uint32_t)k;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = larr;
            rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.1, 1.0);
            rp1.renderTargetArrayLength = 4;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pLay];
            [e1 setVertexBytes:&seed length:4 atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4];
            [e1 endEncoding];

            MTLRenderPassDescriptor *rp2 = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:pCompLay];
            [e2 setFragmentTexture:larr atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w152_gpu_%03d", idx++);
            dump_tex_wh_w152(out_dir, tname, rt, S, S);
        }

        // D3: 40 Hardware Occlusion Query tests (Boolean & Counting)
        id<MTLRenderPipelineState> pOcc = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; });
        id<MTLBuffer> visBuf = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 40; ++k) {
            int counting = (k >= 20);
            float zOcc = 0.5f;
            float zTst = (k % 2 == 0) ? 0.3f : 0.7f;
            float s = 0.25f + 0.15f * (float)((k / 2) % 4);
            float qOcc[6 * 8] = {
                -0.5f,-0.5f,zOcc,1, 0.5f,0.5f,0.5f,1,  0.5f,-0.5f,zOcc,1, 0.5f,0.5f,0.5f,1,  0.5f, 0.5f,zOcc,1, 0.5f,0.5f,0.5f,1,
                -0.5f,-0.5f,zOcc,1, 0.5f,0.5f,0.5f,1,  0.5f, 0.5f,zOcc,1, 0.5f,0.5f,0.5f,1, -0.5f, 0.5f,zOcc,1, 0.5f,0.5f,0.5f,1,
            };
            float qTst[6 * 8] = {
                -s,-s,zTst,1, 0.9f,0.2f,0.2f,1,  s,-s,zTst,1, 0.9f,0.2f,0.2f,1,  s, s,zTst,1, 0.9f,0.2f,0.2f,1,
                -s,-s,zTst,1, 0.9f,0.2f,0.2f,1,  s, s,zTst,1, 0.9f,0.2f,0.2f,1, -s, s,zTst,1, 0.9f,0.2f,0.2f,1,
            };
            memset(visBuf.contents, 0, 64);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
            rp.depthAttachment.texture = dtex; rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
            rp.visibilityResultBuffer = visBuf;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pOcc]; [enc setDepthStencilState:dssLess];
            [enc setVertexBytes:qOcc length:sizeof(qOcc) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setVisibilityResultMode:counting ? MTLVisibilityResultModeCounting : MTLVisibilityResultModeBoolean offset:0];
            [enc setVertexBytes:qTst length:sizeof(qTst) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            uint64_t cnt = *(uint64_t *)visBuf.contents;
            uint32_t outv[4] = {counting ? (uint32_t)cnt : (cnt ? 1u : 0u), (uint32_t)k, 0u, 0u};
            snprintf(tname, sizeof(tname), "w152_gpu_%03d", idx++);
            write_raw(out_dir, tname, outv, 16, "u32");
        }

        // D4: 40 Vertex Amplification stereo/multi-viewport rendering tests
        id<MTLRenderPipelineState> pAmp = make_pso(dev, lib, @"vs_w152_amp", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.maxVertexAmplificationCount = 2; });
        for (int k = 0; k < 40; ++k) {
            float shift = 0.05f * (float)(k % 10);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pAmp];
            MTLViewport vps[2] = {
                {0.0, 0.0, 8.0, 16.0, 0.0, 1.0},
                {8.0, 0.0, 8.0, 16.0, 0.0, 1.0},
            };
            MTLVertexAmplificationViewMapping maps[2] = {{0, 0}, {1, 0}};
            [enc setViewports:vps count:2];
            [enc setVertexAmplificationCount:2 viewMappings:maps];
            [enc setVertexBytes:&shift length:4 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w152_gpu_%03d", idx++);
            dump_tex_wh_w152(out_dir, tname, rt, S, S);
        }
    }
}
