// Wave 41 (1509..1548): 40 differential tests (1,560 total)

static id<MTLComputePipelineState> make_cpso_w41(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}
static void dump_raw_u32_w41(id<MTLDevice> dev, const char *out_dir, const char *name, const uint32_t *data, uint32_t count) {
    id<MTLBuffer> tmp = [dev newBufferWithBytes:data length:count * 4u options:MTLResourceStorageModeShared];
    dump_buf_u32(out_dir, name, tmp, count);
}

static void run_wave41_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W41(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1509..1516: select, narrow unary, bool vec, swizzle wr, geom fast, round, sincos, derivs ----
    RUN_FSQ_W41("1509_frag_int_vec_select_and_ternary_all_widths", "fs_vec_select_all_w41", {});
    RUN_FSQ_W41("1510_frag_scalar_narrow_abs_neg_and_bitwise_not", "fs_narrow_unary_w41", {});
    RUN_FSQ_W41("1511_frag_boolean_vector_any_all_not_and_or_xor", "fs_bool_vec_ops_w41", {});
    RUN_FSQ_W41("1512_frag_int_vec_swizzle_assign_and_write_masks", "fs_vec_swizzle_wr_w41", {});
    RUN_FSQ_W41("1513_frag_fast_math_vs_precise_rsqrt_sqrt_rcp_length", "fs_geom_fast_w41", {});
    RUN_FSQ_W41("1514_frag_round_rint_floor_ceil_trunc_neg_halfway", "fs_round_all_w41", {});
    RUN_FSQ_W41("1515_frag_cbrt_hypot_erf_like_and_exp_m1", "fs_sincos_trans_w41", {});
    RUN_FSQ_W41("1516_frag_dfdx_dfdy_fwidth_fine_and_coarse", "fs_derivs_vec_w41", {});

    // ---- 1517: front_facing on CW vs CCW triangles ----
    if (!w_filter || strstr("1517_frag_front_facing_and_sample_id_builtin", w_filter)) {
        float qL[6][4] = {{-0.875f,-0.5f,0.2f,1},{-0.125f,-0.5f,0.2f,1},{-0.125f,0.5f,0.2f,1},{-0.875f,-0.5f,0.2f,1},{-0.125f,0.5f,0.2f,1},{-0.875f,0.5f,0.2f,1}};
        float qR[6][4] = {{ 0.125f,-0.5f,0.6f,1},{ 0.875f, 0.5f,0.6f,1},{ 0.875f,-0.5f,0.6f,1},{ 0.125f,-0.5f,0.6f,1},{ 0.125f,0.5f,0.6f,1},{ 0.875f,0.5f,0.6f,1}};
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_front_facing_w41", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setFrontFacingWinding:MTLWindingCounterClockwise]; [enc setCullMode:MTLCullModeNone];
        [enc setVertexBytes:qL length:sizeof(qL) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setVertexBytes:qR length:sizeof(qR) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1517_frag_front_facing_and_sample_id_builtin", rt, W, H);
    }

    // ---- 1518: Fragment depth output [[depth(greater)]] & [[depth(less)]] ----
    if (!w_filter || strstr("1518_frag_depth_output_greater_and_less_qualifiers", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float,W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *p1 = [MTLRenderPipelineDescriptor new];
        p1.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"]; p1.fragmentFunction = [lib newFunctionWithName:@"fs_depth_gr_w41"];
        p1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; p1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        MTLRenderPipelineDescriptor *p2 = [MTLRenderPipelineDescriptor new];
        p2.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"]; p2.fragmentFunction = [lib newFunctionWithName:@"fs_depth_ls_w41"];
        p2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; p2.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:p1 error:&err];
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:p2 error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        float q1[6][4] = {{-1,-1,0.2f,1},{1,-1,0.2f,1},{1,1,0.2f,1},{-1,-1,0.2f,1},{1,1,0.2f,1},{-1,1,0.2f,1}};
        float q2[6][4] = {{-1,-1,0.8f,1},{1,-1,0.8f,1},{1,1,0.8f,1},{-1,-1,0.8f,1},{1,1,0.8f,1},{-1,1,0.8f,1}};
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 0.5;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setDepthStencilState:dss];
        [enc setRenderPipelineState:pso1]; [enc setVertexBytes:q1 length:sizeof(q1) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setRenderPipelineState:pso2]; [enc setVertexBytes:q2 length:sizeof(q2) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1518_frag_depth_output_greater_and_less_qualifiers", rt, W, H);
    }

    // ---- 1519: Dynamic loop over cbuf array of structs ----
    if (!w_filter || strstr("1519_frag_struct_array_of_structs_dynamic_index_in_cbuf", w_filter)) {
        typedef struct __attribute__((aligned(16))) { float pos[4]; float col[4]; float radius; int32_t kind; float pad[2]; } LightH;
        typedef struct __attribute__((aligned(16))) { LightH lights[8]; int32_t count, p0, p1, p2; } SceneH;
        SceneH sc; memset(&sc, 0, sizeof(sc)); sc.count = 5;
        LightH ls[5] = {
            {{0.25f,0.25f,0,0}, {1.0f,0.2f,0.2f,1}, 0.55f, 1, {0,0}},
            {{0.75f,0.25f,0,0}, {0.2f,1.0f,0.3f,1}, 0.55f, 0, {0,0}},
            {{0.25f,0.75f,0,0}, {0.2f,0.4f,1.0f,1}, 0.55f, 1, {0,0}},
            {{0.75f,0.75f,0,0}, {1.0f,0.85f,0.15f,1}, 0.55f, 0, {0,0}},
            {{0.50f,0.50f,0,0}, {0.8f,0.2f,0.9f,1}, 0.45f, 1, {0,0}},
        };
        memcpy(sc.lights, ls, sizeof(ls));
        RUN_FSQ_W41("1519_frag_struct_array_of_structs_dynamic_index_in_cbuf", "fs_cbuf_light_arr_w41", {
            [_enc setFragmentBytes:&sc length:sizeof(sc) atIndex:0];
        });
    }

    // ---- 1520: 4-attachment MRT independent blend per attachment ----
    if (!w_filter || strstr("1520_frag_mrt_4_same_format_blend_per_attachment_independent", w_filter)) {
        id<MTLTexture> ts[4];
        for (int i=0;i<4;++i) ts[i] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_indep_blend_w41"];
        for (int i=0;i<4;++i) pd.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = NO;
        pd.colorAttachments[1].blendingEnabled = YES;
        pd.colorAttachments[1].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha; pd.colorAttachments[1].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        pd.colorAttachments[2].blendingEnabled = YES;
        pd.colorAttachments[2].rgbBlendOperation = MTLBlendOperationReverseSubtract;
        pd.colorAttachments[2].sourceRGBBlendFactor = MTLBlendFactorOne; pd.colorAttachments[2].destinationRGBBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[3].blendingEnabled = YES;
        pd.colorAttachments[3].rgbBlendOperation = MTLBlendOperationMax;
        pd.colorAttachments[3].sourceRGBBlendFactor = MTLBlendFactorOne; pd.colorAttachments[3].destinationRGBBlendFactor = MTLBlendFactorOne;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        for (int i=0;i<4;++i) {
            rp.colorAttachments[i].texture = ts[i]; rp.colorAttachments[i].loadAction = MTLLoadActionClear;
            rp.colorAttachments[i].storeAction = MTLStoreActionStore;
            rp.colorAttachments[i].clearColor = MTLClearColorMake(0.4, 0.6, 0.7, 1.0);
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W41("1520_frag_mrt_4_same_format_blend_per_attachment_independent", "fs_mrt4_quad_comp_w41", {
            for (int i=0;i<4;++i) [_enc setFragmentTexture:ts[i] atIndex:i];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1521..1525: RGBA16Unorm, R16/RG16Unorm, R8/RG8Unorm, R32/RG32Float, RGBA8Unorm_sRGB ----
    if (!w_filter || strstr("1521_tex_2d_rgba16unorm_rt_and_linear_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA16Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p = make_pso(dev, lib, @"vs_fullscreen", @"fs_rg11b10f_w39", MTLPixelFormatRGBA16Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [e setRenderPipelineState:p]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W41("1521_tex_2d_rgba16unorm_rt_and_linear_sample", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }
    if (!w_filter || strstr("1522_tex_2d_r16unorm_rg16unorm_rt_and_linear_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Unorm,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rg11b10f_w39", MTLPixelFormatR16Unorm,  nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rg11b10f_w39", MTLPixelFormatRG16Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W41("1522_tex_2d_r16unorm_rg16unorm_rt_and_linear_sample", "fs_f16_pair_comp_w40", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }
    if (!w_filter || strstr("1523_tex_2d_r8unorm_rg8unorm_rt_and_linear_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Unorm,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rg11b10f_w39", MTLPixelFormatR8Unorm,  nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rg11b10f_w39", MTLPixelFormatRG8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W41("1523_tex_2d_r8unorm_rg8unorm_rt_and_linear_sample", "fs_f16_pair_comp_w40", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }
    if (!w_filter || strstr("1524_tex_2d_r32float_rg32float_rt_and_linear_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Float,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rg11b10f_w39", MTLPixelFormatR32Float,  nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rg11b10f_w39", MTLPixelFormatRG32Float, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W41("1524_tex_2d_r32float_rg32float_rt_and_linear_sample", "fs_f16_pair_comp_w40", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }
    if (!w_filter || strstr("1525_tex_2d_rgba8unorm_srgb_rt_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm_sRGB, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p = make_pso(dev, lib, @"vs_fullscreen", @"fs_rg11b10f_w39", MTLPixelFormatRGBA8Unorm_sRGB, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [e setRenderPipelineState:p]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W41("1525_tex_2d_rgba8unorm_srgb_rt_and_sample", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1526: Render to all 4 slices of texture2d_array ----
    if (!w_filter || strstr("1526_tex_2d_array_render_to_all_4_slices_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 4; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLRenderPipelineState> p = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        float cols[4][4] = {{0.9f,0.2f,0.2f,1},{0.2f,0.9f,0.25f,1},{0.2f,0.35f,0.95f,1},{0.95f,0.85f,0.15f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (NSUInteger sl=0; sl<4; ++sl) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.colorAttachments[0].texture = ta; rp.colorAttachments[0].slice = sl;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:p]; [e setFragmentBytes:cols[sl] length:16 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W41("1526_tex_2d_array_render_to_all_4_slices_and_sample", "fs_sample_t2da4_w39", {
            [_enc setFragmentTexture:ta atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1527: Render to all 6 faces of texturecube ----
    if (!w_filter || strstr("1527_tex_cube_render_to_all_6_faces_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:td];
        id<MTLRenderPipelineState> p = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        float cols[6][4] = {{0.9f,0.2f,0.2f,1},{0.2f,0.9f,0.2f,1},{0.2f,0.3f,0.95f,1},{0.9f,0.9f,0.2f,1},{0.9f,0.2f,0.9f,1},{0.2f,0.9f,0.9f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (NSUInteger f=0; f<6; ++f) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.colorAttachments[0].texture = cube; rp.colorAttachments[0].slice = f;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:p]; [e setFragmentBytes:cols[f] length:16 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W41("1527_tex_cube_render_to_all_6_faces_and_sample", "fs_sample_cube6_w41", {
            [_enc setFragmentTexture:cube atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1528: Render directly to mip levels 0, 1, 2 ----
    if (!w_filter || strstr("1528_tex_2d_render_to_mip_level_1_and_2", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLRenderPipelineState> p = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        float cols[3][4] = {{0.9f,0.2f,0.2f,1},{0.2f,0.9f,0.25f,1},{0.2f,0.4f,0.95f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (NSUInteger m=0; m<3; ++m) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.colorAttachments[0].texture = t; rp.colorAttachments[0].level = m;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:p]; [e setFragmentBytes:cols[m] length:16 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W41("1528_tex_2d_render_to_mip_level_1_and_2", "fs_3mips_strip_w41", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1529: Unnormalized pixel-coordinate sampler ----
    if (!w_filter || strstr("1529_tex_2d_sampler_unnormalized_pixel_coords", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t b[16*16*4];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) { int o=(y*16+x)*4; b[o]=x*16; b[o+1]=y*16; b[o+2]=((x^y)&15)*16; b[o+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:b bytesPerRow:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.normalizedCoordinates = NO; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W41("1529_tex_2d_sampler_unnormalized_pixel_coords", "fs_unnorm_smp_w41", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1530: Buffer-backed linear texture ----
    if (!w_filter || strstr("1530_tex_2d_buffer_backed_texture_read_and_sample", w_filter)) {
        NSUInteger bpr = 256; // 256B aligned row stride
        id<MTLBuffer> buf = [dev newBufferWithLength:16 * bpr options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)[buf contents]; memset(p, 0, 16 * bpr);
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
            uint8_t *px = p + y * bpr + x * 4;
            px[0] = (uint8_t)(x * 16); px[1] = (uint8_t)(y * 16); px[2] = 200; px[3] = 255;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [buf newTextureWithDescriptor:td offset:0 bytesPerRow:bpr];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W41("1530_tex_2d_buffer_backed_texture_read_and_sample", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1531: Non-normalized integer vertex attributes ----
    if (!w_filter || strstr("1531_vtx_format_int2_uint2_short2_ushort2_char2_uchar2", w_filter)) {
        typedef struct { float x, y; int32_t i2[2]; uint32_t u2[2]; int16_t s2[2]; uint16_t w2[2]; int8_t c2[2]; uint8_t b2[2]; } VI;
        VI vs[6] = {
            {-0.85f,-0.85f, {-30, 80}, {40, 90}, {60, 10}, {20, 80}, {-10, 30}, {15, 50}},
            { 0.85f,-0.85f, { 70, 20}, {80, 30}, {90, 40}, {50, 60}, { 25,-10}, {40, 70}},
            { 0.85f, 0.85f, { 40, 95}, {50,110}, {30, 80}, {70, 95}, { 15, 45}, {60, 85}},
            {-0.85f,-0.85f, {-30, 80}, {40, 90}, {60, 10}, {20, 80}, {-10, 30}, {15, 50}},
            { 0.85f, 0.85f, { 40, 95}, {50,110}, {30, 80}, {70, 95}, { 15, 45}, {60, 85}},
            {-0.85f, 0.85f, { 10, 50}, {20, 70}, {40, 50}, {30, 40}, { 5, 20}, {25, 60}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2;  vd.attributes[0].offset = offsetof(VI, x);  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatInt2;    vd.attributes[1].offset = offsetof(VI, i2); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUInt2;   vd.attributes[2].offset = offsetof(VI, u2); vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatShort2;  vd.attributes[3].offset = offsetof(VI, s2); vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatUShort2; vd.attributes[4].offset = offsetof(VI, w2); vd.attributes[4].bufferIndex = 0;
        vd.attributes[5].format = MTLVertexFormatChar2;   vd.attributes[5].offset = offsetof(VI, c2); vd.attributes[5].bufferIndex = 0;
        vd.attributes[6].format = MTLVertexFormatUChar2;  vd.attributes[6].offset = offsetof(VI, b2); vd.attributes[6].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VI);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_int_attrs_w41", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:vs length:sizeof(vs) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1531_vtx_format_int2_uint2_short2_ushort2_char2_uchar2", rt, W, H);
    }

    // ---- 1532: setVertexBufferOffset between draws ----
    if (!w_filter || strstr("1532_vtx_buffer_offset_updates_setVertexBufferOffset", w_filter)) {
        float quads[2][6][4] = {
            {{-0.875f,-0.5f,0,1},{-0.125f,-0.5f,0,1},{-0.125f,0.5f,0,1},{-0.875f,-0.5f,0,1},{-0.125f,0.5f,0,1},{-0.875f,0.5f,0,1}},
            {{ 0.125f,-0.5f,0,1},{ 0.875f,-0.5f,0,1},{ 0.875f,0.5f,0,1},{ 0.125f,-0.5f,0,1},{ 0.875f,0.5f,0,1},{ 0.125f,0.5f,0,1}},
        };
        float c0[4] = {0.9f,0.3f,0.2f,1}, c1[4] = {0.2f,0.85f,0.9f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:quads length:sizeof(quads) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setVertexBufferOffset:sizeof(quads[0]) atIndex:0]; [enc setFragmentBytes:c1 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1532_vtx_buffer_offset_updates_setVertexBufferOffset", rt, W, H);
    }

    // ---- 1533: setFragmentBufferOffset (non-256B aligned offsets 0, 16, 32, 48) ----
    if (!w_filter || strstr("1533_vtx_fragment_buffer_offset_updates_setFragmentBufferOffset", w_filter)) {
        float cols[4][4] = {{0.9f,0.2f,0.2f,1},{0.2f,0.9f,0.25f,1},{0.2f,0.35f,0.95f,1},{0.95f,0.85f,0.15f,1}};
        id<MTLBuffer> fb = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        MTLScissorRect sc[4] = {{0,0,32,32},{32,0,32,32},{0,32,32,32},{32,32,32,32}};
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setFragmentBuffer:fb offset:0 atIndex:0];
        for (int i=0;i<4;++i) {
            if (i > 0) [enc setFragmentBufferOffset:(NSUInteger)(i * 16) atIndex:0];
            [enc setScissorRect:sc[i]];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1533_vtx_fragment_buffer_offset_updates_setFragmentBufferOffset", rt, W, H);
    }

    // ---- 1534: Color MTLLoadActionLoad across two render passes ----
    if (!w_filter || strstr("1534_rp_load_action_load_across_two_render_passes", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        float c0[4] = {0.9f,0.25f,0.2f,1}, c1[4] = {0.2f,0.85f,0.35f,1};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.08,0.08,0.12,1)];
        [e1 setRenderPipelineState:pso]; [e1 setScissorRect:(MTLScissorRect){4,4,24,56}]; [e1 setFragmentBytes:c0 length:16 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor new];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionLoad; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso]; [e2 setScissorRect:(MTLScissorRect){36,4,24,56}]; [e2 setFragmentBytes:c1 length:16 atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1534_rp_load_action_load_across_two_render_passes", rt, W, H);
    }

    // ---- 1535: Depth MTLLoadActionLoad across two render passes ----
    if (!w_filter || strstr("1535_rp_depth_load_action_load_across_two_render_passes", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float,W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        float q1[6][4] = {{-0.5f,-0.5f,0.3f,1},{0.5f,-0.5f,0.3f,1},{0.5f,0.5f,0.3f,1},{-0.5f,-0.5f,0.3f,1},{0.5f,0.5f,0.3f,1},{-0.5f,0.5f,0.3f,1}};
        float q2[6][4] = {{-0.875f,-0.875f,0.5f,1},{0.875f,-0.875f,0.5f,1},{0.875f,0.875f,0.5f,1},{-0.875f,-0.875f,0.5f,1},{0.875f,0.875f,0.5f,1},{-0.875f,0.875f,0.5f,1}};
        float c1[4] = {0.9f,0.25f,0.2f,1}, c2[4] = {0.2f,0.85f,0.35f,1};
        MTLRenderPassDescriptor *rp1 = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionStore; rp1.depthAttachment.clearDepth = 1.0;
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor new];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionLoad; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp2.depthAttachment.texture = dt; rp2.depthAttachment.loadAction = MTLLoadActionLoad; rp2.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso]; [e1 setDepthStencilState:dss]; [e1 setVertexBytes:q1 length:sizeof(q1) atIndex:0]; [e1 setFragmentBytes:c1 length:16 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e1 endEncoding];
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso]; [e2 setDepthStencilState:dss]; [e2 setVertexBytes:q2 length:sizeof(q2) atIndex:0]; [e2 setFragmentBytes:c2 length:16 atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1535_rp_depth_load_action_load_across_two_render_passes", rt, W, H);
    }

    // ---- 1536: Dynamic setBlendColorRed:green:blue:alpha: ----
    if (!w_filter || strstr("1536_rp_blend_color_constant_alpha_and_rgb", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor; pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorBlendAlpha; pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        float src[4] = {0.9f, 0.8f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.2, 0.3, 0.4, 1.0)];
        [enc setRenderPipelineState:pso]; [enc setFragmentBytes:src length:16 atIndex:0];
        [enc setBlendColorRed:0.25f green:0.75f blue:0.5f alpha:1.0f]; [enc setScissorRect:(MTLScissorRect){0,0,32,64}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setBlendColorRed:0.85f green:0.15f blue:0.9f alpha:1.0f]; [enc setScissorRect:(MTLScissorRect){32,0,32,64}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1536_rp_blend_color_constant_alpha_and_rgb", rt, W, H);
    }

    // ---- 1537: TriangleFillModeLines vs Fill ----
    if (!w_filter || strstr("1537_rp_triangle_fill_mode_lines_wireframe", w_filter)) {
        float qL[6][4] = {{-0.75f,-0.5f,0,1},{-0.25f,-0.5f,0,1},{-0.25f,0.5f,0,1},{-0.75f,-0.5f,0,1},{-0.25f,0.5f,0,1},{-0.75f,0.5f,0,1}};
        float qR[6][4] = {{ 0.25f,-0.5f,0,1},{ 0.75f,-0.5f,0,1},{ 0.75f,0.5f,0,1},{ 0.25f,-0.5f,0,1},{ 0.75f,0.5f,0,1},{ 0.25f,0.5f,0,1}};
        float c0[4] = {0.95f,0.3f,0.2f,1}, c1[4] = {0.2f,0.9f,0.4f,1};
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setTriangleFillMode:MTLTriangleFillModeLines]; [enc setVertexBytes:qL length:sizeof(qL) atIndex:0]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setTriangleFillMode:MTLTriangleFillModeFill]; [enc setVertexBytes:qR length:sizeof(qR) atIndex:0]; [enc setFragmentBytes:c1 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1537_rp_triangle_fill_mode_lines_wireframe", rt, W, H);
    }

    // ---- 1538: Blit copyFromTexture array slice 1 -> slice 3 -> buffer ----
    if (!w_filter || strstr("1538_blit_copy_tex_2d_array_slice_to_slice_and_buf", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 1; td.arrayLength = 4; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t b[8*8*4];
        for (int y=0;y<8;++y) for (int x=0;x<8;++x) { int o=(y*8+x)*4; b[o]=x*30+10; b[o+1]=y*30+20; b[o+2]=177; b[o+3]=255; }
        [ta replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:1 withBytes:b bytesPerRow:32 bytesPerImage:0];
        id<MTLBuffer> dst = [dev newBufferWithLength:8*8*4 options:MTLResourceStorageModeShared];
        memset([dst contents], 0, 8*8*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:ta sourceSlice:1 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:ta destinationSlice:3 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl copyFromTexture:ta sourceSlice:3 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:dst destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:0];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1538_blit_copy_tex_2d_array_slice_to_slice_and_buf", dst, 64);
    }

    // ---- 1539: Compute setBufferOffset (0, 32, 256, 288) ----
    if (!w_filter || strstr("1539_comp_set_buffer_offset_dynamic_rebind_same_enc", w_filter)) {
        uint32_t inp[128]; for (int i=0;i<128;++i) inp[i] = (uint32_t)(i + 10);
        id<MTLBuffer> bi = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:sizeof(inp) options:MTLResourceStorageModeShared];
        memset([bo contents], 0, sizeof(inp));
        id<MTLComputePipelineState> cp = make_cpso_w41(dev, lib, @"cs_buf_off_w41");
        NSUInteger offs[4] = {0, 32, 256, 288};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
        for (int i=0;i<4;++i) {
            if (i > 0) { [ce setBufferOffset:offs[i] atIndex:0]; [ce setBufferOffset:offs[i] atIndex:1]; }
            [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        }
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[32]; const uint32_t *p = (const uint32_t *)[bo contents];
        for (int i=0;i<4;++i) memcpy(res + i*8, p + offs[i]/4, 32);
        dump_raw_u32_w41(dev, out_dir, "1539_comp_set_buffer_offset_dynamic_rebind_same_enc", res, 32);
    }

    // ---- 1540..1543: CAS histogram, tg transpose8, simd bitops, quad ops ----
    if (!w_filter || strstr("1540_comp_atomic_cmpxchg_weak_and_strong_histogram", w_filter)) {
        uint32_t inp[32]; for (int i=0;i<32;++i) inp[i] = (uint32_t)((i * 19 + 7) % 101);
        id<MTLBuffer> bi = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bh = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bm = [dev newBufferWithLength:4  options:MTLResourceStorageModeShared];
        memset([bh contents], 0, 32); memset([bm contents], 0, 4);
        id<MTLComputePipelineState> cp = make_cpso_w41(dev, lib, @"cs_cas_hist_w41");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bh offset:0 atIndex:1]; [ce setBuffer:bm offset:0 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[9]; memcpy(res, [bh contents], 32); res[8] = *(const uint32_t *)[bm contents];
        dump_raw_u32_w41(dev, out_dir, "1540_comp_atomic_cmpxchg_weak_and_strong_histogram", res, 9);
    }
    if (!w_filter || strstr("1541_comp_tg_matrix_transpose_8x8_with_padding", w_filter)) {
        uint32_t inp[64]; for (int i=0;i<64;++i) inp[i] = (uint32_t)(i + 1);
        id<MTLBuffer> bi = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w41(dev, lib, @"cs_tg_transpose8_w41");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1541_comp_tg_matrix_transpose_8x8_with_padding", bo, 64);
    }
    if (!w_filter || strstr("1542_comp_simd_and_or_xor_uint_4lane", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w41(dev, lib, @"cs_simd_bit_w41");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1542_comp_simd_and_or_xor_uint_4lane", bo, 4);
    }
    if (!w_filter || strstr("1543_comp_simd_quad_shuffle_and_quad_broadcast", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:12*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w41(dev, lib, @"cs_quad_ops_w41");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1543_comp_simd_quad_shuffle_and_quad_broadcast", bo, 12);
    }

    // ---- 1544: Compute write R32Float & RG32Float ----
    if (!w_filter || strstr("1544_comp_write_tex2d_r32float_rg32float_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Float,  32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG32Float, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLComputePipelineState> cp = make_cpso_w41(dev, lib, @"cs_write_f32_pair_w41");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W41("1544_comp_write_tex2d_r32float_rg32float_and_sample", "fs_f16_pair_comp_w40", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1545: Compute read_write R32Uint 2-pass in-place accumulation ----
    if (!w_filter || strstr("1545_comp_read_write_tex2d_r32uint_atomic_like_inc", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatR32Uint, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        uint32_t z[32*32]; for (int i=0;i<32*32;++i) z[i] = 10u;
        [t replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:z bytesPerRow:32*4];
        id<MTLComputePipelineState> cp = make_cpso_w41(dev, lib, @"cs_rw_r32u_w41");
        uint32_t a1 = 5u, a2 = 12u;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t atIndex:0];
        [ce setBytes:&a1 length:4 atIndex:0]; [ce dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce setBytes:&a2 length:4 atIndex:0]; [ce dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W41("1545_comp_read_write_tex2d_r32uint_atomic_like_inc", "fs_read_r32u_w41", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1546: Compute kernel sampling mipmapped texture2d with sampler ----
    if (!w_filter || strstr("1546_comp_sampler_in_compute_mipmapped_tex2d", w_filter)) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 4, 1);
        uint8_t mcols[4][4] = {{230,40,40,255},{40,220,50,255},{50,70,235,255},{235,220,40,255}};
        for (NSUInteger m=0; m<4; ++m) {
            NSUInteger sz = 32 >> m; uint8_t b[32*32*4];
            for (NSUInteger i=0;i<sz*sz;++i) memcpy(b+i*4, mcols[m], 4);
            [src replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m withBytes:b bytesPerRow:sz*4];
        }
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLComputePipelineState> cp = make_cpso_w41(dev, lib, @"cs_sample_mip_w41");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:src atIndex:0]; [ce setTexture:dst atIndex:1]; [ce setSamplerState:smp atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(W/8, H/8, 1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1546_comp_sampler_in_compute_mipmapped_tex2d", dst, W, H);
    }

    // ---- 1547: Compute constant struct array + mixed SSBO struct output ----
    if (!w_filter || strstr("1547_comp_constant_buffer_plus_ssbo_struct_array", w_filter)) {
        typedef struct { float scale; int32_t bias; float pad[2]; } CfgH;
        CfgH cfg[4] = {{1.5f, 3, {0,0}}, {2.0f, -2, {0,0}}, {0.5f, 10, {0,0}}, {3.0f, 1, {0,0}}};
        float inp[8] = {1,2,3,4,5,6,7,8};
        id<MTLBuffer> bi = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:8 * 24 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w41(dev, lib, @"cs_mixed_struct_w41");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBytes:cfg length:sizeof(cfg) atIndex:0];
        [ce setBuffer:bi offset:0 atIndex:1]; [ce setBuffer:bo offset:0 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1547_comp_constant_buffer_plus_ssbo_struct_array", bo, 8 * 6);
    }

    // ---- 1548: E2E Compute particle simulation -> Instanced quad render ----
    if (!w_filter || strstr("1548_e2e_compute_particle_sim_to_instanced_render", w_filter)) {
        float quad[6][2] = {{-1,-1},{1,-1},{1,1},{-1,-1},{1,1},{-1,1}};
        id<MTLBuffer> pbuf = [dev newBufferWithLength:16 * 32 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w41(dev, lib, @"cs_sim_particles_w41");
        id<MTLRenderPipelineState> rp = make_pso(dev, lib, @"vs_particle_inst_w41", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:pbuf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [re setRenderPipelineState:rp]; [re setVertexBytes:quad length:sizeof(quad) atIndex:0]; [re setVertexBuffer:pbuf offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:16];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1548_e2e_compute_particle_sim_to_instanced_render", rt, W, H);
    }
}
