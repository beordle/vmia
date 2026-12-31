// Wave 140 (P5 #18): Per-encoder Sampler LOD Clamp (FS/VS/CS), MRT Independent Blend/WriteMask,
// Blit 2D-Array Mipmaps, Unaligned FillBuffer, Swizzle TextureView, Reverse-Z Shadow compare_func::greater (+8 tests)
// 1. setFragmentSamplerState:lodMinClamp:lodMaxClamp:atIndex: across [0,0], [1,1], [2,2] -> bit-exact u8x4
// 2. setVertexSamplerState:lodMinClamp:lodMaxClamp:atIndex: across [0,0] and [2,2] -> bit-exact u8x4
// 3. Compute setSamplerState:lodMinClamp:lodMaxClamp:atIndex: across [0,0], [1,1], [2,2] -> bit-exact u32
// 4. 3-target MRT with independent blend ops (Add/Max/Subtract) + writeMasks -> u8x4
// 5. Blit generateMipmapsForTexture: on 3-slice MTLTextureType2DArray -> u8x4
// 6. Blit fillBuffer:range:value: with aligned + unaligned offsets/lengths -> bit-exact u32
// 7. newTextureViewWithPixelFormat:textureType:levels:slices:swizzle: (B,0,R,1 + mip subset) -> bit-exact u8x4
// 8. Reverse-Z shadow map (clearDepth=0.0, Greater, constexpr sampler compare_func::greater + opaque_black) -> u8x4

static int w140_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static id<MTLTexture> w140_make_color_mips(id<MTLDevice> dev) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:32 height:32 mipmapped:YES];
    td.mipmapLevelCount = 4;
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    const uint8_t cols[4][4] = {
        {240,  40,  40, 255}, // mip 0: red
        { 40, 220,  60, 255}, // mip 1: green
        { 50,  90, 240, 255}, // mip 2: blue
        {240, 210,  40, 255}, // mip 3: yellow
    };
    uint8_t buf[32 * 32 * 4];
    for (uint32_t m = 0; m < 4; ++m) {
        uint32_t sz = 32u >> m;
        for (uint32_t i = 0; i < sz * sz; ++i) {
            memcpy(&buf[i * 4], cols[m], 4);
        }
        [tex replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:m withBytes:buf bytesPerRow:sz * 4];
    }
    return tex;
}

static id<MTLSamplerState> w140_make_mip_sampler(id<MTLDevice> dev) {
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    sd.mipFilter = MTLSamplerMipFilterNearest;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    return [dev newSamplerStateWithDescriptor:sd];
}

