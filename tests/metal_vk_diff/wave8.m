// Wave 8 differential tests (Tests 189..228, +40 subtests -> 240 total).
// Included by tests/metal_vk_diff/runner.m.

static void run_fs_simple_w8(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *tname, NSString *vs_name, NSString *fs_name) {
    id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, vs_name, fs_name,
                                                 MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
    if (!pso || !rt) return;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.1, 0.15, 0.2, 1.0)];
    [enc setRenderPipelineState:pso];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
    dump_tex2d_rgba8(out_dir, tname, rt, W, H);
}

static void run_wave8_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                            const char *out_dir, const char *filter) {
    NSError *err = nil;
    #define WANT8(name) (!filter || strncmp((name), filter, strlen(filter)) == 0)

    // ---- 189..195: Math, geometry, matrices, derivatives, partial-quad discard ----
    if (WANT8("189_frag_math_trig_hyperbolic"))
        run_fs_simple_w8(dev, queue, lib, out_dir, "189_frag_math_trig_hyperbolic", @"vs_fullscreen", @"fs_math_hyper_w8");
    if (WANT8("190_frag_math_pow_log_exp"))
        run_fs_simple_w8(dev, queue, lib, out_dir, "190_frag_math_pow_log_exp", @"vs_fullscreen", @"fs_math_powlog_w8");
    if (WANT8("191_frag_math_classify_round"))
        run_fs_simple_w8(dev, queue, lib, out_dir, "191_frag_math_classify_round", @"vs_fullscreen", @"fs_math_round_w8");
    if (WANT8("192_frag_geom_vec_ops"))
        run_fs_simple_w8(dev, queue, lib, out_dir, "192_frag_geom_vec_ops", @"vs_fullscreen", @"fs_geom_ops_w8");
    if (WANT8("193_frag_matrix_ops"))
        run_fs_simple_w8(dev, queue, lib, out_dir, "193_frag_matrix_ops", @"vs_fullscreen", @"fs_matrix_ops_w8");
    if (WANT8("194_frag_derivatives_dfdx_dfdy"))
        run_fs_simple_w8(dev, queue, lib, out_dir, "194_frag_derivatives_dfdx_dfdy", @"vs_fullscreen", @"fs_deriv_w8");
    if (WANT8("195_frag_discard_partial_quad"))
        run_fs_simple_w8(dev, queue, lib, out_dir, "195_frag_discard_partial_quad", @"vs_fullscreen", @"fs_discard_quad_w8");

    // ---- 196: Fragment depth output [[depth(any)]] ----
    if (WANT8("196_frag_depth_write_greater_less")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_depth_write_w8",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, nil);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && dss && rt && dt) {
            MTLRenderPassDescriptor *rpd = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
            rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear;
            rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
            float p1[4] = {0.9f, 0.2f, 0.2f, 0.5f};
            float p2[4] = {0.2f, 0.85f, 0.3f, 0.45f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
            [enc setFragmentBytes:p1 length:sizeof(p1) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc setFragmentBytes:p2 length:sizeof(p2) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "196_frag_depth_write_greater_less", rt, W, H);
        }
    }

    // ---- 197: Mixed flat + perspective + noperspective varyings ----
    if (WANT8("197_frag_barycentric_flat_center")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_mix_interp_w8", @"fs_mix_interp_w8",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.08, 1.0)];
            [enc setRenderPipelineState:pso];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "197_frag_barycentric_flat_center", rt, W, H);
        }
    }

    // ---- 198: Point sprite with [[point_coord]] & [[point_size]] ----
    if (WANT8("198_frag_point_coord_sprite")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pt_sprite_w8", @"fs_pt_sprite_w8",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.08, 0.12, 1.0)];
            [enc setRenderPipelineState:pso];
            [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "198_frag_point_coord_sprite", rt, W, H);
        }
    }

    // ---- 199: 1D array texture sample ----
    if (WANT8("199_tex_1d_array_sample")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        for (uint32_t s = 0; s < 4; ++s) {
            uint8_t row[16 * 4];
            for (int x = 0; x < 16; ++x) {
                row[x*4+0] = (uint8_t)(s == 0 ? x*17 : (s == 3 ? 255 - x*17 : 40 + s*60));
                row[x*4+1] = (uint8_t)(s == 1 ? x*17 : 30 + (x & 3)*50);
                row[x*4+2] = (uint8_t)(s == 2 ? x*17 : 200 - s*40);
                row[x*4+3] = 255;
            }
            [ta replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 slice:s withBytes:row bytesPerRow:0 bytesPerImage:0];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_tex1d_arr_w8",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && ta) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:ta atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "199_tex_1d_array_sample", rt, W, H);
        }
    }

    // ---- 200: Gather all components + gather_compare ----
    if (WANT8("200_tex_2d_gather_offset_cmp")) {
        id<MTLTexture> tc = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> td = make_tex2d(dev, MTLPixelFormatDepth32Float, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t cpx[16 * 16 * 4];
        float dpx[16 * 16];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = (y * 16 + x) * 4;
            cpx[i+0] = (uint8_t)(x * 16); cpx[i+1] = (uint8_t)(y * 16);
            cpx[i+2] = (uint8_t)(((x + y) & 15) * 16); cpx[i+3] = 255;
            dpx[y * 16 + x] = (float)(x + y) / 30.0f;
        }
        [tc replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:cpx bytesPerRow:16*4];
        [td replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:dpx bytesPerRow:16*4];
        MTLSamplerDescriptor *sd1 = [MTLSamplerDescriptor new];
        sd1.minFilter = MTLSamplerMinMagFilterLinear; sd1.magFilter = MTLSamplerMinMagFilterLinear;
        MTLSamplerDescriptor *sd2 = [MTLSamplerDescriptor new];
        sd2.minFilter = MTLSamplerMinMagFilterLinear; sd2.magFilter = MTLSamplerMinMagFilterLinear;
        sd2.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> s1 = [dev newSamplerStateWithDescriptor:sd1];
        id<MTLSamplerState> s2 = [dev newSamplerStateWithDescriptor:sd2];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_gather_cmp_w8",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && tc && td) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:tc atIndex:0]; [enc setFragmentTexture:td atIndex:1];
            [enc setFragmentSamplerState:s1 atIndex:0]; [enc setFragmentSamplerState:s2 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "200_tex_2d_gather_offset_cmp", rt, W, H);
        }
    }

    // ---- 201: 3D texture mip LOD + bias ----
    if (WANT8("201_tex_3d_mip_lod_bias")) {
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3.width = 8; d3.height = 8; d3.depth = 8; d3.mipmapLevelCount = 3;
        d3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        for (uint32_t m = 0; m < 3; ++m) {
            uint32_t sz = 8u >> m;
            uint8_t *buf = calloc(sz * sz * sz * 4, 1);
            for (uint32_t z = 0; z < sz; ++z)
                for (uint32_t y = 0; y < sz; ++y)
                    for (uint32_t x = 0; x < sz; ++x) {
                        uint32_t idx = ((z * sz + y) * sz + x) * 4;
                        buf[idx+0] = (uint8_t)(m == 0 ? 220 : (m == 1 ? 60 : 255));
                        buf[idx+1] = (uint8_t)(y * (255 / (sz > 1 ? sz - 1 : 1)));
                        buf[idx+2] = (uint8_t)(z * (255 / (sz > 1 ? sz - 1 : 1)));
                        buf[idx+3] = 255;
                    }
            [t3 replaceRegion:MTLRegionMake3D(0, 0, 0, sz, sz, sz) mipmapLevel:m slice:0
                    withBytes:buf bytesPerRow:sz * 4 bytesPerImage:sz * sz * 4];
            free(buf);
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_tex3d_lod_w8",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && t3) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:t3 atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "201_tex_3d_mip_lod_bias", rt, W, H);
        }
    }

    // ---- 202: Cube texture query width + num_mip_levels ----
    if (WANT8("202_tex_cube_array_or_faces")) {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        cd.mipmapLevelCount = 5; cd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:cd];
        const uint8_t fcol[6][3] = {{240,40,40},{40,240,40},{40,40,240},{240,240,40},{240,40,240},{40,240,240}};
        for (uint32_t f = 0; f < 6; ++f) {
            uint8_t px[16 * 16 * 4];
            for (int i = 0; i < 256; ++i) {
                px[i*4+0] = fcol[f][0]; px[i*4+1] = fcol[f][1]; px[i*4+2] = fcol[f][2]; px[i*4+3] = 255;
            }
            [tc replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:16*4 bytesPerImage:16*16*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_cube_query_w8",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && tc) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:tc atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "202_tex_cube_array_or_faces", rt, W, H);
        }
    }

    // ---- 203..206: Render target pixel formats (RGBA16F, RGB10A2, RG8, RG32F) -> sample ----
    struct { const char *name; MTLPixelFormat fmt; float scale; } fmt_cases[4] = {
        {"203_tex_r16f_rg16f_rgba16f_rt", MTLPixelFormatRGBA16Float, 0.5f},
        {"204_tex_rgb10a2unorm_rt_sample", MTLPixelFormatRGB10A2Unorm, 1.0f},
        {"205_tex_r8unorm_rg8unorm_rt", MTLPixelFormatRG8Unorm, 1.0f},
        {"206_tex_r32f_rg32f_rt_blend_off", MTLPixelFormatRG32Float, 0.5f},
    };
    for (int fi = 0; fi < 4; ++fi) {
        if (!WANT8(fmt_cases[fi].name)) continue;
        id<MTLTexture> mid = make_tex2d(dev, fmt_cases[fi].fmt, W, H,
                                        MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_hdr_w8",
                                                    fmt_cases[fi].fmt, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_scale_w8",
                                                    MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (mid && rt && p1 && p2) {
            float sb[4] = {fmt_cases[fi].scale, 0.0f, 0.0f, 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(mid, 0, 0, 0, 1)];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:mid atIndex:0];
            [e2 setFragmentSamplerState:smp atIndex:0]; [e2 setFragmentBytes:sb length:sizeof(sb) atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, fmt_cases[fi].name, rt, W, H);
        }
    }

    // ---- 207: sRGB render target alpha blending ----
    if (WANT8("207_tex_srgb_blending_chain")) {
        id<MTLTexture> srgb = make_tex2d(dev, MTLPixelFormatBGRA8Unorm_sRGB, W, H,
                                         MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w8"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_scale_w8",
                                                    MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (srgb && rt && p1 && p2) {
            float c1[4] = {0.2f, 0.6f, 0.9f, 0.5f};
            float sb[4] = {1.0f, 0.0f, 0.0f, 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(srgb, 0.8, 0.2, 0.1, 1.0)];
            [e1 setRenderPipelineState:p1]; [e1 setFragmentBytes:c1 length:sizeof(c1) atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:srgb atIndex:0];
            [e2 setFragmentSamplerState:smp atIndex:0]; [e2 setFragmentBytes:sb length:sizeof(sb) atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "207_tex_srgb_blending_chain", rt, W, H);
        }
    }

    // ---- 208: 4-quadrant sampler address modes ----
    if (WANT8("208_tex_sampler_mirror_clamp")) {
        id<MTLTexture> tex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = (y * 16 + x) * 4;
            px[i+0] = (uint8_t)(x * 16 + 8); px[i+1] = (uint8_t)(y * 16 + 8);
            px[i+2] = (uint8_t)((x == 0 || y == 0 || x == 15 || y == 15) ? 255 : 40); px[i+3] = 255;
        }
        [tex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];
        MTLSamplerAddressMode modes[4] = {
            MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat,
            MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeClampToZero,
        };
        id<MTLSamplerState> smps[4];
        for (int k = 0; k < 4; ++k) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.sAddressMode = modes[k]; sd.tAddressMode = modes[k];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            smps[k] = [dev newSamplerStateWithDescriptor:sd];
        }
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_addr_modes_w8",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && tex) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:tex atIndex:0];
            for (int k = 0; k < 4; ++k) [enc setFragmentSamplerState:smps[k] atIndex:k];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "208_tex_sampler_mirror_clamp", rt, W, H);
        }
    }

    // ---- 209: Separate RGB/Alpha blend + SourceAlphaSaturated ----
    if (WANT8("209_rp_blend_separate_rgb_alpha")) {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w8"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlphaSaturated;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorDestinationAlpha;
        pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMax;
        pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            float col[4] = {0.9f, 0.5f, 0.3f, 0.7f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.3, 0.6, 0.8, 0.5)];
            [enc setRenderPipelineState:pso];
            [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "209_rp_blend_separate_rgb_alpha", rt, W, H);
        }
    }

    // ---- 210: Blend operations Min / Max / ReverseSubtract ----
    if (WANT8("210_rp_blend_min_max_sub")) {
        MTLBlendOperation ops[3] = {MTLBlendOperationMin, MTLBlendOperationMax, MTLBlendOperationReverseSubtract};
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.6, 0.5, 0.7, 1.0)];
            for (int k = 0; k < 3; ++k) {
                MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
                pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
                pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w8"];
                pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
                pd.colorAttachments[0].blendingEnabled = YES;
                pd.colorAttachments[0].rgbBlendOperation = ops[k];
                pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
                pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
                id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
                if (!pso) continue;
                MTLScissorRect sc = {(NSUInteger)(k * 21), 0, 21, H};
                [enc setScissorRect:sc]; [enc setRenderPipelineState:pso];
                float col[4] = {0.4f, 0.8f, 0.3f, 1.0f};
                [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "210_rp_blend_min_max_sub", rt, W, H);
        }
    }

    // ---- 211: Constant blend color ----
    if (WANT8("211_rp_blend_constant_color")) {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w8"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            float col[4] = {0.9f, 0.8f, 0.7f, 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.1, 0.4, 0.8, 1.0)];
            [enc setRenderPipelineState:pso];
            [enc setBlendColorRed:0.25f green:0.5f blue:0.75f alpha:1.0f];
            [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "211_rp_blend_constant_color", rt, W, H);
        }
    }

    // ---- 212: Two-sided stencil ops + front/back reference values ----
    if (WANT8("212_rp_stencil_two_sided_ops")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w8"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        d1.backFaceStencil = d1.frontFaceStencil;
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        if (rt && ds && pso && s1 && s2) {
            MTLRenderPassDescriptor *rpd = make_rpd_clear(rt, 0.08, 0.08, 0.12, 1.0);
            rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.clearDepth = 1.0;
            rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.clearStencil = 0;
            float c1[4] = {0.2f, 0.2f, 0.5f, 1.0f}, c2[4] = {0.9f, 0.8f, 0.1f, 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso];
            // Increment stencil in left half once, in center strip twice
            [enc setDepthStencilState:s1];
            [enc setScissorRect:(MTLScissorRect){0, 0, 40, H}];
            [enc setFragmentBytes:c1 length:sizeof(c1) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc setScissorRect:(MTLScissorRect){20, 0, 44, H}];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            // Draw gold only where stencil == 2 (x in [20, 40))
            [enc setScissorRect:(MTLScissorRect){0, 0, W, H}];
            [enc setDepthStencilState:s2];
            [enc setStencilFrontReferenceValue:2 backReferenceValue:2];
            [enc setFragmentBytes:c2 length:sizeof(c2) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "212_rp_stencil_two_sided_ops", rt, W, H);
        }
    }

    // ---- 213: Depth bias (polygon offset) on coplanar quads ----
    if (WANT8("213_rp_depth_bias_slope")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_const_col_w8",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, nil);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && dss && rt && dt) {
            MTLRenderPassDescriptor *rpd = make_rpd_clear(rt, 0.05, 0.05, 0.05, 1.0);
            rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.clearDepth = 1.0;
            float red[4] = {0.9f, 0.15f, 0.15f, 1.0f}, grn[4] = {0.15f, 0.9f, 0.25f, 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
            [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
            [enc setFragmentBytes:red length:sizeof(red) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            // Push green slightly closer with negative depth bias in right half -> wins depth test!
            [enc setScissorRect:(MTLScissorRect){32, 0, 32, H}];
            [enc setDepthBias:-4.0f slopeScale:0.0f clamp:0.0f];
            [enc setFragmentBytes:grn length:sizeof(grn) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "213_rp_depth_bias_slope", rt, W, H);
        }
    }

    // ---- 214: 4-MRT mixed formats (RGBA8, RGBA16F, RG16F, R32U) ----
    if (WANT8("214_rp_mrt_4_mixed_formats")) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRG16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t3 = make_tex2d(dev, MTLPixelFormatR32Uint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_mixed_w8"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRG16Float;
        pd.colorAttachments[3].pixelFormat = MTLPixelFormatR32Uint;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_mrt4_vis_w8",
                                                    MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (t0 && t1 && t2 && t3 && rt && p1 && p2) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            id<MTLTexture> ts[4] = {t0, t1, t2, t3};
            for (int k = 0; k < 4; ++k) {
                rpd.colorAttachments[k].texture = ts[k];
                rpd.colorAttachments[k].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[k].storeAction = MTLStoreActionStore;
            }
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rpd];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2];
            for (int k = 0; k < 4; ++k) [e2 setFragmentTexture:ts[k] atIndex:k];
            [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "214_rp_mrt_4_mixed_formats", rt, W, H);
        }
    }

    // ---- 215: 4-MRT independent blend & write masks ----
    if (WANT8("215_rp_mrt_independent_blend")) {
        id<MTLTexture> ts[4];
        for (int k = 0; k < 4; ++k)
            ts[k] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_indep_w8"];
        for (int k = 0; k < 4; ++k) pd.colorAttachments[k].pixelFormat = MTLPixelFormatRGBA8Unorm;
        // 0: normal alpha blend; 1: additive; 2: write only RG; 3: no blend
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        pd.colorAttachments[1].blendingEnabled = YES;
        pd.colorAttachments[1].sourceRGBBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[1].destinationRGBBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[2].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskGreen;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_mrt4_quad_vis_w8",
                                                    MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (p1 && p2 && rt) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            for (int k = 0; k < 4; ++k) {
                rpd.colorAttachments[k].texture = ts[k];
                rpd.colorAttachments[k].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[k].storeAction = MTLStoreActionStore;
                rpd.colorAttachments[k].clearColor = MTLClearColorMake(0.2, 0.3, 0.5, 1.0);
            }
            float kv[4] = {0.8f, 0.4f, 0.9f, 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rpd];
            [e1 setRenderPipelineState:p1]; [e1 setFragmentBytes:kv length:sizeof(kv) atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2];
            for (int k = 0; k < 4; ++k) [e2 setFragmentTexture:ts[k] atIndex:k];
            [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "215_rp_mrt_independent_blend", rt, W, H);
        }
    }

    // ---- 216: Instanced stepRate=2 + baseInstance=2 ----
    if (WANT8("216_vtx_instanced_step_rate")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 8; vd.attributes[2].bufferIndex = 1;
        vd.layouts[1].stride = 24; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 2;
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_inst_step_w8"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_passthrough"];
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        float tri[6] = {-0.1f, -0.1f, 0.1f, -0.1f, 0.0f, 0.1f};
        float inst[4 * 6] = {
            -0.5f, -0.5f, 1.0f, 0.1f, 0.1f, 1.0f,
             0.5f, -0.5f, 0.1f, 1.0f, 0.1f, 1.0f,
            -0.5f,  0.5f, 0.1f, 0.3f, 1.0f, 1.0f,
             0.5f,  0.5f, 1.0f, 0.9f, 0.1f, 1.0f,
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:inst length:sizeof(inst) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.08, 1.0)];
            [enc setRenderPipelineState:pso];
            [enc setVertexBuffer:vb offset:0 atIndex:0]; [enc setVertexBuffer:ib offset:0 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:6 baseInstance:2];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "216_vtx_instanced_step_rate", rt, W, H);
        }
    }

    // ---- 217: Indexed u16 + positive & negative baseVertex + baseInstance ----
    if (WANT8("217_vtx_indexed_u16_base_vtx")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_idx_base_w8"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_passthrough"];
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        float vtx[6 * 6] = {
            -0.8f, -0.6f, 1.0f, 0.2f, 0.2f, 1.0f,
            -0.1f, -0.6f, 0.2f, 1.0f, 0.2f, 1.0f,
            -0.45f, 0.5f, 0.2f, 0.3f, 1.0f, 1.0f,
             0.1f, -0.5f, 1.0f, 0.9f, 0.1f, 1.0f,
             0.8f, -0.5f, 0.9f, 0.2f, 0.9f, 1.0f,
             0.45f, 0.6f, 0.2f, 0.9f, 0.9f, 1.0f,
        };
        uint16_t idx[6] = {0, 1, 2, 5, 6, 7};
        id<MTLBuffer> vb = [dev newBufferWithBytes:vtx length:sizeof(vtx) options:MTLResourceStorageModeShared];
        id<MTLBuffer> idb = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                           indexBuffer:idb indexBufferOffset:0 instanceCount:1 baseVertex:0 baseInstance:1];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                           indexBuffer:idb indexBufferOffset:6 instanceCount:1 baseVertex:-2 baseInstance:2];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "217_vtx_indexed_u16_base_vtx", rt, W, H);
        }
    }

    // ---- 218: Multi-encoder Load/Store preserve color + depth across 3 encoders ----
    if (WANT8("218_rp_load_store_preserve")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_const_col_w8",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            const float cols[3][4] = {{0.9f,0.2f,0.2f,1},{0.2f,0.9f,0.2f,1},{0.2f,0.3f,0.95f,1}};
            for (int k = 0; k < 3; ++k) {
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = rt;
                rpd.colorAttachments[0].loadAction = (k == 0) ? MTLLoadActionClear : MTLLoadActionLoad;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.15, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:pso];
                [enc setScissorRect:(MTLScissorRect){(NSUInteger)(4 + k * 20), (NSUInteger)(4 + k * 10), 18, 36}];
                [enc setFragmentBytes:cols[k] length:16 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
            }
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "218_rp_load_store_preserve", rt, W, H);
        }
    }

    // ---- 219: Bitops (popcount, clz, ctz, reverse_bits, extract_bits, insert_bits) ----
    if (WANT8("219_comp_bitops_popcount_reverse")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_bitops_w8"] error:&err];
        uint32_t in_d[64];
        for (uint32_t i = 0; i < 64; ++i) in_d[i] = (i == 0) ? 0u : ((i == 1) ? 0xFFFFFFFFu : (i * 0x9E3779B9u) ^ (i << 7u));
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_d length:sizeof(in_d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:sizeof(in_d) options:MTLResourceStorageModeShared];
        if (cps && bi && bo) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "219_comp_bitops_popcount_reverse", bo, 64);
        }
    }

    // ---- 220: mulhi, mad24, mul24, addsat, subsat ----
    if (WANT8("220_comp_int_mulhi_mad24_mul24")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_int_hi_sat_w8"] error:&err];
        int32_t a[64], b[64];
        for (int i = 0; i < 64; ++i) {
            a[i] = (i & 1) ? (0x70000000 - i * 1234567) : (-0x70000000 + i * 2345678);
            b[i] = (i % 3 == 0) ? (0x40000000 + i * 7654321) : (-0x30000000 - i * 3456789);
        }
        id<MTLBuffer> ba = [dev newBufferWithBytes:a length:sizeof(a) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithBytes:b length:sizeof(b) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        if (cps && ba && bb && bo) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setBuffer:ba offset:0 atIndex:0]; [ce setBuffer:bb offset:0 atIndex:1]; [ce setBuffer:bo offset:0 atIndex:2];
            [ce dispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "220_comp_int_mulhi_mad24_mul24", bo, 64);
        }
    }

    // ---- 221: Full pack/unpack unorm/snorm 4x8 & 2x16 ----
    if (WANT8("221_comp_float_pack_unorm_snorm")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_pack_all_w8"] error:&err];
        float in_d[64 * 4];
        for (int i = 0; i < 64; ++i) {
            in_d[i*4+0] = (float)i / 63.0f;
            in_d[i*4+1] = (float)((i * 13) & 63) / 63.0f;
            in_d[i*4+2] = 1.0f - (float)i / 63.0f;
            in_d[i*4+3] = (float)((i * 7 + 11) & 63) / 63.0f;
        }
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_d length:sizeof(in_d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        if (cps && bi && bo) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "221_comp_float_pack_unorm_snorm", bo, 64);
        }
    }

    // ---- 222: Blelloch / Hillis-Steele workgroup prefix sum ----
    if (WANT8("222_comp_tg_prefix_sum_blelloch")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_blelloch_scan_w8"] error:&err];
        uint32_t in_d[32];
        for (uint32_t i = 0; i < 32; ++i) in_d[i] = (i * 3u + 1u);
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_d length:sizeof(in_d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        if (cps && bi && bo) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "222_comp_tg_prefix_sum_blelloch", bo, 32);
        }
    }

    // ---- 223: Tiled 16x16 matrix multiply in threadgroup memory ----
    if (WANT8("223_comp_tg_matrix_mul_tiled")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_matmul_tiled_w8"] error:&err];
        float A[256], B[256];
        for (int i = 0; i < 256; ++i) {
            A[i] = (float)((i * 5 + 3) & 7) * 0.25f;
            B[i] = (float)((i * 7 + 1) & 7) * 0.25f;
        }
        id<MTLBuffer> ba = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bc = [dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
        if (cps && ba && bb && bc) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setBuffer:ba offset:0 atIndex:0]; [ce setBuffer:bb offset:0 atIndex:1]; [ce setBuffer:bc offset:0 atIndex:2];
            [ce dispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "223_comp_tg_matrix_mul_tiled", bc, 256);
        }
    }

    // ---- 224: Signed atomic min/max with negative values ----
    if (WANT8("224_comp_atomic_min_max_signed")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_atomic_sminmax_w8"] error:&err];
        int32_t in_d[64];
        for (int i = 0; i < 64; ++i) in_d[i] = (i - 35) * 17;
        int32_t init_out[4] = {0x7FFFFFFF, (int32_t)0x80000000, 0, 0};
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_d length:sizeof(in_d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithBytes:init_out length:sizeof(init_out) options:MTLResourceStorageModeShared];
        if (cps && bi && bo) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "224_comp_atomic_min_max_signed", bo, 4);
        }
    }

    // ---- 225: Multi function_constant specialization (4 PSOs from 1 kernel) ----
    if (WANT8("225_comp_function_constants_combo")) {
        uint32_t in_d[16];
        for (uint32_t i = 0; i < 16; ++i) in_d[i] = i + 1u;
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_d length:sizeof(in_d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        if (bi && bo) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            for (int k = 0; k < 4; ++k) {
                MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
                bool en = (k & 1) != 0;
                int32_t bias = (k - 1) * 10;
                float sc = 2.0f;
                [fcv setConstantValue:&en type:MTLDataTypeBool atIndex:80];
                [fcv setConstantValue:&bias type:MTLDataTypeInt atIndex:81];
                if (k & 2) [fcv setConstantValue:&sc type:MTLDataTypeFloat atIndex:82];
                id<MTLFunction> fn = [lib newFunctionWithName:@"cs_fc_combo_w8" constantValues:fcv error:&err];
                id<MTLComputePipelineState> cps = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
                if (!cps) continue;
                [ce setComputePipelineState:cps];
                [ce setBuffer:bi offset:0 atIndex:0];
                [ce setBuffer:bo offset:(NSUInteger)(k * 16 * 4) atIndex:1];
                [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            }
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "225_comp_function_constants_combo", bo, 64);
        }
    }

    // ---- 226: Non-uniform dispatchThreads(37, 19, 1) ----
    if (WANT8("226_comp_nonuniform_dispatch_grid")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_nonuniform_grid_w8"] error:&err];
        id<MTLBuffer> bo = [dev newBufferWithLength:37 * 19 * 4 options:MTLResourceStorageModeShared];
        if (cps && bo) {
            memset(bo.contents, 0, 37 * 19 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
            [ce dispatchThreads:MTLSizeMake(37, 19, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "226_comp_nonuniform_dispatch_grid", bo, 37 * 19);
        }
    }

    // ---- 227: Compute Sobel 3x3 filter on RGBA16Float texture ----
    if (WANT8("227_comp_texture_read_write_rgba16f")) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H,
                                        MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> mid = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H,
                                        MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_voronoi_w7",
                                                    MTLPixelFormatRGBA16Float, MTLPixelFormatInvalid, 1, nil);
        id<MTLComputePipelineState> cp = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_sobel_f16_w8"] error:&err];
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_scale_w8",
                                                    MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (src && mid && rt && p1 && cp && p2) {
            float sb[4] = {1.0f, 0.0f, 0.0f, 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(src, 0, 0, 0, 1)];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e1 endEncoding];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cp]; [ce setTexture:src atIndex:0]; [ce setTexture:mid atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:mid atIndex:0];
            [e2 setFragmentSamplerState:smp atIndex:0]; [e2 setFragmentBytes:sb length:sizeof(sb) atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "227_comp_texture_read_write_rgba16f", rt, W, H);
        }
    }

    // ---- 228: Deferred G-Buffer MRT -> Fullscreen Phong Lighting ----
    if (WANT8("228_e2e_deferred_gbuffer_lighting")) {
        id<MTLTexture> alb = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> nrm = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_gbuf_fill_w8"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_deferred_light_w8",
                                                    MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (alb && nrm && rt && p1 && p2) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = alb; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[1].texture = nrm; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rpd];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2];
            [e2 setFragmentTexture:alb atIndex:0]; [e2 setFragmentTexture:nrm atIndex:1];
            [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "228_e2e_deferred_gbuffer_lighting", rt, W, H);
        }
    }

    #undef WANT8
}
