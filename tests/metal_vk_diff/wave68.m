// Wave 68 (+100 tests; Waves 65..74 = +1,000 -> 3,500 TOTAL)

static id<MTLTexture> make_rt_w68(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w68(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w68(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w68] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w68] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave68_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w68(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w68(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w68(rt, MTLClearColorMake(0,0,0,1))];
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


    run_comp_u32("cs_t2789_w68", 16, 16, 16, "2789_comp_mat_float_2x2_full");
    run_comp_u32("cs_t2790_w68", 16, 16, 16, "2790_comp_mat_float_2x3_full");
    run_comp_u32("cs_t2791_w68", 16, 16, 16, "2791_comp_mat_float_2x4_full");
    run_comp_u32("cs_t2792_w68", 16, 16, 16, "2792_comp_mat_float_3x2_full");
    run_comp_u32("cs_t2793_w68", 16, 16, 16, "2793_comp_mat_float_3x3_full");
    run_comp_u32("cs_t2794_w68", 16, 16, 16, "2794_comp_mat_float_3x4_full");
    run_comp_u32("cs_t2795_w68", 16, 16, 16, "2795_comp_mat_float_4x2_full");
    run_comp_u32("cs_t2796_w68", 16, 16, 16, "2796_comp_mat_float_4x3_full");
    run_comp_u32("cs_t2797_w68", 16, 16, 16, "2797_comp_mat_float_4x4_full");
    run_comp_u32("cs_t2798_w68", 16, 16, 16, "2798_comp_mat_half_2x2_full");
    run_comp_u32("cs_t2799_w68", 16, 16, 16, "2799_comp_mat_half_2x3_full");
    run_comp_u32("cs_t2800_w68", 16, 16, 16, "2800_comp_mat_half_2x4_full");
    run_comp_u32("cs_t2801_w68", 16, 16, 16, "2801_comp_mat_half_3x2_full");
    run_comp_u32("cs_t2802_w68", 16, 16, 16, "2802_comp_mat_half_3x3_full");
    run_comp_u32("cs_t2803_w68", 16, 16, 16, "2803_comp_mat_half_3x4_full");
    run_comp_u32("cs_t2804_w68", 16, 16, 16, "2804_comp_mat_half_4x2_full");
    run_comp_u32("cs_t2805_w68", 16, 16, 16, "2805_comp_mat_half_4x3_full");
    run_comp_u32("cs_t2806_w68", 16, 16, 16, "2806_comp_mat_half_4x4_full");
    run_comp_u32("cs_t2807_w68", 16, 16, 16, "2807_comp_matchain_2x3_mul_2x2");
    run_comp_u32("cs_t2808_w68", 16, 16, 16, "2808_comp_matchain_2x3_mul_4x2");
    run_comp_u32("cs_t2809_w68", 16, 16, 16, "2809_comp_matchain_2x4_mul_2x2");
    run_comp_u32("cs_t2810_w68", 16, 16, 16, "2810_comp_matchain_2x4_mul_3x2");
    run_comp_u32("cs_t2811_w68", 16, 16, 16, "2811_comp_matchain_3x2_mul_3x3");
    run_comp_u32("cs_t2812_w68", 16, 16, 16, "2812_comp_matchain_3x2_mul_4x3");
    run_comp_u32("cs_t2813_w68", 16, 16, 16, "2813_comp_matchain_3x4_mul_2x3");
    run_comp_u32("cs_t2814_w68", 16, 16, 16, "2814_comp_matchain_3x4_mul_3x3");
    run_comp_u32("cs_t2815_w68", 16, 16, 16, "2815_comp_matchain_4x2_mul_3x4");
    run_comp_u32("cs_t2816_w68", 16, 16, 16, "2816_comp_matchain_4x2_mul_4x4");
    run_comp_u32("cs_t2817_w68", 16, 16, 16, "2817_comp_matchain_4x3_mul_2x4");
    run_comp_u32("cs_t2818_w68", 16, 16, 16, "2818_comp_matchain_4x3_mul_4x4");
    run_comp_u32("cs_t2819_w68", 16, 16, 16, "2819_comp_cast_float4_to_half4");
    run_comp_u32("cs_t2820_w68", 16, 16, 16, "2820_comp_cast_half4_to_float4");
    run_comp_u32("cs_t2821_w68", 16, 16, 16, "2821_comp_cast_float4_to_int4");
    run_comp_u32("cs_t2822_w68", 16, 16, 16, "2822_comp_cast_float4_to_uint4");
    run_comp_u32("cs_t2823_w68", 16, 16, 16, "2823_comp_cast_int4_to_float4");
    run_comp_u32("cs_t2824_w68", 16, 16, 16, "2824_comp_cast_uint4_to_float4");
    run_comp_u32("cs_t2825_w68", 16, 16, 16, "2825_comp_cast_half4_to_int4");
    run_comp_u32("cs_t2826_w68", 16, 16, 16, "2826_comp_cast_half4_to_uint4");
    run_comp_u32("cs_t2827_w68", 16, 16, 16, "2827_comp_cast_int4_to_half4");
    run_comp_u32("cs_t2828_w68", 16, 16, 16, "2828_comp_cast_uint4_to_half4");
    run_comp_u32("cs_t2829_w68", 16, 16, 16, "2829_comp_cast_int4_to_short4");
    run_comp_u32("cs_t2830_w68", 16, 16, 16, "2830_comp_cast_short4_to_int4");
    run_comp_u32("cs_t2831_w68", 16, 16, 16, "2831_comp_cast_uint4_to_ushort4");
    run_comp_u32("cs_t2832_w68", 16, 16, 16, "2832_comp_cast_ushort4_to_uint4");
    run_comp_u32("cs_t2833_w68", 16, 16, 16, "2833_comp_cast_int4_to_char4");
    run_comp_u32("cs_t2834_w68", 16, 16, 16, "2834_comp_cast_char4_to_int4");
    run_comp_u32("cs_t2835_w68", 16, 16, 16, "2835_comp_cast_uint4_to_uchar4");
    run_comp_u32("cs_t2836_w68", 16, 16, 16, "2836_comp_cast_uchar4_to_uint4");
    run_comp_u32("cs_t2837_w68", 16, 16, 16, "2837_comp_cast_short4_to_char4");
    run_comp_u32("cs_t2838_w68", 16, 16, 16, "2838_comp_cast_char4_to_short4");
    run_comp_u32("cs_t2839_w68", 16, 16, 16, "2839_comp_cast_ushort4_to_uchar4");
    run_comp_u32("cs_t2840_w68", 16, 16, 16, "2840_comp_cast_uchar4_to_ushort4");
    run_comp_u32("cs_t2841_w68", 16, 16, 16, "2841_comp_cast_short4_to_float4");
    run_comp_u32("cs_t2842_w68", 16, 16, 16, "2842_comp_cast_uchar4_to_half4");
    run_comp_u32("cs_t2843_w68", 16, 16, 16, "2843_comp_astype_float_uint");
    run_comp_u32("cs_t2844_w68", 16, 16, 16, "2844_comp_astype_float_int");
    run_comp_u32("cs_t2845_w68", 16, 16, 16, "2845_comp_astype_uint_half2");
    run_comp_u32("cs_t2846_w68", 16, 16, 16, "2846_comp_astype_uint_short2");
    run_comp_u32("cs_t2847_w68", 16, 16, 16, "2847_comp_astype_uint_uchar4");
    run_comp_u32("cs_t2848_w68", 16, 16, 16, "2848_comp_astype_uint_char4");
    run_comp_u32("cs_t2849_w68", 16, 16, 16, "2849_comp_astype_float2_uint2");
    run_comp_u32("cs_t2850_w68", 16, 16, 16, "2850_comp_astype_float2_int2");
    run_comp_u32("cs_t2851_w68", 16, 16, 16, "2851_comp_astype_float2_half4");
    run_comp_u32("cs_t2852_w68", 16, 16, 16, "2852_comp_astype_float2_short4");
    run_comp_u32("cs_t2853_w68", 16, 16, 16, "2853_comp_astype_uint2_u64");
    run_comp_u32("cs_t2854_w68", 16, 16, 16, "2854_comp_astype_u64_i64_f2");
    run_comp_u32("cs_t2855_w68", 16, 16, 16, "2855_comp_astype_float4_uint4");
    run_comp_u32("cs_t2856_w68", 16, 16, 16, "2856_comp_astype_float4_int4");
    run_comp_u32("cs_t2857_w68", 16, 16, 16, "2857_comp_astype_half_ushort");
    run_comp_u32("cs_t2858_w68", 16, 16, 16, "2858_comp_astype_half4_uint2");
    run_comp_u32("cs_t2859_w68", 16, 16, 16, "2859_comp_pack_f_snorm4x8");
    run_comp_u32("cs_t2860_w68", 16, 16, 16, "2860_comp_pack_f_unorm4x8");
    run_comp_u32("cs_t2861_w68", 16, 16, 16, "2861_comp_pack_f_snorm2x16");
    run_comp_u32("cs_t2862_w68", 16, 16, 16, "2862_comp_pack_f_unorm2x16");
    run_comp_u32("cs_t2863_w68", 16, 16, 16, "2863_comp_pack_h_snorm4x8");
    run_comp_u32("cs_t2864_w68", 16, 16, 16, "2864_comp_pack_h_unorm4x8");
    run_comp_u32("cs_t2865_w68", 16, 16, 16, "2865_comp_pack_h_snorm2x16");
    run_comp_u32("cs_t2866_w68", 16, 16, 16, "2866_comp_pack_h_unorm2x16");
    run_comp_u32("cs_t2867_w68", 16, 16, 16, "2867_comp_pack_f_unorm10a2");
    run_comp_u32("cs_t2868_w68", 16, 16, 16, "2868_comp_pack_h_unorm10a2");
    run_comp_u32("cs_t2869_w68", 16, 16, 16, "2869_comp_pack_snorm_clamp");
    run_comp_u32("cs_t2870_w68", 16, 16, 16, "2870_comp_pack_unorm_clamp");
    // 2871: comp_dev_packed_float2
    {
        float d[64]; for (int i=0;i<64;++i) d[i] = i * 0.25f;
        id<MTLBuffer> ib = [dev newBufferWithBytes:d length:sizeof(d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLComputePipelineState> cps = make_cps_w68(dev, lib, @"cs_t2871_w68");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2871_comp_dev_packed_float2", ob, 16);
    }
    // 2872: comp_dev_packed_float3
    {
        float d[64]; for (int i=0;i<64;++i) d[i] = i * 0.25f;
        id<MTLBuffer> ib = [dev newBufferWithBytes:d length:sizeof(d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLComputePipelineState> cps = make_cps_w68(dev, lib, @"cs_t2872_w68");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2872_comp_dev_packed_float3", ob, 16);
    }
    // 2873: comp_dev_packed_float4
    {
        float d[64]; for (int i=0;i<64;++i) d[i] = i * 0.25f;
        id<MTLBuffer> ib = [dev newBufferWithBytes:d length:sizeof(d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLComputePipelineState> cps = make_cps_w68(dev, lib, @"cs_t2873_w68");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2873_comp_dev_packed_float4", ob, 16);
    }
    // 2874: comp_dev_packed_int3
    {
        int32_t d[64]; for (int i=0;i<64;++i) d[i] = i * 7 - 100;
        id<MTLBuffer> ib = [dev newBufferWithBytes:d length:sizeof(d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLComputePipelineState> cps = make_cps_w68(dev, lib, @"cs_t2874_w68");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2874_comp_dev_packed_int3", ob, 16);
    }
    // 2875: comp_dev_packed_uint3
    {
        int32_t d[64]; for (int i=0;i<64;++i) d[i] = i * 7 - 100;
        id<MTLBuffer> ib = [dev newBufferWithBytes:d length:sizeof(d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLComputePipelineState> cps = make_cps_w68(dev, lib, @"cs_t2875_w68");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2875_comp_dev_packed_uint3", ob, 16);
    }
    // 2876: comp_dev_packed_short3
    {
        int32_t d[64]; for (int i=0;i<64;++i) d[i] = i * 7 - 100;
        id<MTLBuffer> ib = [dev newBufferWithBytes:d length:sizeof(d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLComputePipelineState> cps = make_cps_w68(dev, lib, @"cs_t2876_w68");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2876_comp_dev_packed_short3", ob, 16);
    }
    run_comp_u32("cs_t2877_w68", 16, 16, 16, "2877_comp_const_lut_float_8");
    run_comp_u32("cs_t2878_w68", 16, 16, 16, "2878_comp_const_lut_int_8");
    run_comp_u32("cs_t2879_w68", 16, 16, 16, "2879_comp_const_lut_uint_8");
    run_comp_u32("cs_t2880_w68", 16, 16, 16, "2880_comp_const_lut_half_8");
    run_comp_u32("cs_t2881_w68", 16, 16, 16, "2881_comp_const_lut_short_8");
    run_comp_u32("cs_t2882_w68", 16, 16, 16, "2882_comp_const_lut_ushort_8");
    run_comp_u32("cs_t2883_w68", 16, 16, 16, "2883_comp_const_lut_char_8");
    run_comp_u32("cs_t2884_w68", 16, 16, 16, "2884_comp_const_lut_uchar_8");
    run_comp_u32("cs_t2885_w68", 16, 16, 16, "2885_comp_const_lut_float2_8");
    run_comp_u32("cs_t2886_w68", 16, 16, 16, "2886_comp_const_lut_int2_8");
    run_comp_u32("cs_t2887_w68", 16, 16, 16, "2887_comp_const_lut_uint3_8");
    run_comp_u32("cs_t2888_w68", 16, 16, 16, "2888_comp_const_lut_float3_8");
}
