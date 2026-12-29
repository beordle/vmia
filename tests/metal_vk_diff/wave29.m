// Wave 29 (1029..1068): 40 differential tests covering bitfields, pack/unpack,
// hyperbolic/frexp/modf/fp-classify, mat3 inverse, short-circuit, half as_type,
// fragment quad ops, 1D-array, gather RGBA, sRGB/RG11B10F/RGB10A2/Int RTs,
// MSAA per-sample read, depth2d sample+read, swizzle view, 3D mips, stepRate=2,
// 3-stream VBs, 4-MRT mixed formats, MRT write masks, blend min/max/sub,
// depth bias, blit fill+copy, signed/unsigned atomic min/max, CAS spin-loop,
// threadgroup atomic histogram, SIMD prefix/minmax/bit, half/uint storage tex,
// compute-generated indirect dispatch, SoA->AoS, and E2E deferred G-buffer.

static id<MTLComputePipelineState> make_cpso_w29(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}
static void dump_raw_u32_w29(id<MTLDevice> dev, const char *out_dir, const char *name, const uint32_t *data, uint32_t count) {
    id<MTLBuffer> tmp = [dev newBufferWithBytes:data length:count * 4u options:MTLResourceStorageModeShared];
    dump_buf_u32(out_dir, name, tmp, count);
}

