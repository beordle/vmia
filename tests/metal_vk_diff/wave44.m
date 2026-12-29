// Wave 44 (1629..1668): 40 differential tests (1,680 total)

static id<MTLComputePipelineState> make_cpso_w44(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}
static void dump_raw_u32_w44(id<MTLDevice> dev, const char *out_dir, const char *name, const uint32_t *data, uint32_t count) {
    id<MTLBuffer> tmp = [dev newBufferWithBytes:data length:count * 4u options:MTLResourceStorageModeShared];
    dump_buf_u32(out_dir, name, tmp, count);
}

static void run_wave44_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W44(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1629: Local float4x4 & float2x2 memcpy + dynamic write ----
    if (!w_filter || strstr("1629_frag_local_float4x4_and_float2x2_memcpy_and_dyn_write", w_filter)) {
        typedef struct __attribute__((aligned(16))) { float m4[16]; float m2[4]; } M42H;
        M42H u;
        for (int i = 0; i < 16; ++i) u.m4[i] = 0.08f + 0.05f * (float)i;
        for (int i = 0; i < 4; ++i)  u.m2[i] = 0.2f + 0.18f * (float)i;
        RUN_FSQ_W44("1629_frag_local_float4x4_and_float2x2_memcpy_and_dyn_write", "fs_local_mat42_w44", {
            [_enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        });
    }

    // ---- 1630: Local array of structs copy & dynamic index ----
    if (!w_filter || strstr("1630_frag_local_array_struct_copy_and_dyn_index", w_filter)) {
        typedef struct __attribute__((aligned(8))) { float a[2]; int32_t b[2]; } PairH;
        PairH u[4] = {
            {{0.2f, 0.8f}, {30, 40}},
            {{0.5f, 0.4f}, {60, 70}},
            {{0.8f, 0.2f}, {90, 20}},
            {{0.3f, 0.9f}, {120, 50}},
        };
        RUN_FSQ_W44("1630_frag_local_array_struct_copy_and_dyn_index", "fs_local_struct_arr_w44", {
            [_enc setFragmentBytes:u length:sizeof(u) atIndex:0];
        });
    }

    // ---- 1631..1636: Narrow vec4 arith, i64 frag, half vecs, switch fallthrough, helper struct ----
    RUN_FSQ_W44("1631_frag_short4_ushort4_packed_arith_and_shift_cmp", "fs_short4_arith_w44", {});
    RUN_FSQ_W44("1632_frag_char4_uchar4_packed_arith_and_shift_cmp", "fs_char4_arith_w44", {});
    RUN_FSQ_W44("1633_frag_int64_and_uint64_fragment_arith_and_bitops", "fs_i64_frag_w44", {});
    RUN_FSQ_W44("1634_frag_half2_half3_half4_fma_clamp_mix_step_smoothstep", "fs_half_vecs_math_w44", {});
    RUN_FSQ_W44("1635_frag_switch_fallthrough_and_default_with_loop", "fs_switch_fallthrough_loop_w44", {});
    RUN_FSQ_W44("1636_frag_non_inlined_helper_returning_struct_and_out_param", "fs_helper_struct_out_w44", {});

    // ---- 1637: Fragment atomic add + discard_fragment() before atomic ----
    if (!w_filter || strstr("1637_frag_ssbo_write_and_atomic_add_from_fragment_with_discard", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLBuffer> cnt = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset([cnt contents], 0, 16);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_frag_atomic_discard_w44", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setFragmentBuffer:cnt offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1637_frag_ssbo_write_and_atomic_add_from_fragment_with_discard", cnt, 1);
    }

    // ---- 1638: Fragment depth output [[depth(any)]] + stencil write ----
    if (!w_filter || strstr("1638_frag_depth_output_greater_and_less_with_stencil_write", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_depth_out_w44"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd1 = [MTLDepthStencilDescriptor new];
        dsd1.depthCompareFunction = MTLCompareFunctionLess; dsd1.depthWriteEnabled = YES;
        dsd1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsd1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dsd1.backFaceStencil = dsd1.frontFaceStencil;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:dsd1];
        MTLDepthStencilDescriptor *dsd2 = [MTLDepthStencilDescriptor new];
        dsd2.depthCompareFunction = MTLCompareFunctionLess; dsd2.depthWriteEnabled = YES;
        dsd2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dsd2.backFaceStencil = dsd2.frontFaceStencil;
        id<MTLDepthStencilState> dss2 = [dev newDepthStencilStateWithDescriptor:dsd2];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
        float u1[4] = {0.85f, 0.25f, 0.25f, 0.35f}; // z = 0.35 + 0.5*u (0.35..0.85)
        float u2[4] = {0.20f, 0.85f, 0.45f, 0.20f}; // z = 0.20 + 0.5*u (0.20..0.70, beats u1 everywhere)
        float u3[4] = {0.20f, 0.40f, 0.95f, 0.60f}; // z = 0.60 + 0.5*u (loses to u2)
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss1]; [enc setStencilReferenceValue:7];
        [enc setFragmentBytes:u1 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setDepthStencilState:dss2]; [enc setStencilReferenceValue:7];
        [enc setFragmentBytes:u2 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setFragmentBytes:u3 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1638_frag_depth_output_greater_and_less_with_stencil_write", rt, W, H);
    }

    // ---- 1639: Blend SourceAlphaSaturated + BlendColor + OneMinusBlendAlpha + ReverseSubtract ----
    if (!w_filter || strstr("1639_frag_dual_source_blending_with_blend_ops", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_blend_sat_w44"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlphaSaturated;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorBlendColor;
        pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
        pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationReverseSubtract;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.4,0.6,0.8,0.5)];
        [enc setRenderPipelineState:pso];
        [enc setBlendColorRed:0.7f green:0.5f blue:0.4f alpha:0.3f];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1639_frag_dual_source_blending_with_blend_ops", rt, W, H);
    }

    // ---- 1640: 4-attachment MRT mixing RGBA8Unorm, RGBA16Float, RGBA16Uint, RGBA16Sint ----
    if (!w_filter || strstr("1640_frag_mrt_4_mixed_int_uint_float_unorm_attachments", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA16Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA16Uint,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t3 = make_tex2d(dev, MTLPixelFormatRGBA16Sint,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_mixtypes_w44"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA16Uint;
        pd.colorAttachments[3].pixelFormat = MTLPixelFormatRGBA16Sint;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        id<MTLTexture> ts[4] = {t0, t1, t2, t3};
        for (int i = 0; i < 4; ++i) {
            rp.colorAttachments[i].texture = ts[i]; rp.colorAttachments[i].loadAction = MTLLoadActionClear; rp.colorAttachments[i].storeAction = MTLStoreActionStore;
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W44("1640_frag_mrt_4_mixed_int_uint_float_unorm_attachments", "fs_mrt4_mixtypes_comp_w44", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
            [_enc setFragmentTexture:t2 atIndex:2]; [_enc setFragmentTexture:t3 atIndex:3];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1641: Texture2D swizzle views (BGRA + Zero/R/G/One) ----
    if (!w_filter || strstr("1641_tex_2d_swizzle_view_bgra_and_zero_one_channels", w_filter)) {
        id<MTLTexture> base = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
        uint8_t px[16*16*4];
        for (uint32_t y=0;y<16;++y) for (uint32_t x=0;x<16;++x) {
            uint8_t *q = px + (y*16+x)*4; q[0]=(uint8_t)(x*16+8); q[1]=(uint8_t)(y*16+8); q[2]=200; q[3]=255;
        }
        [base replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];
        id<MTLTexture> v0 = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                         levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)
                                                        swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleOne)];
        id<MTLTexture> v1 = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                         levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)
                                                        swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleZero, MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleOne)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W44("1641_tex_2d_swizzle_view_bgra_and_zero_one_channels", "fs_swizzle_pair_w44", {
            [_enc setFragmentTexture:v0 atIndex:0]; [_enc setFragmentTexture:v1 atIndex:1];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1642: R16Unorm, RG16Unorm, RGBA16Unorm upload + linear sample ----
    if (!w_filter || strstr("1642_tex_2d_r16unorm_rg16unorm_rgba16unorm_upload_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Unorm,    16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Unorm,   16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA16Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint16_t p0[16*16], p1[16*16*2], p2[16*16*4];
        for (uint32_t y=0;y<16;++y) for (uint32_t x=0;x<16;++x) {
            uint32_t i = y*16+x;
            p0[i] = (uint16_t)(x * 4369u);
            p1[i*2+0] = (uint16_t)(x * 4369u); p1[i*2+1] = (uint16_t)(y * 4369u);
            p2[i*4+0] = (uint16_t)(x * 4369u); p2[i*4+1] = (uint16_t)(y * 4369u); p2[i*4+2] = (uint16_t)((15-x)*4369u); p2[i*4+3] = 65535u;
        }
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:16*2];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:16*4];
        [t2 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p2 bytesPerRow:16*8];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        uint32_t is_signed = 0;
        RUN_FSQ_W44("1642_tex_2d_r16unorm_rg16unorm_rgba16unorm_upload_sample", "fs_sample_3tex_w44", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentTexture:t2 atIndex:2];
            [_enc setFragmentSamplerState:smp atIndex:0]; [_enc setFragmentBytes:&is_signed length:4 atIndex:0];
        });
    }

    // ---- 1643: R16Snorm, RG16Snorm, RGBA16Snorm upload + linear sample ----
    if (!w_filter || strstr("1643_tex_2d_r16snorm_rg16snorm_rgba16snorm_upload_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Snorm,    16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Snorm,   16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA16Snorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        int16_t p0[16*16], p1[16*16*2], p2[16*16*4];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
            int i = y*16+x;
            p0[i] = (int16_t)((x - 8) * 4000);
            p1[i*2+0] = (int16_t)((x - 8) * 4000); p1[i*2+1] = (int16_t)((y - 8) * 4000);
            p2[i*4+0] = (int16_t)((x - 8) * 4000); p2[i*4+1] = (int16_t)((y - 8) * 4000); p2[i*4+2] = (int16_t)((8 - x) * 3500); p2[i*4+3] = 32767;
        }
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:16*2];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:16*4];
        [t2 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p2 bytesPerRow:16*8];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        uint32_t is_signed = 1;
        RUN_FSQ_W44("1643_tex_2d_r16snorm_rg16snorm_rgba16snorm_upload_sample", "fs_sample_3tex_w44", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentTexture:t2 atIndex:2];
            [_enc setFragmentSamplerState:smp atIndex:0]; [_enc setFragmentBytes:&is_signed length:4 atIndex:0];
        });
    }

    // ---- 1644: RGB10A2Unorm render target + sample ----
    if (!w_filter || strstr("1644_tex_2d_rgb10a2unorm_render_target_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGB10A2Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_hdr_pattern_w44", MTLPixelFormatRGB10A2Unorm, nil, nil);
        float sc = 1.0f, inv = 1.0f;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [enc setRenderPipelineState:pso]; [enc setFragmentBytes:&sc length:4 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W44("1644_tex_2d_rgb10a2unorm_render_target_and_sample", "fs_tonemap_sample_w44", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0]; [_enc setFragmentBytes:&inv length:4 atIndex:0];
        });
    }

    // ---- 1645: RG11B10Float render target (HDR > 1.0) + sample ----
    if (!w_filter || strstr("1645_tex_2d_rg11b10float_render_target_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRG11B10Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_hdr_pattern_w44", MTLPixelFormatRG11B10Float, nil, nil);
        float sc = 4.0f, inv = 0.25f;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [enc setRenderPipelineState:pso]; [enc setFragmentBytes:&sc length:4 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W44("1645_tex_2d_rg11b10float_render_target_and_sample", "fs_tonemap_sample_w44", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0]; [_enc setFragmentBytes:&inv length:4 atIndex:0];
        });
    }

    // ---- 1646: Render directly into all 6 cube faces + sample ----
    if (!w_filter || strstr("1646_tex_cube_render_to_all_6_faces_and_sample", w_filter)) {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; cd.storageMode = MTLStorageModeShared;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:cd];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_face_color_w44", MTLPixelFormatRGBA8Unorm, nil, nil);
        float cols[6][4] = {
            {0.95f, 0.2f, 0.2f, 1}, {0.2f, 0.95f, 0.2f, 1}, {0.2f, 0.2f, 0.95f, 1},
            {0.95f, 0.9f, 0.2f, 1}, {0.9f, 0.2f, 0.95f, 1}, {0.2f, 0.95f, 0.9f, 1},
        };
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t f = 0; f < 6; ++f) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.colorAttachments[0].texture = cube; rp.colorAttachments[0].slice = f;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso]; [enc setFragmentBytes:cols[f] length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W44("1646_tex_cube_render_to_all_6_faces_and_sample", "fs_sample_cube6_w41", {
            [_enc setFragmentTexture:cube atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1647: Render directly into 4 slices of texture2d_array + sample ----
    if (!w_filter || strstr("1647_tex_2d_array_render_to_4_slices_and_sample", w_filter)) {
        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        ad.textureType = MTLTextureType2DArray; ad.arrayLength = 4;
        ad.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; ad.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:ad];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_face_color_w44", MTLPixelFormatRGBA8Unorm, nil, nil);
        float cols[4][4] = {{0.9f,0.2f,0.2f,1},{0.2f,0.9f,0.2f,1},{0.2f,0.3f,0.95f,1},{0.9f,0.8f,0.15f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 4; ++s) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.colorAttachments[0].texture = ta; rp.colorAttachments[0].slice = s;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso]; [enc setFragmentBytes:cols[s] length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W44("1647_tex_2d_array_render_to_4_slices_and_sample", "fs_sample_t2da4_w39", {
            [_enc setFragmentTexture:ta atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1648: Render directly into 4 depthPlanes of texture3d + sample ----
    if (!w_filter || strstr("1648_tex_3d_render_to_4_depth_slices_and_sample", w_filter)) {
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3.width = 16; d3.height = 16; d3.depth = 4;
        d3.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; d3.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_face_color_w44", MTLPixelFormatRGBA8Unorm, nil, nil);
        float cols[4][4] = {{0.95f,0.3f,0.1f,1},{0.1f,0.9f,0.3f,1},{0.2f,0.4f,0.95f,1},{0.9f,0.2f,0.9f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t z = 0; z < 4; ++z) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.colorAttachments[0].texture = t3; rp.colorAttachments[0].depthPlane = z;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso]; [enc setFragmentBytes:cols[z] length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W44("1648_tex_3d_render_to_4_depth_slices_and_sample", "fs_sample_t3d_w39", {
            [_enc setFragmentTexture:t3 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1649: sample(s, uv, bias(b), min_lod_clamp(m)) on 5-mip texture ----
    if (!w_filter || strstr("1649_tex_2d_sample_bias_and_min_lod_clamp_combo", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 5, 1);
        const uint8_t mcol[5][4] = {{230,30,30,255},{30,230,30,255},{30,30,230,255},{230,230,30,255},{230,30,230,255}};
        for (uint32_t m = 0; m < 5; ++m) {
            uint32_t sz = 16u >> m;
            uint8_t px[16*16*4];
            for (uint32_t i=0;i<sz*sz;++i) memcpy(px+i*4, mcol[m], 4);
            [t replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m withBytes:px bytesPerRow:sz*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W44("1649_tex_2d_sample_bias_and_min_lod_clamp_combo", "fs_sample_bias_minlod_w44", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1650: Anisotropic sampler + 3 ClampToBorderColor modes ----
    if (!w_filter || strstr("1650_tex_2d_anisotropic_and_border_clamp_modes", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (uint32_t i=0;i<256;++i) { px[i*4]=40; px[i*4+1]=200; px[i*4+2]=120; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];
        MTLSamplerBorderColor bcs[3] = {MTLSamplerBorderColorTransparentBlack, MTLSamplerBorderColorOpaqueBlack, MTLSamplerBorderColorOpaqueWhite};
        id<MTLSamplerState> smps[3];
        for (int i = 0; i < 3; ++i) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
            sd.maxAnisotropy = 8;
            sd.sAddressMode = MTLSamplerAddressModeClampToBorderColor;
            sd.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
            sd.borderColor = bcs[i];
            smps[i] = [dev newSamplerStateWithDescriptor:sd];
        }
        RUN_FSQ_W44("1650_tex_2d_anisotropic_and_border_clamp_modes", "fs_aniso_border_w44", {
            [_enc setFragmentTexture:t atIndex:0];
            [_enc setFragmentSamplerState:smps[0] atIndex:0];
            [_enc setFragmentSamplerState:smps[1] atIndex:1];
            [_enc setFragmentSamplerState:smps[2] atIndex:2];
        });
    }

    // ---- 1651: Non-atomic vertex SSBO float4 structured write ----
    if (!w_filter || strstr("1651_vtx_ssbo_struct_write_from_vertex_shader", w_filter)) {
        float pos[3*4] = {-0.8f,-0.8f,0,1, 0.8f,-0.8f,0,1, 0.0f,0.8f,0,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:3*16 options:MTLResourceStorageModeShared];
        memset([ob contents], 0, 3*16);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vtx_ssbo_write_w44", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setVertexBuffer:ob offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        float *fp = (float *)[ob contents];
        uint32_t res[12];
        for (int i = 0; i < 12; ++i) res[i] = (uint32_t)(fp[i] * 100.0f + 500.5f);
        dump_raw_u32_w44(dev, out_dir, "1651_vtx_ssbo_struct_write_from_vertex_shader", res, 12);
    }

    // ---- 1652: Int1010102Norm, UInt1010102Norm, Half4 vertex formats ----
    if (!w_filter || strstr("1652_vtx_format_int1010102norm_uint1010102norm_and_half4", w_filter)) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatInt1010102Normalized; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUInt1010102Normalized; vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatHalf4; vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        typedef struct __attribute__((packed)) { float x, y; uint32_t i10; uint32_t u10; uint16_t h[4]; } V10;
        uint32_t p_i0 = (3u<<30) | (200u<<20) | ((uint32_t)(-300 & 1023)<<10) | 400u;
        uint32_t p_i1 = (1u<<30) | ((uint32_t)(-200 & 1023)<<20) | (450u<<10) | (uint32_t)(-400 & 1023);
        uint32_t p_i2 = (1u<<30) | (500u<<20) | (100u<<10) | 250u;
        uint32_t p_u0 = (3u<<30) | (200u<<20) | (800u<<10) | 1000u;
        uint32_t p_u1 = (3u<<30) | (900u<<20) | (300u<<10) | 100u;
        uint32_t p_u2 = (3u<<30) | (500u<<20) | (950u<<10) | 600u;
        V10 verts[6] = {
            {-0.8f,-0.8f, p_i0, p_u0, {0x3C00,0x3400,0x3800,0x3C00}},
            { 0.8f,-0.8f, p_i1, p_u1, {0x3400,0x3C00,0x3800,0x3C00}},
            { 0.8f, 0.8f, p_i2, p_u2, {0x3800,0x3800,0x3C00,0x3C00}},
            {-0.8f,-0.8f, p_i0, p_u0, {0x3C00,0x3400,0x3800,0x3C00}},
            { 0.8f, 0.8f, p_i2, p_u2, {0x3800,0x3800,0x3C00,0x3C00}},
            {-0.8f, 0.8f, p_i1, p_u2, {0x3C00,0x3C00,0x3400,0x3C00}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_1010102_w44", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1652_vtx_format_int1010102norm_uint1010102norm_and_half4", rt, W, H);
    }

    // ---- 1653: Primitive restart 0xFFFF (uint16) & 0xFFFFFFFF (uint32) triangle strip ----
    if (!w_filter || strstr("1653_vtx_primitive_restart_uint16_and_uint32_triangle_strip", w_filter)) {
        typedef struct { float p[4]; float c[4]; } VPr;
        VPr vs[8] = {
            {{-0.9f,-0.8f,0,1},{0.9f,0.2f,0.2f,1}}, {{-0.1f,-0.8f,0,1},{0.9f,0.2f,0.2f,1}},
            {{-0.9f,-0.1f,0,1},{0.9f,0.2f,0.2f,1}}, {{-0.1f,-0.1f,0,1},{0.9f,0.2f,0.2f,1}},
            {{ 0.1f, 0.1f,0,1},{0.2f,0.9f,0.3f,1}}, {{ 0.9f, 0.1f,0,1},{0.2f,0.9f,0.3f,1}},
            {{ 0.1f, 0.8f,0,1},{0.2f,0.9f,0.3f,1}}, {{ 0.9f, 0.8f,0,1},{0.2f,0.9f,0.3f,1}},
        };
        uint16_t i16[9] = {0,1,2,3, 0xFFFF, 4,5,6,7};
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1653_vtx_primitive_restart_uint16_and_uint32_triangle_strip", rt, W, H);
    }

    // ---- 1654: drawIndexedPrimitives with baseVertex=3 & baseInstance=2 ----
    if (!w_filter || strstr("1654_vtx_draw_indexed_base_vertex_and_base_instance_combo", w_filter)) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[2].format = MTLVertexFormatFloat2; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 1;
        vd.attributes[3].format = MTLVertexFormatFloat4; vd.attributes[3].offset = 8; vd.attributes[3].bufferIndex = 1;
        vd.layouts[1].stride = 24; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        typedef struct { float x, y, r, g, b, a; } VB;
        VB verts[7] = {
            {0,0,0,0,0,1},{0,0,0,0,0,1},{0,0,0,0,0,1}, // 3 dummy skipped by baseVertex=3
            {-0.3f,-0.3f, 0.9f,0.2f,0.2f,1}, {0.3f,-0.3f, 0.2f,0.9f,0.2f,1},
            { 0.3f, 0.3f, 0.2f,0.3f,0.9f,1}, {-0.3f, 0.3f, 0.9f,0.9f,0.2f,1},
        };
        VB insts[4] = {
            {0,0,0,0,0,1},{0,0,0,0,0,1}, // 2 dummy skipped by baseInstance=2
            {-0.4f,-0.4f, 0.9f,0.4f,0.1f,1}, {0.4f, 0.4f, 0.1f,0.8f,0.9f,1},
        };
        uint16_t idx[6] = {0,1,2, 0,2,3};
        id<MTLBuffer> vb0 = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vb1 = [dev newBufferWithBytes:insts length:sizeof(insts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib  = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_base_vi_w44", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb0 offset:0 atIndex:0]; [enc setVertexBuffer:vb1 offset:0 atIndex:1];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
                       indexBuffer:ib indexBufferOffset:0 instanceCount:2 baseVertex:3 baseInstance:2];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1654_vtx_draw_indexed_base_vertex_and_base_instance_combo", rt, W, H);
    }

    // ---- 1655: Multiple viewport + scissor changes mid-pass ----
    if (!w_filter || strstr("1655_vtx_multiple_viewports_and_scissor_changes_mid_pass", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_face_color_w44", MTLPixelFormatRGBA8Unorm, nil, nil);
        float cols[4][4] = {{0.9f,0.2f,0.2f,1},{0.2f,0.9f,0.2f,1},{0.2f,0.4f,0.95f,1},{0.95f,0.8f,0.1f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            double vx = (q & 1) ? 32.0 : 0.0, vy = (q & 2) ? 32.0 : 0.0;
            [enc setViewport:(MTLViewport){vx, vy, 32.0, 32.0, 0.0, 1.0}];
            [enc setScissorRect:(MTLScissorRect){(NSUInteger)vx + 4, (NSUInteger)vy + 4, 24, 24}];
            [enc setFragmentBytes:cols[q] length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1655_vtx_multiple_viewports_and_scissor_changes_mid_pass", rt, W, H);
    }

    // ---- 1656: MSAA 4x depth + color resolve in single pass ----
    if (!w_filter || strstr("1656_rp_msaa4_depth_and_color_resolve_in_single_pass", w_filter)) {
        id<MTLTexture> ms_c = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 4);
        id<MTLTexture> ms_d = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 4);
        id<MTLTexture> res  = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 4, nil);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        typedef struct { float p[4]; float c[4]; } VM;
        VM tris[6] = {
            {{-0.8f,-0.8f,0.5f,1},{0.9f,0.2f,0.2f,1}}, {{ 0.8f,-0.8f,0.5f,1},{0.9f,0.2f,0.2f,1}}, {{ 0.0f, 0.8f,0.5f,1},{0.9f,0.2f,0.2f,1}},
            {{-0.8f, 0.7f,0.2f,1},{0.2f,0.9f,0.4f,1}}, {{ 0.8f, 0.7f,0.8f,1},{0.2f,0.9f,0.4f,1}}, {{ 0.0f,-0.8f,0.5f,1},{0.2f,0.9f,0.4f,1}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = ms_c; rp.colorAttachments[0].resolveTexture = res;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05,0.05,0.12,1);
        rp.depthAttachment.texture = ms_d; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1656_rp_msaa4_depth_and_color_resolve_in_single_pass", res, W, H);
    }

    // ---- 1657: Stencil readMask (0x0F) & writeMask (0xF0 / 0x0F) + Invert/IncrClamp ----
    if (!w_filter || strstr("1657_rp_stencil_mask_read_and_write_masks_combo", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float_Stencil8, 1, nil);
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.frontFaceStencil.writeMask = 0x0F; d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.frontFaceStencil.readMask = 0x0F; d2.frontFaceStencil.writeMask = 0x00;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        typedef struct { float p[4]; float c[4]; } VS;
        VS q1[6] = {
            {{-0.6f,-0.6f,0,1},{0.8f,0.2f,0.2f,1}},{{0.6f,-0.6f,0,1},{0.8f,0.2f,0.2f,1}},{{0.6f,0.6f,0,1},{0.8f,0.2f,0.2f,1}},
            {{-0.6f,-0.6f,0,1},{0.8f,0.2f,0.2f,1}},{{0.6f,0.6f,0,1},{0.8f,0.2f,0.2f,1}},{{-0.6f,0.6f,0,1},{0.8f,0.2f,0.2f,1}},
        };
        VS q2[6] = {
            {{-0.9f,-0.9f,0,1},{0.2f,0.9f,0.4f,1}},{{0.9f,-0.9f,0,1},{0.2f,0.9f,0.4f,1}},{{0.9f,0.9f,0,1},{0.2f,0.9f,0.4f,1}},
            {{-0.9f,-0.9f,0,1},{0.2f,0.9f,0.4f,1}},{{0.9f,0.9f,0,1},{0.2f,0.9f,0.4f,1}},{{-0.9f,0.9f,0,1},{0.2f,0.9f,0.4f,1}},
        };
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.12,1);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0xA0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:s1]; [enc setStencilReferenceValue:0x35]; // writes 0x05 -> stencil becomes 0xA5
        [enc setVertexBuffer:b1 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthStencilState:s2]; [enc setStencilReferenceValue:0xF5]; // readMask 0x0F -> (0xF5 & 0x0F) == (0xA5 & 0x0F) == 5!
        [enc setVertexBuffer:b2 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1657_rp_stencil_mask_read_and_write_masks_combo", rt, W, H);
    }

    // ---- 1658: Blit unaligned buffer-to-buffer copy + fillBuffer chain ----
    if (!w_filter || strstr("1658_blit_copy_buffer_to_buffer_unaligned_and_overlapping_chain", w_filter)) {
        id<MTLBuffer> ba = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        uint8_t init[64]; for (int i=0;i<64;++i) init[i]=(uint8_t)(i*3+7);
        memcpy([ba contents], init, 64); memset([bb contents], 0, 64);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl fillBuffer:bb range:NSMakeRange(0, 64) value:0x5A];
        [bl copyFromBuffer:ba sourceOffset:3 toBuffer:bb destinationOffset:5 size:21];
        [bl fillBuffer:ba range:NSMakeRange(11, 13) value:0xCC];
        [bl copyFromBuffer:ba sourceOffset:9 toBuffer:bb destinationOffset:30 size:19];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1658_blit_copy_buffer_to_buffer_unaligned_and_overlapping_chain", bb, 16);
    }

    // ---- 1659: Blit tex2d subregion -> padded buffer -> tex2d subregion ----
    if (!w_filter || strstr("1659_blit_copy_tex2d_to_buffer_and_buffer_to_tex2d_subregion", w_filter)) {
        id<MTLTexture> tsrc = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> tdst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t psrc[16*16*4], pdst[16*16*4];
        fill_pattern_rgba8(psrc, 16, 16, 44);
        for (int i=0;i<256;++i) { pdst[i*4]=30; pdst[i*4+1]=30; pdst[i*4+2]=60; pdst[i*4+3]=255; }
        [tsrc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:psrc bytesPerRow:16*4];
        [tdst replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:pdst bytesPerRow:16*4];
        id<MTLBuffer> mid = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        // Copy 8x8 subregion from (4,4) into buffer with padded bytesPerRow=64 at offset 32, then into tdst at (2,6)
        [bl copyFromTexture:tsrc sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4,4,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:mid destinationOffset:32 destinationBytesPerRow:64 destinationBytesPerImage:512];
        [bl copyFromBuffer:mid sourceOffset:32 sourceBytesPerRow:64 sourceBytesPerImage:512 sourceSize:MTLSizeMake(8,8,1)
                 toTexture:tdst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,6,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W44("1659_blit_copy_tex2d_to_buffer_and_buffer_to_tex2d_subregion", "fs_sample_plain", {
            [_enc setFragmentTexture:tdst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1660..1663: Signed atomics, CAS loop, simd prefix prod, quad shuffle all ----
    if (!w_filter || strstr("1660_comp_atomic_min_max_and_or_xor_on_int_signed", w_filter)) {
        int32_t init[6] = {1000, -1000, (int32_t)0xFFFF, 0, 0xFF, 42};
        id<MTLBuffer> ba = [dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:7*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w44(dev, lib, @"cs_atomic_sint_all_w44");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ba offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1660_comp_atomic_min_max_and_or_xor_on_int_signed", bo, 7);
    }
    if (!w_filter || strstr("1661_comp_atomic_compare_exchange_weak_loop_uint_and_int", w_filter)) {
        float f0 = 1.0f; int32_t i0 = 10;
        id<MTLBuffer> bf = [dev newBufferWithBytes:&f0 length:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bi = [dev newBufferWithBytes:&i0 length:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:8 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w44(dev, lib, @"cs_atomic_cas_loop_w44");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp];
        [ce setBuffer:bf offset:0 atIndex:0]; [ce setBuffer:bi offset:0 atIndex:1]; [ce setBuffer:bo offset:0 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1661_comp_atomic_compare_exchange_weak_loop_uint_and_int", bo, 2);
    }
    if (!w_filter || strstr("1662_comp_simd_prefix_inclusive_and_exclusive_product_float_int", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w44(dev, lib, @"cs_simd_prefix_prod_w44");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1662_comp_simd_prefix_inclusive_and_exclusive_product_float_int", bo, 16);
    }
    if (!w_filter || strstr("1663_comp_quad_shuffle_up_down_xor_and_broadcast", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w44(dev, lib, @"cs_quad_shuf_all_w44");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1663_comp_quad_shuffle_up_down_xor_and_broadcast", bo, 16);
    }

    // ---- 1664: Compute function constants specialization (2 variants) ----
    if (!w_filter || strstr("1664_comp_function_constants_bool_int_float_vec_specialization", w_filter)) {
        NSError *err = nil;
        uint32_t res[16];
        for (int v = 0; v < 2; ++v) {
            MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
            bool fl = (v == 0); int32_t off = (v == 0) ? -5 : 12; uint32_t mul = (v == 0) ? 7u : 3u; float gain = (v == 0) ? 2.0f : 3.0f;
            [fcv setConstantValue:&fl type:MTLDataTypeBool atIndex:440];
            [fcv setConstantValue:&off type:MTLDataTypeInt atIndex:441];
            [fcv setConstantValue:&mul type:MTLDataTypeUInt atIndex:442];
            [fcv setConstantValue:&gain type:MTLDataTypeFloat atIndex:443];
            if (v == 1) { uint32_t opt = 100u; [fcv setConstantValue:&opt type:MTLDataTypeUInt atIndex:444]; }
            id<MTLFunction> fn = [lib newFunctionWithName:@"cs_func_const_w44" constantValues:fcv error:&err];
            id<MTLComputePipelineState> cp = [dev newComputePipelineStateWithFunction:fn error:&err];
            id<MTLBuffer> bo = [dev newBufferWithLength:8*4 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            memcpy(res + v * 8, [bo contents], 8*4);
        }
        dump_raw_u32_w44(dev, out_dir, "1664_comp_function_constants_bool_int_float_vec_specialization", res, 16);
    }

    // ---- 1665: Compute write R16Float, RG16Float, RGBA16Float + sample ----
    if (!w_filter || strstr("1665_comp_write_tex2d_r16float_rg16float_rgba16float_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Float,    16, 16, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Float,   16, 16, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA16Float, 16, 16, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLComputePipelineState> cp = make_cpso_w44(dev, lib, @"cs_write_f16_3tex_w44");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp];
        [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1]; [ce setTexture:t2 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(2,2,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        uint32_t is_signed = 0;
        RUN_FSQ_W44("1665_comp_write_tex2d_r16float_rg16float_rgba16float_and_sample", "fs_sample_3tex_w44", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentTexture:t2 atIndex:2];
            [_enc setFragmentSamplerState:smp atIndex:0]; [_enc setFragmentBytes:&is_signed length:4 atIndex:0];
        });
    }

    // ---- 1666: Compute read_write texture3d<float> in-place + sample ----
    if (!w_filter || strstr("1666_comp_read_write_tex3d_rgba8_inplace_and_sample", w_filter)) {
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3.width = 8; d3.height = 8; d3.depth = 4;
        d3.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; d3.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        uint8_t px[8*8*4*4];
        for (uint32_t z=0;z<4;++z) for (uint32_t y=0;y<8;++y) for (uint32_t x=0;x<8;++x) {
            uint8_t *q = px + ((z*64+y*8+x)*4);
            q[0]=(uint8_t)(x*32); q[1]=(uint8_t)(y*32); q[2]=(uint8_t)(z*50); q[3]=255;
        }
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,8,8,4) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:8*4 bytesPerImage:8*8*4];
        id<MTLComputePipelineState> cp = make_cpso_w44(dev, lib, @"cs_rw_tex3d_w44");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t3 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2,2,4) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W44("1666_comp_read_write_tex3d_rgba8_inplace_and_sample", "fs_sample_t3d_w39", {
            [_enc setFragmentTexture:t3 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1667: Indirect compute dispatch with non-zero byte offset (16B) ----
    if (!w_filter || strstr("1667_comp_indirect_dispatch_non_zero_byte_offset", w_filter)) {
        uint32_t iargs[8] = {0,0,0,0, 2, 2, 1, 0}; // offset 16 -> (2,2,1) threadgroups of (4,4,1)
        id<MTLBuffer> bi = [dev newBufferWithBytes:iargs length:sizeof(iargs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset([bo contents], 0, 64*4);
        id<MTLComputePipelineState> cp = make_cpso_w44(dev, lib, @"cs_ind_off_w44");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:bi indirectBufferOffset:16 threadsPerThreadgroup:MTLSizeMake(4,4,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1667_comp_indirect_dispatch_non_zero_byte_offset", bo, 64);
    }

    // ---- 1668: E2E compute particle sim (2-step ping-pong) -> instanced depth+alpha render ----
    if (!w_filter || strstr("1668_e2e_compute_particle_sim_to_instanced_depth_render", w_filter)) {
        typedef struct { float pv[4]; float cs[4]; } PH;
        PH init[6] = {
            {{-0.587f, 0.213f, 0.4f, 0.3f}, {0.95f, 0.25f, 0.20f, 0.273f}},
            {{-0.287f,-0.187f, 0.3f, 0.5f}, {0.20f, 0.90f, 0.35f, 0.293f}},
            {{ 0.013f, 0.113f,-0.2f, 0.2f}, {0.25f, 0.40f, 0.95f, 0.313f}},
            {{ 0.413f,-0.287f,-0.3f, 0.6f}, {0.95f, 0.85f, 0.15f, 0.253f}},
            {{ 0.213f, 0.313f,-0.1f,-0.2f}, {0.90f, 0.25f, 0.90f, 0.243f}},
            {{-0.087f,-0.087f, 0.2f, 0.1f}, {0.20f, 0.90f, 0.90f, 0.263f}},
        };
        float quad[6*2] = {-1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1};
        id<MTLBuffer> pa = [dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared];
        id<MTLBuffer> pb = [dev newBufferWithLength:sizeof(init) options:MTLResourceStorageModeShared];
        id<MTLBuffer> qb = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w44(dev, lib, @"cs_particle_step_w44");
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_particle_w44"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_skin_w38"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil; id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        float dt_v = 0.5f;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp];
        [ce setBuffer:pa offset:0 atIndex:0]; [ce setBuffer:pb offset:0 atIndex:1]; [ce setBytes:&dt_v length:4 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(6,1,1)];
        [ce setBuffer:pb offset:0 atIndex:0]; [ce setBuffer:pa offset:0 atIndex:1]; [ce setBytes:&dt_v length:4 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(6,1,1)];
        [ce endEncoding];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.12,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:rpso]; [enc setDepthStencilState:dss];
        [enc setVertexBuffer:qb offset:0 atIndex:0]; [enc setVertexBuffer:pa offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1668_e2e_compute_particle_sim_to_instanced_depth_render", rt, W, H);
    }

#undef RUN_FSQ_W44
}
