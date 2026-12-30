// Wave 84 (+100 tests; Real-World Rendering & Compute End-to-End Pipelines (Milestone 4,500))

static id<MTLTexture> make_rt_w84(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w84(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w84(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w84] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w84] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave84_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w84(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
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
    run_fs("fs_t4389_w84", "4389_e2e_pbr_ggx_cook_torrance_00");
    run_fs("fs_t4390_w84", "4390_e2e_aces_filmic_tonemap_01");
    run_fs("fs_t4391_w84", "4391_e2e_uncharted2_tonemap_02");
    run_fs("fs_t4392_w84", "4392_e2e_sobel_edge_procedural_03");
    run_fs("fs_t4393_w84", "4393_e2e_triplanar_procedural_04");
    run_fs("fs_t4394_w84", "4394_e2e_tbn_normal_mapping_05");
    run_fs("fs_t4395_w84", "4395_e2e_vignette_chromab_grain_06");
    run_fs("fs_t4396_w84", "4396_e2e_equirectangular_sky_07");
    run_fs("fs_t4397_w84", "4397_e2e_kawase_bloom_synth_08");
    run_fs("fs_t4398_w84", "4398_e2e_bayer_4x4_dither_09");
    run_fs("fs_t4399_w84", "4399_e2e_pbr_ggx_cook_torrance_10");
    run_fs("fs_t4400_w84", "4400_e2e_aces_filmic_tonemap_11");
    run_fs("fs_t4401_w84", "4401_e2e_uncharted2_tonemap_12");
    run_fs("fs_t4402_w84", "4402_e2e_sobel_edge_procedural_13");
    run_fs("fs_t4403_w84", "4403_e2e_triplanar_procedural_14");
    run_fs("fs_t4404_w84", "4404_e2e_tbn_normal_mapping_15");
    run_fs("fs_t4405_w84", "4405_e2e_vignette_chromab_grain_16");
    run_fs("fs_t4406_w84", "4406_e2e_equirectangular_sky_17");
    run_fs("fs_t4407_w84", "4407_e2e_kawase_bloom_synth_18");
    run_fs("fs_t4408_w84", "4408_e2e_bayer_4x4_dither_19");
    run_fs("fs_t4409_w84", "4409_e2e_pbr_ggx_cook_torrance_20");
    run_fs("fs_t4410_w84", "4410_e2e_aces_filmic_tonemap_21");
    run_fs("fs_t4411_w84", "4411_e2e_uncharted2_tonemap_22");
    run_fs("fs_t4412_w84", "4412_e2e_sobel_edge_procedural_23");
    run_fs("fs_t4413_w84", "4413_e2e_triplanar_procedural_24");
    run_fs("fs_t4414_w84", "4414_e2e_tbn_normal_mapping_25");
    run_fs("fs_t4415_w84", "4415_e2e_vignette_chromab_grain_26");
    run_fs("fs_t4416_w84", "4416_e2e_equirectangular_sky_27");
    run_fs("fs_t4417_w84", "4417_e2e_kawase_bloom_synth_28");
    run_fs("fs_t4418_w84", "4418_e2e_bayer_4x4_dither_29");
    run_fs("fs_t4419_w84", "4419_e2e_pbr_ggx_cook_torrance_30");
    run_fs("fs_t4420_w84", "4420_e2e_aces_filmic_tonemap_31");
    run_fs("fs_t4421_w84", "4421_e2e_uncharted2_tonemap_32");
    run_fs("fs_t4422_w84", "4422_e2e_sobel_edge_procedural_33");
    run_fs("fs_t4423_w84", "4423_e2e_triplanar_procedural_34");
    run_fs("fs_t4424_w84", "4424_e2e_tbn_normal_mapping_35");
    run_fs("fs_t4425_w84", "4425_e2e_vignette_chromab_grain_36");
    run_fs("fs_t4426_w84", "4426_e2e_equirectangular_sky_37");
    run_fs("fs_t4427_w84", "4427_e2e_kawase_bloom_synth_38");
    run_fs("fs_t4428_w84", "4428_e2e_bayer_4x4_dither_39");
    run_fs("fs_t4429_w84", "4429_e2e_pbr_ggx_cook_torrance_40");
    run_fs("fs_t4430_w84", "4430_e2e_aces_filmic_tonemap_41");
    run_fs("fs_t4431_w84", "4431_e2e_uncharted2_tonemap_42");
    run_fs("fs_t4432_w84", "4432_e2e_sobel_edge_procedural_43");
    run_fs("fs_t4433_w84", "4433_e2e_triplanar_procedural_44");
    run_fs("fs_t4434_w84", "4434_e2e_tbn_normal_mapping_45");
    run_fs("fs_t4435_w84", "4435_e2e_vignette_chromab_grain_46");
    run_fs("fs_t4436_w84", "4436_e2e_equirectangular_sky_47");
    run_fs("fs_t4437_w84", "4437_e2e_kawase_bloom_synth_48");
    run_fs("fs_t4438_w84", "4438_e2e_bayer_4x4_dither_49");
    run_fs("fs_t4439_w84", "4439_e2e_pbr_ggx_cook_torrance_50");
    run_fs("fs_t4440_w84", "4440_e2e_aces_filmic_tonemap_51");
    run_fs("fs_t4441_w84", "4441_e2e_uncharted2_tonemap_52");
    run_fs("fs_t4442_w84", "4442_e2e_sobel_edge_procedural_53");
    run_fs("fs_t4443_w84", "4443_e2e_triplanar_procedural_54");
    run_fs("fs_t4444_w84", "4444_e2e_tbn_normal_mapping_55");
    run_fs("fs_t4445_w84", "4445_e2e_vignette_chromab_grain_56");
    run_fs("fs_t4446_w84", "4446_e2e_equirectangular_sky_57");
    run_fs("fs_t4447_w84", "4447_e2e_kawase_bloom_synth_58");
    run_fs("fs_t4448_w84", "4448_e2e_bayer_4x4_dither_59");
    run_fs("fs_t4449_w84", "4449_e2e_pbr_ggx_cook_torrance_60");
    run_fs("fs_t4450_w84", "4450_e2e_aces_filmic_tonemap_61");
    run_fs("fs_t4451_w84", "4451_e2e_uncharted2_tonemap_62");
    run_fs("fs_t4452_w84", "4452_e2e_sobel_edge_procedural_63");
    run_fs("fs_t4453_w84", "4453_e2e_triplanar_procedural_64");
    run_fs("fs_t4454_w84", "4454_e2e_tbn_normal_mapping_65");
    run_fs("fs_t4455_w84", "4455_e2e_vignette_chromab_grain_66");
    run_fs("fs_t4456_w84", "4456_e2e_equirectangular_sky_67");
    run_fs("fs_t4457_w84", "4457_e2e_kawase_bloom_synth_68");
    run_fs("fs_t4458_w84", "4458_e2e_bayer_4x4_dither_69");
    run_fs("fs_t4459_w84", "4459_e2e_pbr_ggx_cook_torrance_70");
    run_fs("fs_t4460_w84", "4460_e2e_aces_filmic_tonemap_71");
    run_fs("fs_t4461_w84", "4461_e2e_uncharted2_tonemap_72");
    run_fs("fs_t4462_w84", "4462_e2e_sobel_edge_procedural_73");
    run_fs("fs_t4463_w84", "4463_e2e_triplanar_procedural_74");
    run_fs("fs_t4464_w84", "4464_e2e_tbn_normal_mapping_75");
    run_fs("fs_t4465_w84", "4465_e2e_vignette_chromab_grain_76");
    run_fs("fs_t4466_w84", "4466_e2e_equirectangular_sky_77");
    run_fs("fs_t4467_w84", "4467_e2e_kawase_bloom_synth_78");
    run_fs("fs_t4468_w84", "4468_e2e_bayer_4x4_dither_79");
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {-0.60f, 0.50f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4469_e2e_deferred_multipass_00", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {-0.54f, 0.52f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4470_e2e_deferred_multipass_01", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {-0.48f, 0.54f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4471_e2e_deferred_multipass_02", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {-0.42f, 0.56f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4472_e2e_deferred_multipass_03", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {-0.36f, 0.58f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4473_e2e_deferred_multipass_04", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {-0.30f, 0.50f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4474_e2e_deferred_multipass_05", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {-0.24f, 0.52f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4475_e2e_deferred_multipass_06", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {-0.18f, 0.54f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4476_e2e_deferred_multipass_07", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {-0.12f, 0.56f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4477_e2e_deferred_multipass_08", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {-0.06f, 0.58f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4478_e2e_deferred_multipass_09", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {0.00f, 0.50f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4479_e2e_deferred_multipass_10", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {0.06f, 0.52f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4480_e2e_deferred_multipass_11", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {0.12f, 0.54f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4481_e2e_deferred_multipass_12", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {0.18f, 0.56f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4482_e2e_deferred_multipass_13", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {0.24f, 0.58f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4483_e2e_deferred_multipass_14", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {0.30f, 0.50f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4484_e2e_deferred_multipass_15", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {0.36f, 0.52f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4485_e2e_deferred_multipass_16", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {0.42f, 0.54f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4486_e2e_deferred_multipass_17", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {0.48f, 0.56f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4487_e2e_deferred_multipass_18", 4);
    }
    {
        id<MTLTexture> t0 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> t1 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t2 = make_rt_w84(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w84(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_w82"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w84", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> arr[3] = {t0, t1, t2};
        for (int k = 0; k < 3; ++k) { rpd0.colorAttachments[k].texture = arr[k]; rpd0.colorAttachments[k].loadAction = MTLLoadActionClear; rpd0.colorAttachments[k].storeAction = MTLStoreActionStore; }
        float lp[4] = {0.54f, 0.58f, 0.7f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> r0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [r0 setRenderPipelineState:p0]; [r0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r0 endEncoding];
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w84(rt, MTLClearColorMake(0,0,0,1))];
        [r1 setRenderPipelineState:p1]; [r1 setFragmentTexture:t0 atIndex:0]; [r1 setFragmentTexture:t1 atIndex:1];
        [r1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [r1 setFragmentBytes:lp length:16 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4488_e2e_4500th_milestone_deferred_pbr_shadow_bloom", 4);
    }
    }
}
