// Wave 79 (+100 tests; Complex Control Flow, Loops, Switches, Helpers, SDFs & Fractals)

static id<MTLTexture> make_rt_w79(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w79(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w79(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w79] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w79] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave79_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w79(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w79(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w79(rt, MTLClearColorMake(0,0,0,1))];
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
    run_fs("fs_t3889_w79", "3889_frag_cf_nested_for_break_00");
    run_fs("fs_t3890_w79", "3890_frag_cf_switch_fallthrough_01");
    run_fs("fs_t3891_w79", "3891_frag_cf_noinline_struct_ref_02");
    run_fs("fs_t3892_w79", "3892_frag_cf_local_array_dyn_idx_03");
    run_fs("fs_t3893_w79", "3893_frag_cf_discard_checker_04");
    run_fs("fs_t3894_w79", "3894_frag_cf_raymarch_sdf_csg_05");
    run_fs("fs_t3895_w79", "3895_frag_cf_mandelbrot_iter_06");
    run_fs("fs_t3896_w79", "3896_frag_cf_julia_set_07");
    run_fs("fs_t3897_w79", "3897_frag_cf_voronoi_cells_08");
    run_fs("fs_t3898_w79", "3898_frag_cf_fbm_value_noise_09");
    run_fs("fs_t3899_w79", "3899_frag_cf_nested_for_break_10");
    run_fs("fs_t3900_w79", "3900_frag_cf_switch_fallthrough_11");
    run_fs("fs_t3901_w79", "3901_frag_cf_noinline_struct_ref_12");
    run_fs("fs_t3902_w79", "3902_frag_cf_local_array_dyn_idx_13");
    run_fs("fs_t3903_w79", "3903_frag_cf_discard_checker_14");
    run_fs("fs_t3904_w79", "3904_frag_cf_raymarch_sdf_csg_15");
    run_fs("fs_t3905_w79", "3905_frag_cf_mandelbrot_iter_16");
    run_fs("fs_t3906_w79", "3906_frag_cf_julia_set_17");
    run_fs("fs_t3907_w79", "3907_frag_cf_voronoi_cells_18");
    run_fs("fs_t3908_w79", "3908_frag_cf_fbm_value_noise_19");
    run_fs("fs_t3909_w79", "3909_frag_cf_nested_for_break_20");
    run_fs("fs_t3910_w79", "3910_frag_cf_switch_fallthrough_21");
    run_fs("fs_t3911_w79", "3911_frag_cf_noinline_struct_ref_22");
    run_fs("fs_t3912_w79", "3912_frag_cf_local_array_dyn_idx_23");
    run_fs("fs_t3913_w79", "3913_frag_cf_discard_checker_24");
    run_fs("fs_t3914_w79", "3914_frag_cf_raymarch_sdf_csg_25");
    run_fs("fs_t3915_w79", "3915_frag_cf_mandelbrot_iter_26");
    run_fs("fs_t3916_w79", "3916_frag_cf_julia_set_27");
    run_fs("fs_t3917_w79", "3917_frag_cf_voronoi_cells_28");
    run_fs("fs_t3918_w79", "3918_frag_cf_fbm_value_noise_29");
    run_fs("fs_t3919_w79", "3919_frag_cf_nested_for_break_30");
    run_fs("fs_t3920_w79", "3920_frag_cf_switch_fallthrough_31");
    run_fs("fs_t3921_w79", "3921_frag_cf_noinline_struct_ref_32");
    run_fs("fs_t3922_w79", "3922_frag_cf_local_array_dyn_idx_33");
    run_fs("fs_t3923_w79", "3923_frag_cf_discard_checker_34");
    run_fs("fs_t3924_w79", "3924_frag_cf_raymarch_sdf_csg_35");
    run_fs("fs_t3925_w79", "3925_frag_cf_mandelbrot_iter_36");
    run_fs("fs_t3926_w79", "3926_frag_cf_julia_set_37");
    run_fs("fs_t3927_w79", "3927_frag_cf_voronoi_cells_38");
    run_fs("fs_t3928_w79", "3928_frag_cf_fbm_value_noise_39");
    run_fs("fs_t3929_w79", "3929_frag_cf_nested_for_break_40");
    run_fs("fs_t3930_w79", "3930_frag_cf_switch_fallthrough_41");
    run_fs("fs_t3931_w79", "3931_frag_cf_noinline_struct_ref_42");
    run_fs("fs_t3932_w79", "3932_frag_cf_local_array_dyn_idx_43");
    run_fs("fs_t3933_w79", "3933_frag_cf_discard_checker_44");
    run_fs("fs_t3934_w79", "3934_frag_cf_raymarch_sdf_csg_45");
    run_fs("fs_t3935_w79", "3935_frag_cf_mandelbrot_iter_46");
    run_fs("fs_t3936_w79", "3936_frag_cf_julia_set_47");
    run_fs("fs_t3937_w79", "3937_frag_cf_voronoi_cells_48");
    run_fs("fs_t3938_w79", "3938_frag_cf_fbm_value_noise_49");
    run_fs("fs_t3939_w79", "3939_frag_cf_nested_for_break_50");
    run_fs("fs_t3940_w79", "3940_frag_cf_switch_fallthrough_51");
    run_fs("fs_t3941_w79", "3941_frag_cf_noinline_struct_ref_52");
    run_fs("fs_t3942_w79", "3942_frag_cf_local_array_dyn_idx_53");
    run_fs("fs_t3943_w79", "3943_frag_cf_discard_checker_54");
    run_fs("fs_t3944_w79", "3944_frag_cf_raymarch_sdf_csg_55");
    run_fs("fs_t3945_w79", "3945_frag_cf_mandelbrot_iter_56");
    run_fs("fs_t3946_w79", "3946_frag_cf_julia_set_57");
    run_fs("fs_t3947_w79", "3947_frag_cf_voronoi_cells_58");
    run_fs("fs_t3948_w79", "3948_frag_cf_fbm_value_noise_59");
    run_fs("fs_t3949_w79", "3949_frag_cf_nested_for_break_60");
    run_fs("fs_t3950_w79", "3950_frag_cf_switch_fallthrough_61");
    run_fs("fs_t3951_w79", "3951_frag_cf_noinline_struct_ref_62");
    run_fs("fs_t3952_w79", "3952_frag_cf_local_array_dyn_idx_63");
    run_fs("fs_t3953_w79", "3953_frag_cf_discard_checker_64");
    run_fs("fs_t3954_w79", "3954_frag_cf_raymarch_sdf_csg_65");
    run_fs("fs_t3955_w79", "3955_frag_cf_mandelbrot_iter_66");
    run_fs("fs_t3956_w79", "3956_frag_cf_julia_set_67");
    run_fs("fs_t3957_w79", "3957_frag_cf_voronoi_cells_68");
    run_fs("fs_t3958_w79", "3958_frag_cf_fbm_value_noise_69");
    run_fs("fs_t3959_w79", "3959_frag_cf_nested_for_break_70");
    run_fs("fs_t3960_w79", "3960_frag_cf_switch_fallthrough_71");
    run_fs("fs_t3961_w79", "3961_frag_cf_noinline_struct_ref_72");
    run_fs("fs_t3962_w79", "3962_frag_cf_local_array_dyn_idx_73");
    run_fs("fs_t3963_w79", "3963_frag_cf_discard_checker_74");
    run_fs("fs_t3964_w79", "3964_frag_cf_raymarch_sdf_csg_75");
    run_fs("fs_t3965_w79", "3965_frag_cf_mandelbrot_iter_76");
    run_fs("fs_t3966_w79", "3966_frag_cf_julia_set_77");
    run_fs("fs_t3967_w79", "3967_frag_cf_voronoi_cells_78");
    run_fs("fs_t3968_w79", "3968_frag_cf_fbm_value_noise_79");
    run_fs("fs_t3969_w79", "3969_frag_cf_nested_for_break_80");
    run_fs("fs_t3970_w79", "3970_frag_cf_switch_fallthrough_81");
    run_fs("fs_t3971_w79", "3971_frag_cf_noinline_struct_ref_82");
    run_fs("fs_t3972_w79", "3972_frag_cf_local_array_dyn_idx_83");
    run_fs("fs_t3973_w79", "3973_frag_cf_discard_checker_84");
    run_fs("fs_t3974_w79", "3974_frag_cf_raymarch_sdf_csg_85");
    run_fs("fs_t3975_w79", "3975_frag_cf_mandelbrot_iter_86");
    run_fs("fs_t3976_w79", "3976_frag_cf_julia_set_87");
    run_fs("fs_t3977_w79", "3977_frag_cf_voronoi_cells_88");
    run_fs("fs_t3978_w79", "3978_frag_cf_fbm_value_noise_89");
    run_fs("fs_t3979_w79", "3979_frag_cf_nested_for_break_90");
    run_fs("fs_t3980_w79", "3980_frag_cf_switch_fallthrough_91");
    run_fs("fs_t3981_w79", "3981_frag_cf_noinline_struct_ref_92");
    run_fs("fs_t3982_w79", "3982_frag_cf_local_array_dyn_idx_93");
    run_fs("fs_t3983_w79", "3983_frag_cf_discard_checker_94");
    run_fs("fs_t3984_w79", "3984_frag_cf_raymarch_sdf_csg_95");
    run_fs("fs_t3985_w79", "3985_frag_cf_mandelbrot_iter_96");
    run_fs("fs_t3986_w79", "3986_frag_cf_julia_set_97");
    run_fs("fs_t3987_w79", "3987_frag_cf_voronoi_cells_98");
    run_fs("fs_t3988_w79", "3988_frag_cf_fbm_value_noise_99");
    }
}
