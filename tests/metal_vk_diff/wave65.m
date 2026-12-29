// Wave 65 (+100 tests; Waves 65..74 = +1,000 -> 3,500 TOTAL)

static id<MTLTexture> make_rt_w65(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w65(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w65(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w65] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w65] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave65_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w65(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w65(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w65(rt, MTLClearColorMake(0,0,0,1))];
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


    run_comp_u32("cs_t2489_w65", 16, 16, 16, "2489_comp_alu_char_full");
    run_comp_u32("cs_t2490_w65", 16, 16, 16, "2490_comp_alu_char2_full");
    run_comp_u32("cs_t2491_w65", 16, 16, 16, "2491_comp_alu_char3_full");
    run_comp_u32("cs_t2492_w65", 16, 16, 16, "2492_comp_alu_char4_full");
    run_comp_u32("cs_t2493_w65", 16, 16, 16, "2493_comp_alu_uchar_full");
    run_comp_u32("cs_t2494_w65", 16, 16, 16, "2494_comp_alu_uchar2_full");
    run_comp_u32("cs_t2495_w65", 16, 16, 16, "2495_comp_alu_uchar3_full");
    run_comp_u32("cs_t2496_w65", 16, 16, 16, "2496_comp_alu_uchar4_full");
    run_comp_u32("cs_t2497_w65", 16, 16, 16, "2497_comp_alu_short_full");
    run_comp_u32("cs_t2498_w65", 16, 16, 16, "2498_comp_alu_short2_full");
    run_comp_u32("cs_t2499_w65", 16, 16, 16, "2499_comp_alu_short3_full");
    run_comp_u32("cs_t2500_w65", 16, 16, 16, "2500_comp_alu_short4_full");
    run_comp_u32("cs_t2501_w65", 16, 16, 16, "2501_comp_alu_ushort_full");
    run_comp_u32("cs_t2502_w65", 16, 16, 16, "2502_comp_alu_ushort2_full");
    run_comp_u32("cs_t2503_w65", 16, 16, 16, "2503_comp_alu_ushort3_full");
    run_comp_u32("cs_t2504_w65", 16, 16, 16, "2504_comp_alu_ushort4_full");
    run_comp_u32("cs_t2505_w65", 16, 16, 16, "2505_comp_alu_int_full");
    run_comp_u32("cs_t2506_w65", 16, 16, 16, "2506_comp_alu_int2_full");
    run_comp_u32("cs_t2507_w65", 16, 16, 16, "2507_comp_alu_int3_full");
    run_comp_u32("cs_t2508_w65", 16, 16, 16, "2508_comp_alu_int4_full");
    run_comp_u32("cs_t2509_w65", 16, 16, 16, "2509_comp_alu_uint_full");
    run_comp_u32("cs_t2510_w65", 16, 16, 16, "2510_comp_alu_uint2_full");
    run_comp_u32("cs_t2511_w65", 16, 16, 16, "2511_comp_alu_uint3_full");
    run_comp_u32("cs_t2512_w65", 16, 16, 16, "2512_comp_alu_uint4_full");
    run_comp_u32("cs_t2513_w65", 16, 16, 16, "2513_comp_bitops_s_char");
    run_comp_u32("cs_t2514_w65", 16, 16, 16, "2514_comp_bitops_s_char2");
    run_comp_u32("cs_t2515_w65", 16, 16, 16, "2515_comp_bitops_s_char3");
    run_comp_u32("cs_t2516_w65", 16, 16, 16, "2516_comp_bitops_s_char4");
    run_comp_u32("cs_t2517_w65", 16, 16, 16, "2517_comp_bitops_u_uchar");
    run_comp_u32("cs_t2518_w65", 16, 16, 16, "2518_comp_bitops_u_uchar2");
    run_comp_u32("cs_t2519_w65", 16, 16, 16, "2519_comp_bitops_u_uchar3");
    run_comp_u32("cs_t2520_w65", 16, 16, 16, "2520_comp_bitops_u_uchar4");
    run_comp_u32("cs_t2521_w65", 16, 16, 16, "2521_comp_bitops_s_short");
    run_comp_u32("cs_t2522_w65", 16, 16, 16, "2522_comp_bitops_s_short2");
    run_comp_u32("cs_t2523_w65", 16, 16, 16, "2523_comp_bitops_s_short3");
    run_comp_u32("cs_t2524_w65", 16, 16, 16, "2524_comp_bitops_s_short4");
    run_comp_u32("cs_t2525_w65", 16, 16, 16, "2525_comp_bitops_u_ushort");
    run_comp_u32("cs_t2526_w65", 16, 16, 16, "2526_comp_bitops_u_ushort2");
    run_comp_u32("cs_t2527_w65", 16, 16, 16, "2527_comp_bitops_u_ushort3");
    run_comp_u32("cs_t2528_w65", 16, 16, 16, "2528_comp_bitops_u_ushort4");
    run_comp_u32("cs_t2529_w65", 16, 16, 16, "2529_comp_bitops_s_int");
    run_comp_u32("cs_t2530_w65", 16, 16, 16, "2530_comp_bitops_s_int2");
    run_comp_u32("cs_t2531_w65", 16, 16, 16, "2531_comp_bitops_s_int3");
    run_comp_u32("cs_t2532_w65", 16, 16, 16, "2532_comp_bitops_s_int4");
    run_comp_u32("cs_t2533_w65", 16, 16, 16, "2533_comp_bitops_u_uint");
    run_comp_u32("cs_t2534_w65", 16, 16, 16, "2534_comp_bitops_u_uint2");
    run_comp_u32("cs_t2535_w65", 16, 16, 16, "2535_comp_bitops_u_uint3");
    run_comp_u32("cs_t2536_w65", 16, 16, 16, "2536_comp_bitops_u_uint4");
    run_comp_u32("cs_t2537_w65", 16, 16, 16, "2537_comp_bitfield_char");
    run_comp_u32("cs_t2538_w65", 16, 16, 16, "2538_comp_bitfield_char2");
    run_comp_u32("cs_t2539_w65", 16, 16, 16, "2539_comp_bitfield_char3");
    run_comp_u32("cs_t2540_w65", 16, 16, 16, "2540_comp_bitfield_char4");
    run_comp_u32("cs_t2541_w65", 16, 16, 16, "2541_comp_bitfield_uchar");
    run_comp_u32("cs_t2542_w65", 16, 16, 16, "2542_comp_bitfield_uchar2");
    run_comp_u32("cs_t2543_w65", 16, 16, 16, "2543_comp_bitfield_uchar3");
    run_comp_u32("cs_t2544_w65", 16, 16, 16, "2544_comp_bitfield_uchar4");
    run_comp_u32("cs_t2545_w65", 16, 16, 16, "2545_comp_bitfield_short");
    run_comp_u32("cs_t2546_w65", 16, 16, 16, "2546_comp_bitfield_short2");
    run_comp_u32("cs_t2547_w65", 16, 16, 16, "2547_comp_bitfield_short3");
    run_comp_u32("cs_t2548_w65", 16, 16, 16, "2548_comp_bitfield_short4");
    run_comp_u32("cs_t2549_w65", 16, 16, 16, "2549_comp_bitfield_ushort");
    run_comp_u32("cs_t2550_w65", 16, 16, 16, "2550_comp_bitfield_ushort2");
    run_comp_u32("cs_t2551_w65", 16, 16, 16, "2551_comp_bitfield_ushort3");
    run_comp_u32("cs_t2552_w65", 16, 16, 16, "2552_comp_bitfield_ushort4");
    run_comp_u32("cs_t2553_w65", 16, 16, 16, "2553_comp_bitfield_int");
    run_comp_u32("cs_t2554_w65", 16, 16, 16, "2554_comp_bitfield_int2");
    run_comp_u32("cs_t2555_w65", 16, 16, 16, "2555_comp_bitfield_int3");
    run_comp_u32("cs_t2556_w65", 16, 16, 16, "2556_comp_bitfield_int4");
    run_comp_u32("cs_t2557_w65", 16, 16, 16, "2557_comp_bitfield_uint");
    run_comp_u32("cs_t2558_w65", 16, 16, 16, "2558_comp_bitfield_uint2");
    run_comp_u32("cs_t2559_w65", 16, 16, 16, "2559_comp_bitfield_uint3");
    run_comp_u32("cs_t2560_w65", 16, 16, 16, "2560_comp_bitfield_uint4");
    run_comp_u32("cs_t2561_w65", 16, 16, 32, "2561_comp_i64_add_sub_mul_neg");
    run_comp_u32("cs_t2562_w65", 16, 16, 32, "2562_comp_u64_add_sub_mul_carry");
    run_comp_u32("cs_t2563_w65", 16, 16, 32, "2563_comp_i64_sdiv_srem_all_signs");
    run_comp_u32("cs_t2564_w65", 16, 16, 32, "2564_comp_u64_udiv_urem_large");
    run_comp_u32("cs_t2565_w65", 16, 16, 32, "2565_comp_i64_shl_shr_dynamic_0_63");
    run_comp_u32("cs_t2566_w65", 16, 16, 32, "2566_comp_u64_shl_shr_dynamic_0_63");
    run_comp_u32("cs_t2567_w65", 16, 16, 32, "2567_comp_i64_cmp_all_6_predicates");
    run_comp_u32("cs_t2568_w65", 16, 16, 32, "2568_comp_u64_cmp_all_6_predicates");
    run_comp_u32("cs_t2569_w65", 16, 16, 32, "2569_comp_u64_clz_ctz_popcnt_edge");
    run_comp_u32("cs_t2570_w65", 16, 16, 32, "2570_comp_u64_reverse_bits_rotate");
    run_comp_u32("cs_t2571_w65", 16, 16, 32, "2571_comp_i64_extract_insert_hi_lo");
    run_comp_u32("cs_t2572_w65", 16, 16, 32, "2572_comp_u64_bitwise_not_and_or_xor");
    run_comp_u32("cs_t2573_w65", 16, 16, 16, "2573_comp_select_const_dyn_int2");
    run_comp_u32("cs_t2574_w65", 16, 16, 16, "2574_comp_select_const_dyn_uint2");
    run_comp_u32("cs_t2575_w65", 16, 16, 16, "2575_comp_select_const_dyn_int3");
    run_comp_u32("cs_t2576_w65", 16, 16, 16, "2576_comp_select_const_dyn_uint3");
    run_comp_u32("cs_t2577_w65", 16, 16, 16, "2577_comp_select_const_dyn_int4");
    run_comp_u32("cs_t2578_w65", 16, 16, 16, "2578_comp_select_const_dyn_uint4");
    run_comp_u32("cs_t2579_w65", 16, 16, 16, "2579_comp_select_const_dyn_short4");
    run_comp_u32("cs_t2580_w65", 16, 16, 16, "2580_comp_select_const_dyn_ushort4");
    run_comp_u32("cs_t2581_w65", 16, 16, 16, "2581_comp_select_const_dyn_char4");
    run_comp_u32("cs_t2582_w65", 16, 16, 16, "2582_comp_select_const_dyn_uchar4");
    run_comp_u32("cs_t2583_w65", 16, 16, 16, "2583_comp_select_const_dyn_float2");
    run_comp_u32("cs_t2584_w65", 16, 16, 16, "2584_comp_select_const_dyn_float3");
    run_comp_u32("cs_t2585_w65", 16, 16, 16, "2585_comp_select_const_dyn_float4");
    run_comp_u32("cs_t2586_w65", 16, 16, 16, "2586_comp_select_const_dyn_half2");
    run_comp_u32("cs_t2587_w65", 16, 16, 16, "2587_comp_select_const_dyn_half3");
    run_comp_u32("cs_t2588_w65", 16, 16, 16, "2588_comp_select_const_dyn_half4");
}
