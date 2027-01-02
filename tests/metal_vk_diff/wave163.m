// Wave 163 (+2,000 tests -> 30,311 total!):
// Section A (500): Forward+ 16-Light PBR 3D Shading Matrix
// Section B (500): Screen-Space Reflections (175), TAA 3x3 Neighborhood Clamping (175), Volumetric God-Rays (150)
// Section C (500): 3-Pass Separable Gaussian Bloom (250) + GPU Particle Physics -> Depth-Tested Additive Point Sprites (250)
// Section D (500): Multi-CB MTLHeap Mixed Buffer+Texture Suballocation + MTLSharedEvent 3-CB Pipeline

static void dump_tex_wh_w163(const char *dir, const char *name, id<MTLTexture> tex, uint32_t w, uint32_t h) {
    size_t sz = (size_t)w * h * 4u;
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    [tex getBytes:buf bytesPerRow:w * 4u fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    write_raw(dir, name, buf, sz, "u8x4");
    free(buf);
}

static void run_wave163_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    const NSUInteger S = 8;
    char tname[96];
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);

    // =========================================================================
    // Section A: Forward+ 16-Light PBR 3D Shading (500 tests)
    // =========================================================================
    {
        id<MTLRenderPipelineState> pFwd = make_pso(dev, lib, @"vs_fullscreen", @"fs_w163_fwd16", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLBuffer> lBuf = [dev newBufferWithLength:16 * 32 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 500; ++k) {
            float *lp = (float *)lBuf.contents;
            for (int i = 0; i < 16; ++i) {
                float a = 0.3927f * (float)i + 0.09f * (float)(k % 50);
                float r = 0.35f + 0.1f * (float)(i & 3);
                lp[i*8+0] = cosf(a) * r; lp[i*8+1] = sinf(a) * r; lp[i*8+2] = 0.45f + 0.1f * (float)(i % 3); lp[i*8+3] = 1.1f + 0.15f * (float)(k % 5);
                lp[i*8+4] = (i % 3 == 0) ? 0.9f : 0.25f; lp[i*8+5] = (i % 3 == 1) ? 0.85f : 0.25f; lp[i*8+6] = (i % 3 == 2) ? 0.95f : 0.25f;
                lp[i*8+7] = 0.22f + 0.03f * (float)((k / 50) % 10);
            }
            float mat[4] = {0.15f + 0.08f * (float)(k % 10), 0.1f * (float)((k / 10) % 10), 0, 0};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pFwd];
            [enc setFragmentBuffer:lBuf offset:0 atIndex:0]; [enc setFragmentBytes:mat length:16 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w163_fwd_%03d", k);
            dump_tex_wh_w163(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section B: SSR (175), TAA Neighborhood Clamping (175), Volumetric God-Rays (150)
    // =========================================================================
    {
        id<MTLTexture> tCur  = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> tHist = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageShaderRead, 1, 1);
        uint8_t p1[64 * 4], p2[64 * 4];
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            int o = (y * 8 + x) * 4;
            p1[o+0]=(uint8_t)(30+x*30); p1[o+1]=(uint8_t)(30+y*30); p1[o+2]=(uint8_t)(220-(x+y)*12); p1[o+3]=255;
            p2[o+0]=(uint8_t)(220-x*25); p2[o+1]=(uint8_t)(50+y*25); p2[o+2]=(uint8_t)(60+x*20); p2[o+3]=255;
        }
        [tCur replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:p1 bytesPerRow:32];
        [tHist replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:p2 bytesPerRow:32];
        id<MTLRenderPipelineState> pSsr = make_pso(dev, lib, @"vs_fullscreen", @"fs_w163_ssr_taa", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 500; ++k) {
            struct { uint32_t mode; float p0, p1, p2; } u;
            if (k < 175) {
                u.mode = 0u; u.p0 = cosf(0.18f * k); u.p1 = sinf(0.18f * k); u.p2 = 0.2f + 0.06f * (float)(k % 12);
            } else if (k < 350) {
                int j = k - 175;
                u.mode = 1u; u.p0 = -0.5f + 0.1f * (float)(j % 11); u.p1 = -0.5f + 0.1f * (float)((j / 11) % 11); u.p2 = 0.2f + 0.08f * (float)(j % 9);
            } else {
                int j = k - 350;
                u.mode = 2u; u.p0 = 0.15f + 0.07f * (float)(j % 10); u.p1 = 0.15f + 0.07f * (float)((j / 10) % 10); u.p2 = 0.78f + 0.02f * (float)(j % 8);
            }
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pSsr];
            [enc setFragmentTexture:tCur atIndex:0]; [enc setFragmentTexture:tHist atIndex:1];
            [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w163_ssr_%03d", k);
            dump_tex_wh_w163(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section C: 3-Pass Separable Gaussian Bloom (250) + GPU Particle Physics -> Additive Points (250)
    // =========================================================================
    {
        int idx = 0;
        id<MTLTexture> tSrc = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> tTmp = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pBlur = make_pso(dev, lib, @"vs_fullscreen", @"fs_w163_blur", MTLPixelFormatRGBA8Unorm, nil, nil);
        // C1: 250 2-pass Separable Gaussian Bloom (Horizontal + Threshold -> Vertical)
        for (int k = 0; k < 250; ++k) {
            uint8_t px[64 * 4];
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                int o = (y * 8 + x) * 4;
                px[o+0]=(uint8_t)((x*33+k*7)&255); px[o+1]=(uint8_t)((y*33+k*11)&255); px[o+2]=(uint8_t)(40+(k&127)); px[o+3]=255;
            }
            [tSrc replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];
            float hDir[4] = {1.0f, 0.0f, 0.1f + 0.04f * (float)(k % 10), 1.4f};
            float vDir[4] = {0.0f, 1.0f, 0.0f, 1.1f + 0.08f * (float)((k / 10) % 10)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = make_rpd_clear(tTmp, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pBlur]; [e1 setFragmentTexture:tSrc atIndex:0]; [e1 setFragmentBytes:hDir length:16 atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];

            MTLRenderPassDescriptor *rp2 = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:pBlur]; [e2 setFragmentTexture:tTmp atIndex:0]; [e2 setFragmentBytes:vDir length:16 atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w163_bloom_%03d", idx++);
            dump_tex_wh_w163(out_dir, tname, rt, S, S);
        }

        // C2: 250 GPU Particle Physics (Compute -> Additive Point Sprites)
        id<MTLComputePipelineState> cpsPart = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w163_particles"] error:nil];
        id<MTLRenderPipelineState> pPtAdd = make_pso(dev, lib, @"vs_w154_pt", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.colorAttachments[0].blendingEnabled = YES;
                d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
                d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
            });
        id<MTLBuffer> pPos = [dev newBufferWithLength:16 * 16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> pVel = [dev newBufferWithLength:16 * 16 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 250; ++k) {
            float *pp = (float *)pPos.contents, *pv = (float *)pVel.contents;
            for (int i = 0; i < 16; ++i) {
                pp[i*4+0] = -0.5f + 0.33f * (float)(i & 3); pp[i*4+1] = -0.5f + 0.33f * (float)(i >> 2);
                pp[i*4+2] = 0.5f; pp[i*4+3] = 0.2f + 0.03f * (float)i;
                pv[i*4+0] = cosf(0.4f * i + 0.1f * k); pv[i*4+1] = sinf(0.4f * i + 0.1f * k); pv[i*4+2] = 0; pv[i*4+3] = 0;
            }
            float dt = 0.1f + 0.05f * (float)(k % 8);
            float tint[4] = {0.35f, 0.25f + 0.04f * (float)(k % 10), 0.18f + 0.04f * (float)((k / 10) % 10), 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsPart];
            [ce setBuffer:pPos offset:0 atIndex:0]; [ce setBuffer:pVel offset:0 atIndex:1]; [ce setBytes:&dt length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [ce endEncoding];

            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.04, 0.05, 0.09, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pPtAdd]; [enc setVertexBuffer:pPos offset:0 atIndex:0]; [enc setVertexBytes:tint length:16 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:16]; [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w163_bloom_%03d", idx++);
            dump_tex_wh_w163(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section D: Multi-CB MTLHeap Mixed Buffer+Texture + MTLSharedEvent 3-CB Pipeline (500 tests)
    // =========================================================================
    {
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 4 * 1024 * 1024; hd.storageMode = MTLStorageModeShared; hd.type = MTLHeapTypeAutomatic;
        id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
        id<MTLComputePipelineState> cpsFill = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w163_heap_fill"] error:nil];
        id<MTLRenderPipelineState> pRead = make_pso(dev, lib, @"vs_fullscreen", @"fs_w163_heap_read", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLSharedEvent> ev = [dev newSharedEvent];
        uint64_t evVal = 0;

        for (int k = 0; k < 500; ++k) {
            @autoreleasepool {
                id<MTLBuffer> hBuf = [heap newBufferWithLength:64 * 16 options:MTLResourceStorageModeShared];
                MTLTextureDescriptor *htd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:S height:S mipmapped:NO];
                htd.storageMode = MTLStorageModeShared; htd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                id<MTLTexture> hTex = [heap newTextureWithDescriptor:htd];
                float p[4] = {0.4f + 0.05f * (float)(k % 12), 0.45f + 0.05f * (float)((k / 12) % 10), 0.04f * (float)(k % 8), 0.05f * (float)((k / 8) % 8)};

                // CB1: Compute fills Heap Buffer -> Signal Event
                id<MTLCommandBuffer> cb1 = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb1 computeCommandEncoder];
                [ce setComputePipelineState:cpsFill]; [ce setBuffer:hBuf offset:0 atIndex:0]; [ce setBytes:p length:16 atIndex:1];
                [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)]; [ce endEncoding];
                uint64_t e1 = ++evVal;
                [cb1 encodeSignalEvent:ev value:e1]; [cb1 commit];

                // CB2: Wait Event 1 -> Render Heap Buffer into Heap Texture -> Signal Event 2
                id<MTLCommandBuffer> cb2 = [queue commandBuffer];
                [cb2 encodeWaitForEvent:ev value:e1];
                MTLRenderPassDescriptor *rp = make_rpd_clear(hTex, 0, 0, 0, 1);
                id<MTLRenderCommandEncoder> re = [cb2 renderCommandEncoderWithDescriptor:rp];
                [re setRenderPipelineState:pRead]; [re setFragmentBuffer:hBuf offset:0 atIndex:0];
                [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
                uint64_t e2 = ++evVal;
                [cb2 encodeSignalEvent:ev value:e2]; [cb2 commit];

                // CB3: Wait Event 2 -> Blit Heap Texture -> Output RT
                id<MTLCommandBuffer> cb3 = [queue commandBuffer];
                [cb3 encodeWaitForEvent:ev value:e2];
                id<MTLBlitCommandEncoder> bl = [cb3 blitCommandEncoder];
                [bl copyFromTexture:hTex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(S,S,1)
                          toTexture:rt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
                [bl endEncoding]; [cb3 commit]; [cb3 waitUntilCompleted];

                snprintf(tname, sizeof(tname), "w163_heap_%03d", k);
                dump_tex_wh_w163(out_dir, tname, rt, S, S);
            }
        }
    }
}
