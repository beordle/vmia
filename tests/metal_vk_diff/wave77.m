// Wave 77 (+100 tests; Compute Atomics, SIMD-Group, Threadgroup Reductions & Indirect Dispatch)

static id<MTLTexture> make_rt_w77(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w77(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w77(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w77] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w77] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave77_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w77(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w77(rt, MTLClearColorMake(0,0,0,1))];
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
    run_comp_u32("cs_t3689_w77", 64, 64, 64, "3689_comp_atomic_dev_add_00");
    run_comp_u32("cs_t3690_w77", 64, 64, 64, "3690_comp_atomic_dev_sub_01");
    run_comp_u32("cs_t3691_w77", 64, 64, 64, "3691_comp_atomic_dev_min_02");
    run_comp_u32("cs_t3692_w77", 64, 64, 64, "3692_comp_atomic_dev_max_03");
    run_comp_u32("cs_t3693_w77", 64, 64, 64, "3693_comp_atomic_dev_or_04");
    run_comp_u32("cs_t3694_w77", 64, 64, 64, "3694_comp_atomic_dev_and_05");
    run_comp_u32("cs_t3695_w77", 64, 64, 64, "3695_comp_atomic_dev_xor_06");
    run_comp_u32("cs_t3696_w77", 64, 64, 64, "3696_comp_atomic_tg_hist_07");
    run_comp_u32("cs_t3697_w77", 64, 64, 64, "3697_comp_atomic_tg_minmax_08");
    run_comp_u32("cs_t3698_w77", 64, 64, 64, "3698_comp_atomic_tg_cas_max_09");
    run_comp_u32("cs_t3699_w77", 64, 64, 64, "3699_comp_simd_shuffle_xor_12_10");
    run_comp_u32("cs_t3700_w77", 64, 64, 64, "3700_comp_simd_min_p4_11");
    run_comp_u32("cs_t3701_w77", 64, 64, 64, "3701_comp_simd_max_p4_12");
    run_comp_u32("cs_t3702_w77", 64, 64, 64, "3702_comp_simd_and_p4_13");
    run_comp_u32("cs_t3703_w77", 64, 64, 64, "3703_comp_simd_or_p4_14");
    run_comp_u32("cs_t3704_w77", 64, 64, 64, "3704_comp_simd_any_all_p4_15");
    run_comp_u32("cs_t3705_w77", 64, 64, 64, "3705_comp_tg_tree_sum_64_16");
    run_comp_u32("cs_t3706_w77", 64, 64, 64, "3706_comp_tg_tree_min_64_17");
    run_comp_u32("cs_t3707_w77", 64, 64, 64, "3707_comp_tg_tree_max_64_18");
    run_comp_u32("cs_t3708_w77", 64, 64, 64, "3708_comp_tg_blelloch_scan_19");
    run_comp_u32("cs_t3709_w77", 64, 64, 64, "3709_comp_atomic_dev_add_20");
    run_comp_u32("cs_t3710_w77", 64, 64, 64, "3710_comp_atomic_dev_sub_21");
    run_comp_u32("cs_t3711_w77", 64, 64, 64, "3711_comp_atomic_dev_min_22");
    run_comp_u32("cs_t3712_w77", 64, 64, 64, "3712_comp_atomic_dev_max_23");
    run_comp_u32("cs_t3713_w77", 64, 64, 64, "3713_comp_atomic_dev_or_24");
    run_comp_u32("cs_t3714_w77", 64, 64, 64, "3714_comp_atomic_dev_and_25");
    run_comp_u32("cs_t3715_w77", 64, 64, 64, "3715_comp_atomic_dev_xor_26");
    run_comp_u32("cs_t3716_w77", 64, 64, 64, "3716_comp_atomic_tg_hist_27");
    run_comp_u32("cs_t3717_w77", 64, 64, 64, "3717_comp_atomic_tg_minmax_28");
    run_comp_u32("cs_t3718_w77", 64, 64, 64, "3718_comp_atomic_tg_cas_max_29");
    run_comp_u32("cs_t3719_w77", 64, 64, 64, "3719_comp_simd_shuffle_xor_12_30");
    run_comp_u32("cs_t3720_w77", 64, 64, 64, "3720_comp_simd_min_p4_31");
    run_comp_u32("cs_t3721_w77", 64, 64, 64, "3721_comp_simd_max_p4_32");
    run_comp_u32("cs_t3722_w77", 64, 64, 64, "3722_comp_simd_and_p4_33");
    run_comp_u32("cs_t3723_w77", 64, 64, 64, "3723_comp_simd_or_p4_34");
    run_comp_u32("cs_t3724_w77", 64, 64, 64, "3724_comp_simd_any_all_p4_35");
    run_comp_u32("cs_t3725_w77", 64, 64, 64, "3725_comp_tg_tree_sum_64_36");
    run_comp_u32("cs_t3726_w77", 64, 64, 64, "3726_comp_tg_tree_min_64_37");
    run_comp_u32("cs_t3727_w77", 64, 64, 64, "3727_comp_tg_tree_max_64_38");
    run_comp_u32("cs_t3728_w77", 64, 64, 64, "3728_comp_tg_blelloch_scan_39");
    run_comp_u32("cs_t3729_w77", 64, 64, 64, "3729_comp_atomic_dev_add_40");
    run_comp_u32("cs_t3730_w77", 64, 64, 64, "3730_comp_atomic_dev_sub_41");
    run_comp_u32("cs_t3731_w77", 64, 64, 64, "3731_comp_atomic_dev_min_42");
    run_comp_u32("cs_t3732_w77", 64, 64, 64, "3732_comp_atomic_dev_max_43");
    run_comp_u32("cs_t3733_w77", 64, 64, 64, "3733_comp_atomic_dev_or_44");
    run_comp_u32("cs_t3734_w77", 64, 64, 64, "3734_comp_atomic_dev_and_45");
    run_comp_u32("cs_t3735_w77", 64, 64, 64, "3735_comp_atomic_dev_xor_46");
    run_comp_u32("cs_t3736_w77", 64, 64, 64, "3736_comp_atomic_tg_hist_47");
    run_comp_u32("cs_t3737_w77", 64, 64, 64, "3737_comp_atomic_tg_minmax_48");
    run_comp_u32("cs_t3738_w77", 64, 64, 64, "3738_comp_atomic_tg_cas_max_49");
    run_comp_u32("cs_t3739_w77", 64, 64, 64, "3739_comp_simd_shuffle_xor_12_50");
    run_comp_u32("cs_t3740_w77", 64, 64, 64, "3740_comp_simd_min_p4_51");
    run_comp_u32("cs_t3741_w77", 64, 64, 64, "3741_comp_simd_max_p4_52");
    run_comp_u32("cs_t3742_w77", 64, 64, 64, "3742_comp_simd_and_p4_53");
    run_comp_u32("cs_t3743_w77", 64, 64, 64, "3743_comp_simd_or_p4_54");
    run_comp_u32("cs_t3744_w77", 64, 64, 64, "3744_comp_simd_any_all_p4_55");
    run_comp_u32("cs_t3745_w77", 64, 64, 64, "3745_comp_tg_tree_sum_64_56");
    run_comp_u32("cs_t3746_w77", 64, 64, 64, "3746_comp_tg_tree_min_64_57");
    run_comp_u32("cs_t3747_w77", 64, 64, 64, "3747_comp_tg_tree_max_64_58");
    run_comp_u32("cs_t3748_w77", 64, 64, 64, "3748_comp_tg_blelloch_scan_59");
    run_comp_u32("cs_t3749_w77", 64, 64, 64, "3749_comp_atomic_dev_add_60");
    run_comp_u32("cs_t3750_w77", 64, 64, 64, "3750_comp_atomic_dev_sub_61");
    run_comp_u32("cs_t3751_w77", 64, 64, 64, "3751_comp_atomic_dev_min_62");
    run_comp_u32("cs_t3752_w77", 64, 64, 64, "3752_comp_atomic_dev_max_63");
    run_comp_u32("cs_t3753_w77", 64, 64, 64, "3753_comp_atomic_dev_or_64");
    run_comp_u32("cs_t3754_w77", 64, 64, 64, "3754_comp_atomic_dev_and_65");
    run_comp_u32("cs_t3755_w77", 64, 64, 64, "3755_comp_atomic_dev_xor_66");
    run_comp_u32("cs_t3756_w77", 64, 64, 64, "3756_comp_atomic_tg_hist_67");
    run_comp_u32("cs_t3757_w77", 64, 64, 64, "3757_comp_atomic_tg_minmax_68");
    run_comp_u32("cs_t3758_w77", 64, 64, 64, "3758_comp_atomic_tg_cas_max_69");
    run_comp_u32("cs_t3759_w77", 64, 64, 64, "3759_comp_simd_shuffle_xor_12_70");
    run_comp_u32("cs_t3760_w77", 64, 64, 64, "3760_comp_simd_min_p4_71");
    run_comp_u32("cs_t3761_w77", 64, 64, 64, "3761_comp_simd_max_p4_72");
    run_comp_u32("cs_t3762_w77", 64, 64, 64, "3762_comp_simd_and_p4_73");
    run_comp_u32("cs_t3763_w77", 64, 64, 64, "3763_comp_simd_or_p4_74");
    run_comp_u32("cs_t3764_w77", 64, 64, 64, "3764_comp_simd_any_all_p4_75");
    run_comp_u32("cs_t3765_w77", 64, 64, 64, "3765_comp_tg_tree_sum_64_76");
    run_comp_u32("cs_t3766_w77", 64, 64, 64, "3766_comp_tg_tree_min_64_77");
    run_comp_u32("cs_t3767_w77", 64, 64, 64, "3767_comp_tg_tree_max_64_78");
    run_comp_u32("cs_t3768_w77", 64, 64, 64, "3768_comp_tg_blelloch_scan_79");
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3769_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3769_comp_ind_atomic_dev_add_80", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3770_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3770_comp_ind_atomic_dev_sub_81", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3771_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3771_comp_ind_atomic_dev_min_82", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3772_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3772_comp_ind_atomic_dev_max_83", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3773_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3773_comp_ind_atomic_dev_or_84", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3774_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3774_comp_ind_atomic_dev_and_85", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3775_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3775_comp_ind_atomic_dev_xor_86", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3776_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3776_comp_ind_atomic_tg_hist_87", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3777_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3777_comp_ind_atomic_tg_minmax_88", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3778_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3778_comp_ind_atomic_tg_cas_max_89", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3779_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3779_comp_ind_simd_shuffle_xor_12_90", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3780_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3780_comp_ind_simd_min_p4_91", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3781_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3781_comp_ind_simd_max_p4_92", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3782_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3782_comp_ind_simd_and_p4_93", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3783_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3783_comp_ind_simd_or_p4_94", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3784_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3784_comp_ind_simd_any_all_p4_95", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3785_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3785_comp_ind_tg_tree_sum_64_96", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3786_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3786_comp_ind_tg_tree_min_64_97", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3787_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3787_comp_ind_tg_tree_max_64_98", ob, 64);
    }
    {
        id<MTLComputePipelineState> cps = make_cps_w77(dev, lib, @"cs_t3788_w77");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        uint32_t ind_args[3] = {1u, 1u, 1u};
        id<MTLBuffer> ib = [dev newBufferWithBytes:ind_args length:12 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ib indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3788_comp_ind_tg_blelloch_scan_99", ob, 64);
    }
    }
}
