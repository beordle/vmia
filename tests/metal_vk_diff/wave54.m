// Wave 54 (2029..2068, 2080 TOTAL)

static id<MTLComputePipelineState> make_cps_w54(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w54] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w54] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave54_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;

    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, id<MTLBuffer>, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s,
          id<MTLBuffer> in_buf, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w54(dev, lib, [NSString stringWithUTF8String:fn]);
        if (!cps) return;
        id<MTLBuffer> ob = [dev newBufferWithLength:out_u32s * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, out_u32s * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        if (in_buf) { [ce setBuffer:in_buf offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1]; }
        else { [ce setBuffer:ob offset:0 atIndex:0]; }
        [ce dispatchThreads:MTLSizeMake(n_threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg_x, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, name, ob, out_u32s);
    };
    void (^run_fs)(const char *, const char *) = ^(const char *fn, const char *name) {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", [NSString stringWithUTF8String:fn],
                                                  MTLPixelFormatRGBA8Unorm, nil, nil);
        if (!pso) return;
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, name, 4);
    };

    // 2029: half pack/unpack rgb565, rgb10a2, srgb4x8
    run_comp_u32("cs_pack_half_special_w54", 16, 16, 96, nil, "2029_comp_pack_unpack_half_rgb565_10a2_srgb");

    // 2030: RG11B10Float, RGB9E5Float, RGB10A2Unorm, RGB10A2Uint textures
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_packed_fmts_w54", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRG11B10Float, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGB9E5Float,  8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGB10A2Unorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t3 = make_tex2d(dev, MTLPixelFormatRGB10A2Uint,  8, 8, MTLTextureUsageShaderRead, 1, 1);
            uint32_t b0[64], b1[64], b2[64], b3[64];
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                int i = y * 8 + x;
                // RG11B10Float: exp=15 -> 1.0; (15<<6)=0x3C0 for 11-bit, (15<<5)=0x1E0 for 10-bit
                uint32_t r11 = (14u << 6) | (uint32_t)(x * 8);
                uint32_t g11 = (14u << 6) | (uint32_t)(y * 8);
                uint32_t b10 = (15u << 5);
                b0[i] = r11 | (g11 << 11) | (b10 << 22);
                // RGB9E5Float: exp=16 (2^1, scale 2^(16-15-9)=2^-8): mantissa 256 -> 1.0
                b1[i] = (uint32_t)(x * 60 + 40) | ((uint32_t)(y * 60 + 40) << 9) | (200u << 18) | (16u << 27);
                b2[i] = (uint32_t)(x * 140) | ((uint32_t)(y * 140) << 10) | (512u << 20) | (3u << 30);
                b3[i] = (uint32_t)(1000 - x * 120) | ((uint32_t)(y * 130) << 10) | (700u << 20) | (2u << 30);
            }
            [t0 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b0 bytesPerRow:32];
            [t1 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b1 bytesPerRow:32];
            [t2 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b2 bytesPerRow:32];
            [t3 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b3 bytesPerRow:32];
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso];
            [re setFragmentTexture:t0 atIndex:0]; [re setFragmentTexture:t1 atIndex:1];
            [re setFragmentTexture:t2 atIndex:2]; [re setFragmentTexture:t3 atIndex:3];
            [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2030_frag_packed_rg11b10f_rgb9e5f_rgb10a2", 4);
        }
    }

    // 2031: Read 16-bit integer textures (R16Sint, RG16Sint, RGBA16Sint, R16Uint, RG16Uint, RGBA16Uint)
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_read_6int_tex_w54", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            id<MTLTexture> s0 = make_tex2d(dev, MTLPixelFormatR16Sint,    8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> s1 = make_tex2d(dev, MTLPixelFormatRG16Sint,   8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> s2 = make_tex2d(dev, MTLPixelFormatRGBA16Sint, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> u0 = make_tex2d(dev, MTLPixelFormatR16Uint,    8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> u1 = make_tex2d(dev, MTLPixelFormatRG16Uint,   8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> u2 = make_tex2d(dev, MTLPixelFormatRGBA16Uint, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            int16_t a0[64], a1[128], a2[256]; uint16_t b0[64], b1[128], b2[256];
            for (int k = 0; k < 64; ++k) {
                a0[k] = (int16_t)(k - 32);
                a1[k*2] = (int16_t)(k); a1[k*2+1] = (int16_t)(32 - k);
                a2[k*4] = (int16_t)(k*2 - 64); a2[k*4+1] = 10; a2[k*4+2] = (int16_t)(k - 16); a2[k*4+3] = 1;
                b0[k] = (uint16_t)(k * 3);
                b1[k*2] = (uint16_t)k; b1[k*2+1] = (uint16_t)(200 - k*2);
                b2[k*4] = (uint16_t)k; b2[k*4+1] = 50; b2[k*4+2] = (uint16_t)(k * 2); b2[k*4+3] = 1;
            }
            [s0 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:a0 bytesPerRow:16];
            [s1 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:a1 bytesPerRow:32];
            [s2 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:a2 bytesPerRow:64];
            [u0 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b0 bytesPerRow:16];
            [u1 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b1 bytesPerRow:32];
            [u2 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b2 bytesPerRow:64];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso];
            [re setFragmentTexture:s0 atIndex:0]; [re setFragmentTexture:s1 atIndex:1]; [re setFragmentTexture:s2 atIndex:2];
            [re setFragmentTexture:u0 atIndex:3]; [re setFragmentTexture:u1 atIndex:4]; [re setFragmentTexture:u2 atIndex:5];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2031_frag_read_16bit_sint_uint_textures", 4);
        }
    }

    // 2032: Read 8-bit integer textures (R8Sint, RG8Sint, RGBA8Sint, R8Uint, RG8Uint, RGBA8Uint)
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_read_6int_tex_w54", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            id<MTLTexture> s0 = make_tex2d(dev, MTLPixelFormatR8Sint,    8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> s1 = make_tex2d(dev, MTLPixelFormatRG8Sint,   8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> s2 = make_tex2d(dev, MTLPixelFormatRGBA8Sint, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> u0 = make_tex2d(dev, MTLPixelFormatR8Uint,    8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> u1 = make_tex2d(dev, MTLPixelFormatRG8Uint,   8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> u2 = make_tex2d(dev, MTLPixelFormatRGBA8Uint, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            int8_t a0[64], a1[128], a2[256]; uint8_t b0[64], b1[128], b2[256];
            for (int k = 0; k < 64; ++k) {
                a0[k] = (int8_t)(k - 32);
                a1[k*2] = (int8_t)k; a1[k*2+1] = (int8_t)(32 - k);
                a2[k*4] = (int8_t)(k*2 - 64); a2[k*4+1] = 10; a2[k*4+2] = (int8_t)(k - 16); a2[k*4+3] = 1;
                b0[k] = (uint8_t)(k * 3);
                b1[k*2] = (uint8_t)k; b1[k*2+1] = (uint8_t)(200 - k*2);
                b2[k*4] = (uint8_t)k; b2[k*4+1] = 50; b2[k*4+2] = (uint8_t)(k * 2); b2[k*4+3] = 1;
            }
            [s0 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:a0 bytesPerRow:8];
            [s1 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:a1 bytesPerRow:16];
            [s2 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:a2 bytesPerRow:32];
            [u0 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b0 bytesPerRow:8];
            [u1 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b1 bytesPerRow:16];
            [u2 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b2 bytesPerRow:32];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso];
            [re setFragmentTexture:s0 atIndex:0]; [re setFragmentTexture:s1 atIndex:1]; [re setFragmentTexture:s2 atIndex:2];
            [re setFragmentTexture:u0 atIndex:3]; [re setFragmentTexture:u1 atIndex:4]; [re setFragmentTexture:u2 atIndex:5];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2032_frag_read_8bit_sint_uint_textures", 4);
        }
    }

    // 2033: Render to integer MRT (R32Sint, RG32Uint, RGBA32Sint) + read back
    {
        id<MTLRenderPipelineState> pw = make_pso(dev, lib, @"vs_fullscreen", @"fs_int_mrt_write_w54", MTLPixelFormatR32Sint, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.colorAttachments[1].pixelFormat = MTLPixelFormatRG32Uint;
                d.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA32Sint;
            });
        id<MTLRenderPipelineState> pr = make_pso(dev, lib, @"vs_fullscreen", @"fs_int_mrt_read_w54", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pw && pr) {
            id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Sint,    W, H, MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG32Uint,   W, H, MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA32Sint, W, H, MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = t0; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[1].texture = t1; rp1.colorAttachments[1].loadAction = MTLLoadActionClear; rp1.colorAttachments[1].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[2].texture = t2; rp1.colorAttachments[2].loadAction = MTLLoadActionClear; rp1.colorAttachments[2].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pw]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:pr]; [e2 setFragmentTexture:t0 atIndex:0]; [e2 setFragmentTexture:t1 atIndex:1]; [e2 setFragmentTexture:t2 atIndex:2];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2033_rp_integer_mrt_r32s_rg32u_rgba32s", 4);
        }
    }

    // 2034: Additive blending on RGBA16Float + RG16Float + R16Float MRT
    {
        id<MTLRenderPipelineState> pw = make_pso(dev, lib, @"vs_fullscreen", @"fs_mrt4_mixed_w52", MTLPixelFormatRGBA16Float, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
                d.colorAttachments[2].pixelFormat = MTLPixelFormatR16Float;
                d.colorAttachments[3].pixelFormat = MTLPixelFormatRG16Float;
                for (int i = 0; i < 4; ++i) {
                    d.colorAttachments[i].blendingEnabled = YES;
                    d.colorAttachments[i].sourceRGBBlendFactor = MTLBlendFactorOne;
                    d.colorAttachments[i].destinationRGBBlendFactor = MTLBlendFactorOne;
                    d.colorAttachments[i].rgbBlendOperation = MTLBlendOperationAdd;
                }
            });
        id<MTLRenderPipelineState> pr = make_pso(dev, lib, @"vs_fullscreen", @"fs_mrt4_comp_w52", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pw && pr) {
            id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatR16Float,    W, H, MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t3 = make_tex2d(dev, MTLPixelFormatRG16Float,   W, H, MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,  W, H, MTLTextureUsageRenderTarget, 1, 1);
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            id<MTLTexture> ts[4] = {t0, t1, t2, t3};
            for (int i = 0; i < 4; ++i) {
                rp1.colorAttachments[i].texture = ts[i]; rp1.colorAttachments[i].loadAction = MTLLoadActionClear;
                rp1.colorAttachments[i].storeAction = MTLStoreActionStore;
                rp1.colorAttachments[i].clearColor = MTLClearColorMake(0.1, 0.1, 0.1, 1.0);
            }
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pw];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e1 endEncoding];
            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:pr];
            for (int i = 0; i < 4; ++i) [e2 setFragmentTexture:ts[i] atIndex:i];
            [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2034_rp_f16_mrt_additive_blending", 4);
        }
    }

    // 2035..2047
    run_comp_u32("cs_bswap_i64_i16_w54",           16, 16, 48, nil, "2035_comp_llvm_bswap_i64_and_i16");
    run_comp_u32("cs_i64_var_shift_mul_div_w54",   16, 16, 64, nil, "2036_comp_i64_var_shifts_0_63_and_divrem");
    run_fs("fs_geom_f32_w54",         "2037_frag_geom_f32_cross_reflect_refract_facefwd");
    run_fs("fs_geom_half_w54",        "2038_frag_geom_half_cross_reflect_refract_facefwd");
    run_fs("fs_nonsq_mat_f32_w54",    "2039_frag_nonsq_float_mat_2x3_3x2_3x4_4x3");
    run_fs("fs_mat_det_trans_w54",    "2040_frag_float_mat_2x2_3x3_4x4_det_transpose");
    run_fs("fs_nonsq_mat_half_w54",   "2041_frag_nonsq_half_mat_2x3_3x2_3x4");
    run_fs("fs_hyp_inv_exp_log_w54",  "2042_frag_asinh_acosh_atanh_exp_log_f32_half");
    run_comp_u32("cs_subword_scalar_bitfield_w54", 16, 16, 64, nil, "2043_comp_subword_scalar_insert_extract_bits");
    run_comp_u32("cs_subword_vec23_arith_w54",     16, 16, 64, nil, "2044_comp_subword_vec23_div_rem_shift_not");
    run_comp_u32("cs_tg_mat_struct_w54",            8,  8, 16, nil, "2045_comp_tg_float2x2_and_struct_arrays");
    run_comp_u32("cs_local_subword_vec4_arr_w54",  16, 16, 48, nil, "2046_comp_local_half4_short4_uchar4_arrays");
    run_comp_u32("cs_const_i64_lut_w54",           16, 16, 32, nil, "2047_comp_const_u64_i64_static_luts");

    // 2048: device atomic_uint full suite across 32 threads
    {
        id<MTLComputePipelineState> cps = make_cps_w54(dev, lib, @"cs_dev_atomic_uint_all_w54");
        if (cps) {
            uint32_t init_a[8] = { 0u, 0xFFFFFFFFu, 0u, 0xFFFFu, 0u, 0u, 0u, 0u };
            id<MTLBuffer> ab = [dev newBufferWithBytes:init_a length:sizeof(init_a) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:ab offset:0 atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "2048_comp_dev_atomic_uint_all_ops", ab, 8);
        }
    }

    // 2049: 2-stage barrier prefix scan + scatter
    {
        uint32_t inp[16] = { 4, 7, 10, 3, 18, 22, 9, 14, 1, 6, 30, 11, 8, 15, 2, 13 };
        id<MTLBuffer> ib = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        run_comp_u32("cs_scan_scatter_w54", 16, 16, 16, ib, "2049_comp_2stage_barrier_scan_and_scatter");
    }

    // 2050: nested discard_fragment
    run_fs("fs_nested_discard_w54", "2050_frag_nested_loop_if_discard_fragment");

    // 2051: 8 SSBOs + setBytes at buffer(8)
    {
        id<MTLComputePipelineState> cps = make_cps_w54(dev, lib, @"cs_8_ssbos_plus_bytes_w54");
        if (cps) {
            id<MTLBuffer> bufs[8];
            for (int b = 0; b < 7; ++b) {
                uint32_t d[16]; for (int i = 0; i < 16; ++i) d[i] = (uint32_t)((b + 1) * 10 + i);
                bufs[b] = [dev newBufferWithBytes:d length:sizeof(d) options:MTLResourceStorageModeShared];
            }
            bufs[7] = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
            memset(bufs[7].contents, 0, 64);
            uint32_t k4[4] = { 100, 200, 300, 400 };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            for (int b = 0; b < 8; ++b) [ce setBuffer:bufs[b] offset:0 atIndex:b];
            [ce setBytes:k4 length:sizeof(k4) atIndex:8];
            [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "2051_comp_8_ssbos_plus_setbytes", bufs[7], 16);
        }
    }

    // 2052: Non-uniform 3D dispatchThreads(5, 7, 3) with tg(4, 4, 2)
    {
        id<MTLComputePipelineState> cps = make_cps_w54(dev, lib, @"cs_nonuniform_3d_w54");
        if (cps) {
            id<MTLBuffer> ob = [dev newBufferWithLength:105 * 4 options:MTLResourceStorageModeShared];
            memset(ob.contents, 0, 105 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
            [ce dispatchThreads:MTLSizeMake(5, 7, 3) threadsPerThreadgroup:MTLSizeMake(4, 4, 2)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "2052_comp_nonuniform_3d_dispatch_5x7x3", ob, 105);
        }
    }

    // 2053: 4x MSAA [[sample_id]] per-sample shading + hardware resolve
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_msaa_sample_id_w54", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.rasterSampleCount = 4; });
        if (pso) {
            id<MTLTexture> ms = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 4);
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].resolveTexture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2053_frag_msaa4_sample_id_per_sample", 4);
        }
    }

    // 2054: 4x MSAA [[sample_mask]] output + hardware resolve
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_msaa_sample_mask_w54", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.rasterSampleCount = 4; });
        if (pso) {
            id<MTLTexture> ms = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 4);
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].resolveTexture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.6, 1.0);
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2054_frag_msaa4_sample_mask_output", 4);
        }
    }

    // 2055: [[clip_distance]] 4 clip planes (octagon)
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_clip4_oct_w54", @"fs_clip4_oct_w54", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2055_vert_clip_distance_4_planes_octagon", 4);
        }
    }

    // 2056: Variable [[point_size]] (4, 8, 12, 16) + [[point_coord]]
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_var_pts_w54", @"fs_pt_circle_w54", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            float pts[4 * 4] = { -0.5f,-0.5f, 4.0f,0,  0.5f,-0.5f, 8.0f,0,  -0.5f,0.5f, 12.0f,0,  0.5f,0.5f, 16.0f,0 };
            float cls[4 * 4] = { 1,0.2f,0.2f,1,  0.2f,1,0.2f,1,  0.2f,0.4f,1,1,  1,0.8f,0.2f,1 };
            id<MTLBuffer> bp = [dev newBufferWithBytes:pts length:sizeof(pts) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bc = [dev newBufferWithBytes:cls length:sizeof(cls) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
            [re drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2056_vert_variable_point_size_and_point_coord", 4);
        }
    }

    // 2057: texture2d sample with compile-time int2 offset
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex2d_sample_off_w54", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            id<MTLTexture> tex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[16*16*4];
            for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                int i = (y*16+x)*4; px[i+0]=(uint8_t)(x*16); px[i+1]=(uint8_t)(y*16); px[i+2]=(uint8_t)(((x^y)&15)*16); px[i+3]=255;
            }
            [tex replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2057_frag_tex2d_sample_const_offset_linear", 4);
        }
    }

    // 2058: texture2d_array gather x/y/z across 3 slices
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_2da_gather_w54", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
            td.textureType = MTLTextureType2DArray; td.arrayLength = 3; td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            for (int sl = 0; sl < 3; ++sl) {
                uint8_t px[8*8*4];
                for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                    int i = (y*8+x)*4; px[i+0]=(uint8_t)(x*30+sl*20); px[i+1]=(uint8_t)(y*30+sl*20); px[i+2]=(uint8_t)(sl*90+40); px[i+3]=255;
                }
                [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:32 bytesPerImage:0];
            }
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2058_frag_tex2d_array_gather_xyz", 4);
        }
    }

    // 2059: texturecube gather x/y/z across 6 faces
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_cube_gather_w54", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            uint8_t fc[6][4] = {{240,40,40,255},{40,240,40,255},{40,40,240,255},{240,240,40,255},{40,240,240,255},{240,40,240,255}};
            for (int f = 0; f < 6; ++f) {
                uint8_t px[8*8*4]; for (int i = 0; i < 64; ++i) memcpy(&px[i*4], fc[f], 4);
                [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:f withBytes:px bytesPerRow:32 bytesPerImage:0];
            }
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2059_frag_texcube_gather_xyz_6faces", 4);
        }
    }

    // 2060: depth2d_array sample_compare across 3 shadow cascades
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_depth2da_cmp_w54", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:8 height:8 mipmapped:NO];
            td.textureType = MTLTextureType2DArray; td.arrayLength = 3; td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> dt = [dev newTextureWithDescriptor:td];
            for (int sl = 0; sl < 3; ++sl) {
                float d[64];
                for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) d[y*8+x] = (float)(x + y + sl * 3) / 20.0f;
                [dt replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:sl withBytes:d bytesPerRow:32 bytesPerImage:0];
            }
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            sd.compareFunction = MTLCompareFunctionLessEqual;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:dt atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2060_frag_depth2d_array_sample_compare", 4);
        }
    }

    // 2061: texture2d get_width(lod) & get_height(lod)
    {
        id<MTLComputePipelineState> cps = make_cps_w54(dev, lib, @"cs_tex2d_mip_dims_w54");
        if (cps) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:16 mipmapped:YES];
            td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            id<MTLBuffer> ob = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
            memset(ob.contents, 0, 32);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0]; [ce setBuffer:ob offset:0 atIndex:0];
            [ce dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "2061_comp_tex2d_get_width_height_per_lod", ob, 8);
        }
    }

    // 2062: MTLLoadActionDontCare + MTLStoreActionMultisampleResolve on 4x MSAA fullscreen draw
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_srgb_grad_w53", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.rasterSampleCount = 4; });
        if (pso) {
            id<MTLTexture> ms = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 4);
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].resolveTexture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionDontCare; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2062_rp_msaa4_load_dontcare_store_resolve", 4);
        }
    }

    // 2063: All 8 3-component 8/16-bit vertex formats in one shader
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;             vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar3;             vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar3;              vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUShort3;            vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatShort3;             vd.attributes[4].offset = 24; vd.attributes[4].bufferIndex = 0;
        vd.attributes[5].format = MTLVertexFormatUChar3Normalized;   vd.attributes[5].offset = 32; vd.attributes[5].bufferIndex = 0;
        vd.attributes[6].format = MTLVertexFormatChar3Normalized;    vd.attributes[6].offset = 36; vd.attributes[6].bufferIndex = 0;
        vd.attributes[7].format = MTLVertexFormatUShort3Normalized;  vd.attributes[7].offset = 40; vd.attributes[7].bufferIndex = 0;
        vd.attributes[8].format = MTLVertexFormatShort3Normalized;   vd.attributes[8].offset = 48; vd.attributes[8].bufferIndex = 0;
        vd.layouts[0].stride = 56; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vec3_subword_vattr_w54", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, vd, nil);
        if (pso) {
            struct {
                float x, y; uint8_t u8[4]; int8_t s8[4]; uint16_t u16[4]; int16_t s16[4];
                uint8_t u8n[4]; int8_t s8n[4]; uint16_t u16n[4]; int16_t s16n[4];
            } v[6];
            float p[6][2] = {{-0.8f,-0.8f},{0.8f,-0.8f},{-0.8f,0.8f},{0.8f,-0.8f},{0.8f,0.8f},{-0.8f,0.8f}};
            for (int i = 0; i < 6; ++i) {
                memset(&v[i], 0, sizeof(v[i]));
                v[i].x = p[i][0]; v[i].y = p[i][1];
                v[i].u8[0] = (uint8_t)(40 + i*35); v[i].s8[1] = (int8_t)(-80 + i*30);
                v[i].u16[0] = (uint16_t)(10000 + i*9000); v[i].s16[2] = (int16_t)(-20000 + i*8000);
                v[i].u8n[0] = (uint8_t)(220 - i*30); v[i].u8n[1] = (uint8_t)(50 + i*35);
                v[i].s8n[1] = (int8_t)(100 - i*35);
                v[i].u16n[0] = (uint16_t)(5000 + i*10000); v[i].u16n[2] = (uint16_t)(60000 - i*9000);
                v[i].s16n[2] = (int16_t)(25000 - i*9000);
            }
            id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2063_vert_all_8_3comp_subword_attrs", 4);
        }
    }

    // 2064: MTLPrimitiveTypeLine axis-aligned pixel-center segments + scissor
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_depth_clip_w52", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            float yc = 0.015625f; // pixel center
            float v[4 * 4] = { -0.9f, yc, 0, 0.9f,  0.9f, yc, 0, 0.9f,  yc, -0.9f, 0, 0.2f,  yc, 0.9f, 0, 0.2f };
            id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
            MTLScissorRect sc = { 8, 8, 48, 48 };
            [re setScissorRect:sc];
            [re drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2064_rp_primitive_type_line_and_scissor", 4);
        }
    }

    // 2065: Indexed UInt32 TriangleStrip with 0xFFFFFFFF restart + indexBufferOffset=8
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tristrip_inst_w50", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            float v[8 * 4] = {
                -0.8f,-0.25f,0.9f,0.1f, -0.2f,-0.25f,0.9f,0.5f, -0.8f,0.25f,0.2f,0.9f, -0.2f,0.25f,0.2f,0.5f,
                 0.2f,-0.25f,0.1f,0.9f,  0.8f,-0.25f,0.5f,0.9f,  0.2f,0.25f,0.9f,0.8f,  0.8f,0.25f,0.9f,0.2f,
            };
            uint32_t idx[11] = { 99, 99, 0, 1, 2, 3, 0xFFFFFFFFu, 4, 5, 6, 7 }; // skip first 2 (8 bytes)
            id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt32
                          indexBuffer:ib indexBufferOffset:8];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2065_vert_u32_indexed_tristrip_restart_offset8", 4);
        }
    }

    // 2066: Blit 3D sub-region (1,1,1 size 2x2x2) tex3d -> tex3d -> buffer
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 4; td.height = 4; td.depth = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td], dst = [dev newTextureWithDescriptor:td];
        uint8_t sdata[4*4*4*4], zdata[4*4*4*4];
        memset(zdata, 0x11, sizeof(zdata));
        for (int i = 0; i < 256; ++i) sdata[i] = (uint8_t)(i ^ 0x5A);
        [src replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:0 slice:0 withBytes:sdata bytesPerRow:16 bytesPerImage:64];
        [dst replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:0 slice:0 withBytes:zdata bytesPerRow:16 bytesPerImage:64];
        id<MTLBuffer> ob = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(1,1,1) sourceSize:MTLSizeMake(2,2,2)
                  toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,1,2)];
        [be copyFromTexture:dst sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,4,4)
                   toBuffer:ob destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:64];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2066_blit_tex3d_subregion_copy_to_tex3d_and_buf", ob, 64);
    }

    // 2067: Linear buffer-backed texture (newTextureWithDescriptor:offset:bytesPerRow:)
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            id<MTLBuffer> backing = [dev newBufferWithLength:256 * 16 options:MTLResourceStorageModeShared];
            uint8_t *bp = (uint8_t *)backing.contents;
            memset(bp, 0, 256 * 16);
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                uint8_t *p = bp + y * 256 + x * 4;
                p[0] = (uint8_t)(x * 32 + 16); p[1] = (uint8_t)(y * 32 + 16); p[2] = 200; p[3] = 255;
            }
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
            id<MTLTexture> btex = [backing newTextureWithDescriptor:td offset:0 bytesPerRow:256];
            if (btex) {
                MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
                id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
                [re setRenderPipelineState:pso]; [re setFragmentTexture:btex atIndex:0]; [re setFragmentTexture:btex atIndex:1];
                [re setFragmentSamplerState:smp atIndex:0];
                [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "2067_tex_buffer_backed_linear_rgba8", 4);
            }
        }
    }

    // 2068: E2E Compute particles + indirect args -> Point sprite draw with additive blend
    {
        id<MTLComputePipelineState> cps = make_cps_w54(dev, lib, @"cs_particles_ind_w54");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_var_pts_w54", @"fs_pt_circle_w54", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.colorAttachments[0].blendingEnabled = YES;
                d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
                d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
                d.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
            });
        if (cps && pso) {
            id<MTLBuffer> bp = [dev newBufferWithLength:16 * 16 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bc = [dev newBufferWithLength:16 * 16 options:MTLResourceStorageModeShared];
            id<MTLBuffer> bi = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:bp offset:0 atIndex:0]; [ce setBuffer:bc offset:0 atIndex:1]; [ce setBuffer:bi offset:0 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
            [re drawPrimitives:MTLPrimitiveTypePoint indirectBuffer:bi indirectBufferOffset:0];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2068_e2e_compute_particles_indirect_point_sprites", 4);
        }
    }
}