static void run_wave140_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: Fragment setFragmentSamplerState:lodMinClamp:lodMaxClamp:atIndex: ----
    if (w140_match(filter, "w140_01_frag_sampler_lod_clamp_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w140_sample_mip"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        id<MTLTexture> tex = w140_make_color_mips(dev);
        id<MTLSamplerState> smp = w140_make_mip_sampler(dev);
        id<MTLTexture> rt = w128_make_rt(dev);

        W128Vert qs[3][4] = {
            {{{-1.0f, -1.0f, 0}, {0,1,0}}, {{-0.375f, -1.0f, 0}, {1,1,0}}, {{-1.0f, 1.0f, 0}, {0,0,0}}, {{-0.375f, 1.0f, 0}, {1,0,0}}},
            {{{-0.25f, -1.0f, 0}, {0,1,0}}, {{ 0.25f, -1.0f, 0}, {1,1,0}}, {{-0.25f, 1.0f, 0}, {0,0,0}}, {{ 0.25f, 1.0f, 0}, {1,0,0}}},
            {{{ 0.375f, -1.0f, 0}, {0,1,0}}, {{ 1.0f, -1.0f, 0}, {1,1,0}}, {{ 0.375f, 1.0f, 0}, {0,0,0}}, {{ 1.0f, 1.0f, 0}, {1,0,0}}},
        };
        id<MTLBuffer> vbs[3] = {
            [dev newBufferWithBytes:qs[0] length:sizeof(qs[0]) options:MTLResourceStorageModeShared],
            [dev newBufferWithBytes:qs[1] length:sizeof(qs[1]) options:MTLResourceStorageModeShared],
            [dev newBufferWithBytes:qs[2] length:sizeof(qs[2]) options:MTLResourceStorageModeShared],
        };
        float lods[3] = {0.0f, 1.0f, 2.0f};

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.1, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:tex atIndex:0];
        for (int i = 0; i < 3; ++i) {
            [enc setFragmentSamplerState:smp lodMinClamp:lods[i] lodMaxClamp:lods[i] atIndex:0];
            [enc setVertexBuffer:vbs[i] offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        }
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w140_01_frag_sampler_lod_clamp_3d", 4);
    }

    // ---- Test 2: Vertex setVertexSamplerState:lodMinClamp:lodMaxClamp:atIndex: ----
    if (w140_match(filter, "w140_02_vtx_sampler_lod_clamp_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w140_sample_mip"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        id<MTLTexture> tex = w140_make_color_mips(dev);
        id<MTLSamplerState> smp = w140_make_mip_sampler(dev);
        id<MTLTexture> rt = w128_make_rt(dev);

        W128Vert qL[4] = {{{-0.875f,-0.75f,0},{0.5f,0.5f,0}}, {{-0.125f,-0.75f,0},{0.5f,0.5f,0}}, {{-0.875f,0.75f,0},{0.5f,0.5f,0}}, {{-0.125f,0.75f,0},{0.5f,0.5f,0}}};
        W128Vert qR[4] = {{{ 0.125f,-0.75f,0},{0.5f,0.5f,0}}, {{ 0.875f,-0.75f,0},{0.5f,0.5f,0}}, {{ 0.125f,0.75f,0},{0.5f,0.5f,0}}, {{ 0.875f,0.75f,0},{0.5f,0.5f,0}}};
        id<MTLBuffer> vbL = [dev newBufferWithBytes:qL length:sizeof(qL) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbR = [dev newBufferWithBytes:qR length:sizeof(qR) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.1, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexTexture:tex atIndex:0];
        [enc setVertexSamplerState:smp lodMinClamp:0.0f lodMaxClamp:0.0f atIndex:0];
        [enc setVertexBuffer:vbL offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc setVertexSamplerState:smp lodMinClamp:2.0f lodMaxClamp:2.0f atIndex:0];
        [enc setVertexBuffer:vbR offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w140_02_vtx_sampler_lod_clamp_3d", 4);
    }

    // ---- Test 3: Compute setSamplerState:lodMinClamp:lodMaxClamp:atIndex: ----
    if (w140_match(filter, "w140_03_comp_sampler_lod_clamp_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w140_sample_mip"] error:&err];
        id<MTLTexture> tex = w140_make_color_mips(dev);
        id<MTLSamplerState> smp = w140_make_mip_sampler(dev);
        id<MTLBuffer> bOut = [dev newBufferWithLength:3 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 3 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setTexture:tex atIndex:0];
        for (uint32_t i = 0; i < 3; ++i) {
            [enc setSamplerState:smp lodMinClamp:(float)i lodMaxClamp:(float)i atIndex:0];
            [enc setBuffer:bOut offset:i * sizeof(uint32_t) atIndex:0];
            [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        }
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w140_03_comp_sampler_lod_clamp_exact", bOut, 3);
    }

    // ---- Test 4: 3-target MRT with independent blend ops & write masks ----
    if (w140_match(filter, "w140_04_mrt_independent_blend_writemask_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = [lib newFunctionWithName:@"fs_w140_mrt3"];
        rpd1.vertexDescriptor = w128_vdesc();
        for (int i = 0; i < 3; ++i) {
            rpd1.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA8Unorm;
            rpd1.colorAttachments[i].blendingEnabled = YES;
            rpd1.colorAttachments[i].sourceRGBBlendFactor = MTLBlendFactorOne;
            rpd1.colorAttachments[i].destinationRGBBlendFactor = MTLBlendFactorOne;
            rpd1.colorAttachments[i].sourceAlphaBlendFactor = MTLBlendFactorOne;
            rpd1.colorAttachments[i].destinationAlphaBlendFactor = MTLBlendFactorZero;
        }
        rpd1.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        rpd1.colorAttachments[0].writeMask = MTLColorWriteMaskAll;
        rpd1.colorAttachments[1].rgbBlendOperation = MTLBlendOperationMax;
        rpd1.colorAttachments[1].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskGreen;
        rpd1.colorAttachments[2].rgbBlendOperation = MTLBlendOperationSubtract;
        rpd1.colorAttachments[2].writeMask = MTLColorWriteMaskBlue | MTLColorWriteMaskAlpha;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w140_mrt3_combine"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        id<MTLTexture> t0 = w128_make_rt(dev), t1 = w128_make_rt(dev), t2 = w128_make_rt(dev), outRt = w128_make_rt(dev);
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vb = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> ts[3] = {t0, t1, t2};
        for (int i = 0; i < 3; ++i) {
            rp1.colorAttachments[i].texture = ts[i];
            rp1.colorAttachments[i].loadAction = MTLLoadActionClear;
            rp1.colorAttachments[i].clearColor = MTLClearColorMake(0.25, 0.35, 0.45, 1.0);
            rp1.colorAttachments[i].storeAction = MTLStoreActionStore;
        }
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso1];
        [e1 setVertexBuffer:vb offset:0 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = outRt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2];
        [e2 setVertexBuffer:vb offset:0 atIndex:0];
        [e2 setFragmentTexture:t0 atIndex:0];
        [e2 setFragmentTexture:t1 atIndex:1];
        [e2 setFragmentTexture:t2 atIndex:2];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(outRt, out_dir, "w140_04_mrt_independent_blend_writemask_3d", 4);
    }

    // ---- Test 5: Blit generateMipmapsForTexture on 3-slice 2DArray ----
    if (w140_match(filter, "w140_05_blit_gen_mipmaps_2d_array_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w140_2da_mip"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        td.textureType = MTLTextureType2DArray;
        td.arrayLength = 3;
        td.mipmapLevelCount = 4;
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[32 * 32 * 4];
        for (uint32_t s = 0; s < 3; ++s) {
            for (int y = 0; y < 32; ++y) {
                for (int x = 0; x < 32; ++x) {
                    uint8_t *p = &px[(y * 32 + x) * 4];
                    uint8_t v = ((x + y) & 1) ? 240 : 40;
                    p[0] = (s == 0) ? v : 30;
                    p[1] = (s == 1) ? v : 30;
                    p[2] = (s == 2) ? v : 30;
                    p[3] = 255;
                }
            }
            [ta replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 slice:s withBytes:px bytesPerRow:32 * 4 bytesPerImage:sizeof(px)];
        }
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vb = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be generateMipmapsForTexture:ta];
        [be endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setFragmentTexture:ta atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w140_05_blit_gen_mipmaps_2d_array_3d", 4);
    }

    // ---- Test 6: Blit fillBuffer:range:value: with aligned + unaligned offsets/lengths ----
    if (w140_match(filter, "w140_06_blit_fill_buffer_unaligned_exact")) {
        id<MTLBuffer> b = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        memset(b.contents, 0x11, 32);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b range:NSMakeRange(0, 8) value:0x22];
        [be fillBuffer:b range:NSMakeRange(3, 11) value:0x5A];
        [be fillBuffer:b range:NSMakeRange(17, 7) value:0xC3];
        [be fillBuffer:b range:NSMakeRange(24, 8) value:0x77];
        [be endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w140_06_blit_fill_buffer_unaligned_exact", b, 8);
    }

    // ---- Test 7: TextureView with swizzle (Blue, Zero, Red, One) + mip subset ----
    if (w140_match(filter, "w140_07_texture_swizzle_view_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w140_sample_mip"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        id<MTLTexture> base = w140_make_color_mips(dev);
        MTLTextureSwizzleChannels sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleZero,
                                                                     MTLTextureSwizzleRed, MTLTextureSwizzleOne);
        id<MTLTexture> view = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                      textureType:MTLTextureType2D
                                                           levels:NSMakeRange(2, 2)
                                                           slices:NSMakeRange(0, 1)
                                                          swizzle:sw];
        id<MTLSamplerState> smp = w140_make_mip_sampler(dev);
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vb = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setFragmentTexture:view atIndex:0];
        [enc setFragmentSamplerState:smp lodMinClamp:0.0f lodMaxClamp:0.0f atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w140_07_texture_swizzle_view_3d", 4);
    }

    // ---- Test 8: Reverse-Z shadow map (clearDepth=0.0, Greater, compare_func::greater + opaque_black) ----
    if (w140_match(filter, "w140_08_reverse_z_shadow_compare_greater_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = nil;
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w140_revz_shadow_greater"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionGreater;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:16 height:16 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> rt = w128_make_rt(dev);

        // Reverse-Z occluder at z=0.75 (nearer than receiver z=0.50 in Reverse-Z!)
        W128Vert occ[4] = {{{-0.5f,-0.5f,0.75f},{0,0,0}}, {{0.5f,-0.5f,0.75f},{0,0,0}}, {{-0.5f,0.5f,0.75f},{0,0,0}}, {{0.5f,0.5f,0.75f},{0,0,0}}};
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vbOcc = [dev newBufferWithBytes:occ length:sizeof(occ) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.depthAttachment.texture = dt;
        rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.clearDepth = 0.0;
        rp1.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [enc1 setRenderPipelineState:pso1];
        [enc1 setDepthStencilState:dss];
        [enc1 setVertexBuffer:vbOcc offset:0 atIndex:0];
        [enc1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [enc2 setRenderPipelineState:pso2];
        [enc2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [enc2 setFragmentTexture:dt atIndex:0];
        [enc2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w140_08_reverse_z_shadow_compare_greater_3d", 4);
    }
}
