// ============================================================================
// Wave 12 Differential Tests (Tests 349..388, +40 tests -> 400 TOTAL)
// Focus: packed_float3/half3 SSBO, nested struct arrays, negative switch fallthrough,
//   short-circuit loops, isnan/isinf/copysign, half3 vector ops, int4/uint4 div/mod/shift,
//   non-square matrices, discard+loop+early-ret, flat+nopersp+centroid, cube/2da/3d/1da
//   bias/offset/lod, RG11B10Float/RGB10A2Unorm/RGBA32Uint/Sint, depth gather_compare+offset,
//   3D buffer->tex stride blit, mip-to-mip blit, packed/normalized vertex formats,
//   u32 indexed neg baseVertex, SourceAlphaSaturated/BlendAlpha, depth bias slope+clamp,
//   2-sided stencil, multi-scissor/viewport, 3-pass load/store preserve, MSAA4 depth resolve,
//   simd_ballot/min/max, device/tg atomic CAS loops, 64-bit mul/shift, tg 64-thread reduce,
//   indirect compute dispatch, unaligned compute buffer offsets, 2-pass Gaussian blur,
//   and E2E 2-pass Deferred G-Buffer + Blinn-Phong lighting.
// ============================================================================

static uint16_t f32_to_f16(float f) {
    uint32_t x = 0; memcpy(&x, &f, 4);
    uint32_t s = (x >> 16) & 0x8000u;
    int32_t e = (int32_t)((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = x & 0x7FFFFFu;
    if (e <= 0) return (uint16_t)s;
    if (e >= 31) return (uint16_t)(s | 0x7C00u);
    return (uint16_t)(s | ((uint32_t)e << 10) | (m >> 13));
}

static void run_wave12_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir,
                             const char *filter) {
    #define WANT12(name) (!filter || strcmp(filter, name) == 0)
    NSError *err = nil;

    // ---- 349: packed_float3 (12B) & packed_half3 (6B) SSBO reads ----
    if (WANT12("349_frag_packed_float3_half3_ssbo")) {
        float p3[8 * 3];
        uint16_t h3[8 * 3];
        for (int i = 0; i < 8; ++i) {
            p3[i*3+0] = (float)i / 7.0f;
            p3[i*3+1] = 1.0f - (float)i / 7.0f;
            p3[i*3+2] = 0.25f + (float)(i & 3) * 0.2f;
            h3[i*3+0] = f32_to_f16(0.2f + (float)i * 0.1f);
            h3[i*3+1] = f32_to_f16(0.9f - (float)i * 0.1f);
            h3[i*3+2] = f32_to_f16((float)(i & 1) * 0.8f + 0.1f);
        }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:p3 length:sizeof(p3) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:h3 length:sizeof(h3) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_packed3_ssbo_w12", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (b0 && b1 && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso];
            [enc setFragmentBuffer:b0 offset:0 atIndex:0];
            [enc setFragmentBuffer:b1 offset:0 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "349_frag_packed_float3_half3_ssbo", rt, W, H);
        }
    }

    // ---- 350: Nested struct with embedded arrays & padding ----
    if (WANT12("350_frag_struct_nested_arrays_ssbo")) {
        typedef struct __attribute__((aligned(16))) {
            float pts[6]; // float2[3] = 24B
            uint32_t tag; // 4B (off 24)
            float weight; // 4B (off 28)
            float tint[4];// 16B (off 32)
        } HostNestedW12;
        HostNestedW12 items[4];
        for (int i = 0; i < 4; ++i) {
            for (int j = 0; j < 3; ++j) {
                items[i].pts[j*2+0] = 0.15f + 0.25f * (float)j;
                items[i].pts[j*2+1] = 0.2f + 0.2f * (float)i;
            }
            items[i].tag = (uint32_t)(i + 1);
            items[i].weight = 0.3f + 0.15f * (float)i;
            items[i].tint[0] = (i == 0 || i == 3) ? 0.9f : 0.2f;
            items[i].tint[1] = (i == 1 || i == 2) ? 0.85f : 0.25f;
            items[i].tint[2] = (i == 2 || i == 3) ? 0.95f : 0.3f;
            items[i].tint[3] = 1.0f;
        }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:items length:sizeof(items) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_nested_struct_arr_w12", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (b0 && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentBuffer:b0 offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "350_frag_struct_nested_arrays_ssbo", rt, W, H);
        }
    }

    // ---- 351..352, 354..357: Simple fullscreen fragment tests ----
    struct { const char *name; NSString *fs; } simple_fs12[] = {
        {"351_frag_switch_fallthrough_nested",  @"fs_switch_neg_fall_w12"},
        {"352_frag_short_circuit_side_effects", @"fs_short_circuit_loop_w12"},
        {"354_frag_half_vec_swizzle_mix",       @"fs_half_vec_ops_w12"},
        {"355_frag_uint_vec_div_mod_shift",     @"fs_int4_div_mod_shift_w12"},
        {"356_frag_mat2x3_mat3x2_mat4x2",       @"fs_nonsq_mats_w12"},
        {"357_frag_discard_early_return_loop",  @"fs_discard_loop_ret_w12"},
    };
    for (size_t i = 0; i < sizeof(simple_fs12)/sizeof(simple_fs12[0]); ++i) {
        if (!WANT12(simple_fs12[i].name)) continue;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", simple_fs12[i].fs, MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.1, 0.15, 0.2, 1.0)];
            [enc setRenderPipelineState:pso];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, simple_fs12[i].name, rt, W, H);
        }
    }

    // ---- 353: isnan, isinf, isfinite, signbit, copysign ----
    if (WANT12("353_frag_fp_classify_isnan_isinf")) {
        uint32_t bits[6] = {
            0x00000000u, // +0.0
            0x80000000u, // -0.0
            0x3F800000u, // +1.0
            0xBF800000u, // -1.0
            0x7F800000u, // +inf
            0x7FC00000u, // qNaN
        };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:bits length:sizeof(bits) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_fp_classify_w12", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (b0 && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentBuffer:b0 offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "353_frag_fp_classify_isnan_isinf", rt, W, H);
        }
    }

    // ---- 358: flat + center_no_perspective + centroid_perspective + center_perspective ----
    if (WANT12("358_frag_flat_nopersp_centroid_all")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_interp_all_w12", @"fs_interp_all_w12", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [enc setRenderPipelineState:pso];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "358_frag_flat_nopersp_centroid_all", rt, W, H);
        }
    }

    // ---- 359: texturecube sample level 0 vs level 2 ----
    if (WANT12("359_tex_cube_sample_bias_and_lod")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:td];
        for (int f = 0; f < 6; ++f) {
            for (int m = 0; m < 3; ++m) {
                int sz = 16 >> m;
                uint8_t *b = (uint8_t *)malloc((size_t)(sz * sz * 4));
                for (int y = 0; y < sz; ++y)
                    for (int x = 0; x < sz; ++x) {
                        int o = (y * sz + x) * 4;
                        b[o+0] = (uint8_t)(m * 100 + 30);
                        b[o+1] = (uint8_t)(f * 40 + (x * 40) / (sz > 1 ? sz - 1 : 1));
                        b[o+2] = (uint8_t)(255 - m * 80);
                        b[o+3] = 255;
                    }
                [cube replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)sz, (NSUInteger)sz) mipmapLevel:(NSUInteger)m slice:(NSUInteger)f withBytes:b bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
                free(b);
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_cube_bias_lod_w12", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (cube && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:cube atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "359_tex_cube_sample_bias_and_lod", rt, W, H);
        }
    }

    // ---- 360: texture2d_array sample with bias & offset ----
    if (WANT12("360_tex_2d_array_sample_bias_offset")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 2; td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:td];
        for (int sl = 0; sl < 2; ++sl) {
            for (int m = 0; m < 4; ++m) {
                int sz = 32 >> m;
                uint8_t *b = (uint8_t *)malloc((size_t)(sz * sz * 4));
                for (int y = 0; y < sz; ++y)
                    for (int x = 0; x < sz; ++x) {
                        int o = (y * sz + x) * 4;
                        b[o+0] = (uint8_t)(40 + m * 60);
                        b[o+1] = (uint8_t)((x * 240) / (sz > 1 ? sz - 1 : 1));
                        b[o+2] = (uint8_t)(sl ? 220 : 60);
                        b[o+3] = 255;
                    }
                [arr replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)sz, (NSUInteger)sz) mipmapLevel:(NSUInteger)m slice:(NSUInteger)sl withBytes:b bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
                free(b);
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_2da_bias_off_w12", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (arr && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:arr atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "360_tex_2d_array_sample_bias_offset", rt, W, H);
        }
    }

    // ---- 361: texture3d sample with bias & 3D offset ----
    if (WANT12("361_tex_3d_sample_bias_offset")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 8; td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:td];
        for (int m = 0; m < 3; ++m) {
            int sw = 16 >> m, sh = 16 >> m, sd3 = 8 >> m;
            uint8_t *b = (uint8_t *)malloc((size_t)(sw * sh * sd3 * 4));
            for (int z = 0; z < sd3; ++z)
                for (int y = 0; y < sh; ++y)
                    for (int x = 0; x < sw; ++x) {
                        int o = ((z * sh + y) * sw + x) * 4;
                        b[o+0] = (uint8_t)(40 + m * 80);
                        b[o+1] = (uint8_t)((x * 240) / (sw > 1 ? sw - 1 : 1));
                        b[o+2] = (uint8_t)((y * 240) / (sh > 1 ? sh - 1 : 1));
                        b[o+3] = 255;
                    }
            [t3d replaceRegion:MTLRegionMake3D(0, 0, 0, (NSUInteger)sw, (NSUInteger)sh, (NSUInteger)sd3) mipmapLevel:(NSUInteger)m slice:0 withBytes:b bytesPerRow:(NSUInteger)(sw*4) bytesPerImage:(NSUInteger)(sw*sh*4)];
            free(b);
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_3d_bias_off_w12", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (t3d && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:t3d atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "361_tex_3d_sample_bias_offset", rt, W, H);
        }
    }

    // ---- 362: texture1d_array sample + read + query ----
    if (WANT12("362_tex_1d_array_sample_read")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1a = [dev newTextureWithDescriptor:td];
        for (int sl = 0; sl < 4; ++sl) {
            uint8_t row[16 * 4];
            for (int x = 0; x < 16; ++x) {
                row[x*4+0] = (uint8_t)(x * 16);
                row[x*4+1] = (uint8_t)(sl * 70 + 20);
                row[x*4+2] = (uint8_t)(240 - x * 14);
                row[x*4+3] = 255;
            }
            [t1a replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 slice:(NSUInteger)sl withBytes:row bytesPerRow:64 bytesPerImage:64];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_1da_ops_w12", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (t1a && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:t1a atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "362_tex_1d_array_sample_read", rt, W, H);
        }
    }

    // ---- 363: RG11B10Float HDR render target with alpha blend + sample ----
    if (WANT12("363_tex_r11g11b10float_rt_blend")) {
        id<MTLTexture> hdr = make_tex2d(dev, MTLPixelFormatRG11B10Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_color_uv"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRG11B10Float;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_plain", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (hdr && rt && p1 && p2 && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(hdr, 0.1, 0.2, 0.15, 1.0)];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:hdr atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "363_tex_r11g11b10float_rt_blend", rt, W, H);
        }
    }

    // ---- 364: RGB10A2Unorm render target write + sample ----
    if (WANT12("364_tex_rgb10a2unorm_rt_sample")) {
        id<MTLTexture> t10 = make_tex2d(dev, MTLPixelFormatRGB10A2Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_color_uv", MTLPixelFormatRGB10A2Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_plain", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (t10 && rt && p1 && p2 && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t10, 0, 0, 0, 1)];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:t10 atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "364_tex_rgb10a2unorm_rt_sample", rt, W, H);
        }
    }

    // ---- 365: RGBA32Uint & RGBA32Sint compute write + fragment read ----
    if (WANT12("365_tex_rgba32uint_sint_read_write")) {
        id<MTLTexture> tu = make_tex2d(dev, MTLPixelFormatRGBA32Uint, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> ts = make_tex2d(dev, MTLPixelFormatRGBA32Sint, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_write_u32_s32_tex_w12"] error:&err];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_u32_s32_tex_w12", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (tu && ts && rt && cps && pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tu atIndex:0]; [ce setTexture:ts atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:tu atIndex:0]; [re setFragmentTexture:ts atIndex:1];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "365_tex_rgba32uint_sint_read_write", rt, W, H);
        }
    }

    // ---- 366: depth2d.gather_compare with offset ----
    if (WANT12("366_tex_depth_gather_compare_offset")) {
        id<MTLTexture> dp = make_tex2d(dev, MTLPixelFormatDepth32Float, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        float dpx[16 * 16];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x)
                dpx[y * 16 + x] = ((x + y) < 16) ? 0.25f : 0.75f;
        [dp replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:dpx bytesPerRow:16 * 4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> cs = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_depth_gather_cmp_off_w12", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (dp && cs && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:dp atIndex:0]; [enc setFragmentSamplerState:cs atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "366_tex_depth_gather_compare_offset", rt, W, H);
        }
    }

    // ---- 367: Blit copyFromBuffer:toTexture:3D with padded row/image stride ----
    if (WANT12("367_blit_copy_buf_to_tex_3d_stride")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:td];
        const NSUInteger rowStride = 64;   // 8*4=32, padded to 64
        const NSUInteger imgStride = 64 * 10; // 8 rows, padded to 10 rows
        uint8_t *src = (uint8_t *)calloc(imgStride * 8, 1);
        for (int z = 0; z < 8; ++z)
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    size_t o = (size_t)z * imgStride + (size_t)y * rowStride + (size_t)x * 4;
                    src[o+0] = (uint8_t)(x * 36); src[o+1] = (uint8_t)(y * 36); src[o+2] = (uint8_t)(z * 36); src[o+3] = 255;
                }
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:imgStride * 8 options:MTLResourceStorageModeShared];
        free(src);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_tex3d_w11", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (t3d && sb && rt && pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:rowStride sourceBytesPerImage:imgStride sourceSize:MTLSizeMake(8, 8, 8)
                     toTexture:t3d destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [be endEncoding];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:t3d atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "367_blit_copy_buf_to_tex_3d_stride", rt, W, H);
        }
    }

    // ---- 368: Blit copyFromTexture mip1 -> mip0 non-zero origin ----
    if (WANT12("368_blit_copy_tex_to_tex_mip_offset")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td];
        uint8_t m1[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                m1[o+0] = (uint8_t)(x * 16); m1[o+1] = (uint8_t)(y * 16); m1[o+2] = 200; m1[o+3] = 255;
            }
        [src replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:1 withBytes:m1 bytesPerRow:64];
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_plain", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (src && dst && rt && pso && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> clr = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(dst, 0.1, 0.2, 0.3, 1.0)];
            [clr endEncoding];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromTexture:src sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(2, 2, 0) sourceSize:MTLSizeMake(12, 12, 1)
                      toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(10, 10, 0)];
            [be endEncoding];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:dst atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "368_blit_copy_tex_to_tex_mip_offset", rt, W, H);
        }
    }

    // ---- 369: Vertex format UInt1010102Normalized & Int1010102Normalized ----
    if (WANT12("369_vtx_format_int1010102_norm")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUInt1010102Normalized; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatInt1010102Normalized;  vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = 16; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_vtx_norm_w12", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        typedef struct { float x, y; uint32_t u10; uint32_t s10; } V10;
        uint32_t p_u0 = (1023u) | (512u << 10) | (256u << 20) | (3u << 30);
        uint32_t p_u1 = (256u)  | (1023u << 10) | (768u << 20) | (3u << 30);
        uint32_t p_s0 = (511u) | ((((uint32_t)(-256)) & 1023u) << 10) | (256u << 20) | (1u << 30);
        uint32_t p_s1 = ((((uint32_t)(-256)) & 1023u)) | (511u << 10) | (511u << 20) | (1u << 30);
        V10 vs[6] = {
            {-0.8f,-0.8f,p_u0,p_s0}, { 0.8f,-0.8f,p_u1,p_s0}, { 0.8f, 0.8f,p_u1,p_s1},
            {-0.8f,-0.8f,p_u0,p_s0}, { 0.8f, 0.8f,p_u1,p_s1}, {-0.8f, 0.8f,p_u0,p_s1},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        if (pso && rt && vb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "369_vtx_format_int1010102_norm", rt, W, H);
        }
    }

    // ---- 370: Vertex format UShort4Normalized & Short4Normalized ----
    if (WANT12("370_vtx_format_ushort_short_norm")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUShort4Normalized; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatShort4Normalized;  vd.attributes[2].offset = 16; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = 24; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_vtx_norm_w12", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        typedef struct { float x, y; uint16_t u[4]; int16_t s[4]; } V16;
        V16 vs[6] = {
            {-0.8f,-0.8f, {65535,16384,32768,65535}, { 32767,-16384, 8192,32767}},
            { 0.8f,-0.8f, {16384,65535,32768,65535}, {-16384, 32767, 8192,32767}},
            { 0.8f, 0.8f, {16384,32768,65535,65535}, {-16384, 16384,32767,32767}},
            {-0.8f,-0.8f, {65535,16384,32768,65535}, { 32767,-16384, 8192,32767}},
            { 0.8f, 0.8f, {16384,32768,65535,65535}, {-16384, 16384,32767,32767}},
            {-0.8f, 0.8f, {49152,49152,16384,65535}, { 16384, 16384,-8192,32767}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        if (pso && rt && vb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "370_vtx_format_ushort_short_norm", rt, W, H);
        }
    }

    // ---- 371: Vertex format Half2, Half4, Char4Normalized ----
    if (WANT12("371_vtx_format_half2_half4_uchar4")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatHalf2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatHalf4; vd.attributes[1].offset = 4; vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar4Normalized; vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = 16; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_vtx_norm_w12", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        typedef struct { uint16_t p[2]; uint16_t h[4]; int8_t c[4]; } VH;
        VH vs[6] = {
            {{f32_to_f16(-0.8f),f32_to_f16(-0.8f)}, {f32_to_f16(0.9f),f32_to_f16(0.2f),f32_to_f16(0.1f),f32_to_f16(1.0f)}, { 100,-64, 32,127}},
            {{f32_to_f16( 0.8f),f32_to_f16(-0.8f)}, {f32_to_f16(0.2f),f32_to_f16(0.9f),f32_to_f16(0.3f),f32_to_f16(1.0f)}, { -64,100, 32,127}},
            {{f32_to_f16( 0.8f),f32_to_f16( 0.8f)}, {f32_to_f16(0.2f),f32_to_f16(0.3f),f32_to_f16(0.9f),f32_to_f16(1.0f)}, {  32, 32,127,127}},
            {{f32_to_f16(-0.8f),f32_to_f16(-0.8f)}, {f32_to_f16(0.9f),f32_to_f16(0.2f),f32_to_f16(0.1f),f32_to_f16(1.0f)}, { 100,-64, 32,127}},
            {{f32_to_f16( 0.8f),f32_to_f16( 0.8f)}, {f32_to_f16(0.2f),f32_to_f16(0.3f),f32_to_f16(0.9f),f32_to_f16(1.0f)}, {  32, 32,127,127}},
            {{f32_to_f16(-0.8f),f32_to_f16( 0.8f)}, {f32_to_f16(0.8f),f32_to_f16(0.8f),f32_to_f16(0.2f),f32_to_f16(1.0f)}, {  80, 80,-32,127}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        if (pso && rt && vb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "371_vtx_format_half2_half4_uchar4", rt, W, H);
        }
    }

    // ---- 372: Indexed u32 + negative baseVertex + baseInstance + indexBufferOffset ----
    if (WANT12("372_vtx_indexed_u32_neg_base_vtx")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_idx_base_w8", @"fs_passthrough", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        typedef struct { float x, y; float c[4]; } IV;
        IV vs[4] = {
            {-0.35f,-0.35f, {0.9f,0.2f,0.2f,1}}, { 0.35f,-0.35f, {0.2f,0.9f,0.2f,1}},
            { 0.35f, 0.35f, {0.2f,0.3f,0.95f,1}}, {-0.35f, 0.35f, {0.95f,0.85f,0.2f,1}},
        };
        uint32_t idx[8] = { 99, 99, 5, 6, 7, 5, 7, 8 }; // offset 8B, baseVertex=-5 -> 0,1,2,0,2,3
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        if (pso && rt && vb && ib) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32
                           indexBuffer:ib indexBufferOffset:8 instanceCount:2 baseVertex:-5 baseInstance:1];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "372_vtx_indexed_u32_neg_base_vtx", rt, W, H);
        }
    }

    // ---- 373: Blend SourceAlphaSaturated + BlendAlpha + OneMinusBlendAlpha ----
    if (WANT12("373_rp_blend_src_alpha_saturate")) {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w8"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlphaSaturated;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorBlendAlpha;
        pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
        pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLRenderPipelineState> pvis = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_vis_rgba_alpha_w10", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pso && pvis && t && rt && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0.3, 0.4, 0.5, 0.6)];
            [e1 setRenderPipelineState:pso]; [e1 setBlendColorRed:0.2f green:0.3f blue:0.4f alpha:0.5f];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:pvis]; [e2 setFragmentTexture:t atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "373_rp_blend_src_alpha_saturate", rt, W, H);
        }
    }

    // ---- 374: Depth bias + slopeScale + clamp ----
    if (WANT12("374_rp_depth_bias_slope_clamp")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, vd);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLessEqual; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLTexture> dp = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        typedef struct { float p[4]; float c[4]; } MV;
        MV q1[6] = {
            {{-0.8f,-0.8f,0.5f,1},{0.85f,0.2f,0.2f,1}}, {{ 0.8f,-0.8f,0.5f,1},{0.85f,0.2f,0.2f,1}}, {{ 0.8f, 0.8f,0.5f,1},{0.85f,0.2f,0.2f,1}},
            {{-0.8f,-0.8f,0.5f,1},{0.85f,0.2f,0.2f,1}}, {{ 0.8f, 0.8f,0.5f,1},{0.85f,0.2f,0.2f,1}}, {{-0.8f, 0.8f,0.5f,1},{0.85f,0.2f,0.2f,1}},
        };
        MV q2[6] = {
            {{-0.6f,-0.6f,0.505f,1},{0.2f,0.9f,0.3f,1}}, {{ 0.0f,-0.6f,0.505f,1},{0.2f,0.9f,0.3f,1}}, {{ 0.0f, 0.6f,0.505f,1},{0.2f,0.9f,0.3f,1}},
            {{-0.6f,-0.6f,0.505f,1},{0.2f,0.9f,0.3f,1}}, {{ 0.0f, 0.6f,0.505f,1},{0.2f,0.9f,0.3f,1}}, {{-0.6f, 0.6f,0.505f,1},{0.2f,0.9f,0.3f,1}},
        };
        MV q3[6] = {
            {{ 0.05f,-0.6f,0.495f,1},{0.2f,0.4f,0.95f,1}}, {{ 0.65f,-0.6f,0.495f,1},{0.2f,0.4f,0.95f,1}}, {{ 0.65f, 0.6f,0.495f,1},{0.2f,0.4f,0.95f,1}},
            {{ 0.05f,-0.6f,0.495f,1},{0.2f,0.4f,0.95f,1}}, {{ 0.65f, 0.6f,0.495f,1},{0.2f,0.4f,0.95f,1}}, {{ 0.05f, 0.6f,0.495f,1},{0.2f,0.4f,0.95f,1}},
        };
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b3 = [dev newBufferWithBytes:q3 length:sizeof(q3) options:MTLResourceStorageModeShared];
        if (pso && dss && dp && rt && b1 && b2 && b3) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
            rp.depthAttachment.texture = dp; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:pso]; [e setDepthStencilState:dss];
            [e setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
            [e setVertexBuffer:b1 offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            // Large negative bias pulls q2 (0.505) in front of q1 (0.5)
            [e setDepthBias:-500000.0f slopeScale:0.0f clamp:-0.02f];
            [e setVertexBuffer:b2 offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            // Large positive bias pushes q3 (0.495) behind q1 (0.5)
            [e setDepthBias:500000.0f slopeScale:0.0f clamp:0.02f];
            [e setVertexBuffer:b3 offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "374_rp_depth_bias_slope_clamp", rt, W, H);
        }
    }

    // ---- 375: 2-sided stencil (independent front/back ops + front/back refs) ----
    if (WANT12("375_rp_stencil_2sided_cw_ccw")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float_Stencil8, 1, vd);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.backFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.backFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        id<MTLDepthStencilState> dss2 = [dev newDepthStencilStateWithDescriptor:d2];
        typedef struct { float p[4]; float c[4]; } MV;
        // Left quad CCW (front when frontFacingWinding=CCW), right quad CW (back)
        MV q_lr[12] = {
            {{-0.8f,-0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{-0.1f,-0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{-0.1f, 0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}},
            {{-0.8f,-0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{-0.1f, 0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{-0.8f, 0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}},
            {{ 0.1f,-0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{ 0.8f, 0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{ 0.8f,-0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}},
            {{ 0.1f,-0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{ 0.1f, 0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{ 0.8f, 0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}},
        };
        MV q_full[6] = {
            {{-0.9f,-0.9f,0.5f,1},{0.9f,0.2f,0.2f,1}}, {{ 0.9f,-0.9f,0.5f,1},{0.9f,0.2f,0.2f,1}}, {{ 0.9f, 0.9f,0.5f,1},{0.9f,0.2f,0.2f,1}},
            {{-0.9f,-0.9f,0.5f,1},{0.9f,0.2f,0.2f,1}}, {{ 0.9f, 0.9f,0.5f,1},{0.9f,0.2f,0.2f,1}}, {{-0.9f, 0.9f,0.5f,1},{0.9f,0.2f,0.2f,1}},
        };
        MV q_full2[6] = {
            {{-0.9f,-0.9f,0.5f,1},{0.2f,0.9f,0.3f,1}}, {{ 0.9f,-0.9f,0.5f,1},{0.2f,0.9f,0.3f,1}}, {{ 0.9f, 0.9f,0.5f,1},{0.2f,0.9f,0.3f,1}},
            {{-0.9f,-0.9f,0.5f,1},{0.2f,0.9f,0.3f,1}}, {{ 0.9f, 0.9f,0.5f,1},{0.2f,0.9f,0.3f,1}}, {{-0.9f, 0.9f,0.5f,1},{0.2f,0.9f,0.3f,1}},
        };
        id<MTLBuffer> blr = [dev newBufferWithBytes:q_lr length:sizeof(q_lr) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bf1 = [dev newBufferWithBytes:q_full length:sizeof(q_full) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bf2 = [dev newBufferWithBytes:q_full2 length:sizeof(q_full2) options:MTLResourceStorageModeShared];
        if (pso && ds && rt && dss1 && dss2) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
            rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 0;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:pso]; [e setFrontFacingWinding:MTLWindingCounterClockwise]; [e setCullMode:MTLCullModeNone];
            [e setDepthStencilState:dss1]; [e setStencilFrontReferenceValue:3 backReferenceValue:7];
            [e setVertexBuffer:blr offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
            [e setDepthStencilState:dss2]; [e setStencilReferenceValue:3];
            [e setVertexBuffer:bf1 offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e setStencilReferenceValue:7];
            [e setVertexBuffer:bf2 offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "375_rp_stencil_2sided_cw_ccw", rt, W, H);
        }
    }

    // ---- 376: Multi-scissor & multi-viewport dynamic changes in one encoder ----
    if (WANT12("376_rp_scissor_multi_draw_clip")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_color_uv", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [e setRenderPipelineState:pso];
            MTLViewport vps[4] = {
                {0, 0, 32, 32, 0, 1}, {32, 0, 32, 32, 0, 1},
                {0, 32, 32, 32, 0, 1}, {32, 32, 32, 32, 0, 1},
            };
            MTLScissorRect scs[4] = {
                {4, 4, 24, 24}, {36, 4, 20, 24},
                {4, 36, 24, 20}, {36, 36, 24, 24},
            };
            for (int k = 0; k < 4; ++k) {
                [e setViewport:vps[k]]; [e setScissorRect:scs[k]];
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "376_rp_scissor_multi_draw_clip", rt, W, H);
        }
    }

    // ---- 377: 3-pass color + depth Load/Store preservation ----
    if (WANT12("377_rp_load_store_preserve_3pass")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, vd);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLTexture> dp = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        typedef struct { float p[4]; float c[4]; } MV;
        MV q0[6] = { {{-0.8f,-0.8f,0.5f,1},{0.9f,0.2f,0.2f,1}}, {{ 0.2f,-0.8f,0.5f,1},{0.9f,0.2f,0.2f,1}}, {{ 0.2f, 0.2f,0.5f,1},{0.9f,0.2f,0.2f,1}}, {{-0.8f,-0.8f,0.5f,1},{0.9f,0.2f,0.2f,1}}, {{ 0.2f, 0.2f,0.5f,1},{0.9f,0.2f,0.2f,1}}, {{-0.8f, 0.2f,0.5f,1},{0.9f,0.2f,0.2f,1}} };
        MV q1[6] = { {{-0.2f,-0.2f,0.7f,1},{0.2f,0.9f,0.3f,1}}, {{ 0.8f,-0.2f,0.7f,1},{0.2f,0.9f,0.3f,1}}, {{ 0.8f, 0.8f,0.7f,1},{0.2f,0.9f,0.3f,1}}, {{-0.2f,-0.2f,0.7f,1},{0.2f,0.9f,0.3f,1}}, {{ 0.8f, 0.8f,0.7f,1},{0.2f,0.9f,0.3f,1}}, {{-0.2f, 0.8f,0.7f,1},{0.2f,0.9f,0.3f,1}} };
        MV q2[6] = { {{-0.5f,-0.5f,0.3f,1},{0.2f,0.4f,0.95f,1}}, {{ 0.5f,-0.5f,0.3f,1},{0.2f,0.4f,0.95f,1}}, {{ 0.5f, 0.5f,0.3f,1},{0.2f,0.4f,0.95f,1}}, {{-0.5f,-0.5f,0.3f,1},{0.2f,0.4f,0.95f,1}}, {{ 0.5f, 0.5f,0.3f,1},{0.2f,0.4f,0.95f,1}}, {{-0.5f, 0.5f,0.3f,1},{0.2f,0.4f,0.95f,1}} };
        id<MTLBuffer> bs[3] = {
            [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared],
            [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared],
            [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared],
        };
        if (pso && dss && dp && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (int p = 0; p < 3; ++p) {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt;
                rp.colorAttachments[0].loadAction = (p == 0) ? MTLLoadActionClear : MTLLoadActionLoad;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.1, 1.0);
                rp.depthAttachment.texture = dp;
                rp.depthAttachment.loadAction = (p == 0) ? MTLLoadActionClear : MTLLoadActionLoad;
                rp.depthAttachment.storeAction = MTLStoreActionStore;
                rp.depthAttachment.clearDepth = 1.0;
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                [e setRenderPipelineState:pso]; [e setDepthStencilState:dss];
                [e setVertexBuffer:bs[p] offset:0 atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [e endEncoding];
            }
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "377_rp_load_store_preserve_3pass", rt, W, H);
        }
    }

    // ---- 378: MSAA 4x render pass with 4x MSAA depth + resolve ----
    if (WANT12("378_rp_msaa4_depth_resolve")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 4, vd);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLTexture> ms_col = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 4);
        id<MTLTexture> ms_dep = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 4);
        id<MTLTexture> res_rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        typedef struct { float p[4]; float c[4]; } MV;
        MV tris[12] = {
            {{-0.75f,-0.75f,0.2f,1},{0.9f,0.2f,0.2f,1}}, {{ 0.5f,-0.75f,0.8f,1},{0.9f,0.2f,0.2f,1}}, {{ 0.5f, 0.5f,0.8f,1},{0.9f,0.2f,0.2f,1}},
            {{-0.75f,-0.75f,0.2f,1},{0.9f,0.2f,0.2f,1}}, {{ 0.5f, 0.5f,0.8f,1},{0.9f,0.2f,0.2f,1}}, {{-0.75f, 0.5f,0.2f,1},{0.9f,0.2f,0.2f,1}},
            {{-0.5f,-0.5f,0.8f,1},{0.2f,0.85f,0.3f,1}}, {{ 0.75f,-0.5f,0.2f,1},{0.2f,0.85f,0.3f,1}}, {{ 0.75f, 0.75f,0.2f,1},{0.2f,0.85f,0.3f,1}},
            {{-0.5f,-0.5f,0.8f,1},{0.2f,0.85f,0.3f,1}}, {{ 0.75f, 0.75f,0.2f,1},{0.2f,0.85f,0.3f,1}}, {{-0.5f, 0.75f,0.8f,1},{0.2f,0.85f,0.3f,1}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        if (pso && dss && ms_col && ms_dep && res_rt && vb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = ms_col; rp.colorAttachments[0].resolveTexture = res_rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.12, 1.0);
            rp.depthAttachment.texture = ms_dep; rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:pso]; [e setDepthStencilState:dss];
            [e setVertexBuffer:vb offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "378_rp_msaa4_depth_resolve", res_rt, W, H);
        }
    }

    // ---- 379: simd_ballot, simd_all, simd_any ----
    if (WANT12("379_comp_simd_ballot_all_equal")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_ballot_w12"] error:&err];
        id<MTLBuffer> outb = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        if (cps && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps]; [e setBuffer:outb offset:0 atIndex:0];
            [e dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "379_comp_simd_ballot_all_equal", outb, 16);
        }
    }

    // ---- 380: simd_min / simd_max on float, int, uint ----
    if (WANT12("380_comp_simd_min_max_f32_i32")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_minmax_w12"] error:&err];
        id<MTLBuffer> outb = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        if (cps && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps]; [e setBuffer:outb offset:0 atIndex:0];
            [e dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "380_comp_simd_min_max_f32_i32", outb, 16);
        }
    }

    // ---- 381: Lock-free device atomic CAS loop (float atomic add) ----
    if (WANT12("381_comp_atomic_cmpxchg_loop_f32")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_atomic_cas_f32_w12"] error:&err];
        uint32_t zero = 0;
        id<MTLBuffer> acc = [dev newBufferWithBytes:&zero length:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        if (cps && acc && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps]; [e setBuffer:acc offset:0 atIndex:0]; [e setBuffer:outb offset:0 atIndex:1];
            [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "381_comp_atomic_cmpxchg_loop_f32", outb, 1);
        }
    }

    // ---- 382: threadgroup atomic CAS + fetch_and/or/xor ----
    if (WANT12("382_comp_atomic_tg_cmpxchg_and_or")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_atomic_tg_cas_bit_w12"] error:&err];
        id<MTLBuffer> outb = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        if (cps && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps]; [e setBuffer:outb offset:0 atIndex:0];
            [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "382_comp_atomic_tg_cmpxchg_and_or", outb, 4);
        }
    }

    // ---- 383: 64-bit ulong/long mul, shifts, bitops ----
    if (WANT12("383_comp_int64_mul_shift_bitops")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_int64_mul_shift_w12"] error:&err];
        uint64_t a[16], b[16];
        for (uint64_t i = 0; i < 16; ++i) {
            a[i] = 0x8000000100000003ULL + i * 0x100000007ULL;
            b[i] = 0x0000000200000005ULL + i * 0x300000011ULL;
        }
        id<MTLBuffer> ba = [dev newBufferWithBytes:a length:sizeof(a) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithBytes:b length:sizeof(b) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        if (cps && ba && bb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps]; [e setBuffer:ba offset:0 atIndex:0]; [e setBuffer:bb offset:0 atIndex:1]; [e setBuffer:outb offset:0 atIndex:2];
            [e dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "383_comp_int64_mul_shift_bitops", outb, 32);
        }
    }

    // ---- 384: 64-thread tree reduction in threadgroup float[64] ----
    if (WANT12("384_comp_tg_parallel_reduce_64")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_tg_reduce64_w12"] error:&err];
        float vals[64];
        for (int i = 0; i < 64; ++i) vals[i] = (float)(i + 1) * 0.25f;
        id<MTLBuffer> inb = [dev newBufferWithBytes:vals length:sizeof(vals) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        if (cps && inb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps]; [e setBuffer:inb offset:0 atIndex:0]; [e setBuffer:outb offset:0 atIndex:1];
            [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "384_comp_tg_parallel_reduce_64", outb, 1);
        }
    }

    // ---- 385: Indirect compute dispatch chain ----
    if (WANT12("385_comp_indirect_dispatch_chain")) {
        id<MTLComputePipelineState> c1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_fill_indirect_w12"] error:&err];
        id<MTLComputePipelineState> c2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_indirect_worker_w12"] error:&err];
        id<MTLBuffer> ind = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        if (c1 && c2 && ind && outb) {
            memset([outb contents], 0, 64 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
            [e1 setComputePipelineState:c1]; [e1 setBuffer:ind offset:0 atIndex:0];
            [e1 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [e1 endEncoding];
            id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
            [e2 setComputePipelineState:c2]; [e2 setBuffer:outb offset:0 atIndex:0];
            [e2 dispatchThreadgroupsWithIndirectBuffer:ind indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
            [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "385_comp_indirect_dispatch_chain", outb, 64);
        }
    }

    // ---- 386: Unaligned compute buffer offsets (4B, 12B, 20B, 260B) ----
    if (WANT12("386_comp_buffer_offset_unaligned4")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_buf_offset_w12"] error:&err];
        uint32_t data[128];
        for (uint32_t i = 0; i < 128; ++i) data[i] = i * 17u + 5u;
        id<MTLBuffer> sb = [dev newBufferWithBytes:data length:sizeof(data) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        if (cps && sb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps];
            [e setBuffer:sb offset:4 atIndex:0]; [e setBuffer:sb offset:20 atIndex:1]; [e setBuffer:outb offset:0 atIndex:2];
            [e dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [e setBufferOffset:12 atIndex:0]; [e setBufferOffset:260 atIndex:1]; [e setBufferOffset:64 atIndex:2];
            [e dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "386_comp_buffer_offset_unaligned4", outb, 32);
        }
    }

    // ---- 387: 2-pass separable 5-tap Gaussian blur ----
    if (WANT12("387_comp_2d_separable_gaussian")) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        uint8_t *px = (uint8_t *)malloc((size_t)(W * H * 4));
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                int o = (y * W + x) * 4;
                int chk = ((x / 8) ^ (y / 8)) & 1;
                px[o+0] = chk ? 240 : 20; px[o+1] = chk ? 60 : 200; px[o+2] = (uint8_t)(x * 4); px[o+3] = 255;
            }
        [t0 replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px bytesPerRow:(NSUInteger)(W * 4)];
        free(px);
        id<MTLComputePipelineState> ch = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_blur_h_w12"] error:&err];
        id<MTLComputePipelineState> cv = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_blur_v_w12"] error:&err];
        if (t0 && t1 && t2 && ch && cv) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
            [e1 setComputePipelineState:ch]; [e1 setTexture:t0 atIndex:0]; [e1 setTexture:t1 atIndex:1];
            [e1 dispatchThreadgroups:MTLSizeMake(W/8, H/8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [e1 endEncoding];
            id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
            [e2 setComputePipelineState:cv]; [e2 setTexture:t1 atIndex:0]; [e2 setTexture:t2 atIndex:1];
            [e2 dispatchThreadgroups:MTLSizeMake(W/8, H/8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "387_comp_2d_separable_gaussian", t2, W, H);
        }
    }

    // ---- 388: E2E 2-Pass Deferred G-Buffer + Blinn-Phong Lighting ----
    if (WANT12("388_e2e_deferred_gbuffer_lighting")) {
        id<MTLTexture> gAlb = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> gNrm = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> gDep = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt   = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd1.fragmentFunction = [lib newFunctionWithName:@"fs_gbuffer_w12"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd1.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_deferred_light_w12", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (gAlb && gNrm && gDep && rt && p1 && dss && p2 && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = gAlb; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[1].texture = gNrm; rp1.colorAttachments[1].loadAction = MTLLoadActionClear; rp1.colorAttachments[1].storeAction = MTLStoreActionStore;
            rp1.depthAttachment.texture = gDep; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionStore; rp1.depthAttachment.clearDepth = 0.75;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:p1]; [e1 setDepthStencilState:dss];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2];
            [e2 setFragmentTexture:gAlb atIndex:0]; [e2 setFragmentTexture:gNrm atIndex:1]; [e2 setFragmentTexture:gDep atIndex:2];
            [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "388_e2e_deferred_gbuffer_lighting", rt, W, H);
        }
    }

    #undef WANT12
}
