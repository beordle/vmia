// Wave 66 (+100 tests; Waves 65..74 = +1,000 -> 3,500 TOTAL)

static id<MTLTexture> make_rt_w66(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w66(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w66(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w66] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w66] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave66_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w66(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w66(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w66(rt, MTLClearColorMake(0,0,0,1))];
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


    run_comp_u32("cs_t2589_w66", 16, 16, 16, "2589_comp_abs_minmax_clamp_char");
    run_comp_u32("cs_t2590_w66", 16, 16, 16, "2590_comp_abs_minmax_clamp_char2");
    run_comp_u32("cs_t2591_w66", 16, 16, 16, "2591_comp_abs_minmax_clamp_char3");
    run_comp_u32("cs_t2592_w66", 16, 16, 16, "2592_comp_abs_minmax_clamp_char4");
    run_comp_u32("cs_t2593_w66", 16, 16, 16, "2593_comp_abs_minmax_clamp_uchar");
    run_comp_u32("cs_t2594_w66", 16, 16, 16, "2594_comp_abs_minmax_clamp_uchar2");
    run_comp_u32("cs_t2595_w66", 16, 16, 16, "2595_comp_abs_minmax_clamp_uchar3");
    run_comp_u32("cs_t2596_w66", 16, 16, 16, "2596_comp_abs_minmax_clamp_uchar4");
    run_comp_u32("cs_t2597_w66", 16, 16, 16, "2597_comp_abs_minmax_clamp_short");
    run_comp_u32("cs_t2598_w66", 16, 16, 16, "2598_comp_abs_minmax_clamp_short2");
    run_comp_u32("cs_t2599_w66", 16, 16, 16, "2599_comp_abs_minmax_clamp_short3");
    run_comp_u32("cs_t2600_w66", 16, 16, 16, "2600_comp_abs_minmax_clamp_short4");
    run_comp_u32("cs_t2601_w66", 16, 16, 16, "2601_comp_abs_minmax_clamp_ushort");
    run_comp_u32("cs_t2602_w66", 16, 16, 16, "2602_comp_abs_minmax_clamp_ushort2");
    run_comp_u32("cs_t2603_w66", 16, 16, 16, "2603_comp_abs_minmax_clamp_ushort3");
    run_comp_u32("cs_t2604_w66", 16, 16, 16, "2604_comp_abs_minmax_clamp_ushort4");
    run_comp_u32("cs_t2605_w66", 16, 16, 16, "2605_comp_abs_minmax_clamp_int");
    run_comp_u32("cs_t2606_w66", 16, 16, 16, "2606_comp_abs_minmax_clamp_int2");
    run_comp_u32("cs_t2607_w66", 16, 16, 16, "2607_comp_abs_minmax_clamp_int3");
    run_comp_u32("cs_t2608_w66", 16, 16, 16, "2608_comp_abs_minmax_clamp_int4");
    run_comp_u32("cs_t2609_w66", 16, 16, 16, "2609_comp_abs_minmax_clamp_uint");
    run_comp_u32("cs_t2610_w66", 16, 16, 16, "2610_comp_abs_minmax_clamp_uint2");
    run_comp_u32("cs_t2611_w66", 16, 16, 16, "2611_comp_abs_minmax_clamp_uint3");
    run_comp_u32("cs_t2612_w66", 16, 16, 16, "2612_comp_abs_minmax_clamp_uint4");
    run_comp_u32("cs_t2613_w66", 16, 16, 16, "2613_comp_minmax_median3_char");
    run_comp_u32("cs_t2614_w66", 16, 16, 16, "2614_comp_minmax_median3_char2");
    run_comp_u32("cs_t2615_w66", 16, 16, 16, "2615_comp_minmax_median3_char3");
    run_comp_u32("cs_t2616_w66", 16, 16, 16, "2616_comp_minmax_median3_char4");
    run_comp_u32("cs_t2617_w66", 16, 16, 16, "2617_comp_minmax_median3_uchar");
    run_comp_u32("cs_t2618_w66", 16, 16, 16, "2618_comp_minmax_median3_uchar2");
    run_comp_u32("cs_t2619_w66", 16, 16, 16, "2619_comp_minmax_median3_uchar3");
    run_comp_u32("cs_t2620_w66", 16, 16, 16, "2620_comp_minmax_median3_uchar4");
    run_comp_u32("cs_t2621_w66", 16, 16, 16, "2621_comp_minmax_median3_short");
    run_comp_u32("cs_t2622_w66", 16, 16, 16, "2622_comp_minmax_median3_short2");
    run_comp_u32("cs_t2623_w66", 16, 16, 16, "2623_comp_minmax_median3_short3");
    run_comp_u32("cs_t2624_w66", 16, 16, 16, "2624_comp_minmax_median3_short4");
    run_comp_u32("cs_t2625_w66", 16, 16, 16, "2625_comp_minmax_median3_ushort");
    run_comp_u32("cs_t2626_w66", 16, 16, 16, "2626_comp_minmax_median3_ushort2");
    run_comp_u32("cs_t2627_w66", 16, 16, 16, "2627_comp_minmax_median3_ushort3");
    run_comp_u32("cs_t2628_w66", 16, 16, 16, "2628_comp_minmax_median3_ushort4");
    run_comp_u32("cs_t2629_w66", 16, 16, 16, "2629_comp_minmax_median3_int");
    run_comp_u32("cs_t2630_w66", 16, 16, 16, "2630_comp_minmax_median3_int2");
    run_comp_u32("cs_t2631_w66", 16, 16, 16, "2631_comp_minmax_median3_int3");
    run_comp_u32("cs_t2632_w66", 16, 16, 16, "2632_comp_minmax_median3_int4");
    run_comp_u32("cs_t2633_w66", 16, 16, 16, "2633_comp_minmax_median3_uint");
    run_comp_u32("cs_t2634_w66", 16, 16, 16, "2634_comp_minmax_median3_uint2");
    run_comp_u32("cs_t2635_w66", 16, 16, 16, "2635_comp_minmax_median3_uint3");
    run_comp_u32("cs_t2636_w66", 16, 16, 16, "2636_comp_minmax_median3_uint4");
    run_comp_u32("cs_t2637_w66", 16, 16, 16, "2637_comp_sat_hadd_absdiff_char");
    run_comp_u32("cs_t2638_w66", 16, 16, 16, "2638_comp_sat_hadd_absdiff_char2");
    run_comp_u32("cs_t2639_w66", 16, 16, 16, "2639_comp_sat_hadd_absdiff_char3");
    run_comp_u32("cs_t2640_w66", 16, 16, 16, "2640_comp_sat_hadd_absdiff_char4");
    run_comp_u32("cs_t2641_w66", 16, 16, 16, "2641_comp_sat_hadd_absdiff_uchar");
    run_comp_u32("cs_t2642_w66", 16, 16, 16, "2642_comp_sat_hadd_absdiff_uchar2");
    run_comp_u32("cs_t2643_w66", 16, 16, 16, "2643_comp_sat_hadd_absdiff_uchar3");
    run_comp_u32("cs_t2644_w66", 16, 16, 16, "2644_comp_sat_hadd_absdiff_uchar4");
    run_comp_u32("cs_t2645_w66", 16, 16, 16, "2645_comp_sat_hadd_absdiff_short");
    run_comp_u32("cs_t2646_w66", 16, 16, 16, "2646_comp_sat_hadd_absdiff_short2");
    run_comp_u32("cs_t2647_w66", 16, 16, 16, "2647_comp_sat_hadd_absdiff_short3");
    run_comp_u32("cs_t2648_w66", 16, 16, 16, "2648_comp_sat_hadd_absdiff_short4");
    run_comp_u32("cs_t2649_w66", 16, 16, 16, "2649_comp_sat_hadd_absdiff_ushort");
    run_comp_u32("cs_t2650_w66", 16, 16, 16, "2650_comp_sat_hadd_absdiff_ushort2");
    run_comp_u32("cs_t2651_w66", 16, 16, 16, "2651_comp_sat_hadd_absdiff_ushort3");
    run_comp_u32("cs_t2652_w66", 16, 16, 16, "2652_comp_sat_hadd_absdiff_ushort4");
    run_comp_u32("cs_t2653_w66", 16, 16, 16, "2653_comp_sat_hadd_absdiff_int");
    run_comp_u32("cs_t2654_w66", 16, 16, 16, "2654_comp_sat_hadd_absdiff_int2");
    run_comp_u32("cs_t2655_w66", 16, 16, 16, "2655_comp_sat_hadd_absdiff_int3");
    run_comp_u32("cs_t2656_w66", 16, 16, 16, "2656_comp_sat_hadd_absdiff_int4");
    run_comp_u32("cs_t2657_w66", 16, 16, 16, "2657_comp_sat_hadd_absdiff_uint");
    run_comp_u32("cs_t2658_w66", 16, 16, 16, "2658_comp_sat_hadd_absdiff_uint2");
    run_comp_u32("cs_t2659_w66", 16, 16, 16, "2659_comp_sat_hadd_absdiff_uint3");
    run_comp_u32("cs_t2660_w66", 16, 16, 16, "2660_comp_sat_hadd_absdiff_uint4");
    run_comp_u32("cs_t2661_w66", 16, 16, 16, "2661_comp_mulhi_madhi_short");
    run_comp_u32("cs_t2662_w66", 16, 16, 16, "2662_comp_mulhi_madhi_short2");
    run_comp_u32("cs_t2663_w66", 16, 16, 16, "2663_comp_mulhi_madhi_short3");
    run_comp_u32("cs_t2664_w66", 16, 16, 16, "2664_comp_mulhi_madhi_short4");
    run_comp_u32("cs_t2665_w66", 16, 16, 16, "2665_comp_mulhi_madhi_ushort");
    run_comp_u32("cs_t2666_w66", 16, 16, 16, "2666_comp_mulhi_madhi_ushort2");
    run_comp_u32("cs_t2667_w66", 16, 16, 16, "2667_comp_mulhi_madhi_ushort3");
    run_comp_u32("cs_t2668_w66", 16, 16, 16, "2668_comp_mulhi_madhi_ushort4");
    run_comp_u32("cs_t2669_w66", 16, 16, 16, "2669_comp_mulhi_madhi_int");
    run_comp_u32("cs_t2670_w66", 16, 16, 16, "2670_comp_mulhi_madhi_int2");
    run_comp_u32("cs_t2671_w66", 16, 16, 16, "2671_comp_mulhi_madhi_int3");
    run_comp_u32("cs_t2672_w66", 16, 16, 16, "2672_comp_mulhi_madhi_int4");
    run_comp_u32("cs_t2673_w66", 16, 16, 16, "2673_comp_mulhi_madhi_uint");
    run_comp_u32("cs_t2674_w66", 16, 16, 16, "2674_comp_mulhi_madhi_uint2");
    run_comp_u32("cs_t2675_w66", 16, 16, 16, "2675_comp_mulhi_madhi_uint3");
    run_comp_u32("cs_t2676_w66", 16, 16, 16, "2676_comp_mulhi_madhi_uint4");
    run_comp_u32("cs_t2677_w66", 16, 16, 16, "2677_comp_mul24_mad24_w1");
    run_comp_u32("cs_t2678_w66", 16, 16, 16, "2678_comp_mul24_mad24_w2");
    run_comp_u32("cs_t2679_w66", 16, 16, 16, "2679_comp_mul24_mad24_w3");
    run_comp_u32("cs_t2680_w66", 16, 16, 16, "2680_comp_mul24_mad24_w4");
    run_comp_u32("cs_t2681_w66", 16, 16, 32, "2681_comp_i64_addsat_subsat_overflow");
    run_comp_u32("cs_t2682_w66", 16, 16, 32, "2682_comp_u64_addsat_subsat_overflow");
    run_comp_u32("cs_t2683_w66", 16, 16, 32, "2683_comp_i64_hadd_rhadd_sign");
    run_comp_u32("cs_t2684_w66", 16, 16, 32, "2684_comp_u64_hadd_rhadd_large");
    run_comp_u32("cs_t2685_w66", 16, 16, 32, "2685_comp_i64_u64_absdiff_both");
    run_comp_u32("cs_t2686_w66", 16, 16, 32, "2686_comp_i64_mulhi_madhi_sign");
    run_comp_u32("cs_t2687_w66", 16, 16, 32, "2687_comp_u64_mulhi_madhi_large");
    run_comp_u32("cs_t2688_w66", 16, 16, 32, "2688_comp_u64_min3_max3_median3");
}
