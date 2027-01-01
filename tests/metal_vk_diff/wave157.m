// Wave 157 (+2,000 tests -> ~18,311 total):
// Section A (500): AAA Material BRDF Matrix (Clearcoat 150, Anisotropic GGX 125, Charlie Sheen+SSS 125, Thin-Film Iridescence 100)
// Section B (500): 3D Raymarching SDF CSG (200), SDF Soft-AO (150), Volumetric Ray-Box Beer-Lambert + Henyey-Greenstein (150)
// Section C (500): Screen-Space & HDR Post-FX (POM 125, SSAO 125, VSM Chebyshev 125, HDR Tone Mapping ACES/Reinhard/U2/Lottes 125)
// Section D (500): Shader Compiler Stress (dfdx/dfdy/fwidth 150, Nested Loop/Switch/Local Array Indexing 200, discard_fragment+Depth 150)

static void dump_tex_wh_w157(const char *dir, const char *name, id<MTLTexture> tex, uint32_t w, uint32_t h) {
    size_t sz = (size_t)w * h * 4u;
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    [tex getBytes:buf bytesPerRow:w * 4u fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    write_raw(dir, name, buf, sz, "u8x4");
    free(buf);
}

static void run_wave157_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    const NSUInteger S = 8;
    char tname[96];
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);

    // =========================================================================
    // Section A: AAA Material BRDF Matrix (500 tests)
    // =========================================================================
    {
        id<MTLRenderPipelineState> pBrdf = make_pso(dev, lib, @"vs_fullscreen", @"fs_w157_brdf", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 500; ++k) {
            uint32_t mode = (k < 150) ? 0u : ((k < 275) ? 1u : ((k < 400) ? 2u : 3u));
            float ang = 0.21f * (float)(k % 30);
            struct { uint32_t mode; float rough, p1, p2, lx, ly, lz, pad; } u = {
                mode,
                0.15f + 0.08f * (float)(k % 10),
                0.1f + 0.09f * (float)((k / 10) % 9),
                0.12f + 0.08f * (float)((k / 25) % 10),
                cosf(ang), sinf(ang), 0.75f, 0.0f
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pBrdf];
            [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w157_brdf_%03d", k);
            dump_tex_wh_w157(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section B: 3D SDF Raymarching CSG + AO + Volumetric Fog (500 tests)
    // =========================================================================
    {
        id<MTLRenderPipelineState> pSdf = make_pso(dev, lib, @"vs_fullscreen", @"fs_w157_sdf", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 500; ++k) {
            uint32_t mode = (k < 200) ? 0u : ((k < 350) ? 1u : 2u);
            float ang = 0.19f * (float)(k % 32);
            struct { uint32_t mode; float morph, csg, density, lx, ly, lz, g; } u = {
                mode,
                -0.8f + 0.16f * (float)(k % 11),
                (float)((k / 11) % 3),
                0.4f + 0.18f * (float)(k % 12),
                cosf(ang), sinf(ang), 0.8f,
                -0.5f + 0.1f * (float)((k / 12) % 11)
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pSdf];
            [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w157_sdf_%03d", k);
            dump_tex_wh_w157(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section C: POM, SSAO, VSM & HDR Tone Mapping Matrix (500 tests)
    // =========================================================================
    {
        id<MTLRenderPipelineState> pFx = make_pso(dev, lib, @"vs_fullscreen", @"fs_w157_fx", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 500; ++k) {
            uint32_t mode = (uint32_t)(k / 125); // 0=POM, 1=SSAO, 2=VSM, 3=HDR
            int j = k % 125;
            struct { uint32_t mode; float p0, p1, p2; } u;
            u.mode = mode;
            if (mode == 0u) {
                u.p0 = -0.6f + 0.12f * (float)(j % 11); u.p1 = -0.5f + 0.1f * (float)((j / 11) % 11); u.p2 = 0.05f + 0.03f * (float)(j % 5);
            } else if (mode == 1u) {
                u.p0 = 0.25f * (float)(j % 25); u.p1 = 0.05f + 0.04f * (float)((j / 25) % 5); u.p2 = 0.02f + 0.03f * (float)(j % 4);
            } else if (mode == 2u) {
                u.p0 = 0.15f + 0.04f * (float)(j % 15); u.p1 = 0.005f + 0.02f * (float)((j / 15) % 8); u.p2 = 0.05f + 0.08f * (float)(j % 6);
            } else {
                u.p0 = 0.35f + 0.12f * (float)(j % 25); u.p1 = (float)(j & 3); u.p2 = 1.2f + 0.35f * (float)((j / 25) % 5);
            }
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pFx];
            [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w157_fx_%03d", k);
            dump_tex_wh_w157(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section D: Derivatives, Deep Nested Control-Flow/Arrays & discard_fragment+Depth (500 tests)
    // =========================================================================
    {
        MTLTextureDescriptor *dsd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:S height:S mipmapped:NO];
        dsd.storageMode = MTLStorageModePrivate; dsd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> dtex = [dev newTextureWithDescriptor:dsd];
        MTLDepthStencilDescriptor *ddL = [MTLDepthStencilDescriptor new];
        ddL.depthCompareFunction = MTLCompareFunctionLessEqual; ddL.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dssL = [dev newDepthStencilStateWithDescriptor:ddL];

        id<MTLRenderPipelineState> pCtrl = make_pso(dev, lib, @"vs_fullscreen", @"fs_w157_ctrl", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; });
        for (int k = 0; k < 500; ++k) {
            uint32_t mode = (k < 150) ? 0u : ((k < 350) ? 1u : 2u);
            struct { uint32_t mode; uint32_t iter; float p0, p1; } u;
            u.mode = mode; u.iter = (uint32_t)k;
            if (mode == 0u) {
                u.p0 = 2.0f + 0.35f * (float)(k % 15); u.p1 = 2.0f + 0.4f * (float)((k / 15) % 10);
            } else if (mode == 1u) {
                u.p0 = 0.03f * (float)((k - 150) % 30); u.p1 = 0.0f;
            } else {
                int j = k - 350;
                u.p0 = 0.12f + 0.02f * (float)(j % 12); u.p1 = u.p0 + 0.12f + 0.02f * (float)((j / 12) % 10);
            }
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.06, 0.09, 0.15, 1.0);
            rp.depthAttachment.texture = dtex; rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pCtrl];
            [enc setDepthStencilState:dssL];
            [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w157_ctrl_%03d", k);
            dump_tex_wh_w157(out_dir, tname, rt, S, S);
        }
    }
}
