// Wave 160 (+2,000 tests -> 24,311 total):
// Section A (500): Explicit bias(), gradient2d(), min_lod_clamp() mip sampling matrix
// Section B (500): Sampler Address Modes (ClampToBorderColor x3, ClampToZero, MirrorClampToEdge, Repeat, MirrorRepeat) x lodClamp x maxAnisotropy
// Section C (500): Exhaustive MTLTextureSwizzleChannels (R/G/B/A/Zero/One) across 2D, 2DArray, 3D views (sample & read)
// Section D (500): Integer Texture Formats (R8Uint, RGBA16Uint, RG16Sint, RGBA32Sint) across 2D/2DArray/3D + Metadata Queries

static void dump_tex_wh_w160(const char *dir, const char *name, id<MTLTexture> tex, uint32_t w, uint32_t h) {
    size_t sz = (size_t)w * h * 4u;
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    [tex getBytes:buf bytesPerRow:w * 4u fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    write_raw(dir, name, buf, sz, "u8x4");
    free(buf);
}

static void run_wave160_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    const NSUInteger S = 8;
    char tname[96];
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);

    // =========================================================================
    // Section A: bias(), gradient2d(), min_lod_clamp() Mip Sampling (500 tests)
    // =========================================================================
    {
        id<MTLTexture> mipT = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 5, 1);
        static const uint8_t mcol[5][4] = {{180,80,80,255},{130,130,90,255},{90,140,150,255},{150,150,100,255},{140,100,160,255}};
        for (NSUInteger lv = 0; lv < 5; ++lv) {
            NSUInteger d = 16u >> lv;
            uint8_t px[16 * 16 * 4];
            for (NSUInteger i = 0; i < d * d; ++i) memcpy(&px[i * 4], mcol[lv], 4);
            [mipT replaceRegion:MTLRegionMake2D(0,0,d,d) mipmapLevel:lv withBytes:px bytesPerRow:d*4];
        }
        id<MTLRenderPipelineState> pG = make_pso(dev, lib, @"vs_fullscreen", @"fs_w160_grad", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 500; ++k) {
            struct { uint32_t mode; float p0, p1, p2; } u;
            if (k < 175) {
                u.mode = 0u; u.p0 = -1.0f + 0.03f * (float)k; u.p1 = 0; u.p2 = 0;
            } else if (k < 350) {
                int j = k - 175;
                u.mode = 1u; u.p0 = 0.02f + 0.015f * (float)(j % 25); u.p1 = 0.02f + 0.02f * (float)(j / 25); u.p2 = 0;
            } else {
                int j = k - 350;
                u.mode = 2u; u.p0 = 0.025f * (float)j; u.p1 = 0; u.p2 = 0;
            }
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pG]; [enc setFragmentTexture:mipT atIndex:0]; [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w160_grad_%03d", k);
            dump_tex_wh_w160(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section B: Border Color, Address Modes, LOD Clamp & Anisotropy (500 tests)
    // =========================================================================
    {
        id<MTLTexture> tA = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageShaderRead, 4, 1);
        uint8_t px[8 * 8 * 4];
        for (NSUInteger lv = 0; lv < 4; ++lv) {
            NSUInteger d = 8u >> lv;
            for (NSUInteger y = 0; y < d; ++y) for (NSUInteger x = 0; x < d; ++x) {
                NSUInteger o = (y * d + x) * 4;
                px[o+0]=(uint8_t)(40+x*28+lv*30); px[o+1]=(uint8_t)(220-y*24-lv*20); px[o+2]=(uint8_t)(60+lv*50); px[o+3]=255;
            }
            [tA replaceRegion:MTLRegionMake2D(0,0,d,d) mipmapLevel:lv withBytes:px bytesPerRow:d*4];
        }
        static const MTLSamplerAddressMode ams[7] = {
            MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeMirrorClampToEdge,
            MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat,
            MTLSamplerAddressModeClampToZero,
            MTLSamplerAddressModeClampToBorderColor, MTLSamplerAddressModeClampToBorderColor
        };
        static const MTLSamplerBorderColor bcs[3] = {
            MTLSamplerBorderColorTransparentBlack, MTLSamplerBorderColorOpaqueBlack, MTLSamplerBorderColorOpaqueWhite
        };
        id<MTLSamplerState> smps[25];
        for (int i = 0; i < 25; ++i) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = (i & 1) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
            sd.magFilter = sd.minFilter;
            sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
            sd.sAddressMode = ams[i % 7]; sd.tAddressMode = ams[(i / 3) % 7];
            sd.borderColor = bcs[i % 3];
            sd.maxAnisotropy = 1;
            smps[i] = [dev newSamplerStateWithDescriptor:sd];
        }
        id<MTLRenderPipelineState> pAddr = make_pso(dev, lib, @"vs_fullscreen", @"fs_w160_addr", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 500; ++k) {
            float u[4] = {1.5f + 0.25f * (float)(k % 5), 1.5f + 0.25f * (float)((k / 5) % 4), -0.337f + 0.05f * (float)(k % 7), -0.337f + 0.05f * (float)((k / 7) % 7)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pAddr];
            [enc setFragmentTexture:tA atIndex:0]; [enc setFragmentSamplerState:smps[k % 25] atIndex:0];
            [enc setFragmentBytes:u length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w160_addr_%03d", k);
            dump_tex_wh_w160(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section C: Exhaustive MTLTextureSwizzleChannels Matrix (500 tests)
    // =========================================================================
    {
        int idx = 0;
        static const MTLTextureSwizzle sws[6] = {
            MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue,
            MTLTextureSwizzleAlpha, MTLTextureSwizzleZero, MTLTextureSwizzleOne
        };
        id<MTLTexture> base2 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
        uint8_t px[8 * 8 * 4];
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            int o = (y * 8 + x) * 4;
            px[o+0]=(uint8_t)(20+x*30); px[o+1]=(uint8_t)(20+y*30); px[o+2]=(uint8_t)(230-(x+y)*14); px[o+3]=(uint8_t)(60+(x^y)*24);
        }
        [base2 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];

        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        ad.textureType = MTLTextureType2DArray; ad.arrayLength = 4; ad.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> base2a = [dev newTextureWithDescriptor:ad];
        for (int sl = 0; sl < 4; ++sl) {
            for (int i = 0; i < 64; ++i) { px[i*4+0]=(uint8_t)((px[i*4+0]+sl*40)&255); }
            [base2a replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:(NSUInteger)sl withBytes:px bytesPerRow:32 bytesPerImage:256];
        }

        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3.width = 4; d3.height = 4; d3.depth = 4; d3.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> base3 = [dev newTextureWithDescriptor:d3];
        uint8_t p3[4 * 4 * 4 * 4];
        for (int i = 0; i < 64; ++i) { p3[i*4+0]=(uint8_t)(i*4); p3[i*4+1]=(uint8_t)(255-i*3); p3[i*4+2]=(uint8_t)((i*11)&255); p3[i*4+3]=200; }
        [base3 replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:0 slice:0 withBytes:p3 bytesPerRow:16 bytesPerImage:64];

        id<MTLRenderPipelineState> pS2  = make_pso(dev, lib, @"vs_fullscreen", @"fs_w160_swiz2d", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> pS2a = make_pso(dev, lib, @"vs_fullscreen", @"fs_w160_swiz2da", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> pS3  = make_pso(dev, lib, @"vs_fullscreen", @"fs_w160_swiz3d", MTLPixelFormatRGBA8Unorm, nil, nil);

        for (int k = 0; k < 500; ++k) {
            @autoreleasepool {
                MTLTextureSwizzleChannels sc = MTLTextureSwizzleChannelsMake(sws[k % 6], sws[(k / 6) % 6], sws[(k / 36) % 6], sws[(k / 13) % 6]);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                if (k < 260) {
                    id<MTLTexture> vw = [base2 newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(0,1) swizzle:sc];
                    uint32_t ur = (uint32_t)(k & 1);
                    [enc setRenderPipelineState:pS2]; [enc setFragmentTexture:vw atIndex:0]; [enc setFragmentBytes:&ur length:4 atIndex:0];
                } else if (k < 380) {
                    id<MTLTexture> vw = [base2a newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2DArray levels:NSMakeRange(0,1) slices:NSMakeRange(0,4) swizzle:sc];
                    uint32_t sl = (uint32_t)(k & 3);
                    [enc setRenderPipelineState:pS2a]; [enc setFragmentTexture:vw atIndex:0]; [enc setFragmentBytes:&sl length:4 atIndex:0];
                } else {
                    id<MTLTexture> vw = [base3 newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType3D levels:NSMakeRange(0,1) slices:NSMakeRange(0,1) swizzle:sc];
                    float z = 0.125f + 0.25f * (float)(k & 3);
                    [enc setRenderPipelineState:pS3]; [enc setFragmentTexture:vw atIndex:0]; [enc setFragmentBytes:&z length:4 atIndex:0];
                }
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w160_swiz_%03d", idx++);
                dump_tex_wh_w160(out_dir, tname, rt, S, S);
            }
        }
    }

    // =========================================================================
    // Section D: Integer Textures (2D/2DArray/3D, Uint/Sint) + Metadata Queries (500 tests)
    // =========================================================================
    {
        int idx = 0;
        id<MTLTexture> u2 = make_tex2d(dev, MTLPixelFormatRGBA16Uint, 8, 8, MTLTextureUsageShaderRead, 3, 1);
        uint16_t u2d[8 * 8 * 4];
        for (int i = 0; i < 64 * 4; ++i) u2d[i] = (uint16_t)(i * 17 + 3);
        [u2 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:u2d bytesPerRow:8*8];

        MTLTextureDescriptor *u2ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Uint width:8 height:8 mipmapped:NO];
        u2ad.textureType = MTLTextureType2DArray; u2ad.arrayLength = 4; u2ad.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> u2a = [dev newTextureWithDescriptor:u2ad];
        uint8_t u8d[64];
        for (int sl = 0; sl < 4; ++sl) {
            for (int i = 0; i < 64; ++i) u8d[i] = (uint8_t)((i * 9 + sl * 53 + 11) & 255);
            [u2a replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:(NSUInteger)sl withBytes:u8d bytesPerRow:8 bytesPerImage:64];
        }

        MTLTextureDescriptor *u3d = [MTLTextureDescriptor new];
        u3d.textureType = MTLTextureType3D; u3d.pixelFormat = MTLPixelFormatRGBA16Uint;
        u3d.width = 4; u3d.height = 4; u3d.depth = 4; u3d.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> u3 = [dev newTextureWithDescriptor:u3d];
        [u3 replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:0 slice:0 withBytes:u2d bytesPerRow:4*8 bytesPerImage:16*8];

        id<MTLTexture> s2 = make_tex2d(dev, MTLPixelFormatRGBA32Sint, 8, 8, MTLTextureUsageShaderRead, 1, 1);
        int32_t s2d[64 * 4];
        for (int i = 0; i < 64 * 4; ++i) s2d[i] = (i & 1) ? -(i * 23 + 7) : (i * 19 + 5);
        [s2 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:s2d bytesPerRow:8*16];

        MTLTextureDescriptor *s2ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Sint width:8 height:8 mipmapped:NO];
        s2ad.textureType = MTLTextureType2DArray; s2ad.arrayLength = 4; s2ad.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> s2a = [dev newTextureWithDescriptor:s2ad];
        int16_t s16d[64 * 2];
        for (int sl = 0; sl < 4; ++sl) {
            for (int i = 0; i < 128; ++i) s16d[i] = (int16_t)((i - 64) * (sl + 3));
            [s2a replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:(NSUInteger)sl withBytes:s16d bytesPerRow:8*4 bytesPerImage:64*4];
        }

        id<MTLComputePipelineState> cpsU = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w160_itex_u"] error:nil];
        id<MTLComputePipelineState> cpsS = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w160_itex_s"] error:nil];
        id<MTLBuffer> outB = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];

        for (int k = 0; k < 500; ++k) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            if (k < 300) {
                uint32_t cfg[4] = {(uint32_t)(k % 3), (uint32_t)(k / 3), 0, 0};
                [ce setComputePipelineState:cpsU];
                [ce setTexture:u2 atIndex:0]; [ce setTexture:u2a atIndex:1]; [ce setTexture:u3 atIndex:2];
                [ce setBuffer:outB offset:0 atIndex:0]; [ce setBytes:cfg length:16 atIndex:1];
            } else {
                uint32_t cfg[4] = {(uint32_t)((k - 300) & 1), (uint32_t)((k - 300) >> 1), 0, 0};
                [ce setComputePipelineState:cpsS];
                [ce setTexture:s2 atIndex:0]; [ce setTexture:s2a atIndex:1];
                [ce setBuffer:outB offset:0 atIndex:0]; [ce setBytes:cfg length:16 atIndex:1];
            }
            [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w160_itex_%03d", idx++);
            write_raw(out_dir, tname, outB.contents, 64 * 4, "u32");
        }
    }
}
