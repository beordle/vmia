// Wave 49 (1829..1868): 40 differential tests (1,880 total)

static id<MTLComputePipelineState> make_cpso_w49(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}

static void run_wave49_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W49(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1829: 2 dynamic threadgroup buffers simultaneously ----
    if (!w_filter || strstr("1829_comp_two_dynamic_threadgroup_buffers", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w49(dev, lib, @"cs_dyn_tg2_w49");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce setThreadgroupMemoryLength:16*4 atIndex:0]; [ce setThreadgroupMemoryLength:16*4 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1829_comp_two_dynamic_threadgroup_buffers", ob, 32);
    }

    // ---- 1830: Dynamic subword threadgroup params (short* & half*) ----
    if (!w_filter || strstr("1830_comp_dynamic_subword_threadgroup_short_half", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w49(dev, lib, @"cs_dyn_tg_subword_w49");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce setThreadgroupMemoryLength:16*4 atIndex:0]; [ce setThreadgroupMemoryLength:16*4 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1830_comp_dynamic_subword_threadgroup_short_half", ob, 16);
    }

    // ---- 1831: threadgroup array of structs ----
    if (!w_filter || strstr("1831_comp_threadgroup_struct_array_const_and_dyn", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w49(dev, lib, @"cs_tg_struct_arr_w49");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1831_comp_threadgroup_struct_array_const_and_dyn", ob, 32);
    }

    // ---- 1832: 2D constant static LUT ----
    RUN_FSQ_W49("1832_frag_const_2d_static_lut_float_and_int", "fs_const_2d_lut_w49", {});

    // ---- 1833: Function constants in fragment (defined vs undefined) ----
    if (!w_filter || strstr("1833_frag_function_constants_branch_loop_and_is_defined", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLFunctionConstantValues *fcv1 = [MTLFunctionConstantValues new];
        bool alt1 = true; int it1 = 4; float opt1 = 0.85f;
        [fcv1 setConstantValue:&alt1 type:MTLDataTypeBool atIndex:490];
        [fcv1 setConstantValue:&it1  type:MTLDataTypeInt  atIndex:491];
        [fcv1 setConstantValue:&opt1 type:MTLDataTypeFloat atIndex:492];
        MTLFunctionConstantValues *fcv2 = [MTLFunctionConstantValues new];
        bool alt2 = false; int it2 = 2; // 492 intentionally undefined!
        [fcv2 setConstantValue:&alt2 type:MTLDataTypeBool atIndex:490];
        [fcv2 setConstantValue:&it2  type:MTLDataTypeInt  atIndex:491];
        NSError *err = nil;
        id<MTLFunction> f1 = [lib newFunctionWithName:@"fs_func_const_w49" constantValues:fcv1 error:&err];
        id<MTLFunction> f2 = [lib newFunctionWithName:@"fs_func_const_w49" constantValues:fcv2 error:&err];
        MTLRenderPipelineDescriptor *p1 = [MTLRenderPipelineDescriptor new];
        p1.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; p1.fragmentFunction = f1; p1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        MTLRenderPipelineDescriptor *p2 = [MTLRenderPipelineDescriptor new];
        p2.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; p2.fragmentFunction = f2; p2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:p1 error:&err];
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:p2 error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0,0,0,1)];
        MTLScissorRect scL = {0, 0, W/2, H}, scR = {W/2, 0, W/2, H};
        [enc setScissorRect:scL]; [enc setRenderPipelineState:pso1]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setScissorRect:scR]; [enc setRenderPipelineState:pso2]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1833_frag_function_constants_branch_loop_and_is_defined", rt, W, H);
    }

    // ---- 1834: Function constants in compute ----
    if (!w_filter || strstr("1834_comp_function_constants_bool_int_float", w_filter)) {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool en = true; int addv = 11; float mulv = 1.5f;
        [fcv setConstantValue:&en   type:MTLDataTypeBool  atIndex:493];
        [fcv setConstantValue:&addv type:MTLDataTypeInt   atIndex:494];
        [fcv setConstantValue:&mulv type:MTLDataTypeFloat atIndex:495];
        NSError *err = nil;
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_func_const_w49" constantValues:fcv error:&err];
        id<MTLComputePipelineState> cp = [dev newComputePipelineStateWithFunction:fn error:&err];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1834_comp_function_constants_bool_int_float", ob, 16);
    }

    // ---- 1835: Nested noinline helpers with device ptr, thread ref, struct return ----
    if (!w_filter || strstr("1835_comp_noinline_helpers_thread_ref_and_struct_ret", w_filter)) {
        float in_f[4] = {0.25f, 0.75f, 1.5f, 2.25f};
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_f length:sizeof(in_f) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*3*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w49(dev, lib, @"cs_noinline_ref_struct_w49");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1835_comp_noinline_helpers_thread_ref_and_struct_ret", ob, 16*3);
    }

    // ---- 1836..1841: as_type, subword vec2/3, mulhi/mad_hi, mul24/mad24, vec bitops, vec bitfield ----
    {
        struct { const char *name; NSString *fn; uint32_t words; } ccs[6] = {
            {"1836_comp_astype_bitcasts_f2_u64_h2_h4_s2_uc4",    @"cs_astype_all_w49",          16*6},
            {"1837_comp_subword_vec2_vec3_arithmetic",           @"cs_subword_vec23_arith_w49", 16*5},
            {"1838_comp_mulhi_and_madhi_int_uint_vec2_short",    @"cs_mulhi_madhi_w49",         16*6},
            {"1839_comp_mul24_and_mad24_int_uint_vec4",          @"cs_mul24_mad24_w49",         16*4},
            {"1840_comp_vec_clz_ctz_popcount_reverse_bits",      @"cs_vec_bitops_all_w49",      16*5},
            {"1841_comp_vec_extract_bits_and_insert_bits",       @"cs_vec_bitfield_w49",        16*4},
        };
        for (int i = 0; i < 6; ++i) {
            if (w_filter && !strstr(ccs[i].name, w_filter)) continue;
            id<MTLBuffer> ob = [dev newBufferWithLength:ccs[i].words*4 options:MTLResourceStorageModeShared];
            id<MTLComputePipelineState> cp = make_cpso_w49(dev, lib, ccs[i].fn);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, ccs[i].name, ob, ccs[i].words);
        }
    }

    // ---- 1842: half/half2/half3/half4 fma/mad/mix/clamp/min/max ----
    RUN_FSQ_W49("1842_frag_half_vecs_fma_mad_mix_clamp_min_max", "fs_half_vecs_fma_mix_w49", {});

    // ---- 1843: isnan/isinf/isfinite/isnormal/signbit on float4 & half4 ----
    if (!w_filter || strstr("1843_comp_vec_isnan_isinf_isfinite_isnormal_signbit", w_filter)) {
        float inf = __builtin_inff(), nanv = __builtin_nanf("");
        float in_f[16] = {
            0.0f, -0.0f, 1.5f, -2.5f,
            inf, -inf, nanv, 1e-40f,
            -1e-40f, 100.0f, -0.25f, inf,
            nanv, 0.0f, -1.0f, 65000.0f
        };
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_f length:sizeof(in_f) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:8*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w49(dev, lib, @"cs_vec_fp_classify_w49");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1843_comp_vec_isnan_isinf_isfinite_isnormal_signbit", ob, 8);
    }

    // ---- 1844: [[sample_id]] + [[sample_mask]] on 4x MSAA ----
    if (!w_filter || strstr("1844_msaa_4x_sample_id_and_sample_mask_out", w_filter)) {
        MTLTextureDescriptor *msd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        msd.textureType = MTLTextureType2DMultisample; msd.sampleCount = 4; msd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:msd];
        id<MTLTexture> res = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_msaa_sid_mask_w49"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.rasterSampleCount = 4;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].resolveTexture = res;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.1,0.15,1);
        rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1844_msaa_4x_sample_id_and_sample_mask_out", res, W, H);
    }

    // ---- 1845: alphaToCoverageEnabled on 4x MSAA ----
    if (!w_filter || strstr("1845_msaa_4x_alpha_to_coverage_0_half_1", w_filter)) {
        MTLTextureDescriptor *msd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        msd.textureType = MTLTextureType2DMultisample; msd.sampleCount = 4; msd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:msd];
        id<MTLTexture> res = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_w49"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.rasterSampleCount = 4;
        pd.alphaToCoverageEnabled = YES;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].resolveTexture = res;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.2,0.4,1);
        rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1845_msaa_4x_alpha_to_coverage_0_half_1", res, W, H);
    }

    // ---- 1846: 3 render passes in 1 CB (Clear+Store -> Load+Blend -> Sample) ----
    if (!w_filter || strstr("1846_rp_3pass_clear_load_blend_and_sample_same_cb", w_filter)) {
        id<MTLTexture> rt0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> out_rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_r8_rg8_rt_w47", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPipelineDescriptor *p2d = [MTLRenderPipelineDescriptor new];
        p2d.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; p2d.fragmentFunction = [lib newFunctionWithName:@"fs_pass2_blend_w49"];
        p2d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; p2d.colorAttachments[0].blendingEnabled = YES;
        p2d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha; p2d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        NSError *err = nil; id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:p2d error:&err];
        id<MTLRenderPipelineState> pso3 = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_rgba16f_w47", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt0, 0,0,0,1)];
        [e1 setRenderPipelineState:pso1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor new];
        rp2.colorAttachments[0].texture = rt0; rp2.colorAttachments[0].loadAction = MTLLoadActionLoad; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
        id<MTLRenderCommandEncoder> e3 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(out_rt, 0,0,0,1)];
        [e3 setRenderPipelineState:pso3]; [e3 setFragmentTexture:rt0 atIndex:0]; [e3 setFragmentSamplerState:smp atIndex:0];
        [e3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e3 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1846_rp_3pass_clear_load_blend_and_sample_same_cb", out_rt, W, H);
    }

    // ---- 1847: Fragment depth output [[depth(any)]] + subsequent depth-tested draw ----
    if (!w_filter || strstr("1847_frag_depth_any_output_and_depth_test_probe", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *p1 = [MTLRenderPipelineDescriptor new];
        p1.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; p1.fragmentFunction = [lib newFunctionWithName:@"fs_depth_any_w49"];
        p1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; p1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        MTLRenderPipelineDescriptor *p2 = [MTLRenderPipelineDescriptor new];
        p2.vertexFunction = [lib newFunctionWithName:@"vs_strip_w47"]; p2.fragmentFunction = [lib newFunctionWithName:@"fs_depth_probe_w49"];
        p2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; p2.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:p1 error:&err];
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:p2 error:&err];
        MTLDepthStencilDescriptor *dsd1 = [MTLDepthStencilDescriptor new]; dsd1.depthCompareFunction = MTLCompareFunctionAlways; dsd1.depthWriteEnabled = YES;
        MTLDepthStencilDescriptor *dsd2 = [MTLDepthStencilDescriptor new]; dsd2.depthCompareFunction = MTLCompareFunctionLess; dsd2.depthWriteEnabled = NO;
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0,0,0,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso1]; [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:dsd1]];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setRenderPipelineState:pso2]; [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:dsd2]];
        float u[7] = {-1.0f, 1.0f, 0.505f, 1,1,1,0}; // passes where custom depth > 0.505 (right half!)
        [enc setVertexBytes:u length:sizeof(u) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1847_frag_depth_any_output_and_depth_test_probe", rt, W, H);
    }

    // ---- 1848 & 1849: setVertexBufferOffset & setFragmentBufferOffset mid-encoder ----
    if (!w_filter || strstr("1848_vert_set_vertex_buffer_offset_mid_encoder_4_draws", w_filter)) {
        typedef struct { float pos[2]; float col[2]; } V48;
        V48 vs[24]; // 4 quads * 6 verts
        float xs[4] = {-0.95f, -0.45f, 0.05f, 0.55f};
        for (int q = 0; q < 4; ++q) {
            float x0 = xs[q], x1 = x0 + 0.4f;
            float r = 0.2f + q * 0.25f, g = 0.9f - q * 0.2f;
            V48 quad[6] = {{{x0,-0.7f},{r,g}},{{x1,-0.7f},{r,g}},{{x0,0.7f},{r,g}},
                           {{x1,-0.7f},{r,g}},{{x1,0.7f},{r,g}},{{x0,0.7f},{r,g}}};
            memcpy(&vs[q*6], quad, sizeof(quad));
        }
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vbuf_off_w49", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        for (int q = 0; q < 4; ++q) {
            [enc setVertexBufferOffset:(NSUInteger)(q * 6 * sizeof(V48)) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1848_vert_set_vertex_buffer_offset_mid_encoder_4_draws", rt, W, H);
    }

    if (!w_filter || strstr("1849_frag_set_fragment_buffer_offset_mid_encoder_4_draws", w_filter)) {
        typedef struct { float pos[2]; float col[2]; } V48;
        V48 vs[24];
        float xs[4] = {-0.95f, -0.45f, 0.05f, 0.55f};
        for (int q = 0; q < 4; ++q) {
            float x0 = xs[q], x1 = x0 + 0.4f;
            V48 quad[6] = {{{x0,-0.7f},{1,1}},{{x1,-0.7f},{1,1}},{{x0,0.7f},{1,1}},
                           {{x1,-0.7f},{1,1}},{{x1,0.7f},{1,1}},{{x0,0.7f},{1,1}}};
            memcpy(&vs[q*6], quad, sizeof(quad));
        }
        float ub_data[4 * 64]; memset(ub_data, 0, sizeof(ub_data)); // 256B per slot
        float tints[4][4] = {{0.95f,0.2f,0.2f,1}, {0.2f,0.9f,0.3f,1}, {0.25f,0.4f,0.95f,1}, {0.95f,0.85f,0.2f,1}};
        for (int q = 0; q < 4; ++q) memcpy(&ub_data[q * 64], tints[q], 16);
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ub = [dev newBufferWithBytes:ub_data length:sizeof(ub_data) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vbuf_off_w49", @"fs_fbuf_off_w49", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0]; [enc setFragmentBuffer:ub offset:0 atIndex:0];
        for (int q = 0; q < 4; ++q) {
            [enc setFragmentBufferOffset:(NSUInteger)(q * 256) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:(NSUInteger)(q * 6) vertexCount:6];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1849_frag_set_fragment_buffer_offset_mid_encoder_4_draws", rt, W, H);
    }

    // ---- 1850: LineStrip (scissored) + Point with [[point_size]] & [[point_coord]] ----
    if (!w_filter || strstr("1850_vert_line_strip_and_points_with_point_size_coord", w_filter)) {
        float pts[4 * 4] = {
            -0.5f, -0.5f, 12.0f, 0.9f,
             0.5f, -0.5f, 10.0f, 0.3f,
             0.5f,  0.5f, 14.0f, 0.7f,
            -0.5f,  0.5f,  8.0f, 0.1f,
        };
        float lstrip[3 * 4] = { -1.2f, 0.015625f, 1.0f, 0.8f,  0.015625f, 0.015625f, 1.0f, 0.5f,  1.2f, 0.015625f, 1.0f, 0.2f };
        id<MTLBuffer> bp = [dev newBufferWithBytes:pts length:sizeof(pts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bl = [dev newBufferWithBytes:lstrip length:sizeof(lstrip) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> psoL = make_pso(dev, lib, @"vs_pts_lines_w49", @"fs_lines_w49", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> psoP = make_pso(dev, lib, @"vs_pts_lines_w49", @"fs_pts_w49", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.06,0.08,0.12,1)];
        MTLScissorRect sc = {8, 8, W - 16, H - 16}; [enc setScissorRect:sc];
        [enc setRenderPipelineState:psoL]; [enc setVertexBuffer:bl offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:3];
        [enc setRenderPipelineState:psoP]; [enc setVertexBuffer:bp offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1850_vert_line_strip_and_points_with_point_size_coord", rt, W, H);
    }

    // ---- 1851: Indexed UInt32 with negative baseVertex (-2) & baseInstance (2) ----
    if (!w_filter || strstr("1851_vert_indexed_u32_negative_basevertex_and_baseinstance", w_filter)) {
        typedef struct { float pos[2]; float col[2]; } V48;
        V48 vs[4] = {{{-0.22f,-0.55f},{0.9f,0.2f}}, {{0.22f,-0.55f},{0.2f,0.9f}},
                     {{ 0.22f, 0.55f},{0.9f,0.9f}}, {{-0.22f, 0.55f},{0.3f,0.5f}}};
        uint32_t idx[8] = {99, 99,  2,3,4, 2,4,5}; // offset=8B, baseVertex=-2 -> 0,1,2, 0,2,3!
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_neg_basevtx_w49", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32
                       indexBuffer:ib indexBufferOffset:8 instanceCount:2 baseVertex:-2 baseInstance:2];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1851_vert_indexed_u32_negative_basevertex_and_baseinstance", rt, W, H);
    }

    // ---- 1852..1854: Dual-sided stencil, stencil read/write masks, separate front/back ref ----
    if (!w_filter || strstr("1852_stencil_dual_sided_front_vs_back_ops", w_filter)) {
        float tri[12] = {-0.9f,-0.7f, -0.1f,-0.7f, -0.5f,0.7f,  0.1f,-0.7f, 0.5f,0.7f, 0.9f,-0.7f}; // CCW left, CW right
        id<MTLBuffer> vb = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> st = make_tex2d(dev, MTLPixelFormatStencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_winding_w48"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_winding_w48"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 2; rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
        MTLStencilDescriptor *sf = [MTLStencilDescriptor new]; sf.stencilCompareFunction = MTLCompareFunctionEqual; sf.depthStencilPassOperation = MTLStencilOperationKeep;
        MTLStencilDescriptor *sb = [MTLStencilDescriptor new]; sb.stencilCompareFunction = MTLCompareFunctionNotEqual; sb.depthStencilPassOperation = MTLStencilOperationKeep;
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.frontFaceStencil = sf; dsd.backFaceStencil = sb;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:dsd]]; [enc setStencilReferenceValue:2];
        [enc setVertexBuffer:vb offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1852_stencil_dual_sided_front_vs_back_ops", rt, W, H);
    }

    if (!w_filter || strstr("1853_stencil_read_mask_and_write_mask", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> st = make_tex2d(dev, MTLPixelFormatStencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_strip_w47"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_strip_w47"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 0xA5; rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        // Write 0x3C with writeMask=0x0F -> stencil becomes 0xAC (high nibble 0xA preserved, low becomes 0xC)
        MTLStencilDescriptor *sw = [MTLStencilDescriptor new]; sw.stencilCompareFunction = MTLCompareFunctionAlways;
        sw.depthStencilPassOperation = MTLStencilOperationReplace; sw.writeMask = 0x0F; sw.readMask = 0xFF;
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new]; dw.frontFaceStencil = sw; dw.backFaceStencil = sw;
        [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:dw]]; [enc setStencilReferenceValue:0x3C];
        float u0[7] = {-1.0f, 1.0f, 0.5f, 0.15f,0.15f,0.2f,0};
        [enc setVertexBytes:u0 length:sizeof(u0) atIndex:0]; [enc setFragmentBytes:u0 length:sizeof(u0) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Left: test Equal 0xAC with readMask=0xFF (should PASS)
        MTLStencilDescriptor *sr1 = [MTLStencilDescriptor new]; sr1.stencilCompareFunction = MTLCompareFunctionEqual; sr1.readMask = 0xFF;
        MTLDepthStencilDescriptor *dr1 = [MTLDepthStencilDescriptor new]; dr1.frontFaceStencil = sr1; dr1.backFaceStencil = sr1;
        [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:dr1]]; [enc setStencilReferenceValue:0xAC];
        float u1[7] = {-0.9f, -0.05f, 0.5f, 0.2f,0.9f,0.3f,0};
        [enc setVertexBytes:u1 length:sizeof(u1) atIndex:0]; [enc setFragmentBytes:u1 length:sizeof(u1) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Right: test Equal 0x0C with readMask=0x0F (should PASS)
        MTLStencilDescriptor *sr2 = [MTLStencilDescriptor new]; sr2.stencilCompareFunction = MTLCompareFunctionEqual; sr2.readMask = 0x0F;
        MTLDepthStencilDescriptor *dr2 = [MTLDepthStencilDescriptor new]; dr2.frontFaceStencil = sr2; dr2.backFaceStencil = sr2;
        [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:dr2]]; [enc setStencilReferenceValue:0x5C];
        float u2[7] = {0.05f, 0.9f, 0.5f, 0.9f,0.4f,0.2f,0};
        [enc setVertexBytes:u2 length:sizeof(u2) atIndex:0]; [enc setFragmentBytes:u2 length:sizeof(u2) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1853_stencil_read_mask_and_write_mask", rt, W, H);
    }

    if (!w_filter || strstr("1854_stencil_separate_front_and_back_reference_values", w_filter)) {
        float tri[12] = {-0.9f,-0.7f, -0.1f,-0.7f, -0.5f,0.7f,  0.1f,-0.7f, 0.5f,0.7f, 0.9f,-0.7f};
        id<MTLBuffer> vb = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> st = make_tex2d(dev, MTLPixelFormatStencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_winding_w48"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_winding_w48"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 7; rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
        MTLStencilDescriptor *se = [MTLStencilDescriptor new]; se.stencilCompareFunction = MTLCompareFunctionEqual;
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.frontFaceStencil = se; dsd.backFaceStencil = se;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:dsd]];
        [enc setStencilFrontReferenceValue:7 backReferenceValue:3]; // front matches 7 (draws), back fails 3!=7 (culled)
        [enc setVertexBuffer:vb offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1854_stencil_separate_front_and_back_reference_values", rt, W, H);
    }

    // ---- 1855: setBlendColor mid-encoder ----
    if (!w_filter || strstr("1855_blend_set_blend_color_mid_encoder", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_strip_w47"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid_col_w49"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.2,0.3,0.8,1)];
        [enc setRenderPipelineState:pso];
        float c[4] = {0.9f, 0.8f, 0.2f, 1.0f}; [enc setFragmentBytes:c length:sizeof(c) atIndex:0];
        float uL[7] = {-0.9f, -0.05f, 0.5f, 0,0,0,0};
        [enc setBlendColorRed:0.8f green:0.2f blue:0.5f alpha:1.0f];
        [enc setVertexBytes:uL length:sizeof(uL) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        float uR[7] = { 0.05f,  0.9f, 0.5f, 0,0,0,0};
        [enc setBlendColorRed:0.2f green:0.9f blue:0.1f alpha:1.0f];
        [enc setVertexBytes:uR length:sizeof(uR) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1855_blend_set_blend_color_mid_encoder", rt, W, H);
    }

    // ---- 1856 & 1857: RG11B10Float & RGB10A2Unorm render target + sample ----
    if (!w_filter || strstr("1856_tex_rg11b10float_hdr_rt_and_linear_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRG11B10Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_hdr11_rt_w49", MTLPixelFormatRG11B10Float, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W49("1856_tex_rg11b10float_hdr_rt_and_linear_sample", "fs_hdr11_comp_w49", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    if (!w_filter || strstr("1857_tex_rgb10a2unorm_rt_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGB10A2Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_bgr10a2_rt_w47", MTLPixelFormatRGB10A2Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W49("1857_tex_rgb10a2unorm_rt_and_sample", "fs_sample_rgba16f_w47", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1858: RGB10A2Uint upload & read() ----
    if (!w_filter || strstr("1858_tex_rgb10a2uint_upload_and_read", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGB10A2Uint, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint32_t px[16*16];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            uint32_t r = (uint32_t)(x * 64), g = (uint32_t)(y * 64), b = (uint32_t)((15 - x) * 60), a = (uint32_t)((x + y) & 3);
            px[y*16 + x] = (a << 30u) | (b << 20u) | (g << 10u) | r;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];
        RUN_FSQ_W49("1858_tex_rgb10a2uint_upload_and_read", "fs_rgb10a2u_w49", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1859 & 1860: texture2d & texture3d mip dimension queries ----
    if (!w_filter || strstr("1859_comp_tex2d_mip_queries_w_h_levels", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 16, MTLTextureUsageShaderRead, 4, 1);
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w49(dev, lib, @"cs_tex2d_mip_queries_w49");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t atIndex:0]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1859_comp_tex2d_mip_queries_w_h_levels", ob, 9);
    }

    if (!w_filter || strstr("1860_comp_tex3d_mip_queries_and_read_lod", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 4; td.depth = 4; td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t buf[8*4*4*4];
        for (int m = 0; m < 3; ++m) {
            int mw = 8>>m, mh = 4>>m, md = 4>>m;
            for (int i = 0; i < mw*mh*md; ++i) { buf[i*4+0] = (uint8_t)(40 + m*70); buf[i*4+1] = (uint8_t)(200 - m*50); buf[i*4+2] = 90; buf[i*4+3] = 255; }
            [t replaceRegion:MTLRegionMake3D(0,0,0,mw,mh,md) mipmapLevel:m slice:0 withBytes:buf bytesPerRow:mw*4 bytesPerImage:mw*mh*4];
        }
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w49(dev, lib, @"cs_tex3d_mip_queries_w49");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t atIndex:0]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1860_comp_tex3d_mip_queries_and_read_lod", ob, 13);
    }

    // ---- 1861: texturecube_array (2 cubes = 12 slices) sample + get_array_size() ----
    if (!w_filter || strstr("1861_tex_cube_array_2_cubes_sample_and_array_size", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        td.textureType = MTLTextureTypeCubeArray; td.arrayLength = 2; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t buf[8*8*4];
        for (int s = 0; s < 12; ++s) {
            for (int i = 0; i < 64; ++i) {
                buf[i*4+0] = (uint8_t)(s >= 6 ? 220 : 50); buf[i*4+1] = (uint8_t)(40 + (s % 6) * 35); buf[i*4+2] = 120; buf[i*4+3] = 255;
            }
            [tc replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:s withBytes:buf bytesPerRow:8*4 bytesPerImage:64*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W49("1861_tex_cube_array_2_cubes_sample_and_array_size", "fs_cube_arr_w49", {
            [_enc setFragmentTexture:tc atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1862: texture2d sample with min_lod_clamp + bias ----
    if (!w_filter || strstr("1862_tex_2d_sample_min_lod_clamp_and_bias", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 4, 1);
        uint8_t cols[4][3] = {{230,40,40}, {40,220,50}, {50,80,235}, {235,210,40}};
        for (int m = 0; m < 4; ++m) {
            int sz = 16 >> m; uint8_t buf[16*16*4];
            for (int i = 0; i < sz*sz; ++i) { buf[i*4+0]=cols[m][0]; buf[i*4+1]=cols[m][1]; buf[i*4+2]=cols[m][2]; buf[i*4+3]=255; }
            [t replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m withBytes:buf bytesPerRow:sz*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W49("1862_tex_2d_sample_min_lod_clamp_and_bias", "fs_minlod_bias_w49", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1863 & 1864: Blit fillBuffer & chained copyFromBuffer ----
    if (!w_filter || strstr("1863_blit_fill_buffer_3_subranges", w_filter)) {
        id<MTLBuffer> b = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset([b contents], 0x11, 64);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl fillBuffer:b range:NSMakeRange(4, 12) value:0xAA];
        [bl fillBuffer:b range:NSMakeRange(20, 16) value:0x55];
        [bl fillBuffer:b range:NSMakeRange(44, 16) value:0xF3];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1863_blit_fill_buffer_3_subranges", b, 16);
    }

    if (!w_filter || strstr("1864_blit_chained_copy_across_3_buffers", w_filter)) {
        uint32_t init[16]; for (int i = 0; i < 16; ++i) init[i] = 0x1000u + (uint32_t)i * 0x111u;
        id<MTLBuffer> b0 = [dev newBufferWithBytes:init length:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset([b1 contents], 0, 64); memset([b2 contents], 0, 64);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:b0 sourceOffset:8 toBuffer:b1 destinationOffset:16 size:32];
        [bl copyFromBuffer:b1 sourceOffset:16 toBuffer:b2 destinationOffset:4 size:32];
        [bl copyFromBuffer:b0 sourceOffset:48 toBuffer:b2 destinationOffset:40 size:16];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1864_blit_chained_copy_across_3_buffers", b2, 16);
    }

    // ---- 1865: Blit generateMipmapsForTexture on RGBA16Float ----
    if (!w_filter || strstr("1865_blit_generate_mipmaps_rgba16float", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA16Float, 32, 32, MTLTextureUsageShaderRead, 5, 1);
        uint16_t px[32*32*4];
        uint16_t h1 = 0x3C00, h0 = 0x3000, h5 = 0x3800; // 1.0, 0.125, 0.5
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            int k = (y*32 + x)*4;
            px[k+0] = ((x >> 2) & 1) ? h1 : h0;
            px[k+1] = ((y >> 2) & 1) ? h1 : h5;
            px[k+2] = (((x + y) >> 3) & 1) ? h1 : h0;
            px[k+3] = h1;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:px bytesPerRow:32*8];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:t];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W49("1865_blit_generate_mipmaps_rgba16float", "fs_genmips_f16_w49", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1866: CAS loop atomic_mul_u32 on device & threadgroup ----
    if (!w_filter || strstr("1866_comp_atomic_cas_loop_mul_device_and_threadgroup", w_filter)) {
        uint32_t one = 1u;
        id<MTLBuffer> dp = [dev newBufferWithBytes:&one length:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:8 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w49(dev, lib, @"cs_atomic_cas_mul_w49");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:dp offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1866_comp_atomic_cas_loop_mul_device_and_threadgroup", ob, 2);
    }

    // ---- 1867: simd_broadcast + simd_broadcast_first + simd_is_first ----
    if (!w_filter || strstr("1867_comp_simd_broadcast_and_broadcast_first_and_is_first", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:32*4*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w49(dev, lib, @"cs_simd_bcast_first_w49");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1867_comp_simd_broadcast_and_broadcast_first_and_is_first", ob, 32*4);
    }

    // ---- 1868: E2E 2-step ping-pong particle compute + atomic -> instanced render ----
    if (!w_filter || strstr("1868_e2e_pingpong_compute_particles_to_instanced_render", w_filter)) {
        typedef struct { float pos[2]; float vel[2]; float col[4]; } P49;
        P49 init[16];
        for (int i = 0; i < 16; ++i) {
            int gx = i & 3, gy = i >> 2;
            init[i].pos[0] = -0.65f + gx * 0.42f + 0.013f;
            init[i].pos[1] = -0.65f + gy * 0.42f + 0.013f;
            init[i].vel[0] = (gx - 1.5f) * 0.15f;
            init[i].vel[1] = (gy - 1.5f) * 0.15f;
            init[i].col[0] = 0.25f + gx * 0.22f;
            init[i].col[1] = 0.25f + gy * 0.22f;
            init[i].col[2] = 0.2f;
            init[i].col[3] = 1.0f;
        }
        id<MTLBuffer> bA = [dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithLength:sizeof(init) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bc = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        memset([bc contents], 0, 4);
        id<MTLComputePipelineState> cp = make_cpso_w49(dev, lib, @"cs_part_step_w49");
        id<MTLRenderPipelineState> rp = make_pso(dev, lib, @"vs_part_inst_w49", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
        [c1 setComputePipelineState:cp]; [c1 setBuffer:bA offset:0 atIndex:0]; [c1 setBuffer:bB offset:0 atIndex:1]; [c1 setBuffer:bc offset:0 atIndex:2];
        [c1 dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [c1 setBuffer:bB offset:0 atIndex:0]; [c1 setBuffer:bA offset:0 atIndex:1];
        [c1 dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [c1 endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.06,0.07,0.11,1)];
        [re setRenderPipelineState:rp]; [re setVertexBuffer:bA offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:16];
        [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1868_e2e_pingpong_compute_particles_to_instanced_render", rt, W, H);
    }

#undef RUN_FSQ_W49
}