static void run_wave29_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W29(NAME, FN, SETUP_BLOCK) do { \
    if (!w_filter || strstr(NAME, w_filter)) { \
        id<MTLTexture> _rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1); \
        id<MTLRenderPipelineState> _pso = make_pso(dev, lib, @"vs_fullscreen", @FN, MTLPixelFormatRGBA8Unorm, nil, nil); \
        id<MTLCommandBuffer> _cb = [queue commandBuffer]; \
        id<MTLRenderCommandEncoder> _enc = [_cb renderCommandEncoderWithDescriptor:make_rpd_clear(_rt, 0.05,0.05,0.1,1)]; \
        [_enc setRenderPipelineState:_pso]; \
        SETUP_BLOCK \
        [_enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; \
        [_enc endEncoding]; [_cb commit]; [_cb waitUntilCompleted]; \
        dump_tex2d_rgba8(out_dir, NAME, _rt, (uint32_t)W, (uint32_t)H); \
    } \
} while (0)

    // ---- 1029..1037: Fragment bitfields, pack/unpack, math, mat3, short-circuit ----
    RUN_FSQ_W29("1029_frag_bitfield_extract_insert", "fs_bitfield_ext_ins_w29", {});
    RUN_FSQ_W29("1030_frag_popcount_clz_ctz_reverse_bits", "fs_bit_counts_rev_w29", {});
    RUN_FSQ_W29("1031_frag_pack_unpack_snorm_unorm_2x16", "fs_pack_2x16_w29", {});
    RUN_FSQ_W29("1032_frag_pack_unpack_4x8", "fs_pack_4x8_w29", {});
    RUN_FSQ_W29("1033_frag_hyperbolic_and_inv_trig", "fs_hyperbolic_w29", {});
    RUN_FSQ_W29("1034_frag_frexp_ldexp_modf", "fs_frexp_ldexp_modf_w29", {});
    RUN_FSQ_W29("1035_frag_isinf_isnan_isfinite_signbit", "fs_fp_classify_w29", {});
    RUN_FSQ_W29("1036_frag_matrix_inverse_and_transpose_3x3", "fs_mat3_inv_w29", {});
    RUN_FSQ_W29("1037_frag_short_circuit_and_ternary_side_effects", "fs_short_circuit_w29", {});

    // ---- 1038: Nested array in constant buffer struct ----
    if (!w_filter || strstr("1038_frag_struct_with_nested_array_cbuf", w_filter)) {
        struct { float pal[4][4]; uint32_t idx[4]; float sc[4]; } cb = {
            {{0.9f,0.2f,0.1f,1}, {0.1f,0.85f,0.25f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.15f,1}},
            {2u, 0u, 3u, 1u},
            {0.55f, 0.55f, 0.55f, 1.0f}
        };
        RUN_FSQ_W29("1038_frag_struct_with_nested_array_cbuf", "fs_nested_arr_cbuf_w29", {
            [_enc setFragmentBytes:&cb length:sizeof(cb) atIndex:0];
        });
    }

    // ---- 1039..1040: half as_type & fragment quad ops ----
    RUN_FSQ_W29("1039_frag_half_bitcast_as_type", "fs_half_astype_w29", {});
    RUN_FSQ_W29("1040_frag_quad_broadcast_and_shuffle_xor", "fs_quad_ops_w29", {});

    // ---- 1041: texture1d_array sample & read ----
    if (!w_filter || strstr("1041_tex_1d_array_sample_and_read", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl = 0; sl < 4; ++sl) {
            uint8_t row[16 * 4];
            for (int x = 0; x < 16; ++x) {
                row[x*4+0] = (uint8_t)(x * 16 + sl * 10);
                row[x*4+1] = (uint8_t)(sl * 60 + 30);
                row[x*4+2] = (uint8_t)(240 - x * 12);
                row[x*4+3] = 255;
            }
            [t replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 slice:sl withBytes:row bytesPerRow:0 bytesPerImage:0];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W29("1041_tex_1d_array_sample_and_read", "fs_tex1da_w29", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1042: texture2d gather all 4 components ----
    if (!w_filter || strstr("1042_tex_2d_gather_components_rgba", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                px[o+0] = (uint8_t)(x * 15 + 10); px[o+1] = (uint8_t)(y * 15 + 10);
                px[o+2] = (uint8_t)(((x + y) * 8) & 0xFF); px[o+3] = (uint8_t)(250 - x * 10);
            }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W29("1042_tex_2d_gather_components_rgba", "fs_gather_rgba_w29", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1043: RGBA8Unorm_sRGB RT + sample roundtrip ----
    if (!w_filter || strstr("1043_tex_2d_srgb_rt_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm_sRGB, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatRGBA8Unorm_sRGB, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W29("1043_tex_2d_srgb_rt_and_sample", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1044: BGRA8Unorm_sRGB RT + sample roundtrip ----
    if (!w_filter || strstr("1044_tex_bgra8_srgb_rt_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatBGRA8Unorm_sRGB, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatBGRA8Unorm_sRGB, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W29("1044_tex_bgra8_srgb_rt_and_sample", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1045: RG11B10Float RT + sample ----
    if (!w_filter || strstr("1045_tex_r11g11b10float_rt_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRG11B10Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatRG11B10Float, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W29("1045_tex_r11g11b10float_rt_and_sample", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1046: RGB10A2Unorm RT + sample ----
    if (!w_filter || strstr("1046_tex_rgb10a2unorm_rt_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGB10A2Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatRGB10A2Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W29("1046_tex_rgb10a2unorm_rt_and_sample", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1047: R16Sint & RG16Uint RT + read ----
    if (!w_filter || strstr("1047_tex_r16sint_rg16uint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_r16s_w29", MTLPixelFormatR16Sint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg16u_w29", MTLPixelFormatRG16Uint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W29("1047_tex_r16sint_rg16uint_rt_and_read", "fs_read_int16_rts_w29", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1048: RGBA8Uint RT + read ----
    if (!w_filter || strstr("1048_tex_rgba8uint_rt_and_read", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rgba8u_w29", MTLPixelFormatRGBA8Uint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W29("1048_tex_rgba8uint_rt_and_read", "fs_read_rgba8u_w29", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1049: MSAA 4x texture2d_ms per-sample read ----
    if (!w_filter || strstr("1049_tex_2d_msaa_read_per_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.textureType = MTLTextureType2DMultisample; td.sampleCount = 4;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:td];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid_color_w28"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.rasterSampleCount = 4;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = ms;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.4, 1.0);
        float c[4] = {0.9f, 0.4f, 0.2f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setScissorRect:(MTLScissorRect){16, 16, 32, 32}];
        [enc setFragmentBytes:c length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W29("1049_tex_2d_msaa_read_per_sample", "fs_read_msaa_w29", {
            [_enc setFragmentTexture:ms atIndex:0];
        });
    }

    // ---- 1050: Depth32Float render -> depth2d sample & read ----
    if (!w_filter || strstr("1050_tex_depth2d_sample_and_read", w_filter)) {
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_depth_ramp_w29"];
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionAlways; dd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dd];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W29("1050_tex_depth2d_sample_and_read", "fs_read_depth2d_w29", {
            [_enc setFragmentTexture:dt atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1051: Custom swizzle texture view (R, R, G, One) ----
    if (!w_filter || strstr("1051_tex_swizzle_view_bgra_to_rrgb", w_filter)) {
        id<MTLTexture> base = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                px[o+0] = (uint8_t)(x * 16 + 8); px[o+1] = (uint8_t)(y * 16 + 8);
                px[o+2] = 40; px[o+3] = 128;
            }
        [base replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        MTLTextureSwizzleChannels sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleOne);
        id<MTLTexture> view = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                           levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:sw];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W29("1051_tex_swizzle_view_bgra_to_rrgb", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:view atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1052: 3D texture trilinear mip sampling ----
    if (!w_filter || strstr("1052_tex_3d_trilinear_mip_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 16; td.mipmapLevelCount = 3;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t cols[3][4] = {{230, 50, 40, 255}, {40, 220, 60, 255}, {50, 70, 240, 255}};
        for (NSUInteger lv = 0; lv < 3; ++lv) {
            NSUInteger d = 16u >> lv;
            uint8_t *buf = (uint8_t *)malloc(d * d * d * 4);
            for (NSUInteger i = 0; i < d * d * d; ++i) memcpy(buf + i * 4, cols[lv], 4);
            [t replaceRegion:MTLRegionMake3D(0,0,0,d,d,d) mipmapLevel:lv slice:0 withBytes:buf bytesPerRow:d*4 bytesPerImage:d*d*4];
            free(buf);
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W29("1052_tex_3d_trilinear_mip_sample", "fs_tex3d_mip_w29", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1053: Instanced stepRate = 2 ----
    if (!w_filter || strstr("1053_vtx_instanced_step_rate_2", w_filter)) {
        float tri[6] = {-0.2f,-0.2f, 0.2f,-0.2f, 0.0f,0.2f};
        typedef struct { float off[2]; float col[3]; } InstW29;
        InstW29 insts[2] = { {{0.0f, 0.45f}, {0.9f, 0.3f, 0.2f}}, {{0.0f, -0.45f}, {0.2f, 0.85f, 0.45f}} };
        id<MTLBuffer> vb0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vb1 = [dev newBufferWithBytes:insts length:sizeof(insts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = offsetof(InstW29, off); vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat3; vd.attributes[2].offset = offsetof(InstW29, col); vd.attributes[2].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = sizeof(InstW29); vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 2;
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_step2_w29", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb0 offset:0 atIndex:0]; [enc setVertexBuffer:vb1 offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1053_vtx_instanced_step_rate_2", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1054: 3 separate vertex buffer streams with non-zero offsets ----
    if (!w_filter || strstr("1054_vtx_multi_buffer_3_streams", w_filter)) {
        float pos[10] = {99,99, 99,99, -0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float uv[8]   = {99,99, 0.0f,0.0f, 1.0f,0.0f, 0.5f,1.0f};
        float col[16] = {0,0,0,0, 1,0.2f,0.1f,1, 0.2f,1,0.3f,1, 0.2f,0.3f,1,1};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:uv  length:sizeof(uv)  options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[2].stride = 16;
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_3stream_w29", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:b0 offset:0 atIndex:0]; [enc setVertexBufferOffset:16 atIndex:0];
        [enc setVertexBuffer:b1 offset:8 atIndex:1];
        [enc setVertexBuffer:b2 offset:16 atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1054_vtx_multi_buffer_3_streams", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1055: 4-MRT mixed formats ----
    if (!w_filter || strstr("1055_rp_mrt_4_mixed_formats", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Float,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatR32Float,   32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t3 = make_tex2d(dev, MTLPixelFormatRGBA16Float,32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_mixed_w29"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRG16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatR32Float;
        pd.colorAttachments[3].pixelFormat = MTLPixelFormatRGBA16Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        id<MTLTexture> ts[4] = {t0, t1, t2, t3};
        for (int i = 0; i < 4; ++i) {
            rp.colorAttachments[i].texture = ts[i];
            rp.colorAttachments[i].loadAction = MTLLoadActionClear;
            rp.colorAttachments[i].storeAction = MTLStoreActionStore;
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W29("1055_rp_mrt_4_mixed_formats", "fs_mrt4_combine_w29", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
            [_enc setFragmentTexture:t2 atIndex:2]; [_enc setFragmentTexture:t3 atIndex:3];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1056: 2-MRT distinct color write masks ----
    if (!w_filter || strstr("1056_rp_color_write_mask_per_mrt", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_mask_w29"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskBlue;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].writeMask = MTLColorWriteMaskGreen | MTLColorWriteMaskAlpha;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = t0; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.3, 0.4, 1.0);
        rp.colorAttachments[1].texture = t1; rp.colorAttachments[1].loadAction = MTLLoadActionClear;
        rp.colorAttachments[1].storeAction = MTLStoreActionStore; rp.colorAttachments[1].clearColor = MTLClearColorMake(0.3, 0.2, 0.5, 1.0);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W29("1056_rp_color_write_mask_per_mrt", "fs_sample_pair_w26", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1057: Blend operations Min, Max, ReverseSubtract ----
    if (!w_filter || strstr("1057_rp_blend_min_max_subtract", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLBlendOperation ops[3] = {MTLBlendOperationMin, MTLBlendOperationMax, MTLBlendOperationReverseSubtract};
        id<MTLRenderPipelineState> psos[3];
        for (int i = 0; i < 3; ++i) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
            pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid_color_w28"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pd.colorAttachments[0].blendingEnabled = YES;
            pd.colorAttachments[0].rgbBlendOperation = ops[i];
            pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
            pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
            pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
            NSError *err = nil;
            psos[i] = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        }
        float c[4] = {0.3f, 0.8f, 0.2f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.6, 0.5, 0.7, 1.0)];
        for (int i = 0; i < 3; ++i) {
            [enc setRenderPipelineState:psos[i]];
            [enc setScissorRect:(MTLScissorRect){(NSUInteger)(i * 21), 0, 21, H}];
            [enc setFragmentBytes:c length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1057_rp_blend_min_max_subtract", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1058: Depth bias separating coplanar triangles ----
    if (!w_filter || strstr("1058_rp_depth_bias_slope_clamp", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_coplanar_w29"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w25"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionLess; dd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dd];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08, 0.08, 0.14, 1.0);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        float c1[4] = {0.9f, 0.25f, 0.2f, 1.0f}, c2[4] = {0.2f, 0.9f, 0.45f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBytes:c1 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        // Negative depth bias pulls the second coplanar triangle in front of the first
        [enc setDepthBias:-100.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBytes:c2 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1058_rp_depth_bias_slope_clamp", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1059: Blit fillBuffer + copyFromBuffer with offsets ----
    if (!w_filter || strstr("1059_blit_fill_buffer_and_copy_offset", w_filter)) {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl fillBuffer:b0 range:NSMakeRange(0, 64) value:0x33];
        [bl fillBuffer:b0 range:NSMakeRange(16, 16) value:0xCC];
        [bl fillBuffer:b1 range:NSMakeRange(0, 64) value:0x88];
        [bl copyFromBuffer:b0 sourceOffset:8 toBuffer:b1 destinationOffset:24 size:24];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W29("1059_blit_fill_buffer_and_copy_offset", "fs_read_buf_bytes_w29", {
            [_enc setFragmentBuffer:b1 offset:0 atIndex:0];
        });
    }

    // ---- 1060: atomic_fetch_min/max signed & unsigned ----
    if (!w_filter || strstr("1060_comp_atomic_min_max_signed_and_unsigned", w_filter)) {
        int32_t  sinit[2] = {100000, -100000};
        uint32_t uinit[2] = {0xFFFFFFFFu, 0u};
        id<MTLBuffer> sb = [dev newBufferWithBytes:sinit length:8 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ub = [dev newBufferWithBytes:uinit length:8 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cpso_w29(dev, lib, @"cs_atomic_minmax_su_w29");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:sb offset:0 atIndex:0]; [enc setBuffer:ub offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[4];
        memcpy(res, sb.contents, 8);
        memcpy(res + 2, ub.contents, 8);
        dump_raw_u32_w29(dev, out_dir, "1060_comp_atomic_min_max_signed_and_unsigned", res, 4);
    }

    // ---- 1061: atomic_exchange + CAS spin-loop float add ----
    if (!w_filter || strstr("1061_comp_atomic_exchange_and_cas_loop", w_filter)) {
        uint32_t zero = 0u, seed = 0xDEADBEEFu;
        id<MTLBuffer> ab = [dev newBufferWithBytes:&zero length:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> eb = [dev newBufferWithBytes:&seed length:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 16);
        id<MTLComputePipelineState> cps = make_cpso_w29(dev, lib, @"cs_atomic_cas_fadd_w29");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps];
        [enc setBuffer:ab offset:0 atIndex:0]; [enc setBuffer:eb offset:0 atIndex:1]; [enc setBuffer:ob offset:0 atIndex:2];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[3] = { *(uint32_t *)ab.contents, *(uint32_t *)eb.contents, *(uint32_t *)ob.contents };
        dump_raw_u32_w29(dev, out_dir, "1061_comp_atomic_exchange_and_cas_loop", res, 3);
    }

    // ---- 1062: threadgroup atomic_uint histogram ----
    if (!w_filter || strstr("1062_comp_tg_atomic_histogram", w_filter)) {
        uint32_t inp[64];
        for (uint32_t i = 0; i < 64; ++i) inp[i] = (i * 5u + 3u) % 13u;
        id<MTLBuffer> ib = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64);
        id<MTLComputePipelineState> cps = make_cpso_w29(dev, lib, @"cs_tg_atomic_hist_w29");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ib offset:0 atIndex:0]; [enc setBuffer:ob offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1062_comp_tg_atomic_histogram", ob, 16);
    }

    // ---- 1063: simd_prefix_exclusive_sum & simd_prefix_inclusive_sum ----
    if (!w_filter || strstr("1063_comp_simd_prefix_exclusive_and_inclusive", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64);
        id<MTLComputePipelineState> cps = make_cpso_w29(dev, lib, @"cs_simd_prefix_w29");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ob offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1063_comp_simd_prefix_exclusive_and_inclusive", ob, 4);
    }

    // ---- 1064: simd_min, simd_max, simd_and, simd_or, simd_xor ----
    if (!w_filter || strstr("1064_comp_simd_min_max_and_or_xor", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:112 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 112);
        id<MTLComputePipelineState> cps = make_cpso_w29(dev, lib, @"cs_simd_minmax_bit_w29");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ob offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(4,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1064_comp_simd_min_max_and_or_xor", ob, 28);
    }

    // ---- 1065: compute write texture2d<half> & texture2d<uint> ----
    if (!w_filter || strstr("1065_comp_write_tex2d_half_and_uint", w_filter)) {
        id<MTLTexture> th = make_tex2d(dev, MTLPixelFormatRGBA16Float, 32, 32, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> tu = make_tex2d(dev, MTLPixelFormatRGBA8Uint,  32, 32, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLComputePipelineState> cps = make_cpso_w29(dev, lib, @"cs_write_tex_hu_w29");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setTexture:th atIndex:0]; [enc setTexture:tu atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W29("1065_comp_write_tex2d_half_and_uint", "fs_read_tex_hu_w29", {
            [_enc setFragmentTexture:th atIndex:0]; [_enc setFragmentTexture:tu atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1066: compute-generated indirect dispatch ----
    if (!w_filter || strstr("1066_comp_indirect_dispatch_from_compute", w_filter)) {
        id<MTLBuffer> argb = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> cntb = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(argb.contents, 0, 16); memset(cntb.contents, 0, 16); memset(outb.contents, 0, 64);
        id<MTLComputePipelineState> p1 = make_cpso_w29(dev, lib, @"cs_write_ind_args_w29");
        id<MTLComputePipelineState> p2 = make_cpso_w29(dev, lib, @"cs_ind_worker_w29");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
        [e1 setComputePipelineState:p1]; [e1 setBuffer:argb offset:0 atIndex:0];
        [e1 dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [e1 endEncoding];
        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        [e2 setComputePipelineState:p2]; [e2 setBuffer:cntb offset:0 atIndex:0]; [e2 setBuffer:outb offset:0 atIndex:1];
        [e2 dispatchThreadgroupsWithIndirectBuffer:argb indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(4,4,1)];
        [e2 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[17];
        res[0] = *(uint32_t *)cntb.contents;
        memcpy(res + 1, outb.contents, 64);
        dump_raw_u32_w29(dev, out_dir, "1066_comp_indirect_dispatch_from_compute", res, 17);
    }

    // ---- 1067: SoA -> AoS struct transpose ----
    if (!w_filter || strstr("1067_comp_struct_soa_to_aos_transpose", w_filter)) {
        float    in_f[16];
        uint16_t in_h2[32];
        uint8_t  in_c4[64];
        for (int i = 0; i < 16; ++i) {
            in_f[i] = 1.25f + (float)i * 0.5f;
            in_h2[i*2+0] = (uint16_t)(0x3C00u + (uint16_t)(i * 0x0100u));
            in_h2[i*2+1] = (uint16_t)(0x3800u + (uint16_t)(i * 0x0080u));
            in_c4[i*4+0] = (uint8_t)(i * 11 + 1); in_c4[i*4+1] = (uint8_t)(i * 7 + 2);
            in_c4[i*4+2] = (uint8_t)(i * 5 + 3);  in_c4[i*4+3] = (uint8_t)(250 - i * 9);
        }
        id<MTLBuffer> bf = [dev newBufferWithBytes:in_f length:sizeof(in_f) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bh = [dev newBufferWithBytes:in_h2 length:sizeof(in_h2) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bc = [dev newBufferWithBytes:in_c4 length:sizeof(in_c4) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 256);
        id<MTLComputePipelineState> cps = make_cpso_w29(dev, lib, @"cs_soa_to_aos_w29");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps];
        [enc setBuffer:bf offset:0 atIndex:0]; [enc setBuffer:bh offset:0 atIndex:1];
        [enc setBuffer:bc offset:0 atIndex:2]; [enc setBuffer:bo offset:0 atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1067_comp_struct_soa_to_aos_transpose", bo, 64);
    }

    // ---- 1068: E2E 2-pass Deferred G-Buffer + Blinn-Phong Lighting ----
    if (!w_filter || strstr("1068_e2e_deferred_gbuffer_lighting", w_filter)) {
        id<MTLTexture> g_alb = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,  W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> g_nrm = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> g_dep = make_tex2d(dev, MTLPixelFormatDepth32Float,W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_gbuffer_w29"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionAlways; dd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dd];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = g_alb; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[1].texture = g_nrm; rp.colorAttachments[1].loadAction = MTLLoadActionClear; rp.colorAttachments[1].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = g_dep; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W29("1068_e2e_deferred_gbuffer_lighting", "fs_deferred_light_w29", {
            [_enc setFragmentTexture:g_alb atIndex:0];
            [_enc setFragmentTexture:g_nrm atIndex:1];
            [_enc setFragmentTexture:g_dep atIndex:2];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

#undef RUN_FSQ_W29
}
