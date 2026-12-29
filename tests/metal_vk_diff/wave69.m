// Wave 69 (+100 tests; Waves 65..74 = +1,000 -> 3,500 TOTAL)

static id<MTLTexture> make_rt_w69(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w69(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w69(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w69] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w69] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave69_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w69(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w69(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w69(rt, MTLClearColorMake(0,0,0,1))];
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


    run_comp_u32("cs_t2889_w69", 4, 4, 4, "2889_comp_simd_sum_float");
    run_comp_u32("cs_t2890_w69", 4, 4, 4, "2890_comp_simd_sum_int");
    run_comp_u32("cs_t2891_w69", 4, 4, 4, "2891_comp_simd_sum_uint");
    run_comp_u32("cs_t2892_w69", 4, 4, 4, "2892_comp_simd_sum_half");
    run_comp_u32("cs_t2893_w69", 4, 4, 4, "2893_comp_simd_sum_float2");
    run_comp_u32("cs_t2894_w69", 4, 4, 4, "2894_comp_simd_sum_int2");
    run_comp_u32("cs_t2895_w69", 4, 4, 4, "2895_comp_simd_sum_uint2");
    run_comp_u32("cs_t2896_w69", 4, 4, 4, "2896_comp_simd_sum_half2");
    run_comp_u32("cs_t2897_w69", 4, 4, 4, "2897_comp_simd_sum_float3");
    run_comp_u32("cs_t2898_w69", 4, 4, 4, "2898_comp_simd_sum_int3");
    run_comp_u32("cs_t2899_w69", 4, 4, 4, "2899_comp_simd_sum_uint3");
    run_comp_u32("cs_t2900_w69", 4, 4, 4, "2900_comp_simd_sum_float4");
    run_comp_u32("cs_t2901_w69", 4, 4, 4, "2901_comp_simd_sum_int4");
    run_comp_u32("cs_t2902_w69", 4, 4, 4, "2902_comp_simd_sum_uint4");
    run_comp_u32("cs_t2903_w69", 4, 4, 4, "2903_comp_simd_sum_half4");
    run_comp_u32("cs_t2904_w69", 4, 4, 4, "2904_comp_simd_product_float");
    run_comp_u32("cs_t2905_w69", 4, 4, 4, "2905_comp_simd_product_int");
    run_comp_u32("cs_t2906_w69", 4, 4, 4, "2906_comp_simd_product_uint");
    run_comp_u32("cs_t2907_w69", 4, 4, 4, "2907_comp_simd_product_float2");
    run_comp_u32("cs_t2908_w69", 4, 4, 4, "2908_comp_simd_product_uint2");
    run_comp_u32("cs_t2909_w69", 4, 4, 4, "2909_comp_simd_product_float4");
    run_comp_u32("cs_t2910_w69", 4, 4, 4, "2910_comp_simd_product_uint4");
    run_comp_u32("cs_t2911_w69", 4, 4, 4, "2911_comp_simd_min_float");
    run_comp_u32("cs_t2912_w69", 4, 4, 4, "2912_comp_simd_min_int");
    run_comp_u32("cs_t2913_w69", 4, 4, 4, "2913_comp_simd_min_uint");
    run_comp_u32("cs_t2914_w69", 4, 4, 4, "2914_comp_simd_min_float2");
    run_comp_u32("cs_t2915_w69", 4, 4, 4, "2915_comp_simd_min_int2");
    run_comp_u32("cs_t2916_w69", 4, 4, 4, "2916_comp_simd_min_uint2");
    run_comp_u32("cs_t2917_w69", 4, 4, 4, "2917_comp_simd_min_int4");
    run_comp_u32("cs_t2918_w69", 4, 4, 4, "2918_comp_simd_min_uint4");
    run_comp_u32("cs_t2919_w69", 4, 4, 4, "2919_comp_simd_max_float");
    run_comp_u32("cs_t2920_w69", 4, 4, 4, "2920_comp_simd_max_int");
    run_comp_u32("cs_t2921_w69", 4, 4, 4, "2921_comp_simd_max_uint");
    run_comp_u32("cs_t2922_w69", 4, 4, 4, "2922_comp_simd_max_float2");
    run_comp_u32("cs_t2923_w69", 4, 4, 4, "2923_comp_simd_max_int2");
    run_comp_u32("cs_t2924_w69", 4, 4, 4, "2924_comp_simd_max_uint2");
    run_comp_u32("cs_t2925_w69", 4, 4, 4, "2925_comp_simd_max_int4");
    run_comp_u32("cs_t2926_w69", 4, 4, 4, "2926_comp_simd_max_uint4");
    run_comp_u32("cs_t2927_w69", 4, 4, 4, "2927_comp_simd_and_uint");
    run_comp_u32("cs_t2928_w69", 4, 4, 4, "2928_comp_simd_or_uint");
    run_comp_u32("cs_t2929_w69", 4, 4, 4, "2929_comp_simd_prefix_inclusive_sum_float");
    run_comp_u32("cs_t2930_w69", 4, 4, 4, "2930_comp_simd_prefix_exclusive_sum_float");
    run_comp_u32("cs_t2931_w69", 4, 4, 4, "2931_comp_simd_prefix_inclusive_sum_int");
    run_comp_u32("cs_t2932_w69", 4, 4, 4, "2932_comp_simd_prefix_exclusive_sum_int");
    run_comp_u32("cs_t2933_w69", 4, 4, 4, "2933_comp_simd_prefix_inclusive_sum_uint");
    run_comp_u32("cs_t2934_w69", 4, 4, 4, "2934_comp_simd_prefix_exclusive_sum_uint");
    run_comp_u32("cs_t2935_w69", 4, 4, 4, "2935_comp_simd_prefix_inclusive_sum_float2");
    run_comp_u32("cs_t2936_w69", 4, 4, 4, "2936_comp_simd_prefix_exclusive_sum_int2");
    run_comp_u32("cs_t2937_w69", 4, 4, 4, "2937_comp_simd_prefix_inclusive_sum_float4");
    run_comp_u32("cs_t2938_w69", 4, 4, 4, "2938_comp_simd_prefix_exclusive_sum_uint4");
    run_comp_u32("cs_t2939_w69", 4, 4, 4, "2939_comp_simd_prefix_inclusive_product_float");
    run_comp_u32("cs_t2940_w69", 4, 4, 4, "2940_comp_simd_prefix_exclusive_product_uint");
    run_comp_u32("cs_t2941_w69", 4, 4, 4, "2941_comp_quad_sum_float");
    run_comp_u32("cs_t2942_w69", 4, 4, 4, "2942_comp_quad_sum_int2");
    run_comp_u32("cs_t2943_w69", 4, 4, 4, "2943_comp_quad_min_int4");
    run_comp_u32("cs_t2944_w69", 4, 4, 4, "2944_comp_quad_max_uint4");
    run_comp_u32("cs_t2945_w69", 4, 4, 4, "2945_comp_quad_and_uint2");
    run_comp_u32("cs_t2946_w69", 4, 4, 4, "2946_comp_quad_or_uint4");
    run_comp_u32("cs_t2947_w69", 4, 4, 4, "2947_comp_quad_xor_uint3");
    run_comp_u32("cs_t2948_w69", 4, 4, 4, "2948_comp_quad_product_float2");
    // 2949: comp_atomic_dev_u32_add
    {
        uint32_t iv = 0;
        id<MTLBuffer> ab = [dev newBufferWithBytes:&iv length:4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w69(dev, lib, @"cs_t2949_w69");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ab offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2949_comp_atomic_dev_u32_add", ab, 1);
    }
    // 2950: comp_atomic_dev_u32_sub
    {
        uint32_t iv = 1000;
        id<MTLBuffer> ab = [dev newBufferWithBytes:&iv length:4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w69(dev, lib, @"cs_t2950_w69");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ab offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2950_comp_atomic_dev_u32_sub", ab, 1);
    }
    // 2951: comp_atomic_dev_u32_min
    {
        uint32_t iv = 10000;
        id<MTLBuffer> ab = [dev newBufferWithBytes:&iv length:4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w69(dev, lib, @"cs_t2951_w69");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ab offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2951_comp_atomic_dev_u32_min", ab, 1);
    }
    // 2952: comp_atomic_dev_u32_max
    {
        uint32_t iv = 0;
        id<MTLBuffer> ab = [dev newBufferWithBytes:&iv length:4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w69(dev, lib, @"cs_t2952_w69");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ab offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2952_comp_atomic_dev_u32_max", ab, 1);
    }
    // 2953: comp_atomic_dev_u32_or
    {
        uint32_t iv = 0;
        id<MTLBuffer> ab = [dev newBufferWithBytes:&iv length:4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w69(dev, lib, @"cs_t2953_w69");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ab offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2953_comp_atomic_dev_u32_or", ab, 1);
    }
    // 2954: comp_atomic_dev_i32_add
    {
        int32_t iv = 0;
        id<MTLBuffer> ab = [dev newBufferWithBytes:&iv length:4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w69(dev, lib, @"cs_t2954_w69");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ab offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2954_comp_atomic_dev_i32_add", ab, 1);
    }
    // 2955: comp_atomic_dev_i32_sub
    {
        int32_t iv = 1000;
        id<MTLBuffer> ab = [dev newBufferWithBytes:&iv length:4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w69(dev, lib, @"cs_t2955_w69");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ab offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2955_comp_atomic_dev_i32_sub", ab, 1);
    }
    // 2956: comp_atomic_dev_i32_min
    {
        int32_t iv = 10000;
        id<MTLBuffer> ab = [dev newBufferWithBytes:&iv length:4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w69(dev, lib, @"cs_t2956_w69");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ab offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2956_comp_atomic_dev_i32_min", ab, 1);
    }
    // 2957: comp_atomic_dev_i32_max
    {
        int32_t iv = -10000;
        id<MTLBuffer> ab = [dev newBufferWithBytes:&iv length:4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w69(dev, lib, @"cs_t2957_w69");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ab offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2957_comp_atomic_dev_i32_max", ab, 1);
    }
    // 2958: comp_atomic_dev_i32_or
    {
        int32_t iv = 0;
        id<MTLBuffer> ab = [dev newBufferWithBytes:&iv length:4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w69(dev, lib, @"cs_t2958_w69");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ab offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2958_comp_atomic_dev_i32_or", ab, 1);
    }
    run_comp_u32("cs_t2959_w69", 16, 16, 1, "2959_comp_atomic_tg_u32_add");
    run_comp_u32("cs_t2960_w69", 16, 16, 1, "2960_comp_atomic_tg_u32_sub");
    run_comp_u32("cs_t2961_w69", 16, 16, 1, "2961_comp_atomic_tg_u32_min");
    run_comp_u32("cs_t2962_w69", 16, 16, 1, "2962_comp_atomic_tg_u32_max");
    run_comp_u32("cs_t2963_w69", 16, 16, 1, "2963_comp_atomic_tg_u32_or");
    run_comp_u32("cs_t2964_w69", 16, 16, 1, "2964_comp_atomic_tg_i32_add");
    run_comp_u32("cs_t2965_w69", 16, 16, 1, "2965_comp_atomic_tg_i32_sub");
    run_comp_u32("cs_t2966_w69", 16, 16, 1, "2966_comp_atomic_tg_i32_min");
    run_comp_u32("cs_t2967_w69", 16, 16, 1, "2967_comp_atomic_tg_i32_max");
    run_comp_u32("cs_t2968_w69", 16, 16, 1, "2968_comp_atomic_tg_i32_or");
    run_comp_u32("cs_t2969_w69", 8, 8, 8, "2969_comp_tg_reverse_shift_8_0");
    run_comp_u32("cs_t2970_w69", 16, 16, 16, "2970_comp_tg_reverse_shift_16_1");
    run_comp_u32("cs_t2971_w69", 32, 32, 32, "2971_comp_tg_reverse_shift_32_2");
    run_comp_u32("cs_t2972_w69", 8, 8, 8, "2972_comp_tg_1d_stencil3_8_3");
    run_comp_u32("cs_t2973_w69", 16, 16, 16, "2973_comp_tg_1d_stencil3_16_4");
    run_comp_u32("cs_t2974_w69", 32, 32, 32, "2974_comp_tg_1d_stencil3_32_5");
    run_comp_u32("cs_t2975_w69", 8, 8, 1, "2975_comp_tg_tree_reduce_i32_8_6");
    run_comp_u32("cs_t2976_w69", 16, 16, 1, "2976_comp_tg_tree_reduce_i32_16_7");
    run_comp_u32("cs_t2977_w69", 32, 32, 1, "2977_comp_tg_tree_reduce_i32_32_8");
    run_comp_u32("cs_t2978_w69", 8, 8, 8, "2978_comp_tg_xor_prefix_scan_8_9");
    run_comp_u32("cs_t2979_w69", 16, 16, 16, "2979_comp_tg_xor_prefix_scan_16_10");
    run_comp_u32("cs_t2980_w69", 32, 32, 32, "2980_comp_tg_xor_prefix_scan_32_11");
    run_fs("fs_t2981_w69", "2981_frag_quad_prefix_excl_sum_f32");
    run_fs("fs_t2982_w69", "2982_frag_quad_prefix_incl_prod_f32");
    run_fs("fs_t2983_w69", "2983_frag_quad_prefix_sum_f2");
    run_fs("fs_t2984_w69", "2984_frag_quad_prefix_sum_i32");
    run_fs("fs_t2985_w69", "2985_frag_quad_sum_vec3");
    run_fs("fs_t2986_w69", "2986_frag_quad_min_max_vec2");
    run_fs("fs_t2987_w69", "2987_frag_quad_bcast_lane1_lane2");
    run_fs("fs_t2988_w69", "2988_frag_quad_xor_vec2");
}
