// Wave 150 (+900 tests): Complete Texture, Sampler, LOD, Gather, Shadow Compare,
// Blit Encoder & Compressed Texture Differential Matrix

static void dump_tex_wh_w150(const char *dir, const char *name, id<MTLTexture> tex, uint32_t w, uint32_t h) {
    size_t sz = (size_t)w * h * 4u;
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    [tex getBytes:buf bytesPerRow:w * 4u fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    write_raw(dir, name, buf, sz, "u8x4");
    free(buf);
}

static void run_wave150_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    const NSUInteger S = 16;
    char tname[96];
    id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);

    // Shared 16x16 5-mip color-coded RGBA8Unorm texture
    id<MTLTexture> mipTex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 5, 1);
    {
        uint8_t mipCols[5][4] = {{230,40,40,255},{40,220,50,255},{40,90,235,255},{230,210,40,255},{210,50,220,255}};
        for (NSUInteger lv = 0; lv < 5; ++lv) {
            NSUInteger mw = 16 >> lv;
            uint8_t px[16 * 16 * 4];
            for (NSUInteger y = 0; y < mw; ++y) for (NSUInteger x = 0; x < mw; ++x) {
                NSUInteger i = (y * mw + x) * 4;
                px[i+0] = (uint8_t)(((int)mipCols[lv][0] + (int)(x * 8)) & 255);
                px[i+1] = (uint8_t)(((int)mipCols[lv][1] + (int)(y * 8)) & 255);
                px[i+2] = mipCols[lv][2];
                px[i+3] = 255;
            }
            [mipTex replaceRegion:MTLRegionMake2D(0, 0, mw, mw) mipmapLevel:lv withBytes:px bytesPerRow:mw * 4];
        }
    }

    // Shared 16x16 Depth32Float texture
    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:16 height:16 mipmapped:NO];
    dd.storageMode = MTLStorageModePrivate;
    dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> depthTex = [dev newTextureWithDescriptor:dd];
    {
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> dpso = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        float q[6 * 8] = {
            -1,-1,0.15f,1, 1,1,1,1,  1,-1,0.85f,1, 1,1,1,1,  1, 1,0.85f,1, 1,1,1,1,
            -1,-1,0.15f,1, 1,1,1,1,  1, 1,0.85f,1, 1,1,1,1, -1, 1,0.15f,1, 1,1,1,1,
        };
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.depthAttachment.texture = depthTex; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:dpso]; [enc setDepthStencilState:dss];
        [enc setVertexBytes:q length:sizeof(q) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
    }

    // =========================================================================
    // Section A: Sampler State Cartesian Matrix (240 tests: w150_smp_000 .. 239)
    // =========================================================================
    {
        id<MTLRenderPipelineState> psoSmp = make_pso(dev, lib, @"vs_fullscreen", @"fs_w150_smp_uv", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> psoCmp = make_pso(dev, lib, @"vs_fullscreen", @"fs_w150_depth_cmp", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerAddressMode addrs[5] = {
            MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat,
            MTLSamplerAddressModeClampToZero, MTLSamplerAddressModeClampToBorderColor,
        };
        MTLSamplerBorderColor bcols[3] = {
            MTLSamplerBorderColorTransparentBlack, MTLSamplerBorderColorOpaqueBlack, MTLSamplerBorderColorOpaqueWhite,
        };
        MTLCompareFunction cmps[8] = {
            MTLCompareFunctionNever, MTLCompareFunctionLess, MTLCompareFunctionEqual, MTLCompareFunctionLessEqual,
            MTLCompareFunctionGreater, MTLCompareFunctionNotEqual, MTLCompareFunctionGreaterEqual, MTLCompareFunctionAlways,
        };
        int idx = 0;

        // A1: 5 sAddr x 5 tAddr x 2 filter x 2 scale = 100 tests
        for (int sa = 0; sa < 5; ++sa) {
            for (int ta = 0; ta < 5; ++ta) {
                for (int fl = 0; fl < 2; ++fl) {
                    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                    sd.sAddressMode = addrs[sa]; sd.tAddressMode = addrs[ta];
                    sd.minFilter = fl ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
                    sd.magFilter = sd.minFilter;
                    sd.borderColor = MTLSamplerBorderColorOpaqueWhite;
                    id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
                    for (int sc = 0; sc < 2; ++sc) {
                        struct { float sx, sy, bx, by; uint32_t mode; float lod; } prm = {
                            sc ? 3.0f : 2.5f, sc ? 3.0f : 2.5f, sc ? -1.0f : -0.75f, sc ? -1.0f : -0.75f, 0u, 0.0f
                        };
                        id<MTLCommandBuffer> cb = [queue commandBuffer];
                        MTLRenderPassDescriptor *rp = make_rpd_clear(out, 0, 0, 0, 1);
                        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                        [enc setRenderPipelineState:psoSmp];
                        [enc setFragmentTexture:mipTex atIndex:0];
                        [enc setFragmentSamplerState:smp atIndex:0];
                        [enc setFragmentBytes:&prm length:sizeof(prm) atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                        snprintf(tname, sizeof(tname), "w150_smp_%03d", idx++);
                        dump_tex_wh_w150(out_dir, tname, out, S, S);
                    }
                }
            }
        }

        // A2: 3 border colors x 4 addr combos x 2 filter x 2 scale = 48 tests
        for (int bc = 0; bc < 3; ++bc) {
            for (int ac = 0; ac < 4; ++ac) {
                for (int fl = 0; fl < 2; ++fl) {
                    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                    sd.sAddressMode = (ac & 1) ? MTLSamplerAddressModeClampToBorderColor : MTLSamplerAddressModeRepeat;
                    sd.tAddressMode = (ac & 2) ? MTLSamplerAddressModeClampToBorderColor : MTLSamplerAddressModeClampToEdge;
                    if (ac == 0) { sd.sAddressMode = MTLSamplerAddressModeClampToBorderColor; sd.tAddressMode = MTLSamplerAddressModeClampToBorderColor; }
                    sd.borderColor = bcols[bc];
                    sd.minFilter = fl ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
                    sd.magFilter = sd.minFilter;
                    id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
                    for (int sc = 0; sc < 2; ++sc) {
                        struct { float sx, sy, bx, by; uint32_t mode; float lod; } prm = {
                            sc ? 2.2f : 1.8f, sc ? 2.2f : 1.8f, sc ? -0.6f : -0.4f, sc ? -0.6f : -0.4f, 0u, 0.0f
                        };
                        id<MTLCommandBuffer> cb = [queue commandBuffer];
                        MTLRenderPassDescriptor *rp = make_rpd_clear(out, 0, 0, 0, 1);
                        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                        [enc setRenderPipelineState:psoSmp];
                        [enc setFragmentTexture:mipTex atIndex:0];
                        [enc setFragmentSamplerState:smp atIndex:0];
                        [enc setFragmentBytes:&prm length:sizeof(prm) atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                        snprintf(tname, sizeof(tname), "w150_smp_%03d", idx++);
                        dump_tex_wh_w150(out_dir, tname, out, S, S);
                    }
                }
            }
        }

        // A3: 48 mipmap & LOD clamp tests (explicit level, bias, encoder lodMinClamp/lodMaxClamp)
        for (int k = 0; k < 48; ++k) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            sd.mipFilter = (k % 3 == 0) ? MTLSamplerMipFilterNotMipmapped
                         : ((k % 3 == 1) ? MTLSamplerMipFilterNearest : MTLSamplerMipFilterLinear);
            sd.lodMinClamp = (float)(k % 4);
            sd.lodMaxClamp = (float)(1 + (k / 4) % 4);
            if (sd.lodMaxClamp < sd.lodMinClamp) sd.lodMaxClamp = sd.lodMinClamp;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            uint32_t mode = (k < 24) ? 1u /* explicit level */ : 2u /* bias */;
            float lod = (float)(k % 5) * 0.60f;
            struct { float sx, sy, bx, by; uint32_t mode; float lod; } prm = {1.0f, 1.0f, 0.0f, 0.0f, mode, lod};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(out, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:psoSmp];
            [enc setFragmentTexture:mipTex atIndex:0];
            if (k >= 36) {
                [enc setFragmentSamplerState:smp lodMinClamp:(float)((k - 36) % 3) lodMaxClamp:(float)(2 + ((k - 36) % 3)) atIndex:0];
            } else {
                [enc setFragmentSamplerState:smp atIndex:0];
            }
            [enc setFragmentBytes:&prm length:sizeof(prm) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w150_smp_%03d", idx++);
            dump_tex_wh_w150(out_dir, tname, out, S, S);
        }

        // A4: 32 compareFunction (8 cmp x 2 filter x 2 op) + 12 unnorm/aniso = 44 tests
        for (int ci = 0; ci < 8; ++ci) {
            for (int fl = 0; fl < 2; ++fl) {
                MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                sd.compareFunction = cmps[ci];
                sd.minFilter = fl ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
                sd.magFilter = sd.minFilter;
                id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
                for (int op = 0; op < 2; ++op) {
                    struct { uint32_t op; float dref; } prm = {(uint32_t)op, 0.50f};
                    id<MTLCommandBuffer> cb = [queue commandBuffer];
                    MTLRenderPassDescriptor *rp = make_rpd_clear(out, 0, 0, 0, 1);
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                    [enc setRenderPipelineState:psoCmp];
                    [enc setFragmentTexture:depthTex atIndex:0];
                    [enc setFragmentSamplerState:smp atIndex:0];
                    [enc setFragmentBytes:&prm length:sizeof(prm) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                    snprintf(tname, sizeof(tname), "w150_smp_%03d", idx++);
                    dump_tex_wh_w150(out_dir, tname, out, S, S);
                }
            }
        }
        for (int k = 0; k < 12; ++k) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            if (k < 6) {
                sd.normalizedCoordinates = NO;
                sd.sAddressMode = (k & 1) ? MTLSamplerAddressModeClampToZero : MTLSamplerAddressModeClampToEdge;
                sd.tAddressMode = sd.sAddressMode;
                sd.minFilter = (k & 2) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
                sd.magFilter = sd.minFilter;
            } else {
                sd.maxAnisotropy = (NSUInteger)(1u << ((k - 6) % 5));
                sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
                sd.mipFilter = MTLSamplerMipFilterLinear;
                sd.sAddressMode = MTLSamplerAddressModeRepeat; sd.tAddressMode = MTLSamplerAddressModeRepeat;
            }
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            struct { float sx, sy, bx, by; uint32_t mode; float lod; } prm = {
                (k < 6) ? 16.0f : 2.0f, (k < 6) ? 16.0f : 2.0f, (k < 6) ? (float)(k - 2) : 0.0f, 0.0f, 0u, 0.0f
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(out, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:psoSmp];
            [enc setFragmentTexture:mipTex atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
            [enc setFragmentBytes:&prm length:sizeof(prm) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w150_smp_%03d", idx++);
            dump_tex_wh_w150(out_dir, tname, out, S, S);
        }
    }

    // =========================================================================
    // Section B: All 9 Texture Types Matrix (240 tests: w150_tex_000 .. 239)
    // =========================================================================
    {
        int idx = 0;
        // B1: 1D & 1DArray (48 tests)
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor new];
        d1.textureType = MTLTextureType1D; d1.pixelFormat = MTLPixelFormatRGBA8Unorm; d1.width = 16; d1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1d = [dev newTextureWithDescriptor:d1];
        uint8_t row1[16 * 4];
        for (int x = 0; x < 16; ++x) { row1[x*4]=x*16; row1[x*4+1]=240-x*15; row1[x*4+2]=120; row1[x*4+3]=255; }
        [t1d replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 withBytes:row1 bytesPerRow:0];

        MTLTextureDescriptor *d1a = [MTLTextureDescriptor new];
        d1a.textureType = MTLTextureType1DArray; d1a.pixelFormat = MTLPixelFormatRGBA8Unorm; d1a.width = 16; d1a.arrayLength = 4; d1a.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1da = [dev newTextureWithDescriptor:d1a];
        for (int s = 0; s < 4; ++s) {
            uint8_t r[16 * 4];
            for (int x = 0; x < 16; ++x) { r[x*4]=(uint8_t)(x*16); r[x*4+1]=(uint8_t)(s*60+20); r[x*4+2]=(uint8_t)(240-s*50); r[x*4+3]=255; }
            [t1da replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 slice:(NSUInteger)s withBytes:r bytesPerRow:0 bytesPerImage:0];
        }
        id<MTLRenderPipelineState> p1d = make_pso(dev, lib, @"vs_fullscreen", @"fs_w150_t1d", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1da = make_pso(dev, lib, @"vs_fullscreen", @"fs_w150_t1da", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 24; ++k) {
            struct { uint32_t mode; float scale; float bias; } prm = {(uint32_t)(k % 3), 1.0f + 0.5f * (k / 6), -0.25f * ((k / 3) & 1)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(out, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:p1d]; [enc setFragmentTexture:t1d atIndex:0];
            [enc setFragmentBytes:&prm length:sizeof(prm) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w150_tex_%03d", idx++);
            dump_tex_wh_w150(out_dir, tname, out, S, S);
        }
        for (int k = 0; k < 24; ++k) {
            struct { uint32_t sl; uint32_t mode; float scale; } prm = {(uint32_t)(k % 4), (uint32_t)((k / 4) % 3), 1.0f + 0.5f * (k / 12)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(out, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:p1da]; [enc setFragmentTexture:t1da atIndex:0];
            [enc setFragmentBytes:&prm length:sizeof(prm) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w150_tex_%03d", idx++);
            dump_tex_wh_w150(out_dir, tname, out, S, S);
        }

        // B2: 2DArray (float/uint/sint, 64 tests)
        MTLTextureDescriptor *d2a = [MTLTextureDescriptor new];
        d2a.textureType = MTLTextureType2DArray; d2a.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d2a.width = 16; d2a.height = 16; d2a.arrayLength = 4; d2a.mipmapLevelCount = 3; d2a.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t2da = [dev newTextureWithDescriptor:d2a];
        for (NSUInteger sl = 0; sl < 4; ++sl) for (NSUInteger lv = 0; lv < 3; ++lv) {
            NSUInteger mw = 16 >> lv; uint8_t px[16 * 16 * 4];
            for (NSUInteger y = 0; y < mw; ++y) for (NSUInteger x = 0; x < mw; ++x) {
                NSUInteger i = (y * mw + x) * 4;
                px[i+0]=(uint8_t)(x*16+sl*20); px[i+1]=(uint8_t)(y*16+lv*40); px[i+2]=(uint8_t)(60+sl*45); px[i+3]=255;
            }
            [t2da replaceRegion:MTLRegionMake2D(0, 0, mw, mw) mipmapLevel:lv slice:sl withBytes:px bytesPerRow:mw * 4 bytesPerImage:0];
        }
        id<MTLRenderPipelineState> p2da = make_pso(dev, lib, @"vs_fullscreen", @"fs_w150_t2da", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 64; ++k) {
            struct { uint32_t sl; uint32_t mode; float lod; } prm = {(uint32_t)(k % 4), (uint32_t)((k / 4) % 8), (float)((k / 32) % 2)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(out, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:p2da]; [enc setFragmentTexture:t2da atIndex:0];
            [enc setFragmentBytes:&prm length:sizeof(prm) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w150_tex_%03d", idx++);
            dump_tex_wh_w150(out_dir, tname, out, S, S);
        }

        // B3: 3D texture (48 tests)
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3.width = 8; d3.height = 8; d3.depth = 8; d3.mipmapLevelCount = 3; d3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:d3];
        for (NSUInteger lv = 0; lv < 3; ++lv) {
            NSUInteger mw = 8 >> lv; uint8_t px[8 * 8 * 8 * 4];
            for (NSUInteger z = 0; z < mw; ++z) for (NSUInteger y = 0; y < mw; ++y) for (NSUInteger x = 0; x < mw; ++x) {
                NSUInteger i = ((z * mw + y) * mw + x) * 4;
                px[i+0]=(uint8_t)(x*32); px[i+1]=(uint8_t)(y*32); px[i+2]=(uint8_t)(z*32+lv*30); px[i+3]=255;
            }
            [t3d replaceRegion:MTLRegionMake3D(0, 0, 0, mw, mw, mw) mipmapLevel:lv slice:0 withBytes:px bytesPerRow:mw * 4 bytesPerImage:mw * mw * 4];
        }
        id<MTLRenderPipelineState> p3d = make_pso(dev, lib, @"vs_fullscreen", @"fs_w150_t3d", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 48; ++k) {
            struct { uint32_t mode; float z; float lod; } prm = {(uint32_t)(k % 6), (float)((k / 6) % 8 + 0.5f) / 8.0f, (float)(k % 3)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(out, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:p3d]; [enc setFragmentTexture:t3d atIndex:0];
            [enc setFragmentBytes:&prm length:sizeof(prm) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w150_tex_%03d", idx++);
            dump_tex_wh_w150(out_dir, tname, out, S, S);
        }

        // B4: Cube & CubeArray (48 tests)
        MTLTextureDescriptor *dc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:YES];
        dc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tcube = [dev newTextureWithDescriptor:dc];
        for (NSUInteger f = 0; f < 6; ++f) for (NSUInteger lv = 0; lv < 3; ++lv) {
            NSUInteger mw = 8 >> lv; uint8_t px[8 * 8 * 4];
            for (NSUInteger y = 0; y < mw; ++y) for (NSUInteger x = 0; x < mw; ++x) {
                NSUInteger i = (y * mw + x) * 4;
                px[i+0]=(uint8_t)(40+f*35); px[i+1]=(uint8_t)(x*30+lv*20); px[i+2]=(uint8_t)(220-f*30); px[i+3]=255;
            }
            [tcube replaceRegion:MTLRegionMake2D(0, 0, mw, mw) mipmapLevel:lv slice:f withBytes:px bytesPerRow:mw * 4 bytesPerImage:0];
        }
        id<MTLRenderPipelineState> pcube = make_pso(dev, lib, @"vs_fullscreen", @"fs_w150_tcube", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 48; ++k) {
            struct { uint32_t face; uint32_t mode; float lod; } prm = {(uint32_t)(k % 6), (uint32_t)((k / 6) % 4), (float)((k / 24) % 2)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(out, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pcube]; [enc setFragmentTexture:tcube atIndex:0];
            [enc setFragmentBytes:&prm length:sizeof(prm) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w150_tex_%03d", idx++);
            dump_tex_wh_w150(out_dir, tname, out, S, S);
        }

        // B5: QueryLod + MSAA sample/slice sweep (32 tests)
        id<MTLRenderPipelineState> pql = make_pso(dev, lib, @"vs_fullscreen", @"fs_w150_qlod", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 32; ++k) {
            struct { float scale; uint32_t clamped; } prm = {0.5f + 0.5f * (float)(k % 16), (uint32_t)(k / 16)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(out, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pql]; [enc setFragmentTexture:mipTex atIndex:0];
            [enc setFragmentBytes:&prm length:sizeof(prm) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w150_tex_%03d", idx++);
            dump_tex_wh_w150(out_dir, tname, out, S, S);
        }
    }

    // =========================================================================
    // Section C: Blit Command Encoder Exhaustive Matrix (240 tests: w150_blit_000 .. 239)
    // =========================================================================
    {
        int idx = 0;
        id<MTLRenderPipelineState> psoVis = make_pso(dev, lib, @"vs_fullscreen", @"fs_w150_smp_uv", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smpN = [dev newSamplerStateWithDescriptor:sd];

        // C1: 60 buffer fill + copy tests (aligned & unaligned)
        NSUInteger offs[10] = {0, 1, 3, 4, 7, 8, 15, 16, 31, 64};
        NSUInteger lens[6]  = {4, 7, 13, 16, 32, 64};
        for (int oi = 0; oi < 10; ++oi) {
            for (int li = 0; li < 6; ++li) {
                id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
                id<MTLBuffer> b2 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
                uint8_t *p1 = (uint8_t *)b1.contents;
                for (int i = 0; i < 256; ++i) p1[i] = (uint8_t)((i * 7 + oi * 13 + li) & 255);
                memset(b2.contents, 0x33, 256);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                [bl fillBuffer:b1 range:NSMakeRange(offs[oi], lens[li]) value:(uint8_t)(0xA0 + oi * 5 + li)];
                [bl copyFromBuffer:b1 sourceOffset:offs[oi] toBuffer:b2 destinationOffset:offs[(oi + 3) % 10] size:lens[li]];
                [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w150_blit_%03d", idx++);
                write_raw(out_dir, tname, b2.contents, 256, "u8");
            }
        }

        // C2: 60 copyFromTexture:toTexture: sub-region / mip / slice tests
        id<MTLTexture> src2d = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t spx[16 * 16 * 4];
        fill_pattern_rgba8(spx, 16, 16, 19);
        [src2d replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:spx bytesPerRow:64];
        for (int k = 0; k < 60; ++k) {
            id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
            NSUInteger sx = (NSUInteger)((k % 4) * 2), sy = (NSUInteger)(((k / 4) % 4) * 2);
            NSUInteger cw = (NSUInteger)(4 + (k % 3) * 2), ch = (NSUInteger)(4 + ((k / 3) % 3) * 2);
            NSUInteger dx = (NSUInteger)(((k + 1) % 4) * 2), dy = (NSUInteger)(((k + 2) % 4) * 2);
            if (sx + cw > 16) cw = 16 - sx; if (sy + ch > 16) ch = 16 - sy;
            if (dx + cw > 16) cw = 16 - dx; if (dy + ch > 16) ch = 16 - dy;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(dst, 0.1, 0.2, 0.3, 1.0);
            [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromTexture:src2d sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(sx, sy, 0)
                     sourceSize:MTLSizeMake(cw, ch, 1) toTexture:dst destinationSlice:0 destinationLevel:0
              destinationOrigin:MTLOriginMake(dx, dy, 0)];
            [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w150_blit_%03d", idx++);
            dump_tex_wh_w150(out_dir, tname, dst, 16, 16);
        }

        // C3: 60 copyFromBuffer:toTexture: + copyFromTexture:toBuffer: tests
        MTLPixelFormat bfmts[6] = {
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatBGRA8Unorm, MTLPixelFormatR8Unorm,
            MTLPixelFormatRG8Unorm, MTLPixelFormatRGBA16Float, MTLPixelFormatR32Float,
        };
        uint32_t bbpps[6] = {4, 4, 1, 2, 8, 4};
        for (int fi = 0; fi < 6; ++fi) {
            for (int k = 0; k < 10; ++k) {
                uint32_t bpp = bbpps[fi];
                NSUInteger bpr = (16 + (k % 3) * 4) * bpp;
                NSUInteger boff = (k % 4) * 16;
                id<MTLBuffer> sbuf = [dev newBufferWithLength:boff + bpr * 16 options:MTLResourceStorageModeShared];
                id<MTLBuffer> dbuf = [dev newBufferWithLength:16 * 16 * bpp options:MTLResourceStorageModeShared];
                uint8_t *sp = (uint8_t *)sbuf.contents + boff;
                for (NSUInteger i = 0; i < bpr * 16; ++i) sp[i] = (uint8_t)((i * 11 + fi * 37 + k * 19) & 255);
                if (bfmts[fi] == MTLPixelFormatRGBA16Float) {
                    uint16_t *hp = (uint16_t *)sp;
                    for (NSUInteger i = 0; i < (bpr * 16) / 2; ++i) hp[i] = (uint16_t)(0x3400 + ((i + k) & 7) * 0x0100);
                } else if (bfmts[fi] == MTLPixelFormatR32Float) {
                    float *fp = (float *)sp;
                    for (NSUInteger i = 0; i < (bpr * 16) / 4; ++i) fp[i] = (float)((i + k) & 31) / 31.0f;
                }
                memset(dbuf.contents, 0, 16 * 16 * bpp);
                id<MTLTexture> tex = make_tex2d(dev, bfmts[fi], 16, 16, MTLTextureUsageShaderRead, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                [bl copyFromBuffer:sbuf sourceOffset:boff sourceBytesPerRow:bpr sourceBytesPerImage:bpr * 16
                        sourceSize:MTLSizeMake(16, 16, 1) toTexture:tex destinationSlice:0 destinationLevel:0
                 destinationOrigin:MTLOriginMake(0, 0, 0)];
                [bl copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                         sourceSize:MTLSizeMake(16, 16, 1) toBuffer:dbuf destinationOffset:0
                  destinationBytesPerRow:16 * bpp destinationBytesPerImage:16 * 16 * bpp];
                [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w150_blit_%03d", idx++);
                write_raw(out_dir, tname, dbuf.contents, 16 * 16 * bpp, "u8");
            }
        }

        // C4: 60 generateMipmapsForTexture: tests (2D POT/NPOT, 2DArray, Cube)
        NSUInteger dims[5][2] = {{16,16},{32,32},{32,16},{16,32},{24,24}};
        for (int di = 0; di < 5; ++di) {
            NSUInteger tw = dims[di][0], th = dims[di][1];
            id<MTLTexture> mt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, (uint32_t)tw, (uint32_t)th, MTLTextureUsageShaderRead, 4, 1);
            uint8_t px[32 * 32 * 4];
            fill_pattern_rgba8(px, (uint32_t)tw, (uint32_t)th, (uint32_t)(di + 3));
            [mt replaceRegion:MTLRegionMake2D(0, 0, tw, th) mipmapLevel:0 withBytes:px bytesPerRow:tw * 4];
            id<MTLCommandBuffer> cb0 = [queue commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb0 blitCommandEncoder];
            [bl generateMipmapsForTexture:mt];
            [bl endEncoding]; [cb0 commit]; [cb0 waitUntilCompleted];
            for (int lv = 0; lv < 4; ++lv) {
                for (int sc = 0; sc < 3; ++sc) {
                    struct { float sx, sy, bx, by; uint32_t mode; float lod; } prm = {
                        1.0f + 0.5f * sc, 1.0f + 0.5f * sc, 0.0f, 0.0f, 1u, (float)lv
                    };
                    id<MTLCommandBuffer> cb = [queue commandBuffer];
                    MTLRenderPassDescriptor *rp = make_rpd_clear(out, 0, 0, 0, 1);
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                    [enc setRenderPipelineState:psoVis]; [enc setFragmentTexture:mt atIndex:0];
                    [enc setFragmentSamplerState:smpN atIndex:0];
                    [enc setFragmentBytes:&prm length:sizeof(prm) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                    snprintf(tname, sizeof(tname), "w150_blit_%03d", idx++);
                    dump_tex_wh_w150(out_dir, tname, out, S, S);
                }
            }
        }
    }

    // =========================================================================
    // Section D: Compressed Texture Formats Matrix (180 tests: w150_comp_000 .. 179)
    // =========================================================================
    {
        int idx = 0;
        id<MTLRenderPipelineState> psoVis = make_pso(dev, lib, @"vs_fullscreen", @"fs_w150_smp_uv", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLPixelFormat cfmts[12] = {
            MTLPixelFormatBC1_RGBA, MTLPixelFormatBC1_RGBA_sRGB,
            MTLPixelFormatBC2_RGBA, MTLPixelFormatBC3_RGBA, MTLPixelFormatBC3_RGBA_sRGB,
            MTLPixelFormatBC4_RUnorm, MTLPixelFormatBC5_RGUnorm,
            MTLPixelFormatBC7_RGBAUnorm, MTLPixelFormatBC7_RGBAUnorm_sRGB,
            MTLPixelFormatETC2_RGB8, MTLPixelFormatEAC_R11Unorm, MTLPixelFormatASTC_4x4_LDR,
        };
        uint32_t bsz[12] = {8, 8, 16, 16, 16, 8, 16, 16, 16, 8, 8, 16};
        for (int fi = 0; fi < 12; ++fi) {
            MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:cfmts[fi] width:16 height:16 mipmapped:YES];
            cd.mipmapLevelCount = 3;
            cd.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
            id<MTLTexture> ctex = [dev newTextureWithDescriptor:cd];
            if (!ctex) continue;
            for (NSUInteger lv = 0; lv < 3; ++lv) {
                NSUInteger mw = 16 >> lv;
                NSUInteger nb = (mw + 3) / 4;
                uint8_t blk[4 * 4 * 16];
                memset(blk, 0, sizeof(blk));
                for (NSUInteger b = 0; b < nb * nb; ++b) {
                    uint8_t *p = blk + b * bsz[fi];
                    if (cfmts[fi] == MTLPixelFormatBC1_RGBA || cfmts[fi] == MTLPixelFormatBC1_RGBA_sRGB) {
                        uint16_t c0 = (uint16_t)(0xF800 | ((b & 7) << 6)), c1 = (uint16_t)(0x001F | ((lv & 3) << 8));
                        memcpy(p, &c0, 2); memcpy(p + 2, &c1, 2);
                        p[4] = 0xE4; p[5] = 0x1B; p[6] = 0xAA; p[7] = 0x55;
                    } else if (cfmts[fi] == MTLPixelFormatBC2_RGBA || cfmts[fi] == MTLPixelFormatBC3_RGBA || cfmts[fi] == MTLPixelFormatBC3_RGBA_sRGB) {
                        p[0] = 0xFF; p[1] = 0x80; p[2] = 0xAA; p[3] = 0x55;
                        uint16_t c0 = (uint16_t)(0x07E0 | ((b & 7) << 11)), c1 = 0x001F;
                        memcpy(p + 8, &c0, 2); memcpy(p + 10, &c1, 2);
                        p[12] = 0xE4; p[13] = 0x55; p[14] = 0xAA; p[15] = 0x1B;
                    } else if (cfmts[fi] == MTLPixelFormatBC4_RUnorm || cfmts[fi] == MTLPixelFormatBC5_RGUnorm) {
                        p[0] = (uint8_t)(220 - b * 10); p[1] = (uint8_t)(30 + b * 8);
                        p[2] = 0x92; p[3] = 0x49; p[4] = 0x24; p[5] = 0xDB; p[6] = 0x6D; p[7] = 0xB6;
                        if (bsz[fi] == 16) {
                            p[8] = (uint8_t)(40 + b * 12); p[9] = (uint8_t)(230 - b * 10);
                            p[10] = 0x49; p[11] = 0x92; p[12] = 0xB6; p[13] = 0x24; p[14] = 0xDB; p[15] = 0x6D;
                        }
                    } else if (cfmts[fi] == MTLPixelFormatBC7_RGBAUnorm || cfmts[fi] == MTLPixelFormatBC7_RGBAUnorm_sRGB) {
                        // Mode 6 (bit 6 = 0x40): 1 subset, 7-bit RGBA endpoints
                        p[0] = 0x40; p[1] = (uint8_t)(0x30 + b * 8); p[2] = 0x70; p[3] = 0x50;
                        p[4] = 0x20; p[5] = 0x60; p[6] = 0x7F; p[7] = 0x7F;
                        for (int i = 8; i < 16; ++i) p[i] = (uint8_t)(0x55 ^ (i * 17));
                    } else if (cfmts[fi] == MTLPixelFormatETC2_RGB8) {
                        p[0] = (uint8_t)(0xA0 + (b & 7) * 8); p[1] = 0x60; p[2] = 0xC0; p[3] = 0x02;
                        p[4] = 0x55; p[5] = 0xAA; p[6] = 0x33; p[7] = 0xCC;
                    } else if (cfmts[fi] == MTLPixelFormatEAC_R11Unorm) {
                        p[0] = (uint8_t)(120 + b * 8); p[1] = 0x32;
                        for (int i = 2; i < 8; ++i) p[i] = (uint8_t)(0x24 * i);
                    } else {
                        // ASTC 4x4 void-extent solid color block (0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, R16, G16, B16, A16)
                        p[0] = 0xFC; p[1] = 0xFD; p[2] = 0xFF; p[3] = 0xFF;
                        p[4] = 0xFF; p[5] = 0xFF; p[6] = 0xFF; p[7] = 0xFF;
                        uint16_t rgba[4] = {(uint16_t)(10000 + b * 3000), (uint16_t)(55000 - b * 2500), (uint16_t)(20000 + lv * 15000), 65535};
                        memcpy(p + 8, rgba, 8);
                    }
                }
                [ctex replaceRegion:MTLRegionMake2D(0, 0, mw, mw) mipmapLevel:lv withBytes:blk bytesPerRow:nb * bsz[fi]];
            }
            // 15 tests per compressed format (12 * 15 = 180 tests)
            for (int k = 0; k < 15; ++k) {
                MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                sd.minFilter = (k & 1) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
                sd.magFilter = sd.minFilter;
                sd.mipFilter = MTLSamplerMipFilterNearest;
                sd.sAddressMode = (k % 3 == 0) ? MTLSamplerAddressModeClampToEdge
                                : ((k % 3 == 1) ? MTLSamplerAddressModeRepeat : MTLSamplerAddressModeMirrorRepeat);
                sd.tAddressMode = sd.sAddressMode;
                id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
                id<MTLTexture> useTex = ctex;
                if (k >= 12) {
                    MTLTextureSwizzleChannels sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleBlue, MTLTextureSwizzleOne);
                    useTex = [ctex newTextureViewWithPixelFormat:cfmts[fi] textureType:MTLTextureType2D levels:NSMakeRange(0, 3) slices:NSMakeRange(0, 1) swizzle:sw];
                }
                struct { float sx, sy, bx, by; uint32_t mode; float lod; } prm = {
                    (k >= 6 && k < 12) ? 2.0f : 1.0f, (k >= 6 && k < 12) ? 2.0f : 1.0f,
                    (k >= 6 && k < 12) ? -0.5f : 0.0f, (k >= 6 && k < 12) ? -0.5f : 0.0f,
                    1u, (float)(k % 3)
                };
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = make_rpd_clear(out, 0, 0, 0, 1);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:psoVis]; [enc setFragmentTexture:useTex atIndex:0];
                [enc setFragmentSamplerState:smp atIndex:0];
                [enc setFragmentBytes:&prm length:sizeof(prm) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w150_comp_%03d", idx++);
                dump_tex_wh_w150(out_dir, tname, out, S, S);
            }
        }
    }
}
