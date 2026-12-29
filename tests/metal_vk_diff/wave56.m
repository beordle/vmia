// Wave 56 (2109..2148, 2160 TOTAL)

static id<MTLTexture> make_rt_w56(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w56(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w56(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w56] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w56] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave56_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;

    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, id<MTLBuffer>, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, id<MTLBuffer> in_buf, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w56(dev, lib, [NSString stringWithUTF8String:fn]);
        if (!cps) return;
        id<MTLBuffer> ob = [dev newBufferWithLength:out_u32s * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, out_u32s * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        if (in_buf) { [ce setBuffer:in_buf offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1]; }
        else { [ce setBuffer:ob offset:0 atIndex:0]; }
        [ce dispatchThreads:MTLSizeMake(n_threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg_x, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, name, ob, out_u32s);
    };
    void (^run_fs)(const char *, const char *) = ^(const char *fn, const char *name) {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", [NSString stringWithUTF8String:fn],
                                                  MTLPixelFormatRGBA8Unorm, nil, nil);
        if (!pso) return;
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, name, 4);
    };
    id<MTLSamplerState> (^mk_smp)(MTLSamplerMinMagFilter, MTLSamplerMipFilter, MTLSamplerAddressMode) =
        ^(MTLSamplerMinMagFilter flt, MTLSamplerMipFilter mip, MTLSamplerAddressMode addr) {
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = flt; sd.magFilter = flt; sd.mipFilter = mip;
        sd.sAddressMode = addr; sd.tAddressMode = addr; sd.rAddressMode = addr;
        return [dev newSamplerStateWithDescriptor:sd];
    };

    // 2109..2113: Fragment & compute float/half math, derivatives, rounding, minmax3
    run_fs("fs_deriv_f32_half_w56", "2109_frag_dfdx_dfdy_fwidth_f32_and_half");
    run_fs("fs_half_math_mix_w56", "2110_frag_half_fma_mix_smoothstep_fract_fmod_modf");
    run_fs("fs_half_trig_hyp_w56", "2111_frag_half_sincos_asin_acos_atan2_sinh_cosh_tanh");
    run_fs("fs_exp_log_pow_f32_half_w56", "2112_frag_pow_powr_exp10_log10_sqrt_rsqrt_f32_half");
    run_comp_u32("cs_fp_round_minmax3_w56", 16, 16, 16 * 4, nil, "2113_comp_ceil_floor_trunc_rint_round_copysign_minmax3");

    // 2114: isfinite, isinf, isnan, isnormal, signbit on float & half
    {
        const uint32_t bits[8] = {
            0x00000000u, // +0.0
            0x80000000u, // -0.0
            0x3F800000u, // +1.0
            0xBF800000u, // -1.0
            0x7F800000u, // +Inf
            0xFF800000u, // -Inf
            0x7FC00000u, // +NaN
            0x42C80000u, // +100.0
        };
        id<MTLBuffer> ib = [dev newBufferWithBytes:bits length:sizeof(bits) options:MTLResourceStorageModeShared];
        run_comp_u32("cs_fp_classify_w56", 8, 8, 8, ib, "2114_comp_isfinite_isinf_isnan_isnormal_signbit_f32_half");
    }

    // 2115..2118
    run_fs("fs_fast_precise_math_w56", "2115_frag_fast_and_precise_math_namespace");
    run_comp_u32("cs_select_all_vec_types_w56", 16, 16, 16 * 6, nil, "2116_comp_select_bool4_all_vec_types");
    run_comp_u32("cs_vec_rel_all_any_w56", 16, 16, 16, nil, "2117_comp_vec_rel_ops_all_any_bool234");
    run_comp_u32("cs_as_type_bitcasts_w56", 16, 16, 16 * 6, nil, "2118_comp_as_type_bitcasts_all_widths");

    // 2119: device atomic_int full suite with negative values
    {
        int32_t init_v[8] = { 0, 1000, 100000, -100000, 0x7FFFFFFF, 0, 0, 0 };
        id<MTLBuffer> ab = [dev newBufferWithBytes:init_v length:sizeof(init_v) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w56(dev, lib, @"cs_dev_atomic_int_all_w56");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ab offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2119_comp_dev_atomic_int_signed_all_ops", ab, 8);
    }

    // 2120: threadgroup atomic_int full suite with negative values
    run_comp_u32("cs_tg_atomic_int_all_w56", 16, 16, 8, nil, "2120_comp_tg_atomic_int_signed_all_ops");

    // 2121: [[function_constant]] of all types + is_function_constant_defined
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b = true; int32_t iv = -42; uint32_t uv = 321; float fv = 2.5f;
        uint16_t hv = 0x3E00u; /* half 1.5 */ int16_t sv = -120; uint8_t bv = 199;
        [fcv setConstantValue:&b  type:MTLDataTypeBool   atIndex:560];
        [fcv setConstantValue:&iv type:MTLDataTypeInt    atIndex:561];
        [fcv setConstantValue:&uv type:MTLDataTypeUInt   atIndex:562];
        [fcv setConstantValue:&fv type:MTLDataTypeFloat  atIndex:563];
        [fcv setConstantValue:&hv type:MTLDataTypeHalf   atIndex:564];
        [fcv setConstantValue:&sv type:MTLDataTypeShort  atIndex:565];
        [fcv setConstantValue:&bv type:MTLDataTypeUChar  atIndex:566];
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_func_const_all_types_w56" constantValues:fcv error:nil];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:nil];
        id<MTLBuffer> ob = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 16 * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2121_comp_func_const_all_types_and_is_defined", ob, 16);
    }

    // 2122: [[function_constant]] in both VS and FS of same render pipeline
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        float sc = 0.75f, tn = 0.8f;
        [fcv setConstantValue:&sc type:MTLDataTypeFloat atIndex:570];
        [fcv setConstantValue:&tn type:MTLDataTypeFloat atIndex:571];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fc_scale_w56" constantValues:fcv error:nil];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_fc_tint_w56" constantValues:fcv error:nil];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2122_rp_func_const_in_both_vs_and_fs", 4);
    }

    // 2123: 3D threadgroup dispatch (4x4x4 tgsz, 2x2x2 ntgs = 512 threads)
    {
        id<MTLComputePipelineState> cps = make_cps_w56(dev, lib, @"cs_3d_dispatch_builtins_w56");
        id<MTLBuffer> ob = [dev newBufferWithLength:512 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 512 * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2, 2, 2) threadsPerThreadgroup:MTLSizeMake(4, 4, 4)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2123_comp_3d_dispatch_all_builtins_512", ob, 512);
    }

    // 2124: Two dynamic threadgroup memory buffers ([[threadgroup(0)]] & [[threadgroup(1)]])
    {
        id<MTLComputePipelineState> cps = make_cps_w56(dev, lib, @"cs_two_dyn_tg_bufs_w56");
        id<MTLBuffer> ob = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 32 * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce setThreadgroupMemoryLength:16 * 4 atIndex:0];
        [ce setThreadgroupMemoryLength:16 * 4 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2124_comp_two_dynamic_threadgroup_buffers", ob, 32);
    }

    // 2125 & 2126: simd_prefix float/half & quad_prefix float/int/uint
    run_comp_u32("cs_simd_prefix_f32_half_w56", 4, 4, 4 * 5, nil, "2125_comp_simd_prefix_sum_prod_f32_half");
    run_comp_u32("cs_quad_prefix_all_w56", 16, 16, 16 * 5, nil, "2126_comp_quad_prefix_sum_prod_all_types");

    // 2127: Compute indirect dispatch at offset 16
    {
        id<MTLComputePipelineState> c0 = make_cps_w56(dev, lib, @"cs_gen_dispatch_w56");
        id<MTLComputePipelineState> c1 = make_cps_w56(dev, lib, @"cs_indirect_fill_w56");
        id<MTLBuffer> args = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob   = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        memset(args.contents, 0, 32); memset(ob.contents, 0, 16 * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:c0]; [ce setBuffer:args offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce setComputePipelineState:c1]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:args indirectBufferOffset:16 threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2127_comp_indirect_dispatch_offset16", ob, 16);
    }

    // 2128: packed_float3/int3/short3/uchar3/half3 device struct R/W
    {
        typedef struct __attribute__((packed)) {
            float pf[3]; int32_t pi[3]; int16_t ps[3]; uint8_t pb[3]; uint16_t ph[3];
        } PackedHostW56;
        // Metal aligns each field to its element alignment (4,4,2,1,2) -> size 12+12+6+3+1pad+6 = 40 bytes
        typedef struct {
            float pf[3]; int32_t pi[3]; int16_t ps[3]; uint8_t pb[3]; uint8_t pad0; uint16_t ph[3]; uint16_t pad1;
        } AlignedPackedHostW56;
        (void)sizeof(PackedHostW56);
        AlignedPackedHostW56 recs[8];
        memset(recs, 0, sizeof(recs));
        const uint16_t hvals[4] = { 0x3800u, 0x3C00u, 0x3E00u, 0x4000u }; // 0.5, 1.0, 1.5, 2.0
        for (int i = 0; i < 8; ++i) {
            recs[i].pf[0] = (float)i * 0.5f; recs[i].pf[1] = 1.25f; recs[i].pf[2] = 2.0f - (float)i * 0.25f;
            recs[i].pi[0] = i * 10 - 30; recs[i].pi[1] = 50 - i * 7; recs[i].pi[2] = i * 3;
            recs[i].ps[0] = (int16_t)(i * 20 - 60); recs[i].ps[1] = (int16_t)(40 - i * 5); recs[i].ps[2] = (int16_t)(i * 9);
            recs[i].pb[0] = (uint8_t)(i * 25 + 10); recs[i].pb[1] = (uint8_t)(220 - i * 17); recs[i].pb[2] = (uint8_t)(i * 11 + 50);
            recs[i].ph[0] = hvals[i & 3]; recs[i].ph[1] = hvals[(i + 1) & 3]; recs[i].ph[2] = hvals[(i + 2) & 3];
        }
        id<MTLBuffer> ib = [dev newBufferWithBytes:recs length:sizeof(recs) options:MTLResourceStorageModeShared];
        run_comp_u32("cs_packed_vec3_rw_w56", 8, 8, 8 * 5, ib, "2128_comp_packed_vec3_all_types_struct_rw");
    }

    // 2129: Compute RMW on 4 storage image formats (RGBA16F, R32F, RG32Uint, RGBA32Sint)
    {
        MTLTextureDescriptor *(^mk_rw)(MTLPixelFormat) = ^(MTLPixelFormat fmt) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:8 height:8 mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            return td;
        };
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:mk_rw(MTLPixelFormatRGBA16Float)];
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:mk_rw(MTLPixelFormatR32Float)];
        id<MTLTexture> t2 = [dev newTextureWithDescriptor:mk_rw(MTLPixelFormatRG32Uint)];
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:mk_rw(MTLPixelFormatRGBA32Sint)];
        uint16_t d0[64 * 4]; float d1[64]; uint32_t d2[64 * 2]; int32_t d3[64 * 4];
        for (int i = 0; i < 64; ++i) {
            d0[i*4+0] = 0x3800; d0[i*4+1] = 0x3C00; d0[i*4+2] = 0; d0[i*4+3] = 0x3C00;
            d1[i] = 0.25f;
            d2[i*2+0] = 20u; d2[i*2+1] = 30u;
            d3[i*4+0] = -10; d3[i*4+1] = 20; d3[i*4+2] = 0; d3[i*4+3] = 1;
        }
        [t0 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:d0 bytesPerRow:8*8];
        [t1 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:d1 bytesPerRow:8*4];
        [t2 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:d2 bytesPerRow:8*8];
        [t3 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:d3 bytesPerRow:8*16];
        id<MTLComputePipelineState> cps = make_cps_w56(dev, lib, @"cs_rmw_4fmt_storage_imgs_w56");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_read_4fmt_storage_w56", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1]; [ce setTexture:t2 atIndex:2]; [ce setTexture:t3 atIndex:3];
        [ce dispatchThreads:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        [re setFragmentTexture:t0 atIndex:0]; [re setFragmentTexture:t1 atIndex:1]; [re setFragmentTexture:t2 atIndex:2]; [re setFragmentTexture:t3 atIndex:3];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2129_comp_rmw_4_storage_image_formats", 4);
    }

    // 2130: texture2d_array<float, access::read_write> in-place RMW across 3 slices
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[64 * 4];
        for (int sl = 0; sl < 3; ++sl) {
            for (int i = 0; i < 64; ++i) { px[i*4+0] = 60; px[i*4+1] = (uint8_t)(80 + sl*50); px[i*4+2] = 40; px[i*4+3] = 255; }
            [t replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:(NSUInteger)sl withBytes:px bytesPerRow:32 bytesPerImage:256];
        }
        id<MTLComputePipelineState> cps = make_cps_w56(dev, lib, @"cs_rmw_tex2da_w56");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_tex2da_3sl_w56", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t atIndex:0];
        [ce dispatchThreads:MTLSizeMake(8, 8, 3) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2130_comp_rmw_tex2d_array_inplace", 4);
    }

    // 2131: texturecube<float, access::read_write> in-place RMW across 6 faces
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[64 * 4];
        for (int f = 0; f < 6; ++f) {
            for (int i = 0; i < 64; ++i) { px[i*4+0] = (uint8_t)(40 + f*25); px[i*4+1] = 100; px[i*4+2] = 60; px[i*4+3] = 255; }
            [t replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:(NSUInteger)f withBytes:px bytesPerRow:32 bytesPerImage:256];
        }
        id<MTLComputePipelineState> cps = make_cps_w56(dev, lib, @"cs_rmw_texcube_w56");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_texcube_6f_w56", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t atIndex:0];
        [ce dispatchThreads:MTLSizeMake(8, 8, 6) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2131_comp_rmw_texcube_inplace_6faces", 4);
    }

    // 2132: texture2d gather with const offset + component::x/y/z/w
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[64 * 4];
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            int i = y * 8 + x;
            px[i*4+0] = (uint8_t)(x * 32 + 10); px[i*4+1] = (uint8_t)(y * 32 + 10);
            px[i*4+2] = (uint8_t)((x + y) * 16); px[i*4+3] = (uint8_t)(240 - x * 24);
        }
        [t replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex2d_gather_off_comp_w56", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2132_frag_tex2d_gather_const_offset_xyzw", 4);
    }

    // 2133: depth2d_array gather_compare
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:8 height:8 mipmapped:NO];
        dd.textureType = MTLTextureType2DArray; dd.arrayLength = 3; dd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        for (int sl = 0; sl < 3; ++sl) {
            float dpx[64];
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) dpx[y*8+x] = (((x + y + sl) & 1) ? 0.25f : 0.75f);
            [dt replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:(NSUInteger)sl withBytes:dpx bytesPerRow:32 bytesPerImage:256];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_depth2da_gather_cmp_w56", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dt atIndex:0];
        [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2133_frag_depth2d_array_gather_compare", 4);
    }

    // 2134: depthcube sample_compare
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:8 mipmapped:NO];
        dd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        for (int f = 0; f < 6; ++f) {
            float dpx[64];
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) dpx[y*8+x] = ((f & 1) ? (x < 4 ? 0.25f : 0.75f) : (y < 4 ? 0.25f : 0.75f));
            [dt replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:(NSUInteger)f withBytes:dpx bytesPerRow:32 bytesPerImage:256];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_depthcube_cmp_w56", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dt atIndex:0];
        [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2134_frag_depthcube_sample_compare_6faces", 4);
    }

    // 2135: Fragment interpolant<float4> interpolate_at_center/centroid/offset
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_interp_at_w56", MTLPixelFormatRGBA8Unorm, nil, nil);
        const float vtx[3 * 8] = {
            -1,-1,0,1, 1,0,0,1,   3,-1,0,1, 0,1,0,1,   -1,3,0,1, 0,0,1,1
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vtx length:sizeof(vtx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2135_frag_interpolate_at_center_centroid_offset", 4);
    }

    // 2136: Fragment [[depth(any)]] interacting with second pass
    {
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp0.fragmentFunction = [lib newFunctionWithName:@"fs_depth_any_w56"];
        rp0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp0.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        MTLRenderPipelineDescriptor *rp1 = [MTLRenderPipelineDescriptor new];
        rp1.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"];
        rp1.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:rp1 error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        const float tri[3 * 8] = {
            -0.9f,-0.9f,0.5f,1, 0.2f,0.9f,0.3f,1,
             0.9f,-0.9f,0.5f,1, 0.2f,0.9f,0.3f,1,
             0.0f, 0.9f,0.5f,1, 0.9f,0.9f,0.2f,1
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w56(rt, MTLClearColorMake(0,0,0,1));
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear;
        rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setDepthStencilState:dss];
        [re setRenderPipelineState:p0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setRenderPipelineState:p1]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2136_frag_depth_any_two_draw_depth_test", 4);
    }

    // 2137: MTLLoadActionLoad across two sequential render passes with alpha blending
    {
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPipelineDescriptor *rp1 = [MTLRenderPipelineDescriptor new];
        rp1.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"];
        rp1.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp1.colorAttachments[0].blendingEnabled = YES;
        rp1.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        rp1.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:rp1 error:nil];
        const float t0[3 * 8] = { -0.9f,-0.8f,0,1, 0.9f,0.2f,0.2f,1,  0.3f,-0.8f,0,1, 0.9f,0.2f,0.2f,1, -0.3f,0.8f,0,1, 0.9f,0.6f,0.2f,1 };
        const float t1[3 * 8] = { -0.3f,-0.8f,0,1, 0.2f,0.4f,0.95f,0.5f, 0.9f,-0.8f,0,1, 0.2f,0.4f,0.95f,0.5f, 0.3f,0.8f,0,1, 0.2f,0.9f,0.8f,0.5f };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:t0 length:sizeof(t0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:t1 length:sizeof(t1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0.1,0.1,0.15,1))];
        [re0 setRenderPipelineState:p0]; [re0 setVertexBuffer:b0 offset:0 atIndex:0];
        [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        MTLRenderPassDescriptor *rpd1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd1.colorAttachments[0].texture = rt; rpd1.colorAttachments[0].loadAction = MTLLoadActionLoad; rpd1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:rpd1];
        [re1 setRenderPipelineState:p1]; [re1 setVertexBuffer:b1 offset:0 atIndex:0];
        [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2137_rp_load_action_load_two_passes_blend", 4);
    }

    // 2138: Separate front/back stencil ops & reference values on CW & CCW triangles
    {
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];

        MTLDepthStencilDescriptor *ds_w = [MTLDepthStencilDescriptor new];
        ds_w.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        ds_w.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        ds_w.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        ds_w.backFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        id<MTLDepthStencilState> dss_w = [dev newDepthStencilStateWithDescriptor:ds_w];

        MTLDepthStencilDescriptor *ds_t = [MTLDepthStencilDescriptor new];
        ds_t.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        ds_t.backFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        id<MTLDepthStencilState> dss_t = [dev newDepthStencilStateWithDescriptor:ds_t];

        // Left triangle CCW (front), Right triangle CW (back)
        const float tris[6 * 8] = {
            -0.9f,-0.7f,0,1, 0.3f,0.3f,0.3f,1,  -0.1f,-0.7f,0,1, 0.3f,0.3f,0.3f,1,  -0.5f, 0.7f,0,1, 0.3f,0.3f,0.3f,1,
             0.1f,-0.7f,0,1, 0.3f,0.3f,0.3f,1,   0.5f, 0.7f,0,1, 0.3f,0.3f,0.3f,1,   0.9f,-0.7f,0,1, 0.3f,0.3f,0.3f,1,
        };
        const float fs_g[3 * 8] = { -1,-1,0,1, 0.2f,0.9f,0.3f,1,  3,-1,0,1, 0.2f,0.9f,0.3f,1,  -1,3,0,1, 0.2f,0.9f,0.3f,1 };
        const float fs_b[3 * 8] = { -1,-1,0,1, 0.2f,0.4f,0.95f,1, 3,-1,0,1, 0.2f,0.4f,0.95f,1, -1,3,0,1, 0.2f,0.4f,0.95f,1 };
        id<MTLBuffer> b_t = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b_g = [dev newBufferWithBytes:fs_g length:sizeof(fs_g) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b_b = [dev newBufferWithBytes:fs_b length:sizeof(fs_b) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w56(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear;
        rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setCullMode:MTLCullModeNone];
        [re setFrontFacingWinding:MTLWindingCounterClockwise];
        [re setDepthStencilState:dss_w];
        [re setStencilFrontReferenceValue:1 backReferenceValue:2];
        [re setVertexBuffer:b_t offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:dss_t];
        [re setStencilReferenceValue:1]; [re setVertexBuffer:b_g offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setStencilReferenceValue:2]; [re setVertexBuffer:b_b offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2138_rp_separate_front_back_stencil_refs", 4);
    }

    // 2139: Winding order CW vs CCW + MTLCullModeFront / MTLCullModeBack
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        // 2 triangles: left is CCW, right is CW
        const float tris[6 * 8] = {
            -0.9f,-0.6f,0,1, 0.9f,0.2f,0.2f,1,  -0.1f,-0.6f,0,1, 0.9f,0.2f,0.2f,1,  -0.5f, 0.6f,0,1, 0.9f,0.6f,0.2f,1,
             0.1f,-0.6f,0,1, 0.2f,0.8f,0.3f,1,   0.5f, 0.6f,0,1, 0.2f,0.8f,0.3f,1,   0.9f,-0.6f,0,1, 0.2f,0.9f,0.8f,1,
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeBack];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; // only CW right triangle survives
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2139_rp_winding_cw_cull_back", 4);
    }

    // 2140: Dynamic viewport switching (4 quadrants in 1 encoder)
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        const float cols[4][4] = { {0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.95f,0.85f,0.2f,1} };
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            float vtx[3 * 8] = {
                -0.8f,-0.8f,0,1, cols[q][0],cols[q][1],cols[q][2],1,
                 0.8f,-0.8f,0,1, cols[q][0],cols[q][1],cols[q][2],1,
                 0.0f, 0.8f,0,1, cols[q][0],cols[q][1],cols[q][2],1
            };
            MTLViewport vp = { (q & 1) ? 32.0 : 0.0, (q & 2) ? 32.0 : 0.0, 32.0, 32.0, 0.0, 1.0 };
            [re setViewport:vp];
            [re setVertexBytes:vtx length:sizeof(vtx) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2140_rp_dynamic_4_viewports_single_encoder", 4);
    }

    // 2141: Dynamic scissor rect switching (4 disjoint rects in 1 encoder)
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        const float cols[4][4] = { {0.9f,0.3f,0.2f,1}, {0.2f,0.85f,0.4f,1}, {0.3f,0.4f,0.95f,1}, {0.9f,0.4f,0.85f,1} };
        const MTLScissorRect scs[4] = { {4,4,24,24}, {36,4,24,24}, {4,36,24,24}, {36,36,24,24} };
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            float vtx[3 * 8] = { -1,-1,0,1, cols[q][0],cols[q][1],cols[q][2],1,  3,-1,0,1, cols[q][0],cols[q][1],cols[q][2],1,  -1,3,0,1, cols[q][0],cols[q][1],cols[q][2],1 };
            [re setScissorRect:scs[q]];
            [re setVertexBytes:vtx length:sizeof(vtx) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2141_rp_dynamic_4_scissor_rects_single_encoder", 4);
    }

    // 2142: Render to specific mip=1 & slice=2 of mipmapped 2DArray, then sample
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3; td.mipmapLevelCount = 3;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:td];
        id<MTLRenderPipelineState> pw = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> pr = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_tex2da_3sl_w56", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int sl = 0; sl < 3; ++sl) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = arr; rpd.colorAttachments[0].slice = (NSUInteger)sl;
            rpd.colorAttachments[0].level = (sl == 2) ? 1 : 0;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1*sl, 0.2, 0.3, 1);
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
            [re setRenderPipelineState:pw]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        }
        // Sample mip 1 of slice 2 via mip-scoped texture view
        id<MTLTexture> arr_m1 = [arr newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2DArray levels:NSMakeRange(1, 1) slices:NSMakeRange(0, 3)];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pr]; [re setFragmentTexture:arr_m1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2142_rp_render_to_2darray_mip1_slice2", 4);
    }

    // 2143: Render to all 6 faces of MTLTextureTypeCube render target, then sample
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:td];
        id<MTLRenderPipelineState> pw = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> pr = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_texcube_6f_w56", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int f = 0; f < 6; ++f) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = cube; rpd.colorAttachments[0].slice = (NSUInteger)f;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,1);
            float r = (float)f / 5.0f, g = 1.0f - r, b = (f & 1) ? 0.8f : 0.25f;
            float vtx[3 * 8] = { -1,-1,0,1, r,g,b,1,  3,-1,0,1, r,g,b,1,  -1,3,0,1, r,g,b,1 };
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
            [re setRenderPipelineState:pw]; [re setVertexBytes:vtx length:sizeof(vtx) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        }
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pr]; [re setFragmentTexture:cube atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2143_rp_render_to_cube_6_faces", 4);
    }

    // 2144: Blit generateMipmapsForTexture on 32x32 RGBA8Unorm -> sample mip 0, 1, 2, 3
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[32 * 32 * 4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            int i = y * 32 + x;
            int chk = ((x >> 1) + (y >> 1)) & 1;
            px[i*4+0] = chk ? 240 : 40; px[i*4+1] = (uint8_t)(y * 8); px[i*4+2] = chk ? 40 : 220; px[i*4+3] = 255;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:px bytesPerRow:128];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_4mips_quad_w56", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be generateMipmapsForTexture:t]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2144_blit_generate_mipmaps_32x32", 4);
    }

    // 2145: setVertexBytes + setFragmentBytes + non-zero vertex buffer offset (64 bytes)
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_bytes_off_w56", @"fs_bytes_tint_w56", MTLPixelFormatRGBA8Unorm, nil, nil);
        float vbuf[64]; memset(vbuf, 0, sizeof(vbuf));
        // Put triangle at byte offset 64 (float index 16)
        float tri[3 * 8] = { -0.8f,-0.8f,0,1, 1,0.5f,0.2f,1,  0.8f,-0.8f,0,1, 0.2f,1,0.5f,1,  0.0f,0.8f,0,1, 0.3f,0.4f,1,1 };
        memcpy(&vbuf[16], tri, sizeof(tri));
        id<MTLBuffer> vb = [dev newBufferWithBytes:vbuf length:sizeof(vbuf) options:MTLResourceStorageModeShared];
        float vs_b[4] = { 0.8f, 0.8f, 0.1f, -0.05f };
        float fs_b[4] = { 0.9f, 0.7f, 0.85f, 1.0f };
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso];
        [re setVertexBuffer:vb offset:64 atIndex:0];
        [re setVertexBytes:vs_b length:sizeof(vs_b) atIndex:1];
        [re setFragmentBytes:fs_b length:sizeof(fs_b) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2145_rp_setVertexBytes_setFragmentBytes_vbuf_off64", 4);
    }

    // 2146: Indexed points with variable point_size & point_coord
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_idx_pts_w56", @"fs_idx_pts_w56", MTLPixelFormatRGBA8Unorm, nil, nil);
        const float pts[4 * 8] = {
            -0.5f,-0.5f,10.0f,1, 0.95f,0.25f,0.25f,1,
             0.5f,-0.5f,14.0f,1, 0.25f,0.95f,0.35f,1,
            -0.5f, 0.5f,18.0f,1, 0.25f,0.45f,0.95f,1,
             0.5f, 0.5f,12.0f,1, 0.95f,0.85f,0.2f,1,
        };
        const uint16_t idx[4] = { 3, 1, 2, 0 };
        id<MTLBuffer> vb = [dev newBufferWithBytes:pts length:sizeof(pts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypePoint indexCount:4 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2146_vert_indexed_points_var_size_point_coord", 4);
    }

    // 2147: BGRA8Unorm & BGRA8Unorm_sRGB render targets -> sample & composite into RGBA8Unorm
    {
        id<MTLTexture> t0 = make_rt_w56(dev, 32, 32, MTLPixelFormatBGRA8Unorm);
        id<MTLTexture> t1 = make_rt_w56(dev, 32, 32, MTLPixelFormatBGRA8Unorm_sRGB);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatBGRA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatBGRA8Unorm_sRGB, nil, nil);
        id<MTLRenderPipelineState> pc = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(t0, MTLClearColorMake(0,0,0,1))];
        [re0 setRenderPipelineState:p0]; [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(t1, MTLClearColorMake(0,0,0,1))];
        [re1 setRenderPipelineState:p1]; [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re1 endEncoding];
        id<MTLRenderCommandEncoder> re2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0,0,0,1))];
        [re2 setRenderPipelineState:pc]; [re2 setFragmentTexture:t0 atIndex:0]; [re2 setFragmentTexture:t1 atIndex:1];
        [re2 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2147_rp_bgra8_and_bgra8_srgb_rt_composite", 4);
    }

    // 2148: E2E Compute Terrain Heightmap -> Vertex Displacement (vertex texture sample!) -> Lit Fragment
    {
        MTLTextureDescriptor *hd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:16 height:16 mipmapped:NO];
        hd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> hmap = [dev newTextureWithDescriptor:hd];
        // Build 6x6 quad grid = 72 triangles = 216 vertices
        float grid[6 * 6 * 6 * 2];
        int vi = 0;
        for (int gy = 0; gy < 6; ++gy) for (int gx = 0; gx < 6; ++gx) {
            float u0 = (float)gx / 6.0f, u1 = (float)(gx + 1) / 6.0f;
            float v0 = (float)gy / 6.0f, v1 = (float)(gy + 1) / 6.0f;
            float q[12] = { u0,v0, u1,v0, u1,v1,  u0,v0, u1,v1, u0,v1 };
            memcpy(&grid[vi], q, sizeof(q)); vi += 12;
        }
        id<MTLBuffer> vb = [dev newBufferWithBytes:grid length:sizeof(grid) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cps_w56(dev, lib, @"cs_terrain_gen_w56");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_terrain_disp_w56", @"fs_terrain_lit_w56", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w56(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:hmap atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16, 16, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w56(rt, MTLClearColorMake(0.05,0.08,0.12,1))];
        [re setRenderPipelineState:pso];
        [re setVertexBuffer:vb offset:0 atIndex:0];
        [re setVertexTexture:hmap atIndex:0];
        [re setVertexSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:216]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2148_e2e_compute_terrain_vertex_tex_disp_lit", 4);
    }
}
