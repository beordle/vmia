// ============================================================================
// Wave 26 (909..948): 40 Metal->Vulkan differential tests
// ============================================================================

static id<MTLComputePipelineState> make_cpso_w26(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}

static void run_wave26_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir,
                             const char *w_filter) {
#define RUN_FSQ_W26(NAME, FNAME, BIND_BLOCK) do { \
    if (!w_filter || strstr(NAME, w_filter)) { \
        id<MTLTexture> _rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1); \
        id<MTLRenderPipelineState> _pso = make_pso(dev, lib, @"vs_fullscreen", @FNAME, MTLPixelFormatRGBA8Unorm, nil, nil); \
        id<MTLCommandBuffer> _cb = [queue commandBuffer]; \
        id<MTLRenderCommandEncoder> _enc = [_cb renderCommandEncoderWithDescriptor:make_rpd_clear(_rt, 0.05,0.05,0.1,1)]; \
        [_enc setRenderPipelineState:_pso]; \
        BIND_BLOCK; \
        [_enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; \
        [_enc endEncoding]; [_cb commit]; [_cb waitUntilCompleted]; \
        dump_tex2d_rgba8(out_dir, NAME, _rt, (uint32_t)W, (uint32_t)H); \
    } \
} while (0)

    // ---- 909..915: half vecs, hyperbolic, mulhi/madhi, narrow vec bitops/cmp, classify, geom ----
    RUN_FSQ_W26("909_frag_half234_arith_fma_mix", "fs_half_vecs_arith_w26", {});
    RUN_FSQ_W26("910_frag_hyperbolic_and_inv_trig", "fs_hyperbolic_w26", {});
    RUN_FSQ_W26("911_frag_int_uint_mulhi_madhi", "fs_mulhi_madhi_w26", {});
    RUN_FSQ_W26("912_frag_char_short_vec_bitops_shifts", "fs_narrow_vec_bitops_w26", {});
    RUN_FSQ_W26("913_frag_char_short_vec_cmp_select_clamp", "fs_narrow_vec_cmp_sel_w26", {});
    RUN_FSQ_W26("914_frag_float_isinf_isnan_signbit_copysign", "fs_float_classify_w26", {});
    RUN_FSQ_W26("915_frag_geom_reflect_refract_faceforward", "fs_geom_ops_w26", {});

    // ---- 916: Mixed [[flat]], [[center_no_perspective]], [[center_perspective]] on w!=1 quad ----
    if (!w_filter || strstr("916_frag_interp_flat_nopersp_persp_mix", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_interp_mix_w26", @"fs_interp_mix_w26", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "916_frag_interp_flat_nopersp_persp_mix", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 917: noinline helper with thread pointer out-params ----
    RUN_FSQ_W26("917_frag_noinline_thread_ptr_out_params", "fs_thread_out_param_w26", {});

    // ---- 918: setFragmentBufferOffset dynamic update across two draws ----
    if (!w_filter || strstr("918_frag_set_fragment_buffer_offset", w_filter)) {
        uint8_t raw[512];
        memset(raw, 0, sizeof(raw));
        float c0[4] = {0.9f, 0.2f, 0.2f, 1.0f};
        float c1[4] = {0.2f, 0.85f, 0.9f, 1.0f};
        memcpy(raw + 64, c0, sizeof(c0));
        memcpy(raw + 256, c1, sizeof(c1));
        id<MTLBuffer> buf = [dev newBufferWithBytes:raw length:sizeof(raw) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_buf_off_w26", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0,0,0,1)];
        [enc setRenderPipelineState:pso];
        [enc setFragmentBuffer:buf offset:64 atIndex:0];
        [enc setScissorRect:(MTLScissorRect){0, 0, W / 2, H}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setFragmentBufferOffset:256 atIndex:0];
        [enc setScissorRect:(MTLScissorRect){W / 2, 0, W / 2, H}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "918_frag_set_fragment_buffer_offset", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 919: Dynamic unaligned char/short/ushort buffer array indexing ----
    if (!w_filter || strstr("919_frag_subword_dynamic_array_indexing", w_filter)) {
        uint8_t u8[16]; int8_t s8[16]; uint16_t u16[16]; int16_t s16[16];
        for (int i = 0; i < 16; ++i) {
            u8[i] = (uint8_t)(i * 15 + 10);
            s8[i] = (int8_t)(i * 14 - 110);
            u16[i] = (uint16_t)(i * 20 + 15);
            s16[i] = (int16_t)(i * 18 - 140);
        }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:u8 length:sizeof(u8) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:s8 length:sizeof(s8) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:u16 length:sizeof(u16) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b3 = [dev newBufferWithBytes:s16 length:sizeof(s16) options:MTLResourceStorageModeShared];
        RUN_FSQ_W26("919_frag_subword_dynamic_array_indexing", "fs_subword_dyn_idx_w26", {
            [_enc setFragmentBuffer:b0 offset:0 atIndex:0];
            [_enc setFragmentBuffer:b1 offset:0 atIndex:1];
            [_enc setFragmentBuffer:b2 offset:0 atIndex:2];
            [_enc setFragmentBuffer:b3 offset:0 atIndex:3];
        });
    }

    // ---- 920: discard_fragment inside loop & switch ----
    RUN_FSQ_W26("920_frag_discard_in_loop_and_switch", "fs_discard_loop_switch_w26", {});

    // ---- 921: texture1d<float> sample, read, get_width ----
    if (!w_filter || strstr("921_tex_1d_sample_read_width", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td];
        uint8_t px[16 * 4];
        for (int x = 0; x < 16; ++x) {
            px[x*4+0] = (uint8_t)(x * 16 + 8); px[x*4+1] = (uint8_t)(255 - x * 14);
            px[x*4+2] = 120; px[x*4+3] = 255;
        }
        [t1 replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 withBytes:px bytesPerRow:0];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W26("921_tex_1d_sample_read_width", "fs_tex1d_w26", {
            [_enc setFragmentTexture:t1 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 922: texture1d_array<float> sample, read, get_width, get_array_size ----
    if (!w_filter || strstr("922_tex_1d_array_sample_read_size", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1a = [dev newTextureWithDescriptor:td];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            uint8_t px[16 * 4];
            for (int x = 0; x < 16; ++x) {
                px[x*4+0] = (uint8_t)(x * 15 + 10); px[x*4+1] = (uint8_t)(sl * 60 + 30);
                px[x*4+2] = 200; px[x*4+3] = 255;
            }
            [t1a replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:0 bytesPerImage:0];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W26("922_tex_1d_array_sample_read_size", "fs_tex1da_w26", {
            [_enc setFragmentTexture:t1a atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 923: Sampler MirrorClampToEdge & ClampToBorderColor ----
    if (!w_filter || strstr("923_tex_sampler_mirror_clamp_and_border", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                px[o+0] = (uint8_t)(x * 16 + 8); px[o+1] = (uint8_t)(y * 16 + 8);
                px[o+2] = 160; px[o+3] = 255;
            }
        [t replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16 * 4];
        MTLSamplerDescriptor *s0 = [MTLSamplerDescriptor new];
        s0.sAddressMode = MTLSamplerAddressModeMirrorClampToEdge; s0.tAddressMode = MTLSamplerAddressModeMirrorClampToEdge;
        s0.minFilter = MTLSamplerMinMagFilterNearest; s0.magFilter = MTLSamplerMinMagFilterNearest;
        MTLSamplerDescriptor *s1 = [MTLSamplerDescriptor new];
        s1.sAddressMode = MTLSamplerAddressModeClampToBorderColor; s1.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
        s1.borderColor = MTLSamplerBorderColorOpaqueBlack;
        s1.minFilter = MTLSamplerMinMagFilterNearest; s1.magFilter = MTLSamplerMinMagFilterNearest;
        MTLSamplerDescriptor *s2 = [MTLSamplerDescriptor new];
        s2.sAddressMode = MTLSamplerAddressModeClampToBorderColor; s2.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
        s2.borderColor = MTLSamplerBorderColorOpaqueWhite;
        s2.minFilter = MTLSamplerMinMagFilterNearest; s2.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp0 = [dev newSamplerStateWithDescriptor:s0];
        id<MTLSamplerState> smp1 = [dev newSamplerStateWithDescriptor:s1];
        id<MTLSamplerState> smp2 = [dev newSamplerStateWithDescriptor:s2];
        RUN_FSQ_W26("923_tex_sampler_mirror_clamp_and_border", "fs_smp_border_mirror_w26", {
            [_enc setFragmentTexture:t atIndex:0];
            [_enc setFragmentSamplerState:smp0 atIndex:0];
            [_enc setFragmentSamplerState:smp1 atIndex:1];
            [_enc setFragmentSamplerState:smp2 atIndex:2];
        });
    }

    // ---- 924: Sampler lodMinClamp & lodMaxClamp ----
    if (!w_filter || strstr("924_tex_sampler_lod_min_max_clamp", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 4, 1);
        uint8_t cols[4][3] = {{230, 30, 30}, {30, 230, 30}, {30, 50, 230}, {230, 210, 30}};
        for (uint32_t mip = 0; mip < 4; ++mip) {
            uint32_t sz = 32u >> mip;
            uint8_t px[32 * 32 * 4];
            for (uint32_t i = 0; i < sz * sz; ++i) {
                px[i*4+0] = cols[mip][0]; px[i*4+1] = cols[mip][1]; px[i*4+2] = cols[mip][2]; px[i*4+3] = 255;
            }
            [t replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:mip withBytes:px bytesPerRow:sz * 4];
        }
        MTLSamplerDescriptor *slo = [MTLSamplerDescriptor new];
        slo.mipFilter = MTLSamplerMipFilterNearest; slo.lodMinClamp = 1.0f; slo.lodMaxClamp = 3.0f;
        MTLSamplerDescriptor *shi = [MTLSamplerDescriptor new];
        shi.mipFilter = MTLSamplerMipFilterNearest; shi.lodMinClamp = 0.0f; shi.lodMaxClamp = 2.0f;
        id<MTLSamplerState> smpLo = [dev newSamplerStateWithDescriptor:slo];
        id<MTLSamplerState> smpHi = [dev newSamplerStateWithDescriptor:shi];
        RUN_FSQ_W26("924_tex_sampler_lod_min_max_clamp", "fs_smp_lod_clamp_w26", {
            [_enc setFragmentTexture:t atIndex:0];
            [_enc setFragmentSamplerState:smpLo atIndex:0];
            [_enc setFragmentSamplerState:smpHi atIndex:1];
        });
    }

    // ---- 925: Unnormalized sampler coordinates (normalizedCoordinates = NO) ----
    if (!w_filter || strstr("925_tex_sampler_unnormalized_coords", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                px[o+0] = (uint8_t)(x * 16 + 8); px[o+1] = (uint8_t)(y * 16 + 8);
                px[o+2] = (uint8_t)((x ^ y) * 16); px[o+3] = 255;
            }
        [t replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16 * 4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.normalizedCoordinates = NO;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W26("925_tex_sampler_unnormalized_coords", "fs_smp_unnorm_w26", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 926: texture2d<int> RGBA8Sint & RGBA16Sint read ----
    if (!w_filter || strstr("926_tex_2d_rgba8sint_rgba16sint_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Sint, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA16Sint, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        int8_t p0[16 * 16 * 4]; int16_t p1[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                p0[o+0] = (int8_t)(x * 14 - 110); p0[o+1] = (int8_t)(y * 14 - 110); p0[o+2] = (int8_t)((x - y) * 7); p0[o+3] = 127;
                p1[o+0] = (int16_t)(x * 40 - 300); p1[o+1] = (int16_t)(y * 50 - 400); p1[o+2] = (int16_t)((x + y) * 10 - 150); p1[o+3] = 1000;
            }
        [t0 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:p0 bytesPerRow:16 * 4];
        [t1 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:p1 bytesPerRow:16 * 8];
        RUN_FSQ_W26("926_tex_2d_rgba8sint_rgba16sint_read", "fs_tex2d_sint_read_w26", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 927: texture2d<uint> RGBA16Uint & RGBA32Uint read ----
    if (!w_filter || strstr("927_tex_2d_rgba16uint_rgba32uint_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA16Uint, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA32Uint, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint16_t p0[16 * 16 * 4]; uint32_t p1[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                p0[o+0] = (uint16_t)(x * 60 + 20); p0[o+1] = (uint16_t)(y * 60 + 20); p0[o+2] = (uint16_t)(x * 10 + y); p0[o+3] = 1000;
                p1[o+0] = (uint32_t)(x * 55 + 30); p1[o+1] = (uint32_t)(y * 55 + 30); p1[o+2] = (uint32_t)(x + y * 10); p1[o+3] = 1000;
            }
        [t0 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:p0 bytesPerRow:16 * 8];
        [t1 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:p1 bytesPerRow:16 * 16];
        RUN_FSQ_W26("927_tex_2d_rgba16uint_rgba32uint_read", "fs_tex2d_uint_read_w26", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 928: MTLTextureSwizzleChannels view (.bgra -> .gbr1) ----
    if (!w_filter || strstr("928_tex_2d_swizzle_channels_view", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                px[o+0] = (uint8_t)(x * 16 + 8); px[o+1] = (uint8_t)(y * 16 + 8); px[o+2] = 60; px[o+3] = 255;
            }
        [t replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16 * 4];
        MTLTextureSwizzleChannels sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleRed, MTLTextureSwizzleOne);
        id<MTLTexture> tv = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:sw];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W26("928_tex_2d_swizzle_channels_view", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:tv atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 929: Sub-mip & sub-slice texture view from 2D array ----
    if (!w_filter || strstr("929_tex_2d_array_sub_slice_mip_view", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.mipmapLevelCount = 2; td.arrayLength = 3;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t m1[8 * 8 * 4];
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) {
                int o = (y * 8 + x) * 4;
                m1[o+0] = (uint8_t)(x * 32 + 16); m1[o+1] = (uint8_t)(y * 32 + 16); m1[o+2] = 210; m1[o+3] = 255;
            }
        [ta replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:1 slice:2 withBytes:m1 bytesPerRow:8 * 4 bytesPerImage:8 * 8 * 4];
        id<MTLTexture> tv = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(1, 1) slices:NSMakeRange(2, 1)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W26("929_tex_2d_array_sub_slice_mip_view", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:tv atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 930: RG11B10Float & RGB10A2Unorm RTs + sample ----
    if (!w_filter || strstr("930_tex_rg11b10f_rgb10a2_rt_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRG11B10Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGB10A2Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatRG11B10Float, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatRGB10A2Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W26("930_tex_rg11b10f_rgb10a2_rt_and_sample", "fs_sample_pair_w26", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 931: Blit generateMipmapsForTexture + read mips ----
    if (!w_filter || strstr("931_blit_generate_mipmaps_2d", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 4, 1);
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                px[o+0] = (uint8_t)((x < 8) ? 240 : 40);
                px[o+1] = (uint8_t)((y < 8) ? 220 : 60);
                px[o+2] = 160; px[o+3] = 255;
            }
        [t replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16 * 4];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:t];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W26("931_blit_generate_mipmaps_2d", "fs_2d_read_mips_w24", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 932: Blit fillBuffer + copyFromBuffer with non-zero offsets ----
    if (!w_filter || strstr("932_blit_fill_and_copy_buffer_offsets", w_filter)) {
        id<MTLBuffer> bA = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        memset(bA.contents, 0, 128); memset(bB.contents, 0, 128);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl fillBuffer:bA range:NSMakeRange(0, 64) value:0x3A];
        [bl fillBuffer:bA range:NSMakeRange(64, 64) value:0xC5];
        [bl copyFromBuffer:bA sourceOffset:32 toBuffer:bB destinationOffset:16 size:64];
        [bl fillBuffer:bB range:NSMakeRange(80, 32) value:0x77];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "932_blit_fill_and_copy_buffer_offsets", bB, 32);
    }

    // ---- 933: Indirect non-indexed drawPrimitives:indirectBuffer: ----
    if (!w_filter || strstr("933_vtx_indirect_draw_primitives", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VCW26;
        VCW26 verts[3] = {
            {{-0.8f, -0.7f, 0}, {0.95f, 0.2f, 0.2f, 1}},
            {{ 0.8f, -0.7f, 0}, {0.2f, 0.95f, 0.3f, 1}},
            {{ 0.0f,  0.8f, 0}, {0.2f, 0.35f, 0.95f, 1}},
        };
        MTLDrawPrimitivesIndirectArguments args = {3, 1, 0, 0};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:&args length:sizeof(args) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VCW26);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_pos3_col_w25", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ib indirectBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "933_vtx_indirect_draw_primitives", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 934: Indirect indexed draw with baseVertex ----
    if (!w_filter || strstr("934_vtx_indirect_draw_indexed_basevtx", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VCW26;
        VCW26 verts[5] = {
            {{0,0,0},{0,0,0,1}}, {{0,0,0},{0,0,0,1}},
            {{-0.75f, -0.75f, 0}, {0.9f, 0.8f, 0.2f, 1}},
            {{ 0.75f, -0.75f, 0}, {0.2f, 0.85f, 0.9f, 1}},
            {{ 0.0f,   0.75f, 0}, {0.9f, 0.25f, 0.8f, 1}},
        };
        uint16_t idx[3] = {0, 1, 2};
        MTLDrawIndexedPrimitivesIndirectArguments args = {3, 1, 0, 2, 0};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> idxB = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLBuffer> indB = [dev newBufferWithBytes:&args length:sizeof(args) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VCW26);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_pos3_col_w25", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:idxB indexBufferOffset:0 indirectBuffer:indB indirectBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "934_vtx_indirect_draw_indexed_basevtx", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 935: setVertexBufferOffset between two draws with padded stride ----
    if (!w_filter || strstr("935_vtx_set_vertex_buffer_offset_stride", w_filter)) {
        typedef struct { float p[3]; float pad; float c[4]; } VPadW26; // 32 bytes
        VPadW26 verts[6] = {
            {{-0.85f,-0.6f,0}, 0, {0.9f,0.2f,0.2f,1}}, {{-0.1f,-0.6f,0}, 0, {0.9f,0.6f,0.2f,1}}, {{-0.45f,0.6f,0}, 0, {0.9f,0.9f,0.2f,1}},
            {{ 0.1f, -0.6f,0}, 0, {0.2f,0.4f,0.9f,1}}, {{ 0.85f,-0.6f,0},0, {0.2f,0.9f,0.8f,1}}, {{ 0.45f,0.6f,0}, 0, {0.7f,0.3f,0.9f,1}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VPadW26);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_pos3_col_w25", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setVertexBufferOffset:3 * sizeof(VPadW26) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "935_vtx_set_vertex_buffer_offset_stride", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 936: Per-instance stepRate = 2 ----
    if (!w_filter || strstr("936_vtx_instance_step_rate_2", w_filter)) {
        float tri[6] = {-0.22f,-0.22f,  0.22f,-0.22f,  0.0f,0.22f};
        float offs[8] = {-0.5f,0.45f,  0.5f,0.45f,  -0.5f,-0.45f,  0.5f,-0.45f};
        float cols[8] = {0.95f,0.25f,0.2f,1.0f,  0.2f,0.85f,0.95f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_steprate2_w26", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:b0 offset:0 atIndex:0]; [enc setVertexBuffer:b1 offset:0 atIndex:1]; [enc setVertexBuffer:b2 offset:0 atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "936_vtx_instance_step_rate_2", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 937: Winding CW vs CCW + CullMode Front vs Back ----
    if (!w_filter || strstr("937_rp_winding_and_cull_modes", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VCW26;
        // Left: CCW in NDC (+y up -> CW on screen); Right: CW in NDC (CCW on screen)
        VCW26 verts[6] = {
            {{-0.85f,-0.6f,0},{0.95f,0.2f,0.2f,1}}, {{-0.15f,-0.6f,0},{0.95f,0.2f,0.2f,1}}, {{-0.5f,0.6f,0},{0.95f,0.2f,0.2f,1}},
            {{ 0.15f,-0.6f,0},{0.2f,0.9f,0.3f,1}},  {{ 0.5f,  0.6f,0},{0.2f,0.9f,0.3f,1}},  {{ 0.85f,-0.6f,0},{0.2f,0.9f,0.3f,1}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VCW26);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_pos3_col_w25", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setCullMode:MTLCullModeBack];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "937_rp_winding_and_cull_modes", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 938: MTLDepthClipModeClamp vs Clip ----
    if (!w_filter || strstr("938_rp_depth_clip_mode_clamp", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VCW26;
        // Two axis-aligned quads with z=-0.5 on left edge and z=1.5 on right edge (z in [0,1] only in middle half)
        VCW26 verts[12] = {
            {{-0.875f,-0.75f,-0.5f},{0.95f,0.25f,0.2f,1}}, {{-0.125f,-0.75f,1.5f},{0.95f,0.25f,0.2f,1}}, {{-0.125f,0.75f,1.5f},{0.95f,0.25f,0.2f,1}},
            {{-0.875f,-0.75f,-0.5f},{0.95f,0.25f,0.2f,1}}, {{-0.125f, 0.75f,1.5f},{0.95f,0.25f,0.2f,1}}, {{-0.875f,0.75f,-0.5f},{0.95f,0.25f,0.2f,1}},
            {{ 0.125f,-0.75f,-0.5f},{0.2f,0.85f,0.95f,1}}, {{ 0.875f,-0.75f,1.5f},{0.2f,0.85f,0.95f,1}}, {{ 0.875f,0.75f,1.5f},{0.2f,0.85f,0.95f,1}},
            {{ 0.125f,-0.75f,-0.5f},{0.2f,0.85f,0.95f,1}}, {{ 0.875f, 0.75f,1.5f},{0.2f,0.85f,0.95f,1}}, {{ 0.125f,0.75f,-0.5f},{0.2f,0.85f,0.95f,1}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VCW26);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_pos3_col_w25", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setDepthClipMode:MTLDepthClipModeClip];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthClipMode:MTLDepthClipModeClamp];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:6 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "938_rp_depth_clip_mode_clamp", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 939: MTLBlendOperationMin, Max, ReverseSubtract ----
    if (!w_filter || strstr("939_rp_blend_op_min_max_revsub", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLBlendOperation ops[3] = {MTLBlendOperationMin, MTLBlendOperationMax, MTLBlendOperationReverseSubtract};
        float col[4] = {0.3f, 0.8f, 0.25f, 1.0f};
        MTLScissorRect sc[3] = {{0, 0, 21, H}, {21, 0, 21, H}, {42, 0, 22, H}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.6, 0.4, 0.7, 1.0)];
        for (int i = 0; i < 3; ++i) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
            pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid_color"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pd.colorAttachments[0].blendingEnabled = YES;
            pd.colorAttachments[0].rgbBlendOperation = ops[i];
            pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
            pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
            NSError *err = nil;
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            [enc setRenderPipelineState:pso];
            [enc setScissorRect:sc[i]];
            [enc setFragmentBytes:col length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "939_rp_blend_op_min_max_revsub", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 940: SourceAlphaSaturated blending ----
    if (!w_filter || strstr("940_rp_blend_src_alpha_saturated", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_src_alpha_sat_w26"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlphaSaturated;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.2, 0.35, 0.5, 0.4)];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "940_rp_blend_src_alpha_saturated", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 941: Indirect compute dispatch ----
    if (!w_filter || strstr("941_comp_indirect_dispatch", w_filter)) {
        MTLDispatchThreadgroupsIndirectArguments args = {4, 2, 1};
        id<MTLBuffer> ind = [dev newBufferWithBytes:&args length:sizeof(args) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 64 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w26(dev, lib, @"cs_indirect_fill_w26");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ind indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "941_comp_indirect_dispatch", bo, 64);
    }

    // ---- 942: atomic_exchange_explicit on device & threadgroup ----
    if (!w_filter || strstr("942_comp_atomic_exchange_dev_and_tg", w_filter)) {
        uint32_t init[16];
        for (uint32_t i = 0; i < 16; ++i) init[i] = i * 100u + 7u;
        id<MTLBuffer> ba = [dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:18 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 18 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w26(dev, lib, @"cs_atomic_xchg_w26");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ba offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "942_comp_atomic_exchange_dev_and_tg", bo, 18);
    }

    // ---- 943: 3D wid, num_wg, lidx ----
    if (!w_filter || strstr("943_comp_3d_wid_numwg_lidx", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:48 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 48 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w26(dev, lib, @"cs_3d_ids_w26");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(3, 2, 2) threadsPerThreadgroup:MTLSizeMake(2, 2, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "943_comp_3d_wid_numwg_lidx", bo, 48);
    }

    // ---- 944: Dynamic [[threadgroup(0)]] float4 array ----
    if (!w_filter || strstr("944_comp_dyn_tg_float4_array", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 16 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w26(dev, lib, @"cs_dyn_tg_float4_w26");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setThreadgroupMemoryLength:16 * 16 atIndex:0];
        [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "944_comp_dyn_tg_float4_array", bo, 16);
    }

    // ---- 945: Compute RGBA8Sint & R32Sint storage texture write ----
    if (!w_filter || strstr("945_comp_write_sint_storage_textures", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Sint, 16, 16, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatR32Sint, 16, 16, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLComputePipelineState> cps = make_cpso_w26(dev, lib, @"cs_write_sint_tex_w26");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(16, 16, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W26("945_comp_write_sint_storage_textures", "fs_vis_sint_tex_w26", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 946: Compute 3x3 box blur (texture2d read -> write) ----
    if (!w_filter || strstr("946_comp_image_box_blur_3x3", w_filter)) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[32 * 32 * 4];
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                int o = (y * 32 + x) * 4;
                int chk = ((x >> 2) ^ (y >> 2)) & 1;
                px[o+0] = chk ? 240 : 20; px[o+1] = (uint8_t)(x * 8); px[o+2] = (uint8_t)(y * 8); px[o+3] = 255;
            }
        [src replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:px bytesPerRow:32 * 4];
        id<MTLComputePipelineState> cps = make_cpso_w26(dev, lib, @"cs_box_blur_w26");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:src atIndex:0]; [ce setTexture:dst atIndex:1];
        [ce dispatchThreads:MTLSizeMake(32, 32, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W26("946_comp_image_box_blur_3x3", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:dst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 947: simd_ballot, simd_all, simd_any, simd_prefix_sum ----
    if (!w_filter || strstr("947_comp_simd_ballot_vote_prefix_sum", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:20 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 20 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w26(dev, lib, @"cs_simd_vote_prefix_w26");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "947_comp_simd_ballot_vote_prefix_sum", bo, 20);
    }

    // ---- 948: E2E compute-cull -> indirect-draw -> post-process vignette ----
    if (!w_filter || strstr("948_e2e_cull_indirect_draw_post", w_filter)) {
        id<MTLBuffer> ind = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> vb = [dev newBufferWithLength:3 * 32 options:MTLResourceStorageModeShared];
        id<MTLTexture> scene = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> final_rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLComputePipelineState> cps = make_cpso_w26(dev, lib, @"cs_e2e_cull_w26");
        id<MTLRenderPipelineState> p_scene = make_pso(dev, lib, @"vs_gen_mesh_w25", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p_post = make_pso(dev, lib, @"vs_fullscreen", @"fs_e2e_post_w26", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ind offset:0 atIndex:0]; [ce setBuffer:vb offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [ce endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(scene, 0.08,0.08,0.14,1)];
        [r1 setRenderPipelineState:p_scene]; [r1 setVertexBuffer:vb offset:0 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ind indirectBufferOffset:0];
        [r1 endEncoding];
        id<MTLRenderCommandEncoder> r2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(final_rt, 0,0,0,1)];
        [r2 setRenderPipelineState:p_post]; [r2 setFragmentTexture:scene atIndex:0]; [r2 setFragmentSamplerState:smp atIndex:0];
        [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [r2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "948_e2e_cull_indirect_draw_post", final_rt, (uint32_t)W, (uint32_t)H);
    }

#undef RUN_FSQ_W26
}
