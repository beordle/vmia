// Wave 67 (+100 tests; Waves 65..74 = +1,000 -> 3,500 TOTAL)

static id<MTLTexture> make_rt_w67(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w67(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w67(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w67] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w67] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave67_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w67(dev, lib, [NSString stringWithUTF8String:fn]);
        if (!cps) return;
        id<MTLBuffer> ob = [dev newBufferWithLength:out_u32s * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, out_u32s * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(n_threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg_x, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, name, ob, out_u32s);
    };
    (void)run_comp_u32;
    void (^run_fs)(const char *, const char *) = ^(const char *fn, const char *name) {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", [NSString stringWithUTF8String:fn],
                                                  MTLPixelFormatRGBA8Unorm, nil, nil);
        if (!pso) return;
        id<MTLTexture> rt = make_rt_w67(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w67(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, name, 4);
    };
    (void)run_fs;
    id<MTLSamplerState> (^mk_smp)(MTLSamplerMinMagFilter, MTLSamplerMipFilter, MTLSamplerAddressMode) =
        ^(MTLSamplerMinMagFilter flt, MTLSamplerMipFilter mip, MTLSamplerAddressMode addr) {
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = flt; sd.magFilter = flt; sd.mipFilter = mip;
        sd.sAddressMode = addr; sd.tAddressMode = addr; sd.rAddressMode = addr;
        return [dev newSamplerStateWithDescriptor:sd];
    };
    (void)mk_smp;


    run_comp_u32("cs_t2689_w67", 16, 16, 16, "2689_comp_round_suite_float");
    run_comp_u32("cs_t2690_w67", 16, 16, 16, "2690_comp_fma_fmod_fdim_copysign_float");
    run_comp_u32("cs_t2691_w67", 16, 16, 16, "2691_comp_step_smooth_mix_sat_float");
    run_comp_u32("cs_t2692_w67", 16, 16, 16, "2692_comp_round_suite_float2");
    run_comp_u32("cs_t2693_w67", 16, 16, 16, "2693_comp_fma_fmod_fdim_copysign_float2");
    run_comp_u32("cs_t2694_w67", 16, 16, 16, "2694_comp_step_smooth_mix_sat_float2");
    run_comp_u32("cs_t2695_w67", 16, 16, 16, "2695_comp_round_suite_float3");
    run_comp_u32("cs_t2696_w67", 16, 16, 16, "2696_comp_fma_fmod_fdim_copysign_float3");
    run_comp_u32("cs_t2697_w67", 16, 16, 16, "2697_comp_step_smooth_mix_sat_float3");
    run_comp_u32("cs_t2698_w67", 16, 16, 16, "2698_comp_round_suite_float4");
    run_comp_u32("cs_t2699_w67", 16, 16, 16, "2699_comp_fma_fmod_fdim_copysign_float4");
    run_comp_u32("cs_t2700_w67", 16, 16, 16, "2700_comp_step_smooth_mix_sat_float4");
    run_comp_u32("cs_t2701_w67", 16, 16, 16, "2701_comp_round_suite_half");
    run_comp_u32("cs_t2702_w67", 16, 16, 16, "2702_comp_fma_fmod_fdim_copysign_half");
    run_comp_u32("cs_t2703_w67", 16, 16, 16, "2703_comp_step_smooth_mix_sat_half");
    run_comp_u32("cs_t2704_w67", 16, 16, 16, "2704_comp_round_suite_half2");
    run_comp_u32("cs_t2705_w67", 16, 16, 16, "2705_comp_fma_fmod_fdim_copysign_half2");
    run_comp_u32("cs_t2706_w67", 16, 16, 16, "2706_comp_step_smooth_mix_sat_half2");
    run_comp_u32("cs_t2707_w67", 16, 16, 16, "2707_comp_round_suite_half3");
    run_comp_u32("cs_t2708_w67", 16, 16, 16, "2708_comp_fma_fmod_fdim_copysign_half3");
    run_comp_u32("cs_t2709_w67", 16, 16, 16, "2709_comp_step_smooth_mix_sat_half3");
    run_comp_u32("cs_t2710_w67", 16, 16, 16, "2710_comp_round_suite_half4");
    run_comp_u32("cs_t2711_w67", 16, 16, 16, "2711_comp_fma_fmod_fdim_copysign_half4");
    run_comp_u32("cs_t2712_w67", 16, 16, 16, "2712_comp_step_smooth_mix_sat_half4");
    run_comp_u32("cs_t2713_w67", 16, 16, 16, "2713_comp_trig_sin_cos_tan_pi_float");
    run_comp_u32("cs_t2714_w67", 16, 16, 16, "2714_comp_invtrig_hyperbolic_float");
    run_comp_u32("cs_t2715_w67", 16, 16, 16, "2715_comp_exp_log_pow_sqrt_float");
    run_comp_u32("cs_t2716_w67", 16, 16, 16, "2716_comp_trig_sin_cos_tan_pi_float2");
    run_comp_u32("cs_t2717_w67", 16, 16, 16, "2717_comp_invtrig_hyperbolic_float2");
    run_comp_u32("cs_t2718_w67", 16, 16, 16, "2718_comp_exp_log_pow_sqrt_float2");
    run_comp_u32("cs_t2719_w67", 16, 16, 16, "2719_comp_trig_sin_cos_tan_pi_float3");
    run_comp_u32("cs_t2720_w67", 16, 16, 16, "2720_comp_invtrig_hyperbolic_float3");
    run_comp_u32("cs_t2721_w67", 16, 16, 16, "2721_comp_exp_log_pow_sqrt_float3");
    run_comp_u32("cs_t2722_w67", 16, 16, 16, "2722_comp_trig_sin_cos_tan_pi_float4");
    run_comp_u32("cs_t2723_w67", 16, 16, 16, "2723_comp_invtrig_hyperbolic_float4");
    run_comp_u32("cs_t2724_w67", 16, 16, 16, "2724_comp_exp_log_pow_sqrt_float4");
    run_comp_u32("cs_t2725_w67", 16, 16, 16, "2725_comp_trig_sin_cos_tan_pi_half");
    run_comp_u32("cs_t2726_w67", 16, 16, 16, "2726_comp_invtrig_hyperbolic_half");
    run_comp_u32("cs_t2727_w67", 16, 16, 16, "2727_comp_exp_log_pow_sqrt_half");
    run_comp_u32("cs_t2728_w67", 16, 16, 16, "2728_comp_trig_sin_cos_tan_pi_half2");
    run_comp_u32("cs_t2729_w67", 16, 16, 16, "2729_comp_invtrig_hyperbolic_half2");
    run_comp_u32("cs_t2730_w67", 16, 16, 16, "2730_comp_exp_log_pow_sqrt_half2");
    run_comp_u32("cs_t2731_w67", 16, 16, 16, "2731_comp_trig_sin_cos_tan_pi_half3");
    run_comp_u32("cs_t2732_w67", 16, 16, 16, "2732_comp_invtrig_hyperbolic_half3");
    run_comp_u32("cs_t2733_w67", 16, 16, 16, "2733_comp_exp_log_pow_sqrt_half3");
    run_comp_u32("cs_t2734_w67", 16, 16, 16, "2734_comp_trig_sin_cos_tan_pi_half4");
    run_comp_u32("cs_t2735_w67", 16, 16, 16, "2735_comp_invtrig_hyperbolic_half4");
    run_comp_u32("cs_t2736_w67", 16, 16, 16, "2736_comp_exp_log_pow_sqrt_half4");
    run_comp_u32("cs_t2737_w67", 16, 16, 16, "2737_comp_frexp_ldexp_modf_float");
    run_comp_u32("cs_t2738_w67", 16, 16, 16, "2738_comp_minmax_median3_float");
    run_comp_u32("cs_t2739_w67", 16, 16, 16, "2739_comp_frexp_ldexp_modf_float2");
    run_comp_u32("cs_t2740_w67", 16, 16, 16, "2740_comp_minmax_median3_float2");
    run_comp_u32("cs_t2741_w67", 16, 16, 16, "2741_comp_frexp_ldexp_modf_float3");
    run_comp_u32("cs_t2742_w67", 16, 16, 16, "2742_comp_minmax_median3_float3");
    run_comp_u32("cs_t2743_w67", 16, 16, 16, "2743_comp_frexp_ldexp_modf_float4");
    run_comp_u32("cs_t2744_w67", 16, 16, 16, "2744_comp_minmax_median3_float4");
    run_comp_u32("cs_t2745_w67", 16, 16, 16, "2745_comp_minmax_median3_half");
    run_comp_u32("cs_t2746_w67", 16, 16, 16, "2746_comp_classify_float_w1");
    run_comp_u32("cs_t2747_w67", 16, 16, 16, "2747_comp_minmax_median3_half2");
    run_comp_u32("cs_t2748_w67", 16, 16, 16, "2748_comp_classify_float_w2");
    run_comp_u32("cs_t2749_w67", 16, 16, 16, "2749_comp_minmax_median3_half3");
    run_comp_u32("cs_t2750_w67", 16, 16, 16, "2750_comp_classify_float_w3");
    run_comp_u32("cs_t2751_w67", 16, 16, 16, "2751_comp_minmax_median3_half4");
    run_comp_u32("cs_t2752_w67", 16, 16, 16, "2752_comp_classify_float_w4");
    run_comp_u32("cs_t2753_w67", 16, 16, 16, "2753_comp_geom_dot_len_dist_norm_float2");
    run_comp_u32("cs_t2754_w67", 16, 16, 16, "2754_comp_geom_reflect_refract_ff_float2");
    run_comp_u32("cs_t2755_w67", 16, 16, 16, "2755_comp_geom_dot_len_dist_norm_float3");
    run_comp_u32("cs_t2756_w67", 16, 16, 16, "2756_comp_geom_reflect_refract_ff_float3");
    run_comp_u32("cs_t2757_w67", 16, 16, 16, "2757_comp_geom_dot_len_dist_norm_float4");
    run_comp_u32("cs_t2758_w67", 16, 16, 16, "2758_comp_geom_reflect_refract_ff_float4");
    run_comp_u32("cs_t2759_w67", 16, 16, 16, "2759_comp_geom_dot_len_dist_norm_half2");
    run_comp_u32("cs_t2760_w67", 16, 16, 16, "2760_comp_geom_reflect_refract_ff_half2");
    run_comp_u32("cs_t2761_w67", 16, 16, 16, "2761_comp_geom_dot_len_dist_norm_half3");
    run_comp_u32("cs_t2762_w67", 16, 16, 16, "2762_comp_geom_reflect_refract_ff_half3");
    run_comp_u32("cs_t2763_w67", 16, 16, 16, "2763_comp_geom_dot_len_dist_norm_half4");
    run_comp_u32("cs_t2764_w67", 16, 16, 16, "2764_comp_geom_reflect_refract_ff_half4");
    run_comp_u32("cs_t2765_w67", 16, 16, 16, "2765_comp_geom_cross_float3_half3");
    run_comp_u32("cs_t2766_w67", 16, 16, 16, "2766_comp_atan2_float2_float4");
    run_comp_u32("cs_t2767_w67", 16, 16, 16, "2767_comp_powr_exp10_tanpi_f32");
    run_comp_u32("cs_t2768_w67", 16, 16, 16, "2768_comp_acosh_atanh_f32_vec2");
    run_fs("fs_t2769_w67", "2769_frag_math_pattern_00");
    run_fs("fs_t2770_w67", "2770_frag_math_pattern_01");
    run_fs("fs_t2771_w67", "2771_frag_math_pattern_02");
    run_fs("fs_t2772_w67", "2772_frag_math_pattern_03");
    run_fs("fs_t2773_w67", "2773_frag_math_pattern_04");
    run_fs("fs_t2774_w67", "2774_frag_math_pattern_05");
    run_fs("fs_t2775_w67", "2775_frag_math_pattern_06");
    run_fs("fs_t2776_w67", "2776_frag_math_pattern_07");
    run_fs("fs_t2777_w67", "2777_frag_math_pattern_08");
    run_fs("fs_t2778_w67", "2778_frag_math_pattern_09");
    run_fs("fs_t2779_w67", "2779_frag_math_pattern_10");
    run_fs("fs_t2780_w67", "2780_frag_math_pattern_11");
    run_fs("fs_t2781_w67", "2781_frag_math_pattern_12");
    run_fs("fs_t2782_w67", "2782_frag_math_pattern_13");
    run_fs("fs_t2783_w67", "2783_frag_math_pattern_14");
    run_fs("fs_t2784_w67", "2784_frag_math_pattern_15");
    run_fs("fs_t2785_w67", "2785_frag_math_pattern_16");
    run_fs("fs_t2786_w67", "2786_frag_math_pattern_17");
    run_fs("fs_t2787_w67", "2787_frag_math_pattern_18");
    run_fs("fs_t2788_w67", "2788_frag_math_pattern_19");
}
