// Wave 62 (auto-generated high-coverage Metal-vs-Vulkan differential tests)

static id<MTLTexture> make_rt_w62(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w62(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w62(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w62] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w62] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave62_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w62(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w62(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w62(rt, MTLClearColorMake(0,0,0,1))];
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


    run_comp_u32("cs_t2349_w62", 4, 4, 4, "2349_comp_simd_sum_f32_tg8");
    run_comp_u32("cs_t2350_w62", 4, 4, 4, "2350_comp_simd_sum_i32_u32_tg8");
    run_comp_u32("cs_t2351_w62", 4, 4, 4, "2351_comp_simd_prod_f32_u32_tg4");
    run_comp_u32("cs_t2352_w62", 4, 4, 4, "2352_comp_simd_min_max_f32_i32_u32_tg8");
    run_comp_u32("cs_t2353_w62", 4, 4, 4, "2353_comp_simd_bitwise_and_or_xor_u32_i32_tg8");
    run_comp_u32("cs_t2354_w62", 4, 4, 4, "2354_comp_simd_vote_all_any_ballot_first_tg8");
    run_comp_u32("cs_t2355_w62", 4, 4, 4, "2355_comp_simd_shuffle_all_f32_u32_tg8");
    run_comp_u32("cs_t2356_w62", 4, 4, 4, "2356_comp_simd_shuffle_up_down_rot_tg8");
    run_comp_u32("cs_t2357_w62", 4, 4, 4, "2357_comp_simd_broadcast_f2_i2_u2_tg8");
    run_comp_u32("cs_t2358_w62", 4, 4, 4, "2358_comp_simd_reduce_vec4_f4_i4_u4_tg4");
    run_comp_u32("cs_t2359_w62", 4, 4, 4, "2359_comp_simd_prefix_vec4_f4_i4_u4_tg4");
    run_comp_u32("cs_t2360_w62", 4, 4, 4, "2360_comp_simd_half_scalar_sum_min_max_bcast_tg4");
    run_comp_u32("cs_t2361_w62", 8, 8, 8, "2361_comp_quad_scalar_all_ops_f32_i32_u32_tg8");
    run_comp_u32("cs_t2362_w62", 8, 8, 8, "2362_comp_quad_prefix_scalar_f32_i32_u32_tg8");
    run_comp_u32("cs_t2363_w62", 8, 8, 8, "2363_comp_quad_prefix_vec4_f4_i4_u4_tg8");
    run_comp_u32("cs_t2364_w62", 8, 8, 8, "2364_comp_quad_shuffle_up_down_f32_u32_vec2_tg8");
    // 2365: comp_atomic_dev_u32_multi_wg_add_min_max
    {
        uint32_t init_v[5] = { 0u, 4294967295u, 0u, 0u, 0u };
        id<MTLBuffer> ab = [dev newBufferWithBytes:init_v length:sizeof(init_v) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w62(dev, lib, @"cs_t2365_w62");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ab offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2365_comp_atomic_dev_u32_multi_wg_add_min_max", ab, 5);
    }
    // 2366: comp_atomic_dev_i32_multi_wg_min_max_sub
    {
        int32_t init_v[4] = { 0, 0, 10000, -10000 };
        id<MTLBuffer> ab = [dev newBufferWithBytes:init_v length:sizeof(init_v) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w62(dev, lib, @"cs_t2366_w62");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ab offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2366_comp_atomic_dev_i32_multi_wg_min_max_sub", ab, 4);
    }
    // 2367: comp_atomic_dev_cas_succeed_and_fail
    {
        uint32_t init_v[4] = { 42u, 77u, 13u, 0u };
        id<MTLBuffer> ab = [dev newBufferWithBytes:init_v length:sizeof(init_v) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w62(dev, lib, @"cs_t2367_w62");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ab offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2367_comp_atomic_dev_cas_succeed_and_fail", ab, 4);
    }
    // 2368: comp_atomic_dev_histogram_16_bins
    {
        uint32_t init_v[16] = { 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
        id<MTLBuffer> ab = [dev newBufferWithBytes:init_v length:sizeof(init_v) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w62(dev, lib, @"cs_t2368_w62");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ab offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(128,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2368_comp_atomic_dev_histogram_16_bins", ab, 16);
    }
    run_comp_u32("cs_t2369_w62", 32, 32, 32, "2369_comp_tg_hillis_steele_prefix_sum_32");
    run_comp_u32("cs_t2370_w62", 16, 16, 16, "2370_comp_tg_bitonic_sort_16_u32");
    run_comp_u32("cs_t2371_w62", 32, 32, 3, "2371_comp_tg_reduce_sum_min_max_f32_32");
    run_comp_u32("cs_t2372_w62", 16, 16, 16, "2372_comp_tg_2d_tile_transpose_4x4");
    run_comp_u32("cs_t2373_w62", 32, 32, 8, "2373_comp_tg_atomic_histogram_8bins_32t");
    run_comp_u32("cs_t2374_w62", 16, 16, 16, "2374_comp_tg_multi_array_float2_int2_uint2_16");
    run_comp_u32("cs_t2375_w62", 8, 8, 16, "2375_comp_tg_i64_u64_array_barrier_8");
    run_comp_u32("cs_t2376_w62", 8, 8, 8, "2376_comp_tg_half4_uchar4_short4_barrier_8");
    run_comp_u32("cs_t2377_w62", 16, 16, 16, "2377_comp_tg_3d_dispatch_builtins");
    run_comp_u32("cs_t2378_w62", 16, 16, 16, "2378_comp_tg_double_buffer_pingpong_16");
    run_comp_u32("cs_t2379_w62", 16, 16, 16, "2379_comp_tg_dynamic_stride_mem_device_barrier");
    run_comp_u32("cs_t2380_w62", 16, 16, 4, "2380_comp_tg_simd_plus_tg_hierarchical_sum_16");
    run_fs("fs_t2381_w62", "2381_frag_quad_product_and_or_xor");
    run_fs("fs_t2382_w62", "2382_frag_quad_broadcast_lanes_0123");
    run_fs("fs_t2383_w62", "2383_frag_quad_shuffle_xor_1_2_3");
    run_fs("fs_t2384_w62", "2384_frag_quad_int_min_max_sum");
    run_fs("fs_t2385_w62", "2385_frag_simd_all_any_uniform_bands");
    run_fs("fs_t2386_w62", "2386_frag_quad_vec2_sum_min_max");
    run_fs("fs_t2387_w62", "2387_frag_quad_prefix_inclusive_sum");
    run_fs("fs_t2388_w62", "2388_frag_front_facing_and_fragcoord");
}
