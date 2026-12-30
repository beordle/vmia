// Wave 89 (+100 tests; Fragment Advanced BRDFs, Multi-Light & Volumetrics)

static id<MTLTexture> make_rt_w89(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w89(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w89(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w89] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w89] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave89_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w89(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w89(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w89(rt, MTLClearColorMake(0,0,0,1))];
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
    run_fs("fs_t4889_w89", "4889_frag_brdf_blinn_phong_3light_00");
    run_fs("fs_t4890_w89", "4890_frag_brdf_oren_nayar_01");
    run_fs("fs_t4891_w89", "4891_frag_brdf_beckmann_spec_02");
    run_fs("fs_t4892_w89", "4892_frag_brdf_clearcoat_2lobe_03");
    run_fs("fs_t4893_w89", "4893_frag_brdf_sss_wrap_04");
    run_fs("fs_t4894_w89", "4894_frag_brdf_anisotropic_hair_05");
    run_fs("fs_t4895_w89", "4895_frag_brdf_rim_matcap_06");
    run_fs("fs_t4896_w89", "4896_frag_brdf_metaballs_2d_07");
    run_fs("fs_t4897_w89", "4897_frag_brdf_volumetric_fog_beer_08");
    run_fs("fs_t4898_w89", "4898_frag_brdf_rayleigh_mie_sky_09");
    run_fs("fs_t4899_w89", "4899_frag_brdf_blinn_phong_3light_10");
    run_fs("fs_t4900_w89", "4900_frag_brdf_oren_nayar_11");
    run_fs("fs_t4901_w89", "4901_frag_brdf_beckmann_spec_12");
    run_fs("fs_t4902_w89", "4902_frag_brdf_clearcoat_2lobe_13");
    run_fs("fs_t4903_w89", "4903_frag_brdf_sss_wrap_14");
    run_fs("fs_t4904_w89", "4904_frag_brdf_anisotropic_hair_15");
    run_fs("fs_t4905_w89", "4905_frag_brdf_rim_matcap_16");
    run_fs("fs_t4906_w89", "4906_frag_brdf_metaballs_2d_17");
    run_fs("fs_t4907_w89", "4907_frag_brdf_volumetric_fog_beer_18");
    run_fs("fs_t4908_w89", "4908_frag_brdf_rayleigh_mie_sky_19");
    run_fs("fs_t4909_w89", "4909_frag_brdf_blinn_phong_3light_20");
    run_fs("fs_t4910_w89", "4910_frag_brdf_oren_nayar_21");
    run_fs("fs_t4911_w89", "4911_frag_brdf_beckmann_spec_22");
    run_fs("fs_t4912_w89", "4912_frag_brdf_clearcoat_2lobe_23");
    run_fs("fs_t4913_w89", "4913_frag_brdf_sss_wrap_24");
    run_fs("fs_t4914_w89", "4914_frag_brdf_anisotropic_hair_25");
    run_fs("fs_t4915_w89", "4915_frag_brdf_rim_matcap_26");
    run_fs("fs_t4916_w89", "4916_frag_brdf_metaballs_2d_27");
    run_fs("fs_t4917_w89", "4917_frag_brdf_volumetric_fog_beer_28");
    run_fs("fs_t4918_w89", "4918_frag_brdf_rayleigh_mie_sky_29");
    run_fs("fs_t4919_w89", "4919_frag_brdf_blinn_phong_3light_30");
    run_fs("fs_t4920_w89", "4920_frag_brdf_oren_nayar_31");
    run_fs("fs_t4921_w89", "4921_frag_brdf_beckmann_spec_32");
    run_fs("fs_t4922_w89", "4922_frag_brdf_clearcoat_2lobe_33");
    run_fs("fs_t4923_w89", "4923_frag_brdf_sss_wrap_34");
    run_fs("fs_t4924_w89", "4924_frag_brdf_anisotropic_hair_35");
    run_fs("fs_t4925_w89", "4925_frag_brdf_rim_matcap_36");
    run_fs("fs_t4926_w89", "4926_frag_brdf_metaballs_2d_37");
    run_fs("fs_t4927_w89", "4927_frag_brdf_volumetric_fog_beer_38");
    run_fs("fs_t4928_w89", "4928_frag_brdf_rayleigh_mie_sky_39");
    run_fs("fs_t4929_w89", "4929_frag_brdf_blinn_phong_3light_40");
    run_fs("fs_t4930_w89", "4930_frag_brdf_oren_nayar_41");
    run_fs("fs_t4931_w89", "4931_frag_brdf_beckmann_spec_42");
    run_fs("fs_t4932_w89", "4932_frag_brdf_clearcoat_2lobe_43");
    run_fs("fs_t4933_w89", "4933_frag_brdf_sss_wrap_44");
    run_fs("fs_t4934_w89", "4934_frag_brdf_anisotropic_hair_45");
    run_fs("fs_t4935_w89", "4935_frag_brdf_rim_matcap_46");
    run_fs("fs_t4936_w89", "4936_frag_brdf_metaballs_2d_47");
    run_fs("fs_t4937_w89", "4937_frag_brdf_volumetric_fog_beer_48");
    run_fs("fs_t4938_w89", "4938_frag_brdf_rayleigh_mie_sky_49");
    run_fs("fs_t4939_w89", "4939_frag_brdf_blinn_phong_3light_50");
    run_fs("fs_t4940_w89", "4940_frag_brdf_oren_nayar_51");
    run_fs("fs_t4941_w89", "4941_frag_brdf_beckmann_spec_52");
    run_fs("fs_t4942_w89", "4942_frag_brdf_clearcoat_2lobe_53");
    run_fs("fs_t4943_w89", "4943_frag_brdf_sss_wrap_54");
    run_fs("fs_t4944_w89", "4944_frag_brdf_anisotropic_hair_55");
    run_fs("fs_t4945_w89", "4945_frag_brdf_rim_matcap_56");
    run_fs("fs_t4946_w89", "4946_frag_brdf_metaballs_2d_57");
    run_fs("fs_t4947_w89", "4947_frag_brdf_volumetric_fog_beer_58");
    run_fs("fs_t4948_w89", "4948_frag_brdf_rayleigh_mie_sky_59");
    run_fs("fs_t4949_w89", "4949_frag_brdf_blinn_phong_3light_60");
    run_fs("fs_t4950_w89", "4950_frag_brdf_oren_nayar_61");
    run_fs("fs_t4951_w89", "4951_frag_brdf_beckmann_spec_62");
    run_fs("fs_t4952_w89", "4952_frag_brdf_clearcoat_2lobe_63");
    run_fs("fs_t4953_w89", "4953_frag_brdf_sss_wrap_64");
    run_fs("fs_t4954_w89", "4954_frag_brdf_anisotropic_hair_65");
    run_fs("fs_t4955_w89", "4955_frag_brdf_rim_matcap_66");
    run_fs("fs_t4956_w89", "4956_frag_brdf_metaballs_2d_67");
    run_fs("fs_t4957_w89", "4957_frag_brdf_volumetric_fog_beer_68");
    run_fs("fs_t4958_w89", "4958_frag_brdf_rayleigh_mie_sky_69");
    run_fs("fs_t4959_w89", "4959_frag_brdf_blinn_phong_3light_70");
    run_fs("fs_t4960_w89", "4960_frag_brdf_oren_nayar_71");
    run_fs("fs_t4961_w89", "4961_frag_brdf_beckmann_spec_72");
    run_fs("fs_t4962_w89", "4962_frag_brdf_clearcoat_2lobe_73");
    run_fs("fs_t4963_w89", "4963_frag_brdf_sss_wrap_74");
    run_fs("fs_t4964_w89", "4964_frag_brdf_anisotropic_hair_75");
    run_fs("fs_t4965_w89", "4965_frag_brdf_rim_matcap_76");
    run_fs("fs_t4966_w89", "4966_frag_brdf_metaballs_2d_77");
    run_fs("fs_t4967_w89", "4967_frag_brdf_volumetric_fog_beer_78");
    run_fs("fs_t4968_w89", "4968_frag_brdf_rayleigh_mie_sky_79");
    run_fs("fs_t4969_w89", "4969_frag_brdf_blinn_phong_3light_80");
    run_fs("fs_t4970_w89", "4970_frag_brdf_oren_nayar_81");
    run_fs("fs_t4971_w89", "4971_frag_brdf_beckmann_spec_82");
    run_fs("fs_t4972_w89", "4972_frag_brdf_clearcoat_2lobe_83");
    run_fs("fs_t4973_w89", "4973_frag_brdf_sss_wrap_84");
    run_fs("fs_t4974_w89", "4974_frag_brdf_anisotropic_hair_85");
    run_fs("fs_t4975_w89", "4975_frag_brdf_rim_matcap_86");
    run_fs("fs_t4976_w89", "4976_frag_brdf_metaballs_2d_87");
    run_fs("fs_t4977_w89", "4977_frag_brdf_volumetric_fog_beer_88");
    run_fs("fs_t4978_w89", "4978_frag_brdf_rayleigh_mie_sky_89");
    run_fs("fs_t4979_w89", "4979_frag_brdf_blinn_phong_3light_90");
    run_fs("fs_t4980_w89", "4980_frag_brdf_oren_nayar_91");
    run_fs("fs_t4981_w89", "4981_frag_brdf_beckmann_spec_92");
    run_fs("fs_t4982_w89", "4982_frag_brdf_clearcoat_2lobe_93");
    run_fs("fs_t4983_w89", "4983_frag_brdf_sss_wrap_94");
    run_fs("fs_t4984_w89", "4984_frag_brdf_anisotropic_hair_95");
    run_fs("fs_t4985_w89", "4985_frag_brdf_rim_matcap_96");
    run_fs("fs_t4986_w89", "4986_frag_brdf_metaballs_2d_97");
    run_fs("fs_t4987_w89", "4987_frag_brdf_volumetric_fog_beer_98");
    run_fs("fs_t4988_w89", "4988_frag_brdf_rayleigh_mie_sky_99");
    }
}
