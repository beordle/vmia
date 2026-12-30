// Wave 78 (+100 tests; Fragment Math, Special Functions, Derivatives & Half/Matrix Precision)

static id<MTLTexture> make_rt_w78(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w78(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w78(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w78] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w78] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave78_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w78(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w78(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w78(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, name, 4);
    };
    (void)run_fs;
    id<MTLSamplerState> (^mk_smp)(MTLSamplerMinMagFilter, MTLSamplerMipFilter, MTLSamplerAddressMode) =
        ^(MTLSamplerMinMagFilter f, MTLSamplerMipFilter mf, MTLSamplerAddressMode am) {
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = f; sd.magFilter = f; sd.mipFilter = mf;
        sd.sAddressMode = am; sd.tAddressMode = am; sd.rAddressMode = am;
        return [dev newSamplerStateWithDescriptor:sd];
    };
    (void)mk_smp;
    run_fs("fs_t3789_w78", "3789_frag_math_sin_cos_tan_00");
    run_fs("fs_t3790_w78", "3790_frag_math_asin_acos_atan_01");
    run_fs("fs_t3791_w78", "3791_frag_math_atan2_polar_02");
    run_fs("fs_t3792_w78", "3792_frag_math_sinh_cosh_tanh_03");
    run_fs("fs_t3793_w78", "3793_frag_math_asinh_acosh_atanh_04");
    run_fs("fs_t3794_w78", "3794_frag_math_sinpi_cospi_05");
    run_fs("fs_t3795_w78", "3795_frag_math_sincos_out_06");
    run_fs("fs_t3796_w78", "3796_frag_math_exp_exp2_exp10_07");
    run_fs("fs_t3797_w78", "3797_frag_math_log_log2_log10_08");
    run_fs("fs_t3798_w78", "3798_frag_math_pow_powr_cbrt_09");
    run_fs("fs_t3799_w78", "3799_frag_math_sqrt_rsqrt_fma_10");
    run_fs("fs_t3800_w78", "3800_frag_math_fract_fmod_modf_11");
    run_fs("fs_t3801_w78", "3801_frag_math_frexp_ldexp_12");
    run_fs("fs_t3802_w78", "3802_frag_math_copysign_sign_13");
    run_fs("fs_t3803_w78", "3803_frag_math_round_rint_trunc_14");
    run_fs("fs_t3804_w78", "3804_frag_math_floor_ceil_step_15");
    run_fs("fs_t3805_w78", "3805_frag_math_smoothstep_mix_16");
    run_fs("fs_t3806_w78", "3806_frag_math_dfdx_dfdy_fwidth_17");
    run_fs("fs_t3807_w78", "3807_frag_math_half4_arith_18");
    run_fs("fs_t3808_w78", "3808_frag_math_half3x3_mul_19");
    run_fs("fs_t3809_w78", "3809_frag_math_mat2x3_3x2_20");
    run_fs("fs_t3810_w78", "3810_frag_math_mat3x4_4x3_21");
    run_fs("fs_t3811_w78", "3811_frag_math_mat4x4_transpose_22");
    run_fs("fs_t3812_w78", "3812_frag_math_reflect_refract_23");
    run_fs("fs_t3813_w78", "3813_frag_math_cross_dot_dist_24");
    run_fs("fs_t3814_w78", "3814_frag_math_sin_cos_tan_25");
    run_fs("fs_t3815_w78", "3815_frag_math_asin_acos_atan_26");
    run_fs("fs_t3816_w78", "3816_frag_math_atan2_polar_27");
    run_fs("fs_t3817_w78", "3817_frag_math_sinh_cosh_tanh_28");
    run_fs("fs_t3818_w78", "3818_frag_math_asinh_acosh_atanh_29");
    run_fs("fs_t3819_w78", "3819_frag_math_sinpi_cospi_30");
    run_fs("fs_t3820_w78", "3820_frag_math_sincos_out_31");
    run_fs("fs_t3821_w78", "3821_frag_math_exp_exp2_exp10_32");
    run_fs("fs_t3822_w78", "3822_frag_math_log_log2_log10_33");
    run_fs("fs_t3823_w78", "3823_frag_math_pow_powr_cbrt_34");
    run_fs("fs_t3824_w78", "3824_frag_math_sqrt_rsqrt_fma_35");
    run_fs("fs_t3825_w78", "3825_frag_math_fract_fmod_modf_36");
    run_fs("fs_t3826_w78", "3826_frag_math_frexp_ldexp_37");
    run_fs("fs_t3827_w78", "3827_frag_math_copysign_sign_38");
    run_fs("fs_t3828_w78", "3828_frag_math_round_rint_trunc_39");
    run_fs("fs_t3829_w78", "3829_frag_math_floor_ceil_step_40");
    run_fs("fs_t3830_w78", "3830_frag_math_smoothstep_mix_41");
    run_fs("fs_t3831_w78", "3831_frag_math_dfdx_dfdy_fwidth_42");
    run_fs("fs_t3832_w78", "3832_frag_math_half4_arith_43");
    run_fs("fs_t3833_w78", "3833_frag_math_half3x3_mul_44");
    run_fs("fs_t3834_w78", "3834_frag_math_mat2x3_3x2_45");
    run_fs("fs_t3835_w78", "3835_frag_math_mat3x4_4x3_46");
    run_fs("fs_t3836_w78", "3836_frag_math_mat4x4_transpose_47");
    run_fs("fs_t3837_w78", "3837_frag_math_reflect_refract_48");
    run_fs("fs_t3838_w78", "3838_frag_math_cross_dot_dist_49");
    run_fs("fs_t3839_w78", "3839_frag_math_sin_cos_tan_50");
    run_fs("fs_t3840_w78", "3840_frag_math_asin_acos_atan_51");
    run_fs("fs_t3841_w78", "3841_frag_math_atan2_polar_52");
    run_fs("fs_t3842_w78", "3842_frag_math_sinh_cosh_tanh_53");
    run_fs("fs_t3843_w78", "3843_frag_math_asinh_acosh_atanh_54");
    run_fs("fs_t3844_w78", "3844_frag_math_sinpi_cospi_55");
    run_fs("fs_t3845_w78", "3845_frag_math_sincos_out_56");
    run_fs("fs_t3846_w78", "3846_frag_math_exp_exp2_exp10_57");
    run_fs("fs_t3847_w78", "3847_frag_math_log_log2_log10_58");
    run_fs("fs_t3848_w78", "3848_frag_math_pow_powr_cbrt_59");
    run_fs("fs_t3849_w78", "3849_frag_math_sqrt_rsqrt_fma_60");
    run_fs("fs_t3850_w78", "3850_frag_math_fract_fmod_modf_61");
    run_fs("fs_t3851_w78", "3851_frag_math_frexp_ldexp_62");
    run_fs("fs_t3852_w78", "3852_frag_math_copysign_sign_63");
    run_fs("fs_t3853_w78", "3853_frag_math_round_rint_trunc_64");
    run_fs("fs_t3854_w78", "3854_frag_math_floor_ceil_step_65");
    run_fs("fs_t3855_w78", "3855_frag_math_smoothstep_mix_66");
    run_fs("fs_t3856_w78", "3856_frag_math_dfdx_dfdy_fwidth_67");
    run_fs("fs_t3857_w78", "3857_frag_math_half4_arith_68");
    run_fs("fs_t3858_w78", "3858_frag_math_half3x3_mul_69");
    run_fs("fs_t3859_w78", "3859_frag_math_mat2x3_3x2_70");
    run_fs("fs_t3860_w78", "3860_frag_math_mat3x4_4x3_71");
    run_fs("fs_t3861_w78", "3861_frag_math_mat4x4_transpose_72");
    run_fs("fs_t3862_w78", "3862_frag_math_reflect_refract_73");
    run_fs("fs_t3863_w78", "3863_frag_math_cross_dot_dist_74");
    run_fs("fs_t3864_w78", "3864_frag_math_sin_cos_tan_75");
    run_fs("fs_t3865_w78", "3865_frag_math_asin_acos_atan_76");
    run_fs("fs_t3866_w78", "3866_frag_math_atan2_polar_77");
    run_fs("fs_t3867_w78", "3867_frag_math_sinh_cosh_tanh_78");
    run_fs("fs_t3868_w78", "3868_frag_math_asinh_acosh_atanh_79");
    run_fs("fs_t3869_w78", "3869_frag_math_sinpi_cospi_80");
    run_fs("fs_t3870_w78", "3870_frag_math_sincos_out_81");
    run_fs("fs_t3871_w78", "3871_frag_math_exp_exp2_exp10_82");
    run_fs("fs_t3872_w78", "3872_frag_math_log_log2_log10_83");
    run_fs("fs_t3873_w78", "3873_frag_math_pow_powr_cbrt_84");
    run_fs("fs_t3874_w78", "3874_frag_math_sqrt_rsqrt_fma_85");
    run_fs("fs_t3875_w78", "3875_frag_math_fract_fmod_modf_86");
    run_fs("fs_t3876_w78", "3876_frag_math_frexp_ldexp_87");
    run_fs("fs_t3877_w78", "3877_frag_math_copysign_sign_88");
    run_fs("fs_t3878_w78", "3878_frag_math_round_rint_trunc_89");
    run_fs("fs_t3879_w78", "3879_frag_math_floor_ceil_step_90");
    run_fs("fs_t3880_w78", "3880_frag_math_smoothstep_mix_91");
    run_fs("fs_t3881_w78", "3881_frag_math_dfdx_dfdy_fwidth_92");
    run_fs("fs_t3882_w78", "3882_frag_math_half4_arith_93");
    run_fs("fs_t3883_w78", "3883_frag_math_half3x3_mul_94");
    run_fs("fs_t3884_w78", "3884_frag_math_mat2x3_3x2_95");
    run_fs("fs_t3885_w78", "3885_frag_math_mat3x4_4x3_96");
    run_fs("fs_t3886_w78", "3886_frag_math_mat4x4_transpose_97");
    run_fs("fs_t3887_w78", "3887_frag_math_reflect_refract_98");
    run_fs("fs_t3888_w78", "3888_frag_math_cross_dot_dist_99");
    }
}
