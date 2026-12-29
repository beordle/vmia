// Wave 60 (auto-generated high-coverage Metal-vs-Vulkan differential tests)

static id<MTLTexture> make_rt_w60(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w60(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w60(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w60] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w60] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave60_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w60(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w60(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w60(rt, MTLClearColorMake(0,0,0,1))];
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


    run_comp_u32("cs_t2269_w60", 16, 16, 16, "2269_comp_alu_char_scalar");
    run_comp_u32("cs_t2270_w60", 16, 16, 16, "2270_comp_alu_uchar_scalar");
    run_comp_u32("cs_t2271_w60", 16, 16, 16, "2271_comp_alu_short_scalar");
    run_comp_u32("cs_t2272_w60", 16, 16, 16, "2272_comp_alu_ushort_scalar");
    run_comp_u32("cs_t2273_w60", 16, 16, 16, "2273_comp_alu_char2_vec");
    run_comp_u32("cs_t2274_w60", 16, 16, 16, "2274_comp_alu_ushort3_vec");
    run_comp_u32("cs_t2275_w60", 16, 16, 16, "2275_comp_alu_int3_vec");
    run_comp_u32("cs_t2276_w60", 16, 16, 16, "2276_comp_alu_uint4_vec");
    run_comp_u32("cs_t2277_w60", 16, 16, 32, "2277_comp_i64_full_alu_div_rem_cmp");
    run_comp_u32("cs_t2278_w60", 16, 16, 32, "2278_comp_u64_full_alu_div_rem_shift");
    run_comp_u32("cs_t2279_w60", 16, 16, 32, "2279_comp_i64_u64_abs_min_max_clamp");
    run_comp_u32("cs_t2280_w60", 16, 16, 32, "2280_comp_i64_u64_extract_insert_bits");
    run_comp_u32("cs_t2281_w60", 16, 16, 16, "2281_comp_sat_hadd_char_short_scalar");
    run_comp_u32("cs_t2282_w60", 16, 16, 16, "2282_comp_mulhi_madhi_short_ushort_vec4");
    run_comp_u32("cs_t2283_w60", 16, 16, 16, "2283_comp_mul24_mad24_int_uint_vec234");
    run_comp_u32("cs_t2284_w60", 16, 16, 16, "2284_comp_bitops_char_short_vec23");
    run_comp_u32("cs_t2285_w60", 16, 16, 16, "2285_comp_int2_uint2_bitops_rotate_bitfield");
    run_comp_u32("cs_t2286_w60", 16, 16, 16, "2286_comp_int2_uint2_sat_hadd_absdiff_mulhi");
    run_comp_u32("cs_t2287_w60", 16, 16, 16, "2287_comp_int3_uint3_sat_hadd_absdiff_mulhi");
    run_comp_u32("cs_t2288_w60", 16, 16, 16, "2288_comp_min3_max3_median3_int_uint_vec23");
    run_comp_u32("cs_t2289_w60", 16, 16, 16, "2289_comp_float_rounding_suite_vec4");
    run_comp_u32("cs_t2290_w60", 16, 16, 16, "2290_comp_float_fma_fmod_fdim_copysign_vec4");
    run_comp_u32("cs_t2291_w60", 16, 16, 16, "2291_comp_float_frexp_ldexp_modf_vec2");
    run_comp_u32("cs_t2292_w60", 16, 16, 16, "2292_comp_float_classify_isnan_isinf_signbit");
    run_comp_u32("cs_t2293_w60", 16, 16, 16, "2293_comp_float_trig_sin_cos_tan_vec3");
    run_comp_u32("cs_t2294_w60", 16, 16, 16, "2294_comp_float_invtrig_asin_acos_atan2_vec2");
    run_comp_u32("cs_t2295_w60", 16, 16, 16, "2295_comp_float_hyperbolic_sinh_cosh_tanh_inv");
    run_comp_u32("cs_t2296_w60", 16, 16, 16, "2296_comp_float_exp_log_pow_sqrt_vec4");
    run_comp_u32("cs_t2297_w60", 16, 16, 16, "2297_comp_float_step_smoothstep_mix_saturate_vec4");
    run_comp_u32("cs_t2298_w60", 16, 16, 16, "2298_comp_float_geom_dot_cross_dist_reflect_refract");
    run_comp_u32("cs_t2299_w60", 16, 16, 16, "2299_comp_half_rounding_step_smoothstep_mix");
    run_comp_u32("cs_t2300_w60", 16, 16, 16, "2300_comp_bool_vec_any_all_select_not");
    run_fs("fs_t2301_w60", "2301_frag_dfdx_dfdy_fwidth_float_vec234");
    run_fs("fs_t2302_w60", "2302_frag_trig_exp_log_pow_grad");
    run_fs("fs_t2303_w60", "2303_frag_swizzle_write_masks_chain");
    run_fs("fs_t2304_w60", "2304_frag_int_uint_vec4_div_mod_shift");
    run_fs("fs_t2305_w60", "2305_frag_half4_fma_clamp_mix_dot");
    run_fs("fs_t2306_w60", "2306_frag_astype_float_uint_xor_pattern");
    run_fs("fs_t2307_w60", "2307_frag_min3_max3_median3_float_int");
    run_fs("fs_t2308_w60", "2308_frag_bitfield_popcnt_clz_ctz_rev");
}
