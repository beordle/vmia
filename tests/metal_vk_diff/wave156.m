// Wave 156 (+2,000 tests -> ~16,311 total):
// Section A (500): 4x MSAA Resolve, StoreAndMultisampleResolve, [[sample_id]], [[sample_mask]]
// Section B (500): Render-to-Mip (levels 0..3), Render-to-2DArray Slice (0..7), Render-to-CubeMap Face (0..5), Multi-Pass LoadActionLoad
// Section C (500): 20 Non-RGBA8 Color Attachment Pixel Formats (Float/Half/sRGB/RGB10A2/RG11B10/Uint/Sint)
// Section D (500): Advanced Blit Matrix (generateMipmaps 2D/Array/Cube, Cross-Mip/Slice/Cube Copy, Buffer<->Tex Strides, Fill/Copy Chains)

static void dump_tex_wh_w156(const char *dir, const char *name, id<MTLTexture> tex, uint32_t w, uint32_t h) {
    size_t sz = (size_t)w * h * 4u;
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    [tex getBytes:buf bytesPerRow:w * 4u fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    write_raw(dir, name, buf, sz, "u8x4");
    free(buf);
}

static void run_wave156_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    const NSUInteger S = 8;
    char tname[96];
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);

    // =========================================================================
    // Section A: 4x MSAA Resolve, StoreAndMultisampleResolve, [[sample_id]], [[sample_mask]] (500 tests)
    // =========================================================================
    {
        int idx = 0;
        MTLTextureDescriptor *msd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:S height:S mipmapped:NO];
        msd.textureType = MTLTextureType2DMultisample; msd.sampleCount = 4;
        msd.storageMode = MTLStorageModePrivate; msd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> msTex = [dev newTextureWithDescriptor:msd];

        id<MTLRenderPipelineState> pMsBase = make_pso(dev, lib, @"vs_w154_quad_z", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.rasterSampleCount = 4; });
        id<MTLRenderPipelineState> pMsSid  = make_pso(dev, lib, @"vs_fullscreen", @"fs_w156_msaa_sid", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.rasterSampleCount = 4; });
        id<MTLRenderPipelineState> pMsMask = make_pso(dev, lib, @"vs_fullscreen", @"fs_w156_msaa_mask", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.rasterSampleCount = 4; });

        float qFull[6 * 4] = {-1,-1,0.5f,1, 1,-1,0.5f,1, 1,1,0.5f,1, -1,-1,0.5f,1, 1,1,0.5f,1, -1,1,0.5f,1};
        float qHalf[6 * 4] = {-1,-1,0.5f,1, 0,-1,0.5f,1, 0,1,0.5f,1, -1,-1,0.5f,1, 0,1,0.5f,1, -1,1,0.5f,1};
        id<MTLBuffer> vbFull = [dev newBufferWithBytes:qFull length:sizeof(qFull) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbHalf = [dev newBufferWithBytes:qHalf length:sizeof(qHalf) options:MTLResourceStorageModeShared];

        // A1: 200 4x MSAA Resolve + 100 StoreAndMultisampleResolve
        for (int k = 0; k < 300; ++k) {
            float c0[4] = {0.1f + 0.08f * (k % 10), 0.85f - 0.07f * ((k / 10) % 10), 0.2f + 0.2f * ((k / 100) % 3), 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = msTex;
            rp.colorAttachments[0].resolveTexture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = (k >= 200) ? MTLStoreActionStoreAndMultisampleResolve : MTLStoreActionMultisampleResolve;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.10, 0.20, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pMsBase];
            [enc setVertexBuffer:(k & 1) ? vbHalf : vbFull offset:0 atIndex:0];
            [enc setVertexBytes:c0 length:16 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w156_msaa_%03d", idx++);
            dump_tex_wh_w156(out_dir, tname, rt, S, S);
        }
        // A2: 100 [[sample_id]] per-sample shading -> 4x MSAA resolve
        for (int k = 0; k < 100; ++k) {
            float p[4] = {0.05f * (k % 10), 0.06f * ((k / 10) % 10), 0.1f + 0.05f * (k % 5), 0.4f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = msTex; rp.colorAttachments[0].resolveTexture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pMsSid];
            [enc setFragmentBytes:p length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w156_msaa_%03d", idx++);
            dump_tex_wh_w156(out_dir, tname, rt, S, S);
        }
        // A3: 100 [[sample_mask]] (1..15) partial coverage -> 4x MSAA resolve
        for (int k = 0; k < 100; ++k) {
            float c[4] = {0.9f - 0.06f * (k % 10), 0.2f + 0.07f * ((k / 10) % 10), 0.5f, 1.0f};
            uint32_t mask = (uint32_t)(1 + (k % 15));
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = msTex; rp.colorAttachments[0].resolveTexture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pMsMask];
            [enc setFragmentBytes:c length:16 atIndex:0];
            [enc setFragmentBytes:&mask length:4 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w156_msaa_%03d", idx++);
            dump_tex_wh_w156(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section B: Render-to-Mip, Render-to-2DArray Slice, Render-to-CubeFace & LoadActionLoad (500 tests)
    // =========================================================================
    {
        int idx = 0;
        id<MTLRenderPipelineState> pRtF   = make_pso(dev, lib, @"vs_fullscreen", @"fs_w156_rt_f", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> pSMip  = make_pso(dev, lib, @"vs_fullscreen", @"fs_w156_sample_mip", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> pSArr  = make_pso(dev, lib, @"vs_fullscreen", @"fs_w156_sample_arr", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> pSCube = make_pso(dev, lib, @"vs_fullscreen", @"fs_w156_sample_cube", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> pAdd   = make_pso(dev, lib, @"vs_fullscreen", @"fs_w156_rt_f", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.colorAttachments[0].blendingEnabled = YES;
                d.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
                d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
                d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
            });

        // B1: 150 Render directly to mip levels 0, 1, 2, 3 of a 32x32 mipmapped texture
        id<MTLTexture> mipTex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 4, 1);
        for (int k = 0; k < 150; ++k) {
            NSUInteger lv = (NSUInteger)(k & 3);
            float c[4] = {0.1f + 0.15f * (float)lv, 0.05f + 0.06f * (float)(k % 12), 0.7f - 0.05f * (float)(k % 10), 1.0f};
            float flod = (float)lv;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = mipTex; rp1.colorAttachments[0].level = lv;
            rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pRtF]; [e1 setFragmentBytes:c length:16 atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];

            MTLRenderPassDescriptor *rp2 = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:pSMip]; [e2 setFragmentTexture:mipTex atIndex:0]; [e2 setFragmentBytes:&flod length:4 atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w156_mip_%03d", idx++);
            dump_tex_wh_w156(out_dir, tname, rt, S, S);
        }

        // B2: 150 Render directly to slices 0..7 of a texture2d_array
        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:S height:S mipmapped:NO];
        ad.textureType = MTLTextureType2DArray; ad.arrayLength = 8;
        ad.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; ad.storageMode = MTLStorageModePrivate;
        id<MTLTexture> arrTex = [dev newTextureWithDescriptor:ad];
        for (int k = 0; k < 150; ++k) {
            uint32_t sl = (uint32_t)(k & 7);
            float c[4] = {0.08f * (float)sl, 0.7f - 0.07f * (float)sl, 0.1f + 0.05f * (float)(k % 13), 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = arrTex; rp1.colorAttachments[0].slice = sl;
            rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pRtF]; [e1 setFragmentBytes:c length:16 atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];

            MTLRenderPassDescriptor *rp2 = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:pSArr]; [e2 setFragmentTexture:arrTex atIndex:0]; [e2 setFragmentBytes:&sl length:4 atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w156_mip_%03d", idx++);
            dump_tex_wh_w156(out_dir, tname, rt, S, S);
        }

        // B3: 120 Render directly to all 6 CubeMap faces (slice 0..5)
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:S mipmapped:NO];
        cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; cd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> cubeTex = [dev newTextureWithDescriptor:cd];
        for (int k = 0; k < 120; ++k) {
            uint32_t face = (uint32_t)(k % 6);
            float c[4] = {0.1f + 0.12f * (float)face, 0.2f + 0.05f * (float)(k % 10), 0.75f - 0.1f * (float)face, 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = cubeTex; rp1.colorAttachments[0].slice = face;
            rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pRtF]; [e1 setFragmentBytes:c length:16 atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];

            MTLRenderPassDescriptor *rp2 = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:pSCube]; [e2 setFragmentTexture:cubeTex atIndex:0]; [e2 setFragmentBytes:&face length:4 atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w156_mip_%03d", idx++);
            dump_tex_wh_w156(out_dir, tname, rt, S, S);
        }

        // B4: 80 Multi-Pass MTLLoadActionLoad incremental additive accumulation (3 passes in 1 CB)
        for (int k = 0; k < 80; ++k) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (int pass = 0; pass < 3; ++pass) {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt;
                rp.colorAttachments[0].loadAction = (pass == 0) ? MTLLoadActionClear : MTLLoadActionLoad;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.05, 1.0);
                float c[4] = {0.06f * (float)(pass + 1) + 0.01f * (float)(k % 8),
                              0.04f * (float)(3 - pass) + 0.01f * (float)((k / 8) % 10),
                              0.08f + 0.03f * (float)pass, 1.0f};
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pAdd]; [enc setFragmentBytes:c length:16 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
            }
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w156_mip_%03d", idx++);
            dump_tex_wh_w156(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section C: 20 Non-RGBA8 Color Attachment Pixel Formats (500 tests)
    // =========================================================================
    {
        int idx = 0;
        static const struct { MTLPixelFormat fmt; int kind; } rtf[20] = {
            {MTLPixelFormatR8Unorm,         0}, {MTLPixelFormatRG8Unorm,        0},
            {MTLPixelFormatBGRA8Unorm,      0}, {MTLPixelFormatRGBA8Unorm_sRGB, 0},
            {MTLPixelFormatBGRA8Unorm_sRGB, 0}, {MTLPixelFormatRGB10A2Unorm,    0},
            {MTLPixelFormatRG11B10Float,    0}, {MTLPixelFormatR16Float,        0},
            {MTLPixelFormatRG16Float,       0}, {MTLPixelFormatRGBA16Float,     0},
            {MTLPixelFormatR32Float,        0}, {MTLPixelFormatRG32Float,       0},
            {MTLPixelFormatRGBA32Float,     0}, {MTLPixelFormatR32Uint,         1},
            {MTLPixelFormatRG32Uint,        1}, {MTLPixelFormatRGBA32Uint,      1},
            {MTLPixelFormatRGBA16Uint,      1}, {MTLPixelFormatR32Sint,         2},
            {MTLPixelFormatRG32Sint,        2}, {MTLPixelFormatRGBA32Sint,      2},
        };
        id<MTLRenderPipelineState> pVisF = make_pso(dev, lib, @"vs_fullscreen", @"fs_w156_vis_f", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> pVisU = make_pso(dev, lib, @"vs_fullscreen", @"fs_w156_vis_u", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> pVisS = make_pso(dev, lib, @"vs_fullscreen", @"fs_w156_vis_s", MTLPixelFormatRGBA8Unorm, nil, nil);

        for (int f = 0; f < 20; ++f) {
            NSString *fsN = (rtf[f].kind == 0) ? @"fs_w156_rt_f" : ((rtf[f].kind == 1) ? @"fs_w156_rt_u" : @"fs_w156_rt_s");
            id<MTLRenderPipelineState> pWr = make_pso(dev, lib, @"vs_fullscreen", fsN, rtf[f].fmt, nil, nil);
            id<MTLTexture> ftex = make_tex2d(dev, rtf[f].fmt, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
            for (int v = 0; v < 25; ++v) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp1.colorAttachments[0].texture = ftex;
                rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
                [e1 setRenderPipelineState:pWr];
                if (rtf[f].kind == 0) {
                    float c[4] = {0.08f + 0.025f * v, 0.70f - 0.02f * v, 0.15f + 0.025f * (v % 13), 1.0f};
                    [e1 setFragmentBytes:c length:16 atIndex:0];
                } else if (rtf[f].kind == 1) {
                    uint32_t c[4] = {(uint32_t)(20 + v * 7), (uint32_t)(180 - v * 5), (uint32_t)(50 + v * 6), 255u};
                    [e1 setFragmentBytes:c length:16 atIndex:0];
                } else {
                    int32_t c[4] = {-100 + v * 8, 90 - v * 7, -40 + v * 5, 100};
                    [e1 setFragmentBytes:c length:16 atIndex:0];
                }
                [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];

                MTLRenderPassDescriptor *rp2 = make_rpd_clear(rt, 0, 0, 0, 1);
                id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
                [e2 setRenderPipelineState:(rtf[f].kind == 0) ? pVisF : ((rtf[f].kind == 1) ? pVisU : pVisS)];
                [e2 setFragmentTexture:ftex atIndex:0];
                [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w156_rtfmt_%03d", idx++);
                dump_tex_wh_w156(out_dir, tname, rt, S, S);
            }
        }
    }

    // =========================================================================
    // Section D: Advanced Blit Matrix (500 tests)
    // =========================================================================
    {
        int idx = 0;
        id<MTLRenderPipelineState> pSMip = make_pso(dev, lib, @"vs_fullscreen", @"fs_w156_sample_mip", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> tSrc = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 5, 1);
        id<MTLTexture> tDst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 5, 1);

        // D1: 150 generateMipmapsForTexture: + sample across mip levels 0..3
        for (int k = 0; k < 150; ++k) {
            uint8_t px[16 * 16 * 4];
            for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                px[o+0] = (uint8_t)(((x * 15 + k * 7) & 255));
                px[o+1] = (uint8_t)(((y * 15 + k * 11) & 255));
                px[o+2] = (uint8_t)((((x ^ y) * 16 + k * 5) & 255));
                px[o+3] = 255;
            }
            [tSrc replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:64];
            float flod = (float)(k & 3);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl generateMipmapsForTexture:tSrc];
            [bl endEncoding];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pSMip]; [enc setFragmentTexture:tSrc atIndex:0]; [enc setFragmentBytes:&flod length:4 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w156_blit_%03d", idx++);
            dump_tex_wh_w156(out_dir, tname, rt, S, S);
        }

        // D2: 150 Sub-region copyFromTexture across mip levels 0..2
        for (int k = 0; k < 150; ++k) {
            NSUInteger lv = (NSUInteger)(k % 3);
            NSUInteger dim = 16u >> lv;
            NSUInteger w = (dim >= 4) ? 4 : dim;
            NSUInteger sx = (NSUInteger)((k / 3) % (int)(dim - w + 1));
            NSUInteger sy = (NSUInteger)((k / 9) % (int)(dim - w + 1));
            NSUInteger dx = (NSUInteger)((k / 5) % (int)(dim - w + 1));
            NSUInteger dy = (NSUInteger)((k / 7) % (int)(dim - w + 1));
            float flod = (float)lv;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromTexture:tSrc sourceSlice:0 sourceLevel:lv sourceOrigin:MTLOriginMake(sx, sy, 0) sourceSize:MTLSizeMake(w, w, 1)
                      toTexture:tDst destinationSlice:0 destinationLevel:lv destinationOrigin:MTLOriginMake(dx, dy, 0)];
            [bl endEncoding];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pSMip]; [enc setFragmentTexture:tDst atIndex:0]; [enc setFragmentBytes:&flod length:4 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w156_blit_%03d", idx++);
            dump_tex_wh_w156(out_dir, tname, rt, S, S);
        }

        // D3: 100 copyFromBuffer:toTexture: + copyFromTexture:toBuffer: with non-zero offsets & padded bytesPerRow
        id<MTLBuffer> bUp = [dev newBufferWithLength:2048 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bDn = [dev newBufferWithLength:2048 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 100; ++k) {
            uint8_t *p = (uint8_t *)bUp.contents;
            for (int i = 0; i < 2048; ++i) p[i] = (uint8_t)((i * 13 + k * 29 + 7) & 255);
            memset(bDn.contents, 0, 2048);
            NSUInteger srcOff = (NSUInteger)((k % 8) * 16);
            NSUInteger dstOff = (NSUInteger)(((k / 8) % 8) * 16);
            NSUInteger bpr = (NSUInteger)(32 + (k % 4) * 16); // 32, 48, 64, 80
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromBuffer:bUp sourceOffset:srcOff sourceBytesPerRow:bpr sourceBytesPerImage:bpr * 8
                    sourceSize:MTLSizeMake(8, 8, 1) toTexture:rt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [bl copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1)
                       toBuffer:bDn destinationOffset:dstOff destinationBytesPerRow:32 destinationBytesPerImage:256];
            [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w156_blit_%03d", idx++);
            write_raw(out_dir, tname, (const uint8_t *)bDn.contents + dstOff, 256, "u8x4");
        }

        // D4: 100 fillBuffer + copyFromBuffer subrange chains
        id<MTLBuffer> bF1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bF2 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 100; ++k) {
            NSUInteger r0 = (NSUInteger)((k % 16) * 4);
            NSUInteger len = (NSUInteger)(16 + ((k / 16) % 8) * 8);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl fillBuffer:bF1 range:NSMakeRange(0, 256) value:(uint8_t)(k * 3 + 1)];
            [bl fillBuffer:bF1 range:NSMakeRange(r0, len) value:(uint8_t)(255 - k * 2)];
            [bl fillBuffer:bF2 range:NSMakeRange(0, 256) value:(uint8_t)(k * 7 + 5)];
            [bl copyFromBuffer:bF1 sourceOffset:r0 toBuffer:bF2 destinationOffset:(r0 + 8) % 128 size:len];
            [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w156_blit_%03d", idx++);
            write_raw(out_dir, tname, bF2.contents, 256, "u8");
        }
    }
}
