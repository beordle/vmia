// Wave 61 (auto-generated high-coverage Metal-vs-Vulkan differential tests)

static id<MTLTexture> make_rt_w61(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w61(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w61(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w61] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w61] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave61_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w61(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w61(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w61(rt, MTLClearColorMake(0,0,0,1))];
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


    run_comp_u32("cs_t2309_w61", 16, 16, 16, "2309_comp_mat_2x2_mul_trans_vec");
    run_comp_u32("cs_t2310_w61", 16, 16, 16, "2310_comp_mat_2x3_mul_trans_vec");
    run_comp_u32("cs_t2311_w61", 16, 16, 16, "2311_comp_mat_2x4_mul_trans_vec");
    run_comp_u32("cs_t2312_w61", 16, 16, 16, "2312_comp_mat_3x2_mul_trans_vec");
    run_comp_u32("cs_t2313_w61", 16, 16, 16, "2313_comp_mat_3x3_mul_trans_vec");
    run_comp_u32("cs_t2314_w61", 16, 16, 16, "2314_comp_mat_3x4_mul_trans_vec");
    run_comp_u32("cs_t2315_w61", 16, 16, 16, "2315_comp_mat_4x2_mul_trans_vec");
    run_comp_u32("cs_t2316_w61", 16, 16, 16, "2316_comp_mat_4x3_mul_trans_vec");
    run_comp_u32("cs_t2317_w61", 16, 16, 16, "2317_comp_mat_4x4_mul_trans_vec");
    run_comp_u32("cs_t2318_w61", 16, 16, 16, "2318_comp_half_mat_2x4_transpose_mul");
    run_comp_u32("cs_t2319_w61", 16, 16, 16, "2319_comp_half_mat_4x2_transpose_mul");
    run_comp_u32("cs_t2320_w61", 16, 16, 16, "2320_comp_half_mat_3x4_transpose_mul");
    run_comp_u32("cs_t2321_w61", 16, 16, 16, "2321_comp_half_mat_4x3_transpose_mul");
    run_comp_u32("cs_t2322_w61", 16, 16, 16, "2322_comp_const_mat2x2_mat3x3_luts");
    run_comp_u32("cs_t2323_w61", 16, 16, 16, "2323_comp_local_mat2x2_array_dynamic");
    run_comp_u32("cs_t2324_w61", 8, 8, 8, "2324_comp_tg_mat2x2_array_barrier");
    run_comp_u32("cs_t2325_w61", 16, 16, 16, "2325_comp_mat4x4_inverse_like_chain");
    // 2326: comp_device_packed_char_uchar_short_ushort_rw
    {
        typedef struct { int8_t pc3[3]; uint8_t p0; uint8_t puc3[3]; uint8_t p1; int16_t ps3[3]; uint16_t p2; uint16_t pus3[3]; uint16_t p3; } PNW61;
        PNW61 d[16];
        for (int i = 0; i < 16; ++i) {
            d[i] = (PNW61){{(int8_t)(i*5-40),(int8_t)(20-i),(int8_t)i},0,{(uint8_t)(i*10),(uint8_t)(250-i*8),(uint8_t)(i+5)},0,
                           {(int16_t)(i*300-2000),(int16_t)(1000-i*100),(int16_t)(i*50)},0,{(uint16_t)(i*500),(uint16_t)(30000-i*400),(uint16_t)(i*100)},0};
        }
        id<MTLBuffer> ib = [dev newBufferWithBytes:d length:sizeof(d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLComputePipelineState> cps = make_cps_w61(dev, lib, @"cs_t2326_w61");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2326_comp_device_packed_char_uchar_short_ushort_rw", ob, 16);
    }
    // 2327: comp_device_packed_float_half_int_uint3_rw
    {
        typedef struct { float pf3[3]; float p0; uint16_t ph3[3]; uint16_t p1; int32_t pi3[3]; int32_t p2; uint32_t pu3[3]; uint32_t p3; } PWW61;
        PWW61 d[16];
        for (int i = 0; i < 16; ++i) {
            d[i] = (PWW61){{i*0.25f, 1.5f, -0.5f}, 0.0f, {0x3C00, 0x3800, 0x4000}, 0, {i*10-50, i*3, -i*7}, 0, {(uint32_t)(i*11+1), (uint32_t)(i*17+3), 0x55AAu^(uint32_t)i}, 0};
        }
        id<MTLBuffer> ib = [dev newBufferWithBytes:d length:sizeof(d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLComputePipelineState> cps = make_cps_w61(dev, lib, @"cs_t2327_w61");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2327_comp_device_packed_float_half_int_uint3_rw", ob, 16);
    }
    run_comp_u32("cs_t2328_w61", 16, 16, 16, "2328_comp_cast_chain_float_half_int_uint_vec4");
    run_comp_u32("cs_t2329_w61", 16, 16, 16, "2329_comp_cast_chain_u32_i32_i64_u64_float");
    run_comp_u32("cs_t2330_w61", 16, 16, 16, "2330_comp_cast_subword_sign_zero_ext_vec4");
    run_comp_u32("cs_t2331_w61", 16, 16, 16, "2331_comp_astype_scalar_u32_f32_i32_h2_b4");
    run_comp_u32("cs_t2332_w61", 16, 16, 16, "2332_comp_astype_u64_i64_uint2_float2_short4");
    run_comp_u32("cs_t2333_w61", 16, 16, 32, "2333_comp_pack_unpack_unorm10a2_dyadic");
    run_comp_u32("cs_t2334_w61", 16, 16, 32, "2334_comp_pack_unpack_half_unorm2x16_snorm4x8");
    run_comp_u32("cs_t2335_w61", 16, 16, 16, "2335_comp_nested_struct_copy_and_array");
    run_comp_u32("cs_t2336_w61", 16, 16, 16, "2336_comp_const_struct_lut_array");
    run_comp_u32("cs_t2337_w61", 16, 16, 16, "2337_comp_local_struct_array_dynamic_idx");
    run_comp_u32("cs_t2338_w61", 16, 16, 16, "2338_comp_vec_shuffle_swizzle_construct_all");
    run_comp_u32("cs_t2339_w61", 16, 16, 32, "2339_comp_const_i64_u64_lut_arrays");
    run_fs("fs_t2340_w61", "2340_frag_mat2x2_3x3_4x4_chain");
    run_fs("fs_t2341_w61", "2341_frag_nonsq_mat_2x3_3x2_3x4_4x3");
    run_fs("fs_t2342_w61", "2342_frag_half_mat2x2_3x3_transpose");
    run_fs("fs_t2343_w61", "2343_frag_const_float4_int4_half4_luts");
    run_fs("fs_t2344_w61", "2344_frag_local_float4_array_dynamic");
    run_fs("fs_t2345_w61", "2345_frag_pack_unpack_snorm_unorm_visual");
    run_fs("fs_t2346_w61", "2346_frag_i64_hash_checkerboard");
    run_fs("fs_t2347_w61", "2347_frag_nested_struct_ret_helper");
    run_fs("fs_t2348_w61", "2348_frag_subword_char4_short4_color");
}
