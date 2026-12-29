// Wave 51 (1909..1948): 40 differential tests (1,960 total)

static id<MTLComputePipelineState> make_cpso_w51(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}

static void run_wave51_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W51(NAME, FN, SETUP_BLOCK) do { \
    if (!w_filter || strstr(NAME, w_filter)) { \
        id<MTLTexture> _rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1); \
        id<MTLRenderPipelineState> _pso = make_pso(dev, lib, @"vs_fullscreen", [NSString stringWithUTF8String:(FN)], MTLPixelFormatRGBA8Unorm, nil, nil); \
        id<MTLCommandBuffer> _cb = [queue commandBuffer]; \
        id<MTLRenderCommandEncoder> _enc = [_cb renderCommandEncoderWithDescriptor:make_rpd_clear(_rt, 0.05,0.05,0.1,1)]; \
        [_enc setRenderPipelineState:_pso]; \
        SETUP_BLOCK \
        [_enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; \
        [_enc endEncoding]; [_cb commit]; [_cb waitUntilCompleted]; \
        dump_tex2d_rgba8(out_dir, NAME, _rt, (uint32_t)W, (uint32_t)H); \
    } \
} while (0)

    // ---- 1909 & 1910: as_type bitcasts (short2/half2/short4/int2<->int64, half4/short4<->uint64) ----
    {
        uint32_t in_u[32];
        uint16_t hs[6] = {0x3400, 0x3800, 0xBC00, 0x4000, 0x7C00, 0xFC00}; // 0.25, 0.5, -1, 2, +Inf, -Inf
        for (int i = 0; i < 16; ++i) {
            in_u[i*2+0] = (uint32_t)hs[i % 6] | ((uint32_t)hs[(i+1) % 6] << 16u);
            in_u[i*2+1] = (uint32_t)hs[(i+2) % 6] | ((uint32_t)hs[(i+3) % 6] << 16u);
        }
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_u length:sizeof(in_u) options:MTLResourceStorageModeShared];
        if (!w_filter || strstr("1909_comp_astype_short2_half2_short4_int2_int64", w_filter)) {
            id<MTLBuffer> ob = [dev newBufferWithLength:16*6*4 options:MTLResourceStorageModeShared];
            id<MTLComputePipelineState> cp = make_cpso_w51(dev, lib, @"cs_astype_more_w51");
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cp]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "1909_comp_astype_short2_half2_short4_int2_int64", ob, 16*6);
        }
        if (!w_filter || strstr("1910_comp_astype_uint64_half4_and_short4", w_filter)) {
            id<MTLBuffer> ob = [dev newBufferWithLength:16*4*4 options:MTLResourceStorageModeShared];
            id<MTLComputePipelineState> cp = make_cpso_w51(dev, lib, @"cs_astype_64_subword_w51");
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cp]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "1910_comp_astype_uint64_half4_and_short4", ob, 16*4);
        }
    }

    // ---- 1911..1916: subword minmax, subword vec3, i64 bitops, i64 sat/absdiff, int vec div/shift, select mixed ----
    {
        struct { const char *name; NSString *fn; uint32_t words; } ccs[6] = {
            {"1911_comp_subword_vec_abs_min_max_clamp",          @"cs_subword_vec_minmax_w51", 16*4},
            {"1912_comp_subword_vec3_sat_mulhi_bitops",          @"cs_subword_vec3_ops_w51",   16*4},
            {"1913_comp_i64_rotate_revbits_clz_ctz_pop_bitfield",@"cs_i64_bitops_ext_w51",     16*5},
            {"1914_comp_i64_addsat_subsat_absdiff",              @"cs_i64_sat_absdiff_w51",    16*5},
            {"1915_comp_int_vec_div_rem_variable_shifts",        @"cs_int_vec_div_shift_w51",  16*4},
            {"1916_comp_select_i64_short4_char4_half3",          @"cs_select_mixed_w51",       16*4},
        };
        for (int i = 0; i < 6; ++i) {
            if (w_filter && !strstr(ccs[i].name, w_filter)) continue;
            id<MTLBuffer> ob = [dev newBufferWithLength:ccs[i].words*4 options:MTLResourceStorageModeShared];
            id<MTLComputePipelineState> cp = make_cpso_w51(dev, lib, ccs[i].fn);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, ccs[i].name, ob, ccs[i].words);
        }
    }

    // ---- 1917 & 1918: matrix arith & half trig all ----
    RUN_FSQ_W51("1917_frag_float_and_half_matrix_arith", "fs_mat_arith_w51", {});
    RUN_FSQ_W51("1918_frag_half_and_half_vec_trig_all", "fs_half_trig_all_w51", {});

    // ---- 1919: fp rounding modes on negative & half-way values ----
    if (!w_filter || strstr("1919_comp_fp_rounding_floor_ceil_round_rint_trunc_fract", w_filter)) {
        float vals[8] = {-2.5f, -1.5f, -0.5f, -0.25f, 0.25f, 0.5f, 1.5f, 2.5f};
        id<MTLBuffer> bi = [dev newBufferWithBytes:vals length:sizeof(vals) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:8*6*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w51(dev, lib, @"cs_fp_rounding_w51");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1919_comp_fp_rounding_floor_ceil_round_rint_trunc_fract", ob, 8*6);
    }

    // ---- 1920: Mixed-type struct SSBO writes ----
    if (!w_filter || strstr("1920_comp_mixed_type_struct_ssbo_writes", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:16*20 options:MTLResourceStorageModeShared]; // 5 words * 16
        memset([ob contents], 0, 16*20);
        id<MTLComputePipelineState> cp = make_cpso_w51(dev, lib, @"cs_mix_struct_write_w51");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1920_comp_mixed_type_struct_ssbo_writes", ob, 16*5);
    }

    // ---- 1921..1925: local struct arr, local mat2 arr, tg fvec234, tg ivec24, const subword LUTs ----
    RUN_FSQ_W51("1921_frag_local_struct_array_dyn_idx_and_update", "fs_local_struct_arr_w51", {});
    RUN_FSQ_W51("1922_frag_local_float2x2_matrix_array_dyn_idx", "fs_local_mat2_arr_w51", {});
    if (!w_filter || strstr("1923_comp_threadgroup_float2_float3_float4_arrays", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:16*3*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w51(dev, lib, @"cs_tg_fvec234_w51");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1923_comp_threadgroup_float2_float3_float4_arrays", ob, 16*3);
    }
    if (!w_filter || strstr("1924_comp_threadgroup_int2_and_uint4_arrays", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:16*2*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w51(dev, lib, @"cs_tg_ivec24_w51");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1924_comp_threadgroup_int2_and_uint4_arrays", ob, 16*2);
    }
    RUN_FSQ_W51("1925_frag_const_half4_short4_uchar4_static_luts", "fs_const_subword_luts_w51", {});

    // ---- 1926: Vertex shader function constants ----
    if (!w_filter || strstr("1926_vert_function_constants_scale_offset_swizzle", w_filter)) {
        MTLFunctionConstantValues *fcv1 = [MTLFunctionConstantValues new];
        float s1 = 0.55f, o1 = -0.45f; bool sw1 = false;
        [fcv1 setConstantValue:&s1 type:MTLDataTypeFloat atIndex:510];
        [fcv1 setConstantValue:&o1 type:MTLDataTypeFloat atIndex:511];
        [fcv1 setConstantValue:&sw1 type:MTLDataTypeBool atIndex:512];
        MTLFunctionConstantValues *fcv2 = [MTLFunctionConstantValues new];
        float s2 = 0.55f, o2 =  0.45f; bool sw2 = true;
        [fcv2 setConstantValue:&s2 type:MTLDataTypeFloat atIndex:510];
        [fcv2 setConstantValue:&o2 type:MTLDataTypeFloat atIndex:511];
        [fcv2 setConstantValue:&sw2 type:MTLDataTypeBool atIndex:512];
        NSError *err = nil;
        MTLRenderPipelineDescriptor *p1 = [MTLRenderPipelineDescriptor new];
        p1.vertexFunction = [lib newFunctionWithName:@"vs_func_const_w51" constantValues:fcv1 error:&err];
        p1.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"]; p1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        MTLRenderPipelineDescriptor *p2 = [MTLRenderPipelineDescriptor new];
        p2.vertexFunction = [lib newFunctionWithName:@"vs_func_const_w51" constantValues:fcv2 error:&err];
        p2.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"]; p2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:p1 error:&err];
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:p2 error:&err];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.06,0.06,0.1,1)];
        [enc setRenderPipelineState:pso1]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setRenderPipelineState:pso2]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1926_vert_function_constants_scale_offset_swizzle", rt, W, H);
    }

    // ---- 1927: [[early_fragment_tests]] with atomic counter + depth test ----
    if (!w_filter || strstr("1927_frag_early_fragment_tests_atomic_counter_and_depth", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLBuffer> cnt = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        memset([cnt contents], 0, 4);
        MTLRenderPipelineDescriptor *p1 = [MTLRenderPipelineDescriptor new];
        p1.vertexFunction = [lib newFunctionWithName:@"vs_strip_w47"]; p1.fragmentFunction = [lib newFunctionWithName:@"fs_strip_w47"];
        p1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; p1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        MTLRenderPipelineDescriptor *p2 = [MTLRenderPipelineDescriptor new];
        p2.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; p2.fragmentFunction = [lib newFunctionWithName:@"fs_early_z_atomic_w51"];
        p2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; p2.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:p1 error:&err];
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:p2 error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setDepthStencilState:dss];
        // Occlude left half at z=0.2 (vs_fullscreen is at z=0.0? Wait: check vs_fullscreen z=0.0! Use clearDepth=0.5 & Greater!)
        // Actually set left half z=0.2, then test Greater with clearDepth=0.5? No: vs_fullscreen has z=0.0, so clearDepth=0.5, occlude left half at z=0.0 with Always, then test Less (0.0 < 0.0 is false on left, 0.0 < 0.5 is true on right!)
        MTLDepthStencilDescriptor *ds1 = [MTLDepthStencilDescriptor new]; ds1.depthCompareFunction = MTLCompareFunctionAlways; ds1.depthWriteEnabled = YES;
        [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:ds1]];
        [enc setRenderPipelineState:pso1];
        float uL[7] = {-1.0f, 0.0f, 0.0f, 0.8f,0.2f,0.2f,0};
        [enc setVertexBytes:uL length:sizeof(uL) atIndex:0]; [enc setFragmentBytes:uL length:sizeof(uL) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthStencilState:dss]; // Less: passes ONLY right half (0.0 < 1.0), fails left half (0.0 < 0.0)!
        [enc setRenderPipelineState:pso2]; [enc setFragmentBuffer:cnt offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1927_frag_early_fragment_tests_atomic_counter_and_depth", cnt, 1);
    }

    // ---- 1928: Depth-only render pass + depth2d::read() ----
    if (!w_filter || strstr("1928_depth_only_render_pass_and_depth2d_read", w_filter)) {
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_depth_only_w51"];
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:dsd]];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W51("1928_depth_only_render_pass_and_depth2d_read", "fs_depth_read_w51", {
            [_enc setFragmentTexture:dt atIndex:0];
        });
    }

    // ---- 1929: Float3 + Int2/3/4 + UInt2/3/4 vertex attributes ----
    if (!w_filter || strstr("1929_vert_float3_int234_uint234_vertex_attrs", w_filter)) {
        typedef struct { float pos[3]; int32_t i2[2]; int32_t i3[3]; int32_t i4[4]; uint32_t u2[2]; uint32_t u3[3]; uint32_t u4[4]; } IV51;
        IV51 vs[6] = {
            {{-0.85f,-0.85f,0.2f}, {-40,0}, {0,-20,0}, {0,0,10,0},  {10,0}, {0,20,0}, {0,0,0,30}},
            {{ 0.85f,-0.85f,0.8f}, { 80,0}, {0, 60,0}, {0,0,50,0},  {90,0}, {0,80,0}, {0,0,0,100}},
            {{-0.85f, 0.85f,0.5f}, { 20,0}, {0, 10,0}, {0,0,30,0},  {40,0}, {0,50,0}, {0,0,0,60}},
            {{ 0.85f,-0.85f,0.8f}, { 80,0}, {0, 60,0}, {0,0,50,0},  {90,0}, {0,80,0}, {0,0,0,100}},
            {{ 0.85f, 0.85f,0.9f}, { 90,0}, {0, 70,0}, {0,0,60,0}, {100,0}, {0,90,0}, {0,0,0,110}},
            {{-0.85f, 0.85f,0.5f}, { 20,0}, {0, 10,0}, {0,0,30,0},  {40,0}, {0,50,0}, {0,0,0,60}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = offsetof(IV51, pos); vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatInt2;   vd.attributes[1].offset = offsetof(IV51, i2);  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatInt3;   vd.attributes[2].offset = offsetof(IV51, i3);  vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatInt4;   vd.attributes[3].offset = offsetof(IV51, i4);  vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatUInt2;  vd.attributes[4].offset = offsetof(IV51, u2);  vd.attributes[4].bufferIndex = 0;
        vd.attributes[5].format = MTLVertexFormatUInt3;  vd.attributes[5].offset = offsetof(IV51, u3);  vd.attributes[5].bufferIndex = 0;
        vd.attributes[6].format = MTLVertexFormatUInt4;  vd.attributes[6].offset = offsetof(IV51, u4);  vd.attributes[6].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(IV51);
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_intvec_vattr_w51", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1929_vert_float3_int234_uint234_vertex_attrs", rt, W, H);
    }

    // ---- 1930 & 1931: 2/4-comp 8/16-bit unnormalized & normalized vertex attributes ----
    {
        typedef struct __attribute__((packed)) {
            float pos[2]; uint8_t u8_2[2]; int8_t s8_2[2]; uint8_t u8_4[4]; int8_t s8_4[4];
            uint16_t u16_2[2]; int16_t s16_2[2]; uint16_t u16_4[4]; int16_t s16_4[4];
        } S24;
        S24 vs[6] = {
            {{-0.85f,-0.85f},{30,0},{0,-90},{0,0,40,0},{0,0,0,-80},{10000,0},{0,-20000},{0,0,0,12000},{0,0,-18000,0}},
            {{ 0.85f,-0.85f},{230,0},{0,95},{0,0,220,0},{0,0,0,90},{58000,0},{0, 26000},{0,0,0,55000},{0,0, 24000,0}},
            {{-0.85f, 0.85f},{120,0},{0,20},{0,0,140,0},{0,0,0,30},{32000,0},{0,  4000},{0,0,0,30000},{0,0,  6000,0}},
            {{ 0.85f,-0.85f},{230,0},{0,95},{0,0,220,0},{0,0,0,90},{58000,0},{0, 26000},{0,0,0,55000},{0,0, 24000,0}},
            {{ 0.85f, 0.85f},{250,0},{0,120},{0,0,250,0},{0,0,0,120},{64000,0},{0,31000},{0,0,0,64000},{0,0,31000,0}},
            {{-0.85f, 0.85f},{120,0},{0,20},{0,0,140,0},{0,0,0,30},{32000,0},{0,  4000},{0,0,0,30000},{0,0,  6000,0}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        if (!w_filter || strstr("1930_vert_all_8_2comp_4comp_int_vertex_attrs", w_filter)) {
            MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
            vd.attributes[0].format = MTLVertexFormatFloat2;  vd.attributes[0].offset = offsetof(S24, pos);   vd.attributes[0].bufferIndex = 0;
            vd.attributes[1].format = MTLVertexFormatUChar2;  vd.attributes[1].offset = offsetof(S24, u8_2);  vd.attributes[1].bufferIndex = 0;
            vd.attributes[2].format = MTLVertexFormatChar2;   vd.attributes[2].offset = offsetof(S24, s8_2);  vd.attributes[2].bufferIndex = 0;
            vd.attributes[3].format = MTLVertexFormatUChar4;  vd.attributes[3].offset = offsetof(S24, u8_4);  vd.attributes[3].bufferIndex = 0;
            vd.attributes[4].format = MTLVertexFormatChar4;   vd.attributes[4].offset = offsetof(S24, s8_4);  vd.attributes[4].bufferIndex = 0;
            vd.attributes[5].format = MTLVertexFormatUShort2; vd.attributes[5].offset = offsetof(S24, u16_2); vd.attributes[5].bufferIndex = 0;
            vd.attributes[6].format = MTLVertexFormatShort2;  vd.attributes[6].offset = offsetof(S24, s16_2); vd.attributes[6].bufferIndex = 0;
            vd.attributes[7].format = MTLVertexFormatUShort4; vd.attributes[7].offset = offsetof(S24, u16_4); vd.attributes[7].bufferIndex = 0;
            vd.attributes[8].format = MTLVertexFormatShort4;  vd.attributes[8].offset = offsetof(S24, s16_4); vd.attributes[8].bufferIndex = 0;
            vd.layouts[0].stride = sizeof(S24);
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_sub24_vattr_w51", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, vd, nil);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "1930_vert_all_8_2comp_4comp_int_vertex_attrs", rt, W, H);
        }
        if (!w_filter || strstr("1931_vert_all_8_2comp_4comp_norm_vertex_attrs", w_filter)) {
            MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
            vd.attributes[0].format = MTLVertexFormatFloat2;            vd.attributes[0].offset = offsetof(S24, pos);   vd.attributes[0].bufferIndex = 0;
            vd.attributes[1].format = MTLVertexFormatUChar2Normalized;  vd.attributes[1].offset = offsetof(S24, u8_2);  vd.attributes[1].bufferIndex = 0;
            vd.attributes[2].format = MTLVertexFormatChar2Normalized;   vd.attributes[2].offset = offsetof(S24, s8_2);  vd.attributes[2].bufferIndex = 0;
            vd.attributes[3].format = MTLVertexFormatUChar4Normalized;  vd.attributes[3].offset = offsetof(S24, u8_4);  vd.attributes[3].bufferIndex = 0;
            vd.attributes[4].format = MTLVertexFormatChar4Normalized;   vd.attributes[4].offset = offsetof(S24, s8_4);  vd.attributes[4].bufferIndex = 0;
            vd.attributes[5].format = MTLVertexFormatUShort2Normalized; vd.attributes[5].offset = offsetof(S24, u16_2); vd.attributes[5].bufferIndex = 0;
            vd.attributes[6].format = MTLVertexFormatShort2Normalized;  vd.attributes[6].offset = offsetof(S24, s16_2); vd.attributes[6].bufferIndex = 0;
            vd.attributes[7].format = MTLVertexFormatUShort4Normalized; vd.attributes[7].offset = offsetof(S24, u16_4); vd.attributes[7].bufferIndex = 0;
            vd.attributes[8].format = MTLVertexFormatShort4Normalized;  vd.attributes[8].offset = offsetof(S24, s16_4); vd.attributes[8].bufferIndex = 0;
            vd.layouts[0].stride = sizeof(S24);
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_sub24n_vattr_w51", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, vd, nil);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "1931_vert_all_8_2comp_4comp_norm_vertex_attrs", rt, W, H);
        }
    }

    // ---- 1932: Non-indexed indirect draw (offset=16, GPU-filled) ----
    if (!w_filter || strstr("1932_vert_draw_nonindexed_indirect_offset_16_gpu_filled", w_filter)) {
        typedef struct { float pos[2]; float col[2]; } V48;
        V48 vs[8] = {
            {{0,0},{0,0}}, {{0,0},{0,0}}, // skipped via vertexStart=2
            {{-0.2f,-0.5f},{0.9f,0.2f}}, {{0.2f,-0.5f},{0.2f,0.9f}}, {{-0.2f,0.5f},{0.3f,0.4f}},
            {{ 0.2f,-0.5f},{0.2f,0.9f}}, {{0.2f, 0.5f},{0.9f,0.9f}}, {{-0.2f,0.5f},{0.3f,0.4f}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ind = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        memset([ind contents], 0, 32);
        id<MTLComputePipelineState> cp = make_cpso_w51(dev, lib, @"cs_fill_draw_ind_w51");
        id<MTLRenderPipelineState> rp = make_pso(dev, lib, @"vs_ind_off_w47", @"fs_int3_vattr_w47", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ind offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [re setRenderPipelineState:rp]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ind indirectBufferOffset:16];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1932_vert_draw_nonindexed_indirect_offset_16_gpu_filled", rt, W, H);
    }

    // ---- 1933..1935: 4x scissor mid-pass, 4x viewport mid-pass, cull Front vs Back toggle ----
    if (!w_filter || strstr("1933_rp_scissor_changed_4_times_mid_pass", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_solid_col_w49", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0,0,0,1)];
        [enc setRenderPipelineState:pso];
        MTLScissorRect scs[4] = {{0,0,32,32},{32,0,32,32},{0,32,32,32},{32,32,32,32}};
        float cols[4][4] = {{0.9f,0.2f,0.2f,1},{0.2f,0.9f,0.2f,1},{0.2f,0.3f,0.95f,1},{0.9f,0.85f,0.2f,1}};
        for (int i = 0; i < 4; ++i) {
            [enc setScissorRect:scs[i]]; [enc setFragmentBytes:cols[i] length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1933_rp_scissor_changed_4_times_mid_pass", rt, W, H);
    }

    if (!w_filter || strstr("1934_rp_viewport_changed_4_times_mid_pass", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_r8_rg8_rt_w47", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0,0,0,1)];
        [enc setRenderPipelineState:pso];
        MTLViewport vps[4] = {{0,0,32,32,0,1},{32,0,32,32,0,1},{0,32,32,32,0,1},{32,32,32,32,0,1}};
        for (int i = 0; i < 4; ++i) {
            [enc setViewport:vps[i]];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1934_rp_viewport_changed_4_times_mid_pass", rt, W, H);
    }

    if (!w_filter || strstr("1935_rp_cull_mode_front_vs_back_toggle", w_filter)) {
        float tri[12] = {-0.9f,-0.7f, -0.1f,-0.7f, -0.5f,0.7f,  0.1f,-0.7f, 0.5f,0.7f, 0.9f,-0.7f};
        id<MTLBuffer> vb = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_winding_w48", @"fs_winding_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.08,0.08,0.12,1)];
        [enc setRenderPipelineState:pso]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        MTLScissorRect topS = {0,0,W,H/2}, botS = {0,H/2,W,H/2};
        [enc setScissorRect:topS]; [enc setCullMode:MTLCullModeBack];  [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setScissorRect:botS]; [enc setCullMode:MTLCullModeFront]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1935_rp_cull_mode_front_vs_back_toggle", rt, W, H);
    }

    // ---- 1936 & 1937: Compute read_write R32F/RG32F/RGBA32F and R16F/RG16F ----
    if (!w_filter || strstr("1936_comp_read_write_r32f_rg32f_rgba32f_inplace", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Float,    8, 8, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG32Float,   8, 8, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA32Float, 8, 8, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        float p0[64], p1[128], p2[256];
        for (int i = 0; i < 64; ++i) { p0[i]=0.2f; p1[i*2]=0.3f; p1[i*2+1]=0.2f; p2[i*4]=0.1f; p2[i*4+1]=0.2f; p2[i*4+2]=0.25f; p2[i*4+3]=1.0f; }
        [t0 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:p0 bytesPerRow:32];
        [t1 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        [t2 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:p2 bytesPerRow:128];
        id<MTLComputePipelineState> cp = make_cpso_w51(dev, lib, @"cs_rw_3f32_w51");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1]; [ce setTexture:t2 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W51("1936_comp_read_write_r32f_rg32f_rgba32f_inplace", "fs_f32_blend_comp_w48", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentTexture:t2 atIndex:2];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    if (!w_filter || strstr("1937_comp_read_write_r16f_and_rg16f_inplace", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Float,  8, 8, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Float, 8, 8, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        uint16_t p0[64], p1[128];
        for (int i = 0; i < 64; ++i) { p0[i]=0x3400; p1[i*2]=0x3400; p1[i*2+1]=0x3000; }
        [t0 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:p0 bytesPerRow:16];
        [t1 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:p1 bytesPerRow:32];
        id<MTLComputePipelineState> cp = make_cpso_w51(dev, lib, @"cs_rw_2f16_w51");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W51("1937_comp_read_write_r16f_and_rg16f_inplace", "fs_r8_rg8_comp_w47", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1938: Compute write() into texture2d_array R32Float & RGBA32Float ----
    if (!w_filter || strstr("1938_comp_write_tex2d_array_r32f_rgba32f_then_read", w_filter)) {
        MTLTextureDescriptor *d0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:8 height:8 mipmapped:NO];
        d0.textureType = MTLTextureType2DArray; d0.arrayLength = 3; d0.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:8 height:8 mipmapped:NO];
        d1.textureType = MTLTextureType2DArray; d1.arrayLength = 3; d1.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:d0], t1 = [dev newTextureWithDescriptor:d1];
        id<MTLComputePipelineState> cp = make_cpso_w51(dev, lib, @"cs_write_2da_f32_w51");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,3) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W51("1938_comp_write_tex2d_array_r32f_rgba32f_then_read", "fs_read_2da_f32_w51", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1939 & 1940: generateMipmaps on 3D & Cube RGBA16Float textures ----
    if (!w_filter || strstr("1939_blit_generate_mipmaps_3d_rgba16float", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA16Float;
        td.width=8; td.height=8; td.depth=4; td.mipmapLevelCount=3;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cp = make_cpso_w51(dev, lib, @"cs_write_3d_f16_w51");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t3 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,8,4)];
        [ce endEncoding];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:t3]; [bl endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W51("1939_blit_generate_mipmaps_3d_rgba16float", "fs_sample_3d_mip1_w51", {
            [_enc setFragmentTexture:t3 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    if (!w_filter || strstr("1940_blit_generate_mipmaps_cube_rgba16float", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float size:16 mipmapped:YES];
        td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint16_t hs[4] = {0x3C00, 0x3800, 0x3400, 0x3000};
        for (int f = 0; f < 6; ++f) {
            uint16_t px[16*16*4];
            for (int i = 0; i < 256; ++i) { px[i*4+0]=hs[f&3]; px[i*4+1]=hs[(f+1)&3]; px[i*4+2]=hs[(f+2)&3]; px[i*4+3]=0x3C00; }
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:16*8 bytesPerImage:16*16*8];
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:tc]; [bl endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W51("1940_blit_generate_mipmaps_cube_rgba16float", "fs_cube_mips_w47", {
            [_enc setFragmentTexture:tc atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1941 & 1942: Pixel format reinterpret view & custom MTLTextureSwizzleChannels view ----
    if (!w_filter || strstr("1941_tex_view_reinterpret_rgba8unorm_as_r32uint", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
        uint8_t px[8*8*4];
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            int k = (y*8+x)*4; px[k+0]=(uint8_t)(x*32+16); px[k+1]=(uint8_t)(y*32+16); px[k+2]=180; px[k+3]=255;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];
        id<MTLTexture> vu = [t newTextureViewWithPixelFormat:MTLPixelFormatR32Uint];
        RUN_FSQ_W51("1941_tex_view_reinterpret_rgba8unorm_as_r32uint", "fs_reinterpret_u32_w51", {
            [_enc setFragmentTexture:vu atIndex:0];
        });
    }

    if (!w_filter || strstr("1942_tex_view_custom_swizzle_bgra_rrra_01gb", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[8*8*4];
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            int k = (y*8+x)*4; px[k+0]=(uint8_t)(x*32+16); px[k+1]=(uint8_t)(y*32+16); px[k+2]=210; px[k+3]=255;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];
        MTLTextureSwizzleChannels sw0 = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha);
        MTLTextureSwizzleChannels sw1 = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleZero, MTLTextureSwizzleOne, MTLTextureSwizzleGreen, MTLTextureSwizzleAlpha);
        id<MTLTexture> v0 = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(0,1) swizzle:sw0];
        id<MTLTexture> v1 = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(0,1) swizzle:sw1];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W51("1942_tex_view_custom_swizzle_bgra_rrra_01gb", "fs_srgb_comp_w48", {
            [_enc setFragmentTexture:v0 atIndex:0]; [_enc setFragmentTexture:v1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1943 & 1944: Blit copyFromTexture:toBuffer: from 2DArray/Cube and 3D ----
    if (!w_filter || strstr("1943_blit_tex2d_array_and_cube_to_buffer", w_filter)) {
        MTLTextureDescriptor *tda = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:4 height:4 mipmapped:NO];
        tda.textureType = MTLTextureType2DArray; tda.arrayLength = 2; tda.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:tda];
        MTLTextureDescriptor *tdc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatR32Uint size:4 mipmapped:NO];
        tdc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:tdc];
        uint32_t p[16];
        for (int s = 0; s < 2; ++s) { for (int i=0;i<16;++i) p[i]=(uint32_t)(0x100u+s*0x100u+i); [ta replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 slice:s withBytes:p bytesPerRow:16 bytesPerImage:64]; }
        for (int f = 0; f < 6; ++f) { for (int i=0;i<16;++i) p[i]=(uint32_t)(0x1000u+f*0x100u+i); [tc replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 slice:f withBytes:p bytesPerRow:16 bytesPerImage:64]; }
        id<MTLBuffer> db = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        memset([db contents], 0, 32*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:ta sourceSlice:1 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,4,1) toBuffer:db destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:64];
        [bl copyFromTexture:tc sourceSlice:3 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,4,1) toBuffer:db destinationOffset:64 destinationBytesPerRow:16 destinationBytesPerImage:64];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1943_blit_tex2d_array_and_cube_to_buffer", db, 32);
    }

    if (!w_filter || strstr("1944_blit_tex3d_to_buffer", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatR32Uint; td.width=4; td.height=4; td.depth=4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        uint32_t p[64]; for (int i = 0; i < 64; ++i) p[i] = (uint32_t)(0x5000u + i * 17u);
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:0 slice:0 withBytes:p bytesPerRow:16 bytesPerImage:64];
        id<MTLBuffer> db = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset([db contents], 0, 64*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:t3 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,4,4) toBuffer:db destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:64];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1944_blit_tex3d_to_buffer", db, 64);
    }

    // ---- 1945..1947: 3D dispatch builtins, 4-thread simd_sum/prefix, quad int/uint ----
    if (!w_filter || strstr("1945_comp_3d_dispatch_builtins_tgpos_tpg_tpt_lidx", w_filter)) {
        uint32_t n = 3*2*2 * 2*2*2; // 96
        id<MTLBuffer> ob = [dev newBufferWithLength:n*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w51(dev, lib, @"cs_3d_dispatch_builtins_w51");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(3,2,2) threadsPerThreadgroup:MTLSizeMake(2,2,2)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1945_comp_3d_dispatch_builtins_tgpos_tpg_tpt_lidx", ob, n);
    }

    if (!w_filter || strstr("1946_comp_simd_sum_prod_prefix_4threads", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:4*6*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w51(dev, lib, @"cs_simd_sum_prefix_4t_w51");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1946_comp_simd_sum_prod_prefix_4threads", ob, 4*6);
    }

    if (!w_filter || strstr("1947_comp_quad_shuffle_broadcast_sum_prod_int_uint", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:16*6*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w51(dev, lib, @"cs_quad_int_uint_w51");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1947_comp_quad_shuffle_broadcast_sum_prod_int_uint", ob, 16*6);
    }

    // ---- 1948: E2E compute ray-sphere + checkerboard ground plane -> fragment gamma encode ----
    if (!w_filter || strstr("1948_e2e_compute_raytrace_sphere_checker_to_gamma", w_filter)) {
        id<MTLTexture> hdr = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLComputePipelineState> cp = make_cpso_w51(dev, lib, @"cs_raytrace_sphere_w51");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:hdr atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(W/8, H/8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W51("1948_e2e_compute_raytrace_sphere_checker_to_gamma", "fs_gamma_encode_w51", {
            [_enc setFragmentTexture:hdr atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

#undef RUN_FSQ_W51
}
