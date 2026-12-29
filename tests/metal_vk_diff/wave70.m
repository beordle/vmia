// Wave 70 (+100 tests; Waves 65..74 = +1,000 -> 3,500 TOTAL)

static id<MTLTexture> make_rt_w70(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w70(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w70(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w70] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w70] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave70_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w70(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w70(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w70(rt, MTLClearColorMake(0,0,0,1))];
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


    run_comp_u32("cs_t2989_w70", 16, 16, 16, "2989_comp_cfg_switch_6_cases");
    run_comp_u32("cs_t2990_w70", 16, 16, 16, "2990_comp_cfg_switch_8_cases");
    run_comp_u32("cs_t2991_w70", 16, 16, 16, "2991_comp_cfg_switch_10_cases");
    run_comp_u32("cs_t2992_w70", 16, 16, 16, "2992_comp_cfg_switch_12_cases");
    run_comp_u32("cs_t2993_w70", 16, 16, 16, "2993_comp_cfg_switch_14_cases");
    run_comp_u32("cs_t2994_w70", 16, 16, 16, "2994_comp_cfg_switch_16_cases");
    run_comp_u32("cs_t2995_w70", 16, 16, 16, "2995_comp_cfg_switch_18_cases");
    run_comp_u32("cs_t2996_w70", 16, 16, 16, "2996_comp_cfg_switch_20_cases");
    run_comp_u32("cs_t2997_w70", 16, 16, 16, "2997_comp_cfg_nested_for_bc_3");
    run_comp_u32("cs_t2998_w70", 16, 16, 16, "2998_comp_cfg_nested_for_bc_4");
    run_comp_u32("cs_t2999_w70", 16, 16, 16, "2999_comp_cfg_nested_for_bc_5");
    run_comp_u32("cs_t3000_w70", 16, 16, 16, "3000_comp_cfg_nested_for_bc_6");
    run_comp_u32("cs_t3001_w70", 16, 16, 16, "3001_comp_cfg_nested_for_bc_7");
    run_comp_u32("cs_t3002_w70", 16, 16, 16, "3002_comp_cfg_nested_for_bc_8");
    run_comp_u32("cs_t3003_w70", 16, 16, 16, "3003_comp_cfg_nested_for_bc_9");
    run_comp_u32("cs_t3004_w70", 16, 16, 16, "3004_comp_cfg_nested_for_bc_10");
    run_comp_u32("cs_t3005_w70", 16, 16, 16, "3005_comp_cfg_while_phi_f4_i4_0");
    run_comp_u32("cs_t3006_w70", 16, 16, 16, "3006_comp_cfg_while_phi_f4_i4_1");
    run_comp_u32("cs_t3007_w70", 16, 16, 16, "3007_comp_cfg_while_phi_f4_i4_2");
    run_comp_u32("cs_t3008_w70", 16, 16, 16, "3008_comp_cfg_while_phi_f4_i4_3");
    run_comp_u32("cs_t3009_w70", 16, 16, 16, "3009_comp_cfg_while_phi_f4_i4_4");
    run_comp_u32("cs_t3010_w70", 16, 16, 16, "3010_comp_cfg_while_phi_f4_i4_5");
    run_comp_u32("cs_t3011_w70", 16, 16, 16, "3011_comp_cfg_while_phi_f4_i4_6");
    run_comp_u32("cs_t3012_w70", 16, 16, 16, "3012_comp_cfg_while_phi_f4_i4_7");
    run_comp_u32("cs_t3013_w70", 16, 16, 16, "3013_comp_cfg_while_phi_f4_i4_8");
    run_comp_u32("cs_t3014_w70", 16, 16, 16, "3014_comp_local_arr_int_4");
    run_comp_u32("cs_t3015_w70", 16, 16, 16, "3015_comp_local_arr_int_8");
    run_comp_u32("cs_t3016_w70", 16, 16, 16, "3016_comp_local_arr_uint_4");
    run_comp_u32("cs_t3017_w70", 16, 16, 16, "3017_comp_local_arr_uint_8");
    run_comp_u32("cs_t3018_w70", 16, 16, 16, "3018_comp_local_arr_float_4");
    run_comp_u32("cs_t3019_w70", 16, 16, 16, "3019_comp_local_arr_float_8");
    run_comp_u32("cs_t3020_w70", 16, 16, 16, "3020_comp_local_arr_float2_4");
    run_comp_u32("cs_t3021_w70", 16, 16, 16, "3021_comp_local_arr_float2_8");
    run_comp_u32("cs_t3022_w70", 16, 16, 16, "3022_comp_local_arr_float4_4");
    run_comp_u32("cs_t3023_w70", 16, 16, 16, "3023_comp_local_arr_float4_8");
    run_comp_u32("cs_t3024_w70", 16, 16, 16, "3024_comp_local_arr_int4_4");
    run_comp_u32("cs_t3025_w70", 16, 16, 16, "3025_comp_local_arr_int4_8");
    run_comp_u32("cs_t3026_w70", 16, 16, 16, "3026_comp_local_arr_uint4_4");
    run_comp_u32("cs_t3027_w70", 16, 16, 16, "3027_comp_local_arr_uint4_8");
    run_comp_u32("cs_t3028_w70", 16, 16, 16, "3028_comp_local_arr_half4_4");
    run_comp_u32("cs_t3029_w70", 16, 16, 16, "3029_comp_local_arr_half4_8");
    run_comp_u32("cs_t3030_w70", 16, 16, 16, "3030_comp_local_2d_arr_2x4");
    run_comp_u32("cs_t3031_w70", 16, 16, 16, "3031_comp_local_2d_arr_4x2");
    run_comp_u32("cs_t3032_w70", 16, 16, 16, "3032_comp_local_2d_arr_3x3");
    run_comp_u32("cs_t3033_w70", 16, 16, 16, "3033_comp_local_2d_arr_4x4");
    run_comp_u32("cs_t3034_w70", 16, 16, 16, "3034_comp_local_2d_arr_2x2");
    run_comp_u32("cs_t3035_w70", 16, 16, 16, "3035_comp_local_2d_arr_3x4");
    run_comp_u32("cs_t3036_w70", 16, 16, 16, "3036_comp_local_2d_arr_4x3");
    run_comp_u32("cs_t3037_w70", 16, 16, 16, "3037_comp_local_2d_arr_2x3");
    run_comp_u32("cs_t3038_w70", 16, 16, 16, "3038_comp_local_2d_arr_3x2");
    run_comp_u32("cs_t3039_w70", 16, 16, 16, "3039_comp_noinline_u32_chain_0");
    run_comp_u32("cs_t3040_w70", 16, 16, 16, "3040_comp_noinline_u32_chain_1");
    run_comp_u32("cs_t3041_w70", 16, 16, 16, "3041_comp_noinline_u32_chain_2");
    run_comp_u32("cs_t3042_w70", 16, 16, 16, "3042_comp_noinline_u32_chain_3");
    run_comp_u32("cs_t3043_w70", 16, 16, 16, "3043_comp_noinline_u32_chain_4");
    run_comp_u32("cs_t3044_w70", 16, 16, 16, "3044_comp_noinline_u32_chain_5");
    run_comp_u32("cs_t3045_w70", 16, 16, 16, "3045_comp_noinline_u32_chain_6");
    run_comp_u32("cs_t3046_w70", 16, 16, 16, "3046_comp_noinline_u32_chain_7");
    run_comp_u32("cs_t3047_w70", 16, 16, 16, "3047_comp_noinline_u32_chain_8");
    run_comp_u32("cs_t3048_w70", 16, 16, 16, "3048_comp_noinline_u32_chain_9");
    run_comp_u32("cs_t3049_w70", 16, 16, 16, "3049_comp_noinline_thread_ptr_struct_10");
    run_comp_u32("cs_t3050_w70", 16, 16, 16, "3050_comp_noinline_thread_ptr_struct_11");
    run_comp_u32("cs_t3051_w70", 16, 16, 16, "3051_comp_noinline_thread_ptr_struct_12");
    run_comp_u32("cs_t3052_w70", 16, 16, 16, "3052_comp_noinline_thread_ptr_struct_13");
    run_comp_u32("cs_t3053_w70", 16, 16, 16, "3053_comp_noinline_thread_ptr_struct_14");
    run_comp_u32("cs_t3054_w70", 16, 16, 16, "3054_comp_noinline_thread_ptr_struct_15");
    run_comp_u32("cs_t3055_w70", 16, 16, 16, "3055_comp_noinline_thread_ptr_struct_16");
    run_comp_u32("cs_t3056_w70", 16, 16, 16, "3056_comp_noinline_thread_ptr_struct_17");
    run_fs("fs_t3057_w70", "3057_frag_noinline_helper_18");
    run_fs("fs_t3058_w70", "3058_frag_noinline_helper_19");
    run_fs("fs_t3059_w70", "3059_frag_noinline_helper_20");
    run_fs("fs_t3060_w70", "3060_frag_noinline_helper_21");
    run_fs("fs_t3061_w70", "3061_frag_noinline_helper_22");
    run_fs("fs_t3062_w70", "3062_frag_noinline_helper_23");
    run_fs("fs_t3063_w70", "3063_frag_noinline_helper_24");
    // 3064: comp_func_const_pair_0
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool fb = true; uint32_t fu = 5u;
        [fcv setConstantValue:&fb type:MTLDataTypeBool atIndex:620];
        [fcv setConstantValue:&fu type:MTLDataTypeUInt atIndex:621];
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_t3064_w70" constantValues:fcv error:nil];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:nil];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3064_comp_func_const_pair_0", ob, 16);
    }
    // 3065: comp_func_const_pair_1
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool fb = false; uint32_t fu = 8u;
        [fcv setConstantValue:&fb type:MTLDataTypeBool atIndex:622];
        [fcv setConstantValue:&fu type:MTLDataTypeUInt atIndex:623];
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_t3065_w70" constantValues:fcv error:nil];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:nil];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3065_comp_func_const_pair_1", ob, 16);
    }
    // 3066: comp_func_const_pair_2
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool fb = true; uint32_t fu = 11u;
        [fcv setConstantValue:&fb type:MTLDataTypeBool atIndex:624];
        [fcv setConstantValue:&fu type:MTLDataTypeUInt atIndex:625];
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_t3066_w70" constantValues:fcv error:nil];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:nil];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3066_comp_func_const_pair_2", ob, 16);
    }
    // 3067: comp_func_const_pair_3
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool fb = false; uint32_t fu = 14u;
        [fcv setConstantValue:&fb type:MTLDataTypeBool atIndex:626];
        [fcv setConstantValue:&fu type:MTLDataTypeUInt atIndex:627];
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_t3067_w70" constantValues:fcv error:nil];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:nil];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3067_comp_func_const_pair_3", ob, 16);
    }
    // 3068: comp_func_const_pair_4
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool fb = true; uint32_t fu = 17u;
        [fcv setConstantValue:&fb type:MTLDataTypeBool atIndex:628];
        [fcv setConstantValue:&fu type:MTLDataTypeUInt atIndex:629];
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_t3068_w70" constantValues:fcv error:nil];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:nil];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3068_comp_func_const_pair_4", ob, 16);
    }
    // 3069: comp_func_const_pair_5
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool fb = false; uint32_t fu = 20u;
        [fcv setConstantValue:&fb type:MTLDataTypeBool atIndex:630];
        [fcv setConstantValue:&fu type:MTLDataTypeUInt atIndex:631];
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_t3069_w70" constantValues:fcv error:nil];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:nil];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3069_comp_func_const_pair_5", ob, 16);
    }
    // 3070: comp_func_const_pair_6
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool fb = true; uint32_t fu = 23u;
        [fcv setConstantValue:&fb type:MTLDataTypeBool atIndex:632];
        [fcv setConstantValue:&fu type:MTLDataTypeUInt atIndex:633];
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_t3070_w70" constantValues:fcv error:nil];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:nil];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3070_comp_func_const_pair_6", ob, 16);
    }
    // 3071: comp_func_const_pair_7
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool fb = false; uint32_t fu = 26u;
        [fcv setConstantValue:&fb type:MTLDataTypeBool atIndex:634];
        [fcv setConstantValue:&fu type:MTLDataTypeUInt atIndex:635];
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_t3071_w70" constantValues:fcv error:nil];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:nil];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3071_comp_func_const_pair_7", ob, 16);
    }
    // 3072: comp_func_const_pair_8
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool fb = true; uint32_t fu = 29u;
        [fcv setConstantValue:&fb type:MTLDataTypeBool atIndex:636];
        [fcv setConstantValue:&fu type:MTLDataTypeUInt atIndex:637];
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_t3072_w70" constantValues:fcv error:nil];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:nil];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3072_comp_func_const_pair_8", ob, 16);
    }
    // 3073: comp_func_const_pair_9
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool fb = false; uint32_t fu = 32u;
        [fcv setConstantValue:&fb type:MTLDataTypeBool atIndex:638];
        [fcv setConstantValue:&fu type:MTLDataTypeUInt atIndex:639];
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_t3073_w70" constantValues:fcv error:nil];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:nil];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3073_comp_func_const_pair_9", ob, 16);
    }
    // 3074: frag_func_const_pair_10
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool fb = true; float ff = 0.25f;
        [fcv setConstantValue:&fb type:MTLDataTypeBool atIndex:640];
        [fcv setConstantValue:&ff type:MTLDataTypeFloat atIndex:641];
        id<MTLFunction> ff_fn = [lib newFunctionWithName:@"fs_t3074_w70" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = ff_fn;
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w70(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w70(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3074_frag_func_const_pair_10", 4);
    }
    // 3075: frag_func_const_pair_11
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool fb = false; float ff = 0.40f;
        [fcv setConstantValue:&fb type:MTLDataTypeBool atIndex:642];
        [fcv setConstantValue:&ff type:MTLDataTypeFloat atIndex:643];
        id<MTLFunction> ff_fn = [lib newFunctionWithName:@"fs_t3075_w70" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = ff_fn;
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w70(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w70(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3075_frag_func_const_pair_11", 4);
    }
    // 3076: frag_func_const_pair_12
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool fb = true; float ff = 0.55f;
        [fcv setConstantValue:&fb type:MTLDataTypeBool atIndex:644];
        [fcv setConstantValue:&ff type:MTLDataTypeFloat atIndex:645];
        id<MTLFunction> ff_fn = [lib newFunctionWithName:@"fs_t3076_w70" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = ff_fn;
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w70(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w70(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3076_frag_func_const_pair_12", 4);
    }
    // 3077: frag_func_const_pair_13
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool fb = false; float ff = 0.70f;
        [fcv setConstantValue:&fb type:MTLDataTypeBool atIndex:646];
        [fcv setConstantValue:&ff type:MTLDataTypeFloat atIndex:647];
        id<MTLFunction> ff_fn = [lib newFunctionWithName:@"fs_t3077_w70" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = ff_fn;
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w70(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w70(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3077_frag_func_const_pair_13", 4);
    }
    // 3078: frag_func_const_pair_14
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool fb = true; float ff = 0.85f;
        [fcv setConstantValue:&fb type:MTLDataTypeBool atIndex:648];
        [fcv setConstantValue:&ff type:MTLDataTypeFloat atIndex:649];
        id<MTLFunction> ff_fn = [lib newFunctionWithName:@"fs_t3078_w70" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; rp.fragmentFunction = ff_fn;
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w70(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w70(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3078_frag_func_const_pair_14", 4);
    }
    run_fs("fs_t3079_w70", "3079_frag_discard_cfg_0");
    run_fs("fs_t3080_w70", "3080_frag_discard_cfg_1");
    run_fs("fs_t3081_w70", "3081_frag_discard_cfg_2");
    run_fs("fs_t3082_w70", "3082_frag_discard_cfg_3");
    run_fs("fs_t3083_w70", "3083_frag_discard_cfg_4");
    run_fs("fs_t3084_w70", "3084_frag_discard_cfg_5");
    run_fs("fs_t3085_w70", "3085_frag_discard_cfg_6");
    run_fs("fs_t3086_w70", "3086_frag_discard_cfg_7");
    run_fs("fs_t3087_w70", "3087_frag_discard_cfg_8");
    run_fs("fs_t3088_w70", "3088_frag_discard_cfg_9");
}
