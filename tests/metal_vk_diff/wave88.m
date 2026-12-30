// Wave 88 (+100 tests; Fragment Color Spaces, HDR Encoding & Procedural Patterns)

static id<MTLTexture> make_rt_w88(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w88(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w88(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w88] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w88] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave88_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w88(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w88(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w88(rt, MTLClearColorMake(0,0,0,1))];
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
    run_fs("fs_t4789_w88", "4789_frag_col_srgb_linear_rt_00");
    run_fs("fs_t4790_w88", "4790_frag_col_rgb_hsv_roundtrip_01");
    run_fs("fs_t4791_w88", "4791_frag_col_ycbcr_bt709_02");
    run_fs("fs_t4792_w88", "4792_frag_col_oklab_mix_03");
    run_fs("fs_t4793_w88", "4793_frag_col_rgbe_hdr_pack_04");
    run_fs("fs_t4794_w88", "4794_frag_col_pbr_neutral_tm_05");
    run_fs("fs_t4795_w88", "4795_frag_col_brick_pattern_06");
    run_fs("fs_t4796_w88", "4796_frag_col_hex_grid_07");
    run_fs("fs_t4797_w88", "4797_frag_col_polar_rose_08");
    run_fs("fs_t4798_w88", "4798_frag_col_wood_rings_09");
    run_fs("fs_t4799_w88", "4799_frag_col_srgb_linear_rt_10");
    run_fs("fs_t4800_w88", "4800_frag_col_rgb_hsv_roundtrip_11");
    run_fs("fs_t4801_w88", "4801_frag_col_ycbcr_bt709_12");
    run_fs("fs_t4802_w88", "4802_frag_col_oklab_mix_13");
    run_fs("fs_t4803_w88", "4803_frag_col_rgbe_hdr_pack_14");
    run_fs("fs_t4804_w88", "4804_frag_col_pbr_neutral_tm_15");
    run_fs("fs_t4805_w88", "4805_frag_col_brick_pattern_16");
    run_fs("fs_t4806_w88", "4806_frag_col_hex_grid_17");
    run_fs("fs_t4807_w88", "4807_frag_col_polar_rose_18");
    run_fs("fs_t4808_w88", "4808_frag_col_wood_rings_19");
    run_fs("fs_t4809_w88", "4809_frag_col_srgb_linear_rt_20");
    run_fs("fs_t4810_w88", "4810_frag_col_rgb_hsv_roundtrip_21");
    run_fs("fs_t4811_w88", "4811_frag_col_ycbcr_bt709_22");
    run_fs("fs_t4812_w88", "4812_frag_col_oklab_mix_23");
    run_fs("fs_t4813_w88", "4813_frag_col_rgbe_hdr_pack_24");
    run_fs("fs_t4814_w88", "4814_frag_col_pbr_neutral_tm_25");
    run_fs("fs_t4815_w88", "4815_frag_col_brick_pattern_26");
    run_fs("fs_t4816_w88", "4816_frag_col_hex_grid_27");
    run_fs("fs_t4817_w88", "4817_frag_col_polar_rose_28");
    run_fs("fs_t4818_w88", "4818_frag_col_wood_rings_29");
    run_fs("fs_t4819_w88", "4819_frag_col_srgb_linear_rt_30");
    run_fs("fs_t4820_w88", "4820_frag_col_rgb_hsv_roundtrip_31");
    run_fs("fs_t4821_w88", "4821_frag_col_ycbcr_bt709_32");
    run_fs("fs_t4822_w88", "4822_frag_col_oklab_mix_33");
    run_fs("fs_t4823_w88", "4823_frag_col_rgbe_hdr_pack_34");
    run_fs("fs_t4824_w88", "4824_frag_col_pbr_neutral_tm_35");
    run_fs("fs_t4825_w88", "4825_frag_col_brick_pattern_36");
    run_fs("fs_t4826_w88", "4826_frag_col_hex_grid_37");
    run_fs("fs_t4827_w88", "4827_frag_col_polar_rose_38");
    run_fs("fs_t4828_w88", "4828_frag_col_wood_rings_39");
    run_fs("fs_t4829_w88", "4829_frag_col_srgb_linear_rt_40");
    run_fs("fs_t4830_w88", "4830_frag_col_rgb_hsv_roundtrip_41");
    run_fs("fs_t4831_w88", "4831_frag_col_ycbcr_bt709_42");
    run_fs("fs_t4832_w88", "4832_frag_col_oklab_mix_43");
    run_fs("fs_t4833_w88", "4833_frag_col_rgbe_hdr_pack_44");
    run_fs("fs_t4834_w88", "4834_frag_col_pbr_neutral_tm_45");
    run_fs("fs_t4835_w88", "4835_frag_col_brick_pattern_46");
    run_fs("fs_t4836_w88", "4836_frag_col_hex_grid_47");
    run_fs("fs_t4837_w88", "4837_frag_col_polar_rose_48");
    run_fs("fs_t4838_w88", "4838_frag_col_wood_rings_49");
    run_fs("fs_t4839_w88", "4839_frag_col_srgb_linear_rt_50");
    run_fs("fs_t4840_w88", "4840_frag_col_rgb_hsv_roundtrip_51");
    run_fs("fs_t4841_w88", "4841_frag_col_ycbcr_bt709_52");
    run_fs("fs_t4842_w88", "4842_frag_col_oklab_mix_53");
    run_fs("fs_t4843_w88", "4843_frag_col_rgbe_hdr_pack_54");
    run_fs("fs_t4844_w88", "4844_frag_col_pbr_neutral_tm_55");
    run_fs("fs_t4845_w88", "4845_frag_col_brick_pattern_56");
    run_fs("fs_t4846_w88", "4846_frag_col_hex_grid_57");
    run_fs("fs_t4847_w88", "4847_frag_col_polar_rose_58");
    run_fs("fs_t4848_w88", "4848_frag_col_wood_rings_59");
    run_fs("fs_t4849_w88", "4849_frag_col_srgb_linear_rt_60");
    run_fs("fs_t4850_w88", "4850_frag_col_rgb_hsv_roundtrip_61");
    run_fs("fs_t4851_w88", "4851_frag_col_ycbcr_bt709_62");
    run_fs("fs_t4852_w88", "4852_frag_col_oklab_mix_63");
    run_fs("fs_t4853_w88", "4853_frag_col_rgbe_hdr_pack_64");
    run_fs("fs_t4854_w88", "4854_frag_col_pbr_neutral_tm_65");
    run_fs("fs_t4855_w88", "4855_frag_col_brick_pattern_66");
    run_fs("fs_t4856_w88", "4856_frag_col_hex_grid_67");
    run_fs("fs_t4857_w88", "4857_frag_col_polar_rose_68");
    run_fs("fs_t4858_w88", "4858_frag_col_wood_rings_69");
    run_fs("fs_t4859_w88", "4859_frag_col_srgb_linear_rt_70");
    run_fs("fs_t4860_w88", "4860_frag_col_rgb_hsv_roundtrip_71");
    run_fs("fs_t4861_w88", "4861_frag_col_ycbcr_bt709_72");
    run_fs("fs_t4862_w88", "4862_frag_col_oklab_mix_73");
    run_fs("fs_t4863_w88", "4863_frag_col_rgbe_hdr_pack_74");
    run_fs("fs_t4864_w88", "4864_frag_col_pbr_neutral_tm_75");
    run_fs("fs_t4865_w88", "4865_frag_col_brick_pattern_76");
    run_fs("fs_t4866_w88", "4866_frag_col_hex_grid_77");
    run_fs("fs_t4867_w88", "4867_frag_col_polar_rose_78");
    run_fs("fs_t4868_w88", "4868_frag_col_wood_rings_79");
    run_fs("fs_t4869_w88", "4869_frag_col_srgb_linear_rt_80");
    run_fs("fs_t4870_w88", "4870_frag_col_rgb_hsv_roundtrip_81");
    run_fs("fs_t4871_w88", "4871_frag_col_ycbcr_bt709_82");
    run_fs("fs_t4872_w88", "4872_frag_col_oklab_mix_83");
    run_fs("fs_t4873_w88", "4873_frag_col_rgbe_hdr_pack_84");
    run_fs("fs_t4874_w88", "4874_frag_col_pbr_neutral_tm_85");
    run_fs("fs_t4875_w88", "4875_frag_col_brick_pattern_86");
    run_fs("fs_t4876_w88", "4876_frag_col_hex_grid_87");
    run_fs("fs_t4877_w88", "4877_frag_col_polar_rose_88");
    run_fs("fs_t4878_w88", "4878_frag_col_wood_rings_89");
    run_fs("fs_t4879_w88", "4879_frag_col_srgb_linear_rt_90");
    run_fs("fs_t4880_w88", "4880_frag_col_rgb_hsv_roundtrip_91");
    run_fs("fs_t4881_w88", "4881_frag_col_ycbcr_bt709_92");
    run_fs("fs_t4882_w88", "4882_frag_col_oklab_mix_93");
    run_fs("fs_t4883_w88", "4883_frag_col_rgbe_hdr_pack_94");
    run_fs("fs_t4884_w88", "4884_frag_col_pbr_neutral_tm_95");
    run_fs("fs_t4885_w88", "4885_frag_col_brick_pattern_96");
    run_fs("fs_t4886_w88", "4886_frag_col_hex_grid_97");
    run_fs("fs_t4887_w88", "4887_frag_col_polar_rose_98");
    run_fs("fs_t4888_w88", "4888_frag_col_wood_rings_99");
    }
}
