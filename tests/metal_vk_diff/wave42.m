// Wave 42 (1549..1588): 40 differential tests (1,600 TOTAL MILESTONE!)

static id<MTLComputePipelineState> make_cpso_w42(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}
static void dump_raw_u32_w42(id<MTLDevice> dev, const char *out_dir, const char *name, const uint32_t *data, uint32_t count) {
    id<MTLBuffer> tmp = [dev newBufferWithBytes:data length:count * 4u options:MTLResourceStorageModeShared];
    dump_buf_u32(out_dir, name, tmp, count);
}

static void run_wave42_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W42(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1549..1555: rotate/absdiff, sat/hadd, half mix/trans, int vec3, local 2D array, do-while ----
    RUN_FSQ_W42("1549_frag_rotate_and_absdiff_signed_unsigned_scalar_vec", "fs_rotate_absdiff_w42", {});
    RUN_FSQ_W42("1550_frag_addsat_subsat_hadd_rhadd_signed_unsigned", "fs_sat_hadd_w42", {});
    RUN_FSQ_W42("1551_frag_fmin_fmax_fclamp_mix_step_smoothstep_half4", "fs_half_mix_smooth_w42", {});
    RUN_FSQ_W42("1552_frag_half_trig_exp_log_pow_rsqrt_sqrt", "fs_half_trans_w42", {});
    RUN_FSQ_W42("1553_frag_int_vec3_arith_cmp_select_and_swizzle", "fs_int_vec3_all_w42", {});
    RUN_FSQ_W42("1554_frag_local_struct_array_of_arrays_2d_dynamic_rw", "fs_local_2d_dyn_w42", {});
    RUN_FSQ_W42("1555_frag_do_while_and_nested_break_continue_phi", "fs_dowhile_phi_w42", {});

    // ---- 1556: packed float/half cbuf ----
    if (!w_filter || strstr("1556_frag_packed_float2_float3_half2_half3_half4_cbuf", w_filter)) {
        typedef struct {
            float pf2[2]; float pf3[3]; float pad0;
            uint16_t ph2[2]; uint16_t ph3[3]; uint16_t pad1; uint16_t ph4[4];
        } PackedFHH;
        PackedFHH u = {
            .pf2 = {0.8f, 0.3f}, .pf3 = {0.4f, 0.9f, 0.6f}, .pad0 = 0.0f,
            .ph2 = {0x3800, 0x3A66}, .ph3 = {0x3400, 0x3999, 0x3B33}, .pad1 = 0,
            .ph4 = {0x3800, 0x3400, 0x3A00, 0x3C00},
        };
        RUN_FSQ_W42("1556_frag_packed_float2_float3_half2_half3_half4_cbuf", "fs_packed_fh_cbuf_w42", {
            [_enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        });
    }

    // ---- 1557: MSAA4 [[sample_mask]] + resolve ----
    if (!w_filter || strstr("1557_frag_sample_mask_output_msaa4_resolve", w_filter)) {
        id<MTLTexture> ms = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 4);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_msaa4_mask_w42"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.rasterSampleCount = 4;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].resolveTexture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.15, 0.3, 1.0);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1557_frag_sample_mask_output_msaa4_resolve", rt, W, H);
    }

    // ---- 1558: MSAA4 alphaToCoverageEnabled + resolve ----
    if (!w_filter || strstr("1558_frag_msaa4_alpha_to_coverage_and_resolve", w_filter)) {
        id<MTLTexture> ms = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 4);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_msaa4_a2c_w42"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.rasterSampleCount = 4; pd.alphaToCoverageEnabled = YES;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].resolveTexture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.35, 1.0);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1558_frag_msaa4_alpha_to_coverage_and_resolve", rt, W, H);
    }

    // ---- 1559: [[early_fragment_tests]] rejecting occluded SSBO atomic ----
    if (!w_filter || strstr("1559_frag_depth_clip_and_early_fragment_tests_with_ssbo", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float,W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLBuffer> cnt = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        memset([cnt contents], 0, 4);
        MTLRenderPipelineDescriptor *p1 = [MTLRenderPipelineDescriptor new];
        p1.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"]; p1.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        p1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; p1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        MTLRenderPipelineDescriptor *p2 = [MTLRenderPipelineDescriptor new];
        p2.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"]; p2.fragmentFunction = [lib newFunctionWithName:@"fs_early_z_ssbo_w42"];
        p2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; p2.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:p1 error:&err];
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:p2 error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        // Occluder covers left half (32x64 = 2048 px) at z=0.2; early-Z quad covers full screen (4096 px) at z=0.5 -> only 2048 px pass!
        float qOcc[6][4] = {{-1,-1,0.2f,1},{0,-1,0.2f,1},{0,1,0.2f,1},{-1,-1,0.2f,1},{0,1,0.2f,1},{-1,1,0.2f,1}};
        float qFull[6][4] = {{-1,-1,0.5f,1},{1,-1,0.5f,1},{1,1,0.5f,1},{-1,-1,0.5f,1},{1,1,0.5f,1},{-1,1,0.5f,1}};
        float c0[4] = {0.8f,0.2f,0.2f,1};
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setDepthStencilState:dss];
        [enc setRenderPipelineState:pso1]; [enc setVertexBytes:qOcc length:sizeof(qOcc) atIndex:0]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setRenderPipelineState:pso2]; [enc setVertexBytes:qFull length:sizeof(qFull) atIndex:0]; [enc setFragmentBuffer:cnt offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1559_frag_depth_clip_and_early_fragment_tests_with_ssbo", cnt, 1);
    }

    // ---- 1560: 4-attachment MRT mixed R32Float + RG16Float + RGBA8Unorm + RGBA16Uint ----
    if (!w_filter || strstr("1560_frag_mrt_4_mixed_r32f_rg16f_rgba8_rgba16u", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Float,   32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Float,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t3 = make_tex2d(dev, MTLPixelFormatRGBA16Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_mix_w42"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatR32Float;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRG16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[3].pixelFormat = MTLPixelFormatRGBA16Uint;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        id<MTLTexture> ts[4] = {t0,t1,t2,t3};
        for (int i=0;i<4;++i) { rp.colorAttachments[i].texture = ts[i]; rp.colorAttachments[i].loadAction = MTLLoadActionClear; rp.colorAttachments[i].storeAction = MTLStoreActionStore; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W42("1560_frag_mrt_4_mixed_r32f_rg16f_rgba8_rgba16u", "fs_mrt4_mix_comp_w42", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
            [_enc setFragmentTexture:t2 atIndex:2]; [_enc setFragmentTexture:t3 atIndex:3];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1561: texture2d_ms<float> per-sample read ----
    if (!w_filter || strstr("1561_tex_2d_msaa4_read_per_sample_in_shader", w_filter)) {
        id<MTLTexture> ms = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 4);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_msaa4_mask_w42"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.rasterSampleCount = 4;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.4, 1.0);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W42("1561_tex_2d_msaa4_read_per_sample_in_shader", "fs_msaa4_read_w42", {
            [_enc setFragmentTexture:ms atIndex:0];
        });
    }

    // ---- 1562..1565: R16/RG16 Sint & Uint, BGRA8Unorm, RGBA32Uint & RGBA32Sint ----
    if (!w_filter || strstr("1562_tex_2d_r16sint_rg16sint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Sint,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_r32s_w39", MTLPixelFormatR16Sint,  nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_r32s_w39", MTLPixelFormatRG16Sint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, -50,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, -50,-50,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W42("1562_tex_2d_r16sint_rg16sint_rt_and_read", "fs_read_s32_pair_w39", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }
    if (!w_filter || strstr("1563_tex_2d_r16uint_rg16uint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Uint,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_r32u_w39", MTLPixelFormatR16Uint,  nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_r32u_w39", MTLPixelFormatRG16Uint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W42("1563_tex_2d_r16uint_rg16uint_rt_and_read", "fs_read_u32_pair_w39", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }
    if (!w_filter || strstr("1564_tex_2d_bgra8unorm_rt_and_linear_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatBGRA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p = make_pso(dev, lib, @"vs_fullscreen", @"fs_rg11b10f_w39", MTLPixelFormatBGRA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [e setRenderPipelineState:p]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W42("1564_tex_2d_bgra8unorm_rt_and_linear_sample", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }
    if (!w_filter || strstr("1565_tex_2d_rgba32uint_rgba32sint_rt_and_read", w_filter)) {
        id<MTLTexture> tu = make_tex2d(dev, MTLPixelFormatRGBA32Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> ts = make_tex2d(dev, MTLPixelFormatRGBA32Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pu = make_pso(dev, lib, @"vs_fullscreen", @"fs_r32u_w39", MTLPixelFormatRGBA32Uint, nil, nil);
        id<MTLRenderPipelineState> ps = make_pso(dev, lib, @"vs_fullscreen", @"fs_r32s_w39", MTLPixelFormatRGBA32Sint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(tu, 0,0,0,0)];
        [e0 setRenderPipelineState:pu]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ts, -50,-50,0,0)];
        [e1 setRenderPipelineState:ps]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W42("1565_tex_2d_rgba32uint_rgba32sint_rt_and_read", "fs_read_rgba32_us_w42", {
            [_enc setFragmentTexture:tu atIndex:0]; [_enc setFragmentTexture:ts atIndex:1];
        });
    }

    // ---- 1566: sRGB view of linear RGBA8 & linear view of sRGB RGBA8 ----
    if (!w_filter || strstr("1566_tex_2d_srgb_view_of_linear_rgba8_and_vice_versa", w_filter)) {
        id<MTLTexture> tlin = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,      16, 16, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
        id<MTLTexture> tsrg = make_tex2d(dev, MTLPixelFormatRGBA8Unorm_sRGB, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
        uint8_t b[16*16*4];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) { int o=(y*16+x)*4; b[o]=x*16+8; b[o+1]=y*16+8; b[o+2]=128; b[o+3]=255; }
        [tlin replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:b bytesPerRow:64];
        [tsrg replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:b bytesPerRow:64];
        id<MTLTexture> v0 = [tlin newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];
        id<MTLTexture> v1 = [tsrg newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W42("1566_tex_2d_srgb_view_of_linear_rgba8_and_vice_versa", "fs_srgb_view_pair_w42", {
            [_enc setFragmentTexture:v0 atIndex:0]; [_enc setFragmentTexture:v1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1567: gather on int & uint textures ----
    if (!w_filter || strstr("1567_tex_2d_gather_int_and_uint_textures", w_filter)) {
        id<MTLTexture> ti = make_tex2d(dev, MTLPixelFormatRGBA16Sint, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> tu = make_tex2d(dev, MTLPixelFormatRGBA16Uint, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        int16_t bi[16*16*4]; uint16_t bu[16*16*4];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
            int o=(y*16+x)*4;
            bi[o]=(int16_t)(x*12-90); bi[o+1]=0; bi[o+2]=0; bi[o+3]=100;
            bu[o]=0; bu[o+1]=(uint16_t)(y*16+10); bu[o+2]=0; bu[o+3]=255;
        }
        [ti replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:bi bytesPerRow:16*8];
        [tu replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:bu bytesPerRow:16*8];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W42("1567_tex_2d_gather_int_and_uint_textures", "fs_gather_int_uint_w42", {
            [_enc setFragmentTexture:ti atIndex:0]; [_enc setFragmentTexture:tu atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1568: depthcube sample_compare ----
    if (!w_filter || strstr("1568_tex_cube_gather_compare_depth_cube", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:16 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dc = [dev newTextureWithDescriptor:td];
        double ds[6] = {0.2, 0.8, 0.3, 0.7, 0.4, 0.9};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (NSUInteger f=0; f<6; ++f) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.depthAttachment.texture = dc; rp.depthAttachment.slice = f;
            rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = ds[f];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp]; [e endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> cs = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W42("1568_tex_cube_gather_compare_depth_cube", "fs_depth_cube_cmp_w42", {
            [_enc setFragmentTexture:dc atIndex:0]; [_enc setFragmentSamplerState:cs atIndex:0];
        });
    }

    // ---- 1569: depth2d_array sample_compare ----
    if (!w_filter || strstr("1569_tex_2d_array_sample_compare_depth_array", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatDepth32Float;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 3; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> da = [dev newTextureWithDescriptor:td];
        double ds[3] = {0.25, 0.75, 0.35};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (NSUInteger sl=0; sl<3; ++sl) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.depthAttachment.texture = da; rp.depthAttachment.slice = sl;
            rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = ds[sl];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp]; [e endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> cs = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W42("1569_tex_2d_array_sample_compare_depth_array", "fs_depth_arr_cmp_w42", {
            [_enc setFragmentTexture:da atIndex:0]; [_enc setFragmentSamplerState:cs atIndex:0];
        });
    }

    // ---- 1570: texture3d read across mips 0, 1, 2 ----
    if (!w_filter || strstr("1570_tex_3d_read_multiple_mips_and_slices", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        for (NSUInteger m=0; m<3; ++m) {
            NSUInteger sz = 8 >> m; uint8_t b[8*8*8*4];
            for (NSUInteger z=0;z<sz;++z) for (NSUInteger y=0;y<sz;++y) for (NSUInteger x=0;x<sz;++x) {
                NSUInteger o = ((z*sz+y)*sz+x)*4;
                b[o]=(uint8_t)(m*90+35); b[o+1]=(uint8_t)(x*(255/(sz>1?sz-1:1))); b[o+2]=(uint8_t)(y*(255/(sz>1?sz-1:1))); b[o+3]=255;
            }
            [t3 replaceRegion:MTLRegionMake3D(0,0,0,sz,sz,sz) mipmapLevel:m slice:0 withBytes:b bytesPerRow:sz*4 bytesPerImage:sz*sz*4];
        }
        RUN_FSQ_W42("1570_tex_3d_read_multiple_mips_and_slices", "fs_tex3d_read_mips_w42", {
            [_enc setFragmentTexture:t3 atIndex:0];
        });
    }

    // ---- 1571: Float3, Half2, Half3, UChar4, Char4 vertex formats ----
    if (!w_filter || strstr("1571_vtx_format_float3_half2_half3_uchar4_char4", w_filter)) {
        typedef struct { float p[3]; uint16_t h2[2]; uint16_t h3[3]; uint16_t pad; uint8_t u4[4]; int8_t c4[4]; } VM;
        VM vs[6] = {
            {{-0.85f,-0.85f,0}, {0x3B33,0x3266}, {0x3A66,0x3266,0x3400}, 0, {220,40,60,255}, {-60,40,-20,100}},
            {{ 0.85f,-0.85f,0}, {0x3266,0x3B33}, {0x3266,0x3A66,0x3533}, 0, {40,220,80,255}, { 60,-40,40,100}},
            {{ 0.85f, 0.85f,0}, {0x3400,0x3533}, {0x3400,0x3533,0x3B99}, 0, {60,80,235,255}, { 40,80,100,100}},
            {{-0.85f,-0.85f,0}, {0x3B33,0x3266}, {0x3A66,0x3266,0x3400}, 0, {220,40,60,255}, {-60,40,-20,100}},
            {{ 0.85f, 0.85f,0}, {0x3400,0x3533}, {0x3400,0x3533,0x3B99}, 0, {60,80,235,255}, { 40,80,100,100}},
            {{-0.85f, 0.85f,0}, {0x3A66,0x3A66}, {0x3A66,0x3A66,0x3000}, 0, {210,200,30,255}, { 80,60,-40,100}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = offsetof(VM, p);  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatHalf2;  vd.attributes[1].offset = offsetof(VM, h2); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatHalf3;  vd.attributes[2].offset = offsetof(VM, h3); vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUChar4; vd.attributes[3].offset = offsetof(VM, u4); vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatChar4;  vd.attributes[4].offset = offsetof(VM, c4); vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VM);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_mix_w42", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:vs length:sizeof(vs) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1571_vtx_format_float3_half2_half3_uchar4_char4", rt, W, H);
    }

    // ---- 1572: Per-instance stepRate=2 divisor ----
    if (!w_filter || strstr("1572_vtx_step_rate_2_per_instance_divisor", w_filter)) {
        float quad[6][2] = {{-1,-1},{1,-1},{1,1},{-1,-1},{1,1},{-1,1}};
        float cols[2][4] = {{0.95f,0.25f,0.2f,1.0f}, {0.2f,0.85f,0.95f,1.0f}};
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8;  vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 2;
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_step_rate2_w42", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:quad length:sizeof(quad) atIndex:0]; [enc setVertexBytes:cols length:sizeof(cols) atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1572_vtx_step_rate_2_per_instance_divisor", rt, W, H);
    }

    // ---- 1573: Cull Front/Back x Winding CW/CCW ----
    if (!w_filter || strstr("1573_vtx_cull_front_vs_cull_back_cw_ccw", w_filter)) {
        float qCCW[6][4] = {{-1,-1,0,1},{1,-1,0,1},{1,1,0,1},{-1,-1,0,1},{1,1,0,1},{-1,1,0,1}};
        MTLCullMode cms[4] = {MTLCullModeBack, MTLCullModeFront, MTLCullModeBack, MTLCullModeFront};
        MTLWinding  wds[4] = {MTLWindingCounterClockwise, MTLWindingCounterClockwise, MTLWindingClockwise, MTLWindingClockwise};
        MTLScissorRect scs[4] = {{0,0,32,32},{32,0,32,32},{0,32,32,32},{32,32,32,32}};
        float cols[4][4] = {{0.9f,0.2f,0.2f,1},{0.2f,0.9f,0.25f,1},{0.2f,0.4f,0.95f,1},{0.95f,0.85f,0.2f,1}};
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.08,0.08,0.12,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:qCCW length:sizeof(qCCW) atIndex:0];
        for (int i=0;i<4;++i) {
            [enc setCullMode:cms[i]]; [enc setFrontFacingWinding:wds[i]];
            [enc setScissorRect:scs[i]]; [enc setFragmentBytes:cols[i] length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1573_vtx_cull_front_vs_cull_back_cw_ccw", rt, W, H);
    }

    // ---- 1574 & 1575: Occlusion queries (Boolean & Counting) ----
    if (!w_filter || strstr("1574_rp_occlusion_query_boolean_visible_vs_occluded", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float,W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLBuffer> vbuf = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset([vbuf contents], 0, 16);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        float qVis[6][4] = {{-0.5f,-0.5f,0.3f,1},{0.5f,-0.5f,0.3f,1},{0.5f,0.5f,0.3f,1},{-0.5f,-0.5f,0.3f,1},{0.5f,0.5f,0.3f,1},{-0.5f,0.5f,0.3f,1}};
        float qOcc[6][4] = {{-0.25f,-0.25f,0.7f,1},{0.25f,-0.25f,0.7f,1},{0.25f,0.25f,0.7f,1},{-0.25f,-0.25f,0.7f,1},{0.25f,0.25f,0.7f,1},{-0.25f,0.25f,0.7f,1}};
        float c0[4] = {0.9f,0.3f,0.2f,1};
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        rp.visibilityResultBuffer = vbuf;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:0];
        [enc setVertexBytes:qVis length:sizeof(qVis) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:8];
        [enc setVertexBytes:qOcc length:sizeof(qOcc) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        const uint64_t *res64 = (const uint64_t *)[vbuf contents];
        uint32_t out[2] = { res64[0] ? 1u : 0u, res64[1] ? 1u : 0u };
        dump_raw_u32_w42(dev, out_dir, "1574_rp_occlusion_query_boolean_visible_vs_occluded", out, 2);
    }
    if (!w_filter || strstr("1575_rp_occlusion_query_counting_exact_pixels", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLBuffer> vbuf = [dev newBufferWithLength:8 options:MTLResourceStorageModeShared];
        memset([vbuf contents], 0, 8);
        // [-0.25, 0.25] on 64x64 = 16x16 = 256 exact pixels
        float q[6][4] = {{-0.25f,-0.25f,0,1},{0.25f,-0.25f,0,1},{0.25f,0.25f,0,1},{-0.25f,-0.25f,0,1},{0.25f,0.25f,0,1},{-0.25f,0.25f,0,1}};
        float c0[4] = {0.2f,0.9f,0.3f,1};
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.visibilityResultBuffer = vbuf;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:q length:sizeof(q) atIndex:0]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t px = (uint32_t)(*(const uint64_t *)[vbuf contents]);
        dump_raw_u32_w42(dev, out_dir, "1575_rp_occlusion_query_counting_exact_pixels", &px, 1);
    }

    // ---- 1576: Different front vs back stencil ops ----
    if (!w_filter || strstr("1576_rp_stencil_different_front_and_back_ops", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> st = make_tex2d(dev, MTLPixelFormatStencil8,   W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil = [MTLStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        d1.backFaceStencil = [MTLStencilDescriptor new];
        d1.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.backFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil = [MTLStencilDescriptor new]; d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:d1], dss2 = [dev newDepthStencilStateWithDescriptor:d2];
        float qL[6][4] = {{-0.875f,-0.5f,0,1},{-0.125f,-0.5f,0,1},{-0.125f,0.5f,0,1},{-0.875f,-0.5f,0,1},{-0.125f,0.5f,0,1},{-0.875f,0.5f,0,1}};
        float qR[6][4] = {{ 0.125f,-0.5f,0,1},{ 0.875f, 0.5f,0,1},{ 0.875f,-0.5f,0,1},{ 0.125f,-0.5f,0,1},{ 0.125f,0.5f,0,1},{ 0.875f,0.5f,0,1}};
        float qF[6][4] = {{-1,-1,0,1},{1,-1,0,1},{1,1,0,1},{-1,-1,0,1},{1,1,0,1},{-1,1,0,1}};
        float c0[4]={0.2f,0.2f,0.25f,1}, c1[4]={0.9f,0.3f,0.2f,1}, c9[4]={0.2f,0.85f,0.9f,1};
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setFrontFacingWinding:MTLWindingCounterClockwise]; [enc setCullMode:MTLCullModeNone];
        [enc setDepthStencilState:dss1]; [enc setStencilReferenceValue:9]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc setVertexBytes:qL length:sizeof(qL) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; // front -> inc to 1
        [enc setVertexBytes:qR length:sizeof(qR) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; // back -> replace 9
        [enc setDepthStencilState:dss2]; [enc setVertexBytes:qF length:sizeof(qF) atIndex:0];
        [enc setStencilReferenceValue:1]; [enc setFragmentBytes:c1 length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setStencilReferenceValue:9]; [enc setFragmentBytes:c9 length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1576_rp_stencil_different_front_and_back_ops", rt, W, H);
    }

    // ---- 1577: Blit copyFromTexture 3D subregion -> 3D -> buffer ----
    if (!w_filter || strstr("1577_blit_copy_tex_3d_subregion_to_tex_3d_and_buf", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> s3 = [dev newTextureWithDescriptor:td], d3 = [dev newTextureWithDescriptor:td];
        uint8_t b[8*8*8*4];
        for (int z=0;z<8;++z) for (int y=0;y<8;++y) for (int x=0;x<8;++x) { int o=((z*8+y)*8+x)*4; b[o]=x*30; b[o+1]=y*30; b[o+2]=z*30; b[o+3]=255; }
        [s3 replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:b bytesPerRow:32 bytesPerImage:256];
        id<MTLBuffer> outb = [dev newBufferWithLength:4*4*4*4 options:MTLResourceStorageModeShared];
        memset([outb contents], 0, 4*4*4*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:s3 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(2,2,2) sourceSize:MTLSizeMake(4,4,4)
                  toTexture:d3 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(1,1,1)];
        [bl copyFromTexture:d3 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(1,1,1) sourceSize:MTLSizeMake(4,4,4)
                   toBuffer:outb destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:64];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1577_blit_copy_tex_3d_subregion_to_tex_3d_and_buf", outb, 64);
    }

    // ---- 1578: Blit copyFromBuffer -> texture2d_array 3 slices ----
    if (!w_filter || strstr("1578_blit_copy_buffer_to_tex_2d_array_slices", w_filter)) {
        id<MTLBuffer> src = [dev newBufferWithLength:3 * 8 * 8 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)[src contents];
        for (int sl=0;sl<3;++sl) for (int y=0;y<8;++y) for (int x=0;x<8;++x) {
            uint8_t *px = p + (sl*64 + y*8 + x)*4;
            px[0]=(uint8_t)(sl*90+35); px[1]=(uint8_t)(x*30+10); px[2]=(uint8_t)(y*30+10); px[3]=255;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 1; td.arrayLength = 3; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        for (NSUInteger sl=0; sl<3; ++sl) {
            [bl copyFromBuffer:src sourceOffset:sl*256 sourceBytesPerRow:32 sourceBytesPerImage:256 sourceSize:MTLSizeMake(8,8,1)
                     toTexture:ta destinationSlice:sl destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        }
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W42("1578_blit_copy_buffer_to_tex_2d_array_slices", "fs_sample_t2da4_w39", {
            [_enc setFragmentTexture:ta atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1579..1583: Dynamic tgmem, non-mult dispatchThreads, atomic_sub sint, simd minmax, simd first ----
    if (!w_filter || strstr("1579_comp_threadgroup_memory_set_length_dynamic_bytes", w_filter)) {
        uint32_t inp[16]; for (int i=0;i<16;++i) inp[i] = (uint32_t)(i * 3 + 5);
        id<MTLBuffer> bi = [dev newBufferWithBytes:inp length:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w42(dev, lib, @"cs_dyn_tgmem_w42");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
        [ce setThreadgroupMemoryLength:64 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1579_comp_threadgroup_memory_set_length_dynamic_bytes", bo, 16);
    }
    if (!w_filter || strstr("1580_comp_dispatch_threads_non_multiple_of_tg_size", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
        memset([bo contents], 0, 256 * 4);
        id<MTLComputePipelineState> cp = make_cpso_w42(dev, lib, @"cs_non_mult_grid_w42");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(19, 13, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1580_comp_dispatch_threads_non_multiple_of_tg_size", bo, 256);
    }
    if (!w_filter || strstr("1581_comp_atomic_sub_and_fetch_add_negative_sint", w_filter)) {
        int32_t init[2] = {50, 100};
        id<MTLBuffer> ba = [dev newBufferWithBytes:init length:8 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w42(dev, lib, @"cs_atomic_sub_sint_w42");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ba offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1581_comp_atomic_sub_and_fetch_add_negative_sint", ba, 2);
    }
    if (!w_filter || strstr("1582_comp_simd_min_max_float_and_uint_4lane", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w42(dev, lib, @"cs_simd_minmax_fu_w42");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1582_comp_simd_min_max_float_and_uint_4lane", bo, 4);
    }
    if (!w_filter || strstr("1583_comp_simd_is_first_and_broadcast_first", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:8*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w42(dev, lib, @"cs_simd_first_w42");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1583_comp_simd_is_first_and_broadcast_first", bo, 8);
    }

    // ---- 1584: texture2d_array read_write in-place compute ----
    if (!w_filter || strstr("1584_comp_read_write_tex2d_array_rgba8_inplace", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 3; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl=0; sl<3; ++sl) {
            uint8_t b[16*16*4];
            for (int y=0;y<16;++y) for (int x=0;x<16;++x) { int o=(y*16+x)*4; b[o]=x*16; b[o+1]=y*16; b[o+2]=(uint8_t)(sl*80+20); b[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:b bytesPerRow:64 bytesPerImage:0];
        }
        id<MTLComputePipelineState> cp = make_cpso_w42(dev, lib, @"cs_rw_t2da_w42");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:ta atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4,4,3) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W42("1584_comp_read_write_tex2d_array_rgba8_inplace", "fs_sample_t2da4_w39", {
            [_enc setFragmentTexture:ta atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1585: Compute write RGBA16Sint & RGBA16Uint + fragment read ----
    if (!w_filter || strstr("1585_comp_write_tex2d_rgba16sint_and_rgba16uint_read", w_filter)) {
        id<MTLTexture> ts = make_tex2d(dev, MTLPixelFormatRGBA16Sint, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> tu = make_tex2d(dev, MTLPixelFormatRGBA16Uint, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLComputePipelineState> cp = make_cpso_w42(dev, lib, @"cs_write_i16_pair_w42");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:ts atIndex:0]; [ce setTexture:tu atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W42("1585_comp_write_tex2d_rgba16sint_and_rgba16uint_read", "fs_read_rgba32_us_w42", {
            [_enc setFragmentTexture:tu atIndex:0]; [_enc setFragmentTexture:ts atIndex:1];
        });
    }

    // ---- 1586: 3 sequential command buffers chain ----
    if (!w_filter || strstr("1586_comp_multiple_command_buffers_sequential_chain", w_filter)) {
        uint32_t init[8] = {1,2,3,4,5,6,7,8};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:init length:32 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b3 = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w42(dev, lib, @"cs_chain_step_w42");
        id<MTLBuffer> ins[3] = {b0, b1, b2}, outs[3] = {b1, b2, b3};
        uint32_t ks[3] = {3u, 7u, 11u};
        id<MTLCommandBuffer> cbs[3];
        for (int i=0;i<3;++i) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cp]; [ce setBuffer:ins[i] offset:0 atIndex:0]; [ce setBuffer:outs[i] offset:0 atIndex:1];
            [ce setBytes:&ks[i] length:4 atIndex:2];
            [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
            [ce endEncoding]; [cb commit]; cbs[i] = cb;
        }
        [cbs[2] waitUntilCompleted]; [cbs[0] waitUntilCompleted]; [cbs[1] waitUntilCompleted];
        dump_buf_u32(out_dir, "1586_comp_multiple_command_buffers_sequential_chain", b3, 8);
    }

    // ---- 1587: Compute half4 & short4 SSBO read/write ----
    if (!w_filter || strstr("1587_comp_half4_and_short4_ssbo_packed_rw", w_filter)) {
        uint16_t hi[4][4] = {
            {0x3C00,0x4000,0x3800,0xBC00}, {0x4200,0x3400,0xC000,0x3C00},
            {0x3800,0x3C00,0x4000,0x4200}, {0xBC00,0x3800,0x3C00,0x0000},
        };
        int16_t si[4][4] = {{10,-20,30,-40},{50,60,-70,80},{-100,200,-300,400},{7,-9,11,-13}};
        id<MTLBuffer> bhi = [dev newBufferWithBytes:hi length:sizeof(hi) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bsi = [dev newBufferWithBytes:si length:sizeof(si) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bho = [dev newBufferWithLength:sizeof(hi) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bso = [dev newBufferWithLength:sizeof(si) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w42(dev, lib, @"cs_half4_short4_ssbo_w42");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp];
        [ce setBuffer:bhi offset:0 atIndex:0]; [ce setBuffer:bsi offset:0 atIndex:1];
        [ce setBuffer:bho offset:0 atIndex:2]; [ce setBuffer:bso offset:0 atIndex:3];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[16]; memcpy(res, [bho contents], 32); memcpy(res + 8, [bso contents], 32);
        dump_raw_u32_w42(dev, out_dir, "1587_comp_half4_and_short4_ssbo_packed_rw", res, 16);
    }

    // ---- 1588: E2E 3-pass HDR Bloom (Render HDR -> Compute bright+blur -> Fragment tonemap composite) ----
    if (!w_filter || strstr("1588_e2e_postprocess_bloom_brightpass_blur_composite", w_filter)) {
        id<MTLTexture> hdr = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> blm = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageShaderWrite  | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,  W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> rp1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_hdr_scene_w42",  MTLPixelFormatRGBA16Float, nil, nil);
        id<MTLComputePipelineState> cp2 = make_cpso_w42(dev, lib, @"cs_bloom_blur_w42");
        id<MTLRenderPipelineState> rp3 = make_pso(dev, lib, @"vs_fullscreen", @"fs_bloom_comp_w42", MTLPixelFormatRGBA8Unorm,  nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(hdr, 0,0,0,1)];
        [e1 setRenderPipelineState:rp1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        [e2 setComputePipelineState:cp2]; [e2 setTexture:hdr atIndex:0]; [e2 setTexture:blm atIndex:1];
        [e2 dispatchThreadgroups:MTLSizeMake(W/8, H/8, 1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [e2 endEncoding];
        id<MTLRenderCommandEncoder> e3 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(out, 0,0,0,1)];
        [e3 setRenderPipelineState:rp3]; [e3 setFragmentTexture:hdr atIndex:0]; [e3 setFragmentTexture:blm atIndex:1]; [e3 setFragmentSamplerState:smp atIndex:0];
        [e3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e3 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1588_e2e_postprocess_bloom_brightpass_blur_composite", out, W, H);
    }
}
