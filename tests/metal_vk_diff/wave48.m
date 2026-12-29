// Wave 48 (1789..1828): 40 differential tests (1,840 total)

static id<MTLComputePipelineState> make_cpso_w48(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}

static void run_wave48_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W48(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1789: Local short2[4] & half2[4] & uchar2[4] & char2[4] arrays ----
    if (!w_filter || strstr("1789_frag_local_short2_half2_uchar2_char2_arrays", w_filter)) {
        struct { int16_t s2[8]; uint16_t h2[8]; uint8_t u2[8]; int8_t c2[8]; } u;
        uint16_t hv[4] = {0x3400, 0x3800, 0x3A00, 0x3C00};
        for (int i = 0; i < 8; ++i) {
            u.s2[i] = (int16_t)(-300 + i * 90);
            u.h2[i] = hv[i & 3];
            u.u2[i] = (uint8_t)(30 + i * 28);
            u.c2[i] = (int8_t)(-90 + i * 23);
        }
        RUN_FSQ_W48("1789_frag_local_short2_half2_uchar2_char2_arrays", "fs_local_sub2_arr_w48", {
            [_enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        });
    }

    // ---- 1790: threadgroup half[32] constant + dynamic GEP ----
    if (!w_filter || strstr("1790_comp_threadgroup_half32_const_and_dyn_gep", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w48(dev, lib, @"cs_tg_half_const_dyn_w48");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1790_comp_threadgroup_half32_const_and_dyn_gep", ob, 32);
    }

    // ---- 1791: threadgroup short2[16] & half2[16] & uchar4[16] ----
    if (!w_filter || strstr("1791_comp_threadgroup_short2_half2_uchar4_barrier", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w48(dev, lib, @"cs_tg_subword_vec_w48");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1791_comp_threadgroup_short2_half2_uchar4_barrier", ob, 32);
    }

    // ---- 1792: 2D non-square threadgroup int/uint [4][8] ----
    if (!w_filter || strstr("1792_comp_2d_threadgroup_int_uint_4x8", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w48(dev, lib, @"cs_tg_2d_int_w48");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,4,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1792_comp_2d_threadgroup_int_uint_4x8", ob, 64);
    }

    // ---- 1793 & 1794: non-square float matrices & half matrices ----
    RUN_FSQ_W48("1793_frag_nonsquare_float_mat_transpose_and_mul", "fs_nonsq_mat_trans_w48", {});
    RUN_FSQ_W48("1794_frag_half2x2_half3x3_half4x4_transpose_det_mul", "fs_half_mats_w48", {});

    // ---- 1795: packed_float3 / int3 / uint3 / short3 / half3 SSBO read ----
    if (!w_filter || strstr("1795_comp_packed3_float_int_uint_short_half_ssbo", w_filter)) {
        typedef struct __attribute__((packed)) {
            float pf[3]; int32_t pi[3]; uint32_t pu[3]; int16_t ps[3]; uint16_t ph[3];
        } PR48;
        PR48 inb[16];
        uint16_t hv[4] = {0x3400, 0x3800, 0x3C00, 0x4000}; // 0.25, 0.5, 1.0, 2.0
        for (int i = 0; i < 16; ++i) {
            inb[i].pf[0] = (float)i * 0.25f; inb[i].pf[1] = 0.5f; inb[i].pf[2] = 1.25f;
            inb[i].pi[0] = i * 10 - 50; inb[i].pi[1] = -i * 7; inb[i].pi[2] = i * 3 + 5;
            inb[i].pu[0] = (uint32_t)(i + 1); inb[i].pu[1] = (uint32_t)(i * 3 + 2); inb[i].pu[2] = (uint32_t)(i * 5 + 3);
            inb[i].ps[0] = (int16_t)(i * 15 - 100); inb[i].ps[1] = (int16_t)(50 - i * 8); inb[i].ps[2] = (int16_t)(i * 4);
            inb[i].ph[0] = hv[i & 3]; inb[i].ph[1] = hv[(i + 1) & 3]; inb[i].ph[2] = hv[(i + 2) & 3];
        }
        id<MTLBuffer> bi = [dev newBufferWithBytes:inb length:sizeof(inb) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*5*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w48(dev, lib, @"cs_packed3_rw_w48");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1795_comp_packed3_float_int_uint_short_half_ssbo", ob, 16*5);
    }

    // ---- 1796..1800: bool vecs, i64 frag, i64 cmp/minmax, half misc math, derivs half/vec ----
    RUN_FSQ_W48("1796_frag_bool2_bool3_bool4_logical_all_any_select_casts", "fs_bool_vecs_w48", {});
    RUN_FSQ_W48("1797_frag_int64_uint64_div_rem_shifts_clz_ctz_popcount", "fs_i64_div_bitops_w48", {});
    if (!w_filter || strstr("1798_comp_int64_uint64_min_max_clamp_abs_comparisons", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:16*6*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w48(dev, lib, @"cs_i64_cmp_minmax_w48");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1798_comp_int64_uint64_min_max_clamp_abs_comparisons", ob, 16*6);
    }
    RUN_FSQ_W48("1799_frag_half_saturate_fract_fmod_modf_frexp_ldexp_copysign", "fs_half_misc_math_w48", {});
    RUN_FSQ_W48("1800_frag_dfdx_dfdy_fwidth_half_half2_half4_float3_float4", "fs_derivs_half_vec_w48", {});

    // ---- 1801: interpolate_at_center / centroid / offset ----
    if (!w_filter || strstr("1801_frag_interpolate_at_center_centroid_offset", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_interp_at_w48", @"fs_interp_at_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1801_frag_interpolate_at_center_centroid_offset", rt, W, H);
    }

    // ---- 1802: [[front_facing]] with CW & CCW triangles and winding toggle ----
    if (!w_filter || strstr("1802_frag_front_facing_cw_vs_ccw_winding_toggle", w_filter)) {
        float tri[12] = {
            // Left: CCW in NDC
            -0.9f, -0.7f,  -0.1f, -0.7f,  -0.5f, 0.7f,
            // Right: CW in NDC
             0.1f, -0.7f,   0.5f,  0.7f,   0.9f, -0.7f
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_winding_w48", @"fs_winding_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.08,0.08,0.12,1)];
        [enc setRenderPipelineState:pso]; [enc setCullMode:MTLCullModeNone];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        MTLScissorRect topS = {0, 0, W, H/2}, botS = {0, H/2, W, H/2};
        [enc setFrontFacingWinding:MTLWindingCounterClockwise]; [enc setScissorRect:topS];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setFrontFacingWinding:MTLWindingClockwise]; [enc setScissorRect:botS];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1802_frag_front_facing_cw_vs_ccw_winding_toggle", rt, W, H);
    }

    // ---- 1803: DepthClipModeClamp vs DepthClipModeClip ----
    if (!w_filter || strstr("1803_depth_clip_mode_clamp_vs_clip", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zclip_w48"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_zclip_w48"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        float uL[8] = {-0.9f, -0.05f, -0.5f, 1.5f, 0.9f, 0.3f, 0.2f, 0.0f};
        float uR[8] = { 0.05f, 0.9f, -0.5f, 1.5f, 0.2f, 0.85f, 0.4f, 0.0f};
        [enc setDepthClipMode:MTLDepthClipModeClip];
        [enc setVertexBytes:uL length:sizeof(uL) atIndex:0]; [enc setFragmentBytes:uL length:sizeof(uL) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthClipMode:MTLDepthClipModeClamp];
        [enc setVertexBytes:uR length:sizeof(uR) atIndex:0]; [enc setFragmentBytes:uR length:sizeof(uR) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1803_depth_clip_mode_clamp_vs_clip", rt, W, H);
    }

    // ---- 1804: setDepthBias positive vs negative on coplanar quads ----
    if (!w_filter || strstr("1804_depth_bias_positive_vs_negative_coplanar", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zclip_w48"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_zclip_w48"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        float baseQ[8] = {-0.85f, 0.85f, 0.5f, 0.5f, 0.25f, 0.35f, 0.85f, 0.0f};
        [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBytes:baseQ length:sizeof(baseQ) atIndex:0]; [enc setFragmentBytes:baseQ length:sizeof(baseQ) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Left: negative bias (closer -> passes Less)
        float negQ[8] = {-0.75f, -0.05f, 0.5f, 0.5f, 0.95f, 0.25f, 0.2f, 0.0f};
        [enc setDepthBias:-100.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBytes:negQ length:sizeof(negQ) atIndex:0]; [enc setFragmentBytes:negQ length:sizeof(negQ) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Right: positive bias (farther -> fails Less)
        float posQ[8] = {0.05f, 0.75f, 0.5f, 0.5f, 0.2f, 0.95f, 0.2f, 0.0f};
        [enc setDepthBias:100.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBytes:posQ length:sizeof(posQ) atIndex:0]; [enc setFragmentBytes:posQ length:sizeof(posQ) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1804_depth_bias_positive_vs_negative_coplanar", rt, W, H);
    }

    // ---- 1805: 4-MRT with distinct MTLColorWriteMask per attachment ----
    if (!w_filter || strstr("1805_frag_mrt_4_color_write_masks_red_gb_ar_none", w_filter)) {
        MTLColorWriteMask masks[4] = {MTLColorWriteMaskRed, MTLColorWriteMaskGreen | MTLColorWriteMaskBlue,
                                      MTLColorWriteMaskRed | MTLColorWriteMaskAlpha, MTLColorWriteMaskNone};
        id<MTLTexture> ts[4];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_blendops_w47"];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        for (int i = 0; i < 4; ++i) {
            ts[i] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
            pd.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pd.colorAttachments[i].writeMask = masks[i];
            rp.colorAttachments[i].texture = ts[i]; rp.colorAttachments[i].loadAction = MTLLoadActionClear;
            rp.colorAttachments[i].clearColor = MTLClearColorMake(0.2, 0.5, 0.7, 0.4);
            rp.colorAttachments[i].storeAction = MTLStoreActionStore;
        }
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W48("1805_frag_mrt_4_color_write_masks_red_gb_ar_none", "fs_mrt4_blendops_comp_w47", {
            for (int i = 0; i < 4; ++i) [_enc setFragmentTexture:ts[i] atIndex:i];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1806: R32Float/RG32Float/RGBA32Float render targets with blending + sample ----
    if (!w_filter || strstr("1806_tex_r32f_rg32f_rgba32f_rt_blending_and_sample", w_filter)) {
        MTLPixelFormat fmts[3] = {MTLPixelFormatR32Float, MTLPixelFormatRG32Float, MTLPixelFormatRGBA32Float};
        MTLBlendOperation ops[3] = {MTLBlendOperationAdd, MTLBlendOperationMax, MTLBlendOperationAdd};
        id<MTLTexture> ts[3];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int i = 0; i < 3; ++i) {
            ts[i] = make_tex2d(dev, fmts[i], 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_f32_blend_src_w48"];
            pd.colorAttachments[0].pixelFormat = fmts[i]; pd.colorAttachments[0].blendingEnabled = YES;
            pd.colorAttachments[0].rgbBlendOperation = ops[i]; pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne; pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
            NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ts[i], 0.3, 0.4, 0.2, 1.0)];
            [enc setRenderPipelineState:pso];
            float sc[4] = {1.2f, 1.4f, 0.9f, 1.0f};
            [enc setFragmentBytes:sc length:sizeof(sc) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W48("1806_tex_r32f_rg32f_rgba32f_rt_blending_and_sample", "fs_f32_blend_comp_w48", {
            for (int i = 0; i < 3; ++i) [_enc setFragmentTexture:ts[i] atIndex:i];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1807: RGBA8Unorm_sRGB & BGRA8Unorm_sRGB render target blending + sample ----
    if (!w_filter || strstr("1807_tex_rgba8_bgra8_srgb_rt_alpha_blend_and_sample", w_filter)) {
        MTLPixelFormat fmts[2] = {MTLPixelFormatRGBA8Unorm_sRGB, MTLPixelFormatBGRA8Unorm_sRGB};
        id<MTLTexture> ts[2];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int i = 0; i < 2; ++i) {
            ts[i] = make_tex2d(dev, fmts[i], 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_srgb_blend_w48"];
            pd.colorAttachments[0].pixelFormat = fmts[i]; pd.colorAttachments[0].blendingEnabled = YES;
            pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
            pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ts[i], 0.15, 0.25, 0.4, 1.0)];
            [enc setRenderPipelineState:pso];
            float c[4] = {0.9f, 0.5f, 0.3f, 0.55f};
            [enc setFragmentBytes:c length:sizeof(c) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W48("1807_tex_rgba8_bgra8_srgb_rt_alpha_blend_and_sample", "fs_srgb_comp_w48", {
            [_enc setFragmentTexture:ts[0] atIndex:0]; [_enc setFragmentTexture:ts[1] atIndex:1];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1808: R16Unorm & RG16Unorm render target + linear sample ----
    if (!w_filter || strstr("1808_tex_r16unorm_rg16unorm_rt_and_linear_sample", w_filter)) {
        MTLPixelFormat fmts[2] = {MTLPixelFormatR16Unorm, MTLPixelFormatRG16Unorm};
        id<MTLTexture> ts[2];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int i = 0; i < 2; ++i) {
            ts[i] = make_tex2d(dev, fmts[i], 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_r8_rg8_rt_w47", fmts[i], nil, nil);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ts[i], 0,0,0,0)];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W48("1808_tex_r16unorm_rg16unorm_rt_and_linear_sample", "fs_r8_rg8_comp_w47", {
            [_enc setFragmentTexture:ts[0] atIndex:0]; [_enc setFragmentTexture:ts[1] atIndex:1];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1809: RGB9E5Float upload & sample ----
    if (!w_filter || strstr("1809_tex_rgb9e5float_upload_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGB9E5Float, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint32_t px[16*16];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            uint32_t e = 17u; // scale = 2^(17-24) = 1/128 -> max mantissa 511 -> ~4.0
            uint32_t r = (uint32_t)(x * 30 + 20), g = (uint32_t)(y * 30 + 20), b = (uint32_t)((15 - x) * 28 + 30);
            px[y*16 + x] = (e << 27u) | (b << 18u) | (g << 9u) | r;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W48("1809_tex_rgb9e5float_upload_and_sample", "fs_rgb9e5_w48", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1810: texture2d_array gather with component::x/y/z/w and offset ----
    if (!w_filter || strstr("1810_tex_2d_array_gather_components_xyzw_offset", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 2; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t buf[8*8*4];
        for (int s = 0; s < 2; ++s) {
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                int k = (y*8 + x)*4;
                buf[k+0] = (uint8_t)(x * 32 + s * 20); buf[k+1] = (uint8_t)(y * 32 + 10);
                buf[k+2] = (uint8_t)((7 - x) * 30 + s * 40); buf[k+3] = (uint8_t)(200 - y * 20);
            }
            [ta replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:s withBytes:buf bytesPerRow:8*4 bytesPerImage:8*8*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W48("1810_tex_2d_array_gather_components_xyzw_offset", "fs_t2da_gather_comp_w48", {
            [_enc setFragmentTexture:ta atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1811: texture3d gradient3d + level on 3-mip 3D texture ----
    if (!w_filter || strstr("1811_tex_3d_gradient3d_and_levels_3_mips", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        uint8_t mcols[3][3] = {{220,50,60}, {50,220,70}, {60,90,235}};
        for (int m = 0; m < 3; ++m) {
            int sz = 8 >> m; uint8_t buf[8*8*8*4];
            for (int z = 0; z < sz; ++z) for (int y = 0; y < sz; ++y) for (int x = 0; x < sz; ++x) {
                int k = ((z*sz + y)*sz + x)*4;
                buf[k+0] = (uint8_t)((mcols[m][0] + x*12) & 255);
                buf[k+1] = (uint8_t)((mcols[m][1] + y*12) & 255);
                buf[k+2] = (uint8_t)((mcols[m][2] + z*12) & 255);
                buf[k+3] = 255;
            }
            [t3 replaceRegion:MTLRegionMake3D(0,0,0,sz,sz,sz) mipmapLevel:m slice:0 withBytes:buf bytesPerRow:sz*4 bytesPerImage:sz*sz*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W48("1811_tex_3d_gradient3d_and_levels_3_mips", "fs_tex3d_grad_lvl_bias_w48", {
            [_enc setFragmentTexture:t3 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1812: depth2d_array sample_compare + gather_compare across 3 slices ----
    if (!w_filter || strstr("1812_tex_depth2d_array_sample_and_gather_compare_3_slices", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:8 height:8 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:td];
        float dpx[64];
        for (int s = 0; s < 3; ++s) {
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) dpx[y*8 + x] = ((x + y + s) & 1) ? 0.25f : 0.75f;
            [dt replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:s withBytes:dpx bytesPerRow:8*4 bytesPerImage:64*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.compareFunction = MTLCompareFunctionLess;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W48("1812_tex_depth2d_array_sample_and_gather_compare_3_slices", "fs_depth2da_cmp_gather_w48", {
            [_enc setFragmentTexture:dt atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1813: depthcube sample_compare across 6 faces ----
    if (!w_filter || strstr("1813_tex_depthcube_sample_compare_6_faces", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> dc = [dev newTextureWithDescriptor:td];
        float dpx[64];
        for (int f = 0; f < 6; ++f) {
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) dpx[y*8 + x] = (((x >> 1) + (y >> 1) + f) & 1) ? 0.2f : 0.8f;
            [dc replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:f withBytes:dpx bytesPerRow:8*4 bytesPerImage:64*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.compareFunction = MTLCompareFunctionLess;
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W48("1813_tex_depthcube_sample_compare_6_faces", "fs_depthcube_cmp_w48", {
            [_enc setFragmentTexture:dc atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1814: texture1d Repeat / MirrorRepeat / ClampToZero ----
    if (!w_filter || strstr("1814_tex_1d_repeat_mirrorrepeat_clamptozero", w_filter)) {
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor new];
        d1.textureType = MTLTextureType1D; d1.pixelFormat = MTLPixelFormatRGBA8Unorm; d1.width = 16; d1.height = 1; d1.depth = 1;
        d1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:d1];
        uint8_t p1[16*4];
        for (int i = 0; i < 16; ++i) { p1[i*4+0] = (uint8_t)(i * 16 + 8); p1[i*4+1] = (uint8_t)(240 - i * 14); p1[i*4+2] = 90; p1[i*4+3] = 255; }
        [t1 replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 withBytes:p1 bytesPerRow:0];
        MTLSamplerAddressMode modes[3] = {MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat, MTLSamplerAddressModeClampToZero};
        id<MTLSamplerState> smps[3];
        for (int i = 0; i < 3; ++i) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.sAddressMode = modes[i];
            smps[i] = [dev newSamplerStateWithDescriptor:sd];
        }
        RUN_FSQ_W48("1814_tex_1d_repeat_mirrorrepeat_clamptozero", "fs_tex1d_addr_w48", {
            [_enc setFragmentTexture:t1 atIndex:0];
            for (int i = 0; i < 3; ++i) [_enc setFragmentSamplerState:smps[i] atIndex:i];
        });
    }

    // ---- 1815: texture2d ClampToBorderColor (TransparentBlack, OpaqueBlack, OpaqueWhite) ----
    if (!w_filter || strstr("1815_tex_2d_clamp_to_border_3_colors", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[8*8*4];
        for (int i = 0; i < 64; ++i) { px[i*4+0] = 200; px[i*4+1] = 80; px[i*4+2] = 60; px[i*4+3] = 255; }
        [t replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:8*4];
        MTLSamplerBorderColor bcs[3] = {MTLSamplerBorderColorTransparentBlack, MTLSamplerBorderColorOpaqueBlack, MTLSamplerBorderColorOpaqueWhite};
        id<MTLSamplerState> smps[3];
        for (int i = 0; i < 3; ++i) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            sd.sAddressMode = MTLSamplerAddressModeClampToBorderColor; sd.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
            sd.borderColor = bcs[i];
            smps[i] = [dev newSamplerStateWithDescriptor:sd];
        }
        RUN_FSQ_W48("1815_tex_2d_clamp_to_border_3_colors", "fs_border_colors_w48", {
            [_enc setFragmentTexture:t atIndex:0];
            for (int i = 0; i < 3; ++i) [_enc setFragmentSamplerState:smps[i] atIndex:i];
        });
    }

    // ---- 1816: 2D TextureView of single slice of 2DArray & single face of Cube ----
    if (!w_filter || strstr("1816_tex_2d_view_of_2darray_slice_and_cube_face", w_filter)) {
        MTLTextureDescriptor *tda = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        tda.textureType = MTLTextureType2DArray; tda.arrayLength = 3; tda.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:tda];
        uint8_t buf[8*8*4];
        for (int s = 0; s < 3; ++s) {
            for (int i = 0; i < 64; ++i) { buf[i*4+0] = (uint8_t)(s==2 ? 230 : 40); buf[i*4+1] = (uint8_t)(s==1 ? 220 : 60); buf[i*4+2] = 90; buf[i*4+3] = 255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:s withBytes:buf bytesPerRow:8*4 bytesPerImage:64*4];
        }
        MTLTextureDescriptor *tdc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        tdc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:tdc];
        for (int f = 0; f < 6; ++f) {
            for (int i = 0; i < 64; ++i) { buf[i*4+0] = (uint8_t)(f * 40 + 20); buf[i*4+1] = (uint8_t)(240 - f * 35); buf[i*4+2] = 180; buf[i*4+3] = 255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:f withBytes:buf bytesPerRow:8*4 bytesPerImage:64*4];
        }
        id<MTLTexture> va = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(2,1)];
        id<MTLTexture> vc = [tc newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(4,1)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W48("1816_tex_2d_view_of_2darray_slice_and_cube_face", "fs_srgb_comp_w48", {
            [_enc setFragmentTexture:va atIndex:0]; [_enc setFragmentTexture:vc atIndex:1];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1817: Per-instance vertex stepRate = 2 and stepRate = 3 ----
    if (!w_filter || strstr("1817_vert_instance_step_rate_2_and_3", w_filter)) {
        float q[12] = {-0.13f,-0.4f, 0.13f,-0.4f, -0.13f,0.4f, 0.13f,-0.4f, 0.13f,0.4f, -0.13f,0.4f};
        float offs[12] = {-0.75f,0, -0.45f,0, -0.15f,0, 0.15f,0, 0.45f,0, 0.75f,0}; // 6 instances
        float c2[12] = {0.9f,0,0.2f,1,  0.5f,0,0.6f,1,  0.15f,0,0.95f,1}; // 3 entries (stepRate=2)
        float c3[8]  = {0,0.9f,0.2f,1,  0,0.25f,0.9f,1};                  // 2 entries (stepRate=3)
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.attributes[3].format = MTLVertexFormatFloat4; vd.attributes[3].offset = 0; vd.attributes[3].bufferIndex = 3;
        vd.layouts[0].stride = 8;  vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8;  vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        vd.layouts[3].stride = 16; vd.layouts[3].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[3].stepRate = 3;
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:c2 length:sizeof(c2) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b3 = [dev newBufferWithBytes:c3 length:sizeof(c3) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_step_rate_w48", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:b0 offset:0 atIndex:0]; [enc setVertexBuffer:b1 offset:0 atIndex:1];
        [enc setVertexBuffer:b2 offset:0 atIndex:2]; [enc setVertexBuffer:b3 offset:0 atIndex:3];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1817_vert_instance_step_rate_2_and_3", rt, W, H);
    }

    // ---- 1818: UInt1010102Normalized & Int1010102Normalized & UChar4Normalized_BGRA ----
    if (!w_filter || strstr("1818_vert_uint1010102n_int1010102n_bgra8n_attrs", w_filter)) {
        typedef struct { float pos[2]; uint32_t u10; uint32_t s10; uint32_t bgra; } PV48;
        uint32_t uA = (3u<<30)|(200u<<20)|(400u<<10)|100u, uB = (3u<<30)|(900u<<20)|(800u<<10)|950u;
        uint32_t sA = (1u<<30)|((uint32_t)(-300 & 0x3FF)<<10)|100u, sB = (1u<<30)|(400u<<10)|300u;
        uint32_t cA = 0xFF2040E0u, cB = 0xFFE0A030u; // BGRA bytes
        PV48 vs[6] = {
            {{-0.85f,-0.85f}, uA, sA, cA}, {{ 0.85f,-0.85f}, uB, sB, cB}, {{-0.85f, 0.85f}, uB, sA, cB},
            {{ 0.85f,-0.85f}, uB, sB, cB}, {{ 0.85f, 0.85f}, uA, sB, cA}, {{-0.85f, 0.85f}, uB, sA, cB},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2;                 vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUInt1010102Normalized;  vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatInt1010102Normalized;   vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUChar4Normalized_BGRA;  vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(PV48);
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_pack_vfmt_w48", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1818_vert_uint1010102n_int1010102n_bgra8n_attrs", rt, W, H);
    }

    // ---- 1819: Primitive restart indexed triangle strip (UInt16 0xFFFF + UInt32 0xFFFFFFFF) ----
    if (!w_filter || strstr("1819_vert_indexed_tristrip_primitive_restart_u16_u32", w_filter)) {
        typedef struct { float pos[2]; float p0, p1; float col[3]; float p2; } SV48;
        SV48 vs[8] = {
            {{-0.85f,-0.8f},0,0,{0.9f,0.2f,0.2f},0}, {{-0.15f,-0.8f},0,0,{0.9f,0.7f,0.2f},0},
            {{-0.85f,-0.1f},0,0,{0.2f,0.9f,0.3f},0}, {{-0.15f,-0.1f},0,0,{0.2f,0.4f,0.9f},0},
            {{ 0.15f, 0.1f},0,0,{0.9f,0.2f,0.9f},0}, {{ 0.85f, 0.1f},0,0,{0.2f,0.9f,0.9f},0},
            {{ 0.15f, 0.8f},0,0,{0.9f,0.9f,0.2f},0}, {{ 0.85f, 0.8f},0,0,{0.8f,0.8f,0.8f},0},
        };
        uint16_t i16[9] = {0,1,2,3, 0xFFFF, 4,5,6,7};
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_prestart_w48", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1819_vert_indexed_tristrip_primitive_restart_u16_u32", rt, W, H);
    }

    // ---- 1820: Sub-viewport with non-zero origin & znear=0.25, zfar=0.75 ----
    if (!w_filter || strstr("1820_viewport_nonzero_origin_and_znear_zfar_range", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_zclip_w48"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_zclip_w48"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 0.5; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        MTLViewport vp = {10.0, 12.0, 44.0, 40.0, 0.25, 0.75};
        [enc setViewport:vp];
        // z_ndc 0..1 maps to 0.25..0.75 -> half passes < 0.5, half fails!
        float u[8] = {-1.0f, 1.0f, 0.0f, 1.0f, 0.9f, 0.55f, 0.2f, 0.0f};
        [enc setVertexBytes:u length:sizeof(u) atIndex:0]; [enc setFragmentBytes:u length:sizeof(u) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1820_viewport_nonzero_origin_and_znear_zfar_range", rt, W, H);
    }

    // ---- 1821: Stencil IncrementWrap / DecrementWrap / IncrementClamp / DecrementClamp / Invert ----
    if (!w_filter || strstr("1821_stencil_ops_incwrap_decwrap_incclamp_decclamp_invert", w_filter)) {
        MTLStencilOperation ops[5] = {
            MTLStencilOperationIncrementWrap, MTLStencilOperationDecrementWrap,
            MTLStencilOperationIncrementClamp, MTLStencilOperationDecrementClamp, MTLStencilOperationInvert
        };
        uint32_t expected[5] = {0, 255, 255, 0, 255};
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> st = make_tex2d(dev, MTLPixelFormatStencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_strip_w47"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_strip_w47"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.clearStencil = 0; rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        uint32_t init_vals[5] = {255, 0, 255, 0, 0};
        for (int i = 0; i < 5; ++i) {
            float x0 = -1.0f + i * 0.4f, x1 = x0 + 0.4f;
            // Pass 1: set stencil to init_vals[i]
            MTLStencilDescriptor *s1 = [MTLStencilDescriptor new];
            s1.stencilCompareFunction = MTLCompareFunctionAlways; s1.depthStencilPassOperation = MTLStencilOperationReplace;
            MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new]; d1.frontFaceStencil = s1; d1.backFaceStencil = s1;
            [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:d1]];
            [enc setStencilReferenceValue:init_vals[i]];
            float u1[7] = {x0, x1, 0.5f, 0.2f, 0.2f, 0.25f, 0.0f};
            [enc setVertexBytes:u1 length:sizeof(u1) atIndex:0]; [enc setFragmentBytes:u1 length:sizeof(u1) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            // Pass 2: apply ops[i]
            MTLStencilDescriptor *s2 = [MTLStencilDescriptor new];
            s2.stencilCompareFunction = MTLCompareFunctionAlways; s2.depthStencilPassOperation = ops[i];
            MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new]; d2.frontFaceStencil = s2; d2.backFaceStencil = s2;
            [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:d2]];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            // Pass 3: test Equal expected[i] -> paint bright strip
            MTLStencilDescriptor *s3 = [MTLStencilDescriptor new];
            s3.stencilCompareFunction = MTLCompareFunctionEqual; s3.depthStencilPassOperation = MTLStencilOperationKeep;
            MTLDepthStencilDescriptor *d3 = [MTLDepthStencilDescriptor new]; d3.frontFaceStencil = s3; d3.backFaceStencil = s3;
            [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:d3]];
            [enc setStencilReferenceValue:expected[i]];
            float u3[7] = {x0, x1, 0.5f, 0.2f + i*0.18f, 0.85f - i*0.12f, 0.4f, 0.0f};
            [enc setVertexBytes:u3 length:sizeof(u3) atIndex:0]; [enc setFragmentBytes:u3 length:sizeof(u3) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1821_stencil_ops_incwrap_decwrap_incclamp_decclamp_invert", rt, W, H);
    }

    // ---- 1822: Blit copyFromBuffer:toTexture: non-zero offset/stride into 2DArray slice 1 mip 1 ----
    if (!w_filter || strstr("1822_blit_buf_to_tex2d_array_offset_stride_slice1_mip1", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 2; td.mipmapLevelCount = 2; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t raw[64 + 8 * 48]; memset(raw, 0, sizeof(raw)); // offset=64, bytesPerRow=48 (8px=32B + 16B pad)
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            int k = 64 + y * 48 + x * 4;
            raw[k+0] = (uint8_t)(x * 32 + 16); raw[k+1] = (uint8_t)(y * 32 + 16); raw[k+2] = 200; raw[k+3] = 255;
        }
        id<MTLBuffer> sb = [dev newBufferWithBytes:raw length:sizeof(raw) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:sb sourceOffset:64 sourceBytesPerRow:48 sourceBytesPerImage:8*48 sourceSize:MTLSizeMake(8,8,1)
                 toTexture:ta destinationSlice:1 destinationLevel:1 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLTexture> v = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(1,1) slices:NSMakeRange(1,1)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W48("1822_blit_buf_to_tex2d_array_offset_stride_slice1_mip1", "fs_sample_rgba16f_w47", {
            [_enc setFragmentTexture:v atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1823: Blit copyFromTexture:toBuffer: RGBA16Float & R32Uint with non-zero offset & stride ----
    if (!w_filter || strstr("1823_blit_tex_to_buf_rgba16f_and_r32u_offset_stride", w_filter)) {
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA16Float, 4, 4, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatR32Uint, 4, 4, MTLTextureUsageShaderRead, 1, 1);
        uint16_t p1[4*4*4]; uint32_t p2[4*4];
        for (int i = 0; i < 64; ++i) p1[i] = (uint16_t)(0x3400 + (i & 7) * 0x0200);
        for (int i = 0; i < 16; ++i) p2[i] = (uint32_t)(0x1000u + i * 73u);
        [t1 replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 withBytes:p1 bytesPerRow:4*8];
        [t2 replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 withBytes:p2 bytesPerRow:4*4];
        // dst buffer: 16B header + 4 rows * 48B (t1) + 4 rows * 32B (t2) = 336B = 84 u32s
        id<MTLBuffer> db = [dev newBufferWithLength:84*4 options:MTLResourceStorageModeShared];
        memset([db contents], 0, 84*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:t1 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,4,1)
                   toBuffer:db destinationOffset:16 destinationBytesPerRow:48 destinationBytesPerImage:4*48];
        [bl copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,4,1)
                   toBuffer:db destinationOffset:208 destinationBytesPerRow:32 destinationBytesPerImage:4*32];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1823_blit_tex_to_buf_rgba16f_and_r32u_offset_stride", db, 84);
    }

    // ---- 1824: Non-uniform dispatchThreads (13 x 11 x 3) ----
    if (!w_filter || strstr("1824_comp_nonuniform_dispatch_threads_13x11x3", w_filter)) {
        uint32_t n = 13*11*3;
        id<MTLBuffer> ob = [dev newBufferWithLength:n*4 options:MTLResourceStorageModeShared];
        memset([ob contents], 0, n*4);
        id<MTLComputePipelineState> cp = make_cpso_w48(dev, lib, @"cs_nonunif_grid_w48");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(13,11,3) threadsPerThreadgroup:MTLSizeMake(4,4,2)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1824_comp_nonuniform_dispatch_threads_13x11x3", ob, n);
    }

    // ---- 1825: threadgroup atomic_uint & atomic_int fetch_min/max/and/or/xor ----
    if (!w_filter || strstr("1825_comp_threadgroup_atomic_minmax_and_or_xor", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:8*4 options:MTLResourceStorageModeShared];
        memset([ob contents], 0, 8*4);
        id<MTLComputePipelineState> cp = make_cpso_w48(dev, lib, @"cs_tg_atomic_all_w48");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1825_comp_threadgroup_atomic_minmax_and_or_xor", ob, 7);
    }

    // ---- 1826: simd_ballot + simd_all + simd_any with divergent branch ----
    if (!w_filter || strstr("1826_comp_simd_ballot_all_any_divergent_branch", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w48(dev, lib, @"cs_simd_ballot_div_w48");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1826_comp_simd_ballot_all_any_divergent_branch", ob, 32);
    }

    // ---- 1827: Compute read_write texture3d<float, access::read_write> + fragment sample ----
    if (!w_filter || strstr("1827_comp_read_write_tex3d_inplace_then_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA16Float;
        td.width = 4; td.height = 4; td.depth = 4; td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        uint16_t px[4*4*4*4];
        for (int i = 0; i < 64; ++i) { px[i*4+0] = 0x3800; px[i*4+1] = 0x3400; px[i*4+2] = 0x3000; px[i*4+3] = 0x3C00; }
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:4*8 bytesPerImage:4*4*8];
        id<MTLComputePipelineState> cp = make_cpso_w48(dev, lib, @"cs_rw_tex3d_w48");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t3 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,4,4)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W48("1827_comp_read_write_tex3d_inplace_then_sample", "fs_sample_tex3d_w48", {
            [_enc setFragmentTexture:t3 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1828: E2E 3-pass deferred lighting (G-buffer MRT -> compute light -> tonemap) ----
    if (!w_filter || strstr("1828_e2e_3pass_deferred_gbuf_compute_light_tonemap", w_filter)) {
        id<MTLTexture> gpos = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> gnrm = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> galb = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,  W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> hdr  = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_def_gbuf_w48"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil; id<MTLRenderPipelineState> psoG = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpG = [MTLRenderPassDescriptor new];
        id<MTLTexture> gs[3] = {gpos, gnrm, galb};
        for (int i = 0; i < 3; ++i) {
            rpG.colorAttachments[i].texture = gs[i]; rpG.colorAttachments[i].loadAction = MTLLoadActionClear; rpG.colorAttachments[i].storeAction = MTLStoreActionStore;
        }
        id<MTLComputePipelineState> cpL = make_cpso_w48(dev, lib, @"cs_def_light_w48");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rpG];
        [e1 setRenderPipelineState:psoG]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        [e2 setComputePipelineState:cpL];
        [e2 setTexture:gpos atIndex:0]; [e2 setTexture:gnrm atIndex:1]; [e2 setTexture:galb atIndex:2]; [e2 setTexture:hdr atIndex:3];
        [e2 dispatchThreadgroups:MTLSizeMake(W/8, H/8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W48("1828_e2e_3pass_deferred_gbuf_compute_light_tonemap", "fs_def_tonemap_w48", {
            [_enc setFragmentTexture:hdr atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

#undef RUN_FSQ_W48
}
