// Wave 55 (2069..2108, 2120 TOTAL)

static id<MTLTexture> make_rt_w55(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w55(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static void dump_tex_w55(const char *out_dir, const char *name, id<MTLTexture> rt, id<MTLCommandQueue> queue) {
    (void)queue;
    dump_tex_rgba8(rt, out_dir, name, 4);
}

static id<MTLComputePipelineState> make_cps_w55(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w55] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w55] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave55_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;

    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w55(dev, lib, [NSString stringWithUTF8String:fn]);
        if (!cps) return;
        id<MTLBuffer> ob = [dev newBufferWithLength:out_u32s * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, out_u32s * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(n_threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg_x, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, name, ob, out_u32s);
    };
    void (^run_fs)(const char *, const char *) = ^(const char *fn, const char *name) {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", [NSString stringWithUTF8String:fn],
                                                  MTLPixelFormatRGBA8Unorm, nil, nil);
        if (!pso) return;
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, name, rt, queue);
    };
    id<MTLSamplerState> (^mk_smp)(MTLSamplerMinMagFilter, MTLSamplerMipFilter, MTLSamplerAddressMode) =
        ^(MTLSamplerMinMagFilter flt, MTLSamplerMipFilter mip, MTLSamplerAddressMode addr) {
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = flt; sd.magFilter = flt; sd.mipFilter = mip;
        sd.sAddressMode = addr; sd.tAddressMode = addr; sd.rAddressMode = addr;
        return [dev newSamplerStateWithDescriptor:sd];
    };

    // 2069..2086: Compute math, subword bitops/sat/hadd/mulhi/rotate, 64-bit CFG/noinline/tg/local/cmp/bitops/conv, SIMD
    run_comp_u32("cs_pack_unpack_norm_all_w55", 16, 16, 16 * 10, "2069_comp_pack_unpack_snorm_unorm_f32_half");
    run_comp_u32("cs_subword_bitops_w55", 16, 16, 16 * 8, "2070_comp_subword_clz_ctz_popcnt_revbits");
    run_comp_u32("cs_subword_mulhi_madhi_w55", 16, 16, 16 * 6, "2071_comp_subword_mulhi_madhi_signed_unsigned");
    run_comp_u32("cs_subword_sat_arith_w55", 16, 16, 16 * 5, "2072_comp_subword_addsat_subsat_scalar_vec4");
    run_comp_u32("cs_subword_hadd_rhadd_w55", 16, 16, 16 * 5, "2073_comp_subword_hadd_rhadd_scalar_vec4");
    run_comp_u32("cs_subword_absdiff_w55", 16, 16, 16 * 5, "2074_comp_subword_absdiff_scalar_vec4");
    run_comp_u32("cs_rotate_all_types_w55", 16, 16, 16 * 7, "2075_comp_rotate_u8_u16_u32_i32_u64_vec4");
    run_comp_u32("cs_subword_minmax3_median3_w55", 16, 16, 16 * 5, "2076_comp_subword_clamp_min3_max3_median3");
    run_comp_u32("cs_i64_cfg_loops_switch_w55", 16, 16, 16 * 4, "2077_comp_i64_nested_loop_switch_phi");
    run_comp_u32("cs_i64_noinline_2level_w55", 16, 16, 16 * 4, "2078_comp_i64_noinline_2level_val_and_ptr");
    run_comp_u32("cs_tg_i64_arrays_w55", 8, 8, 8 * 4, "2079_comp_tg_u64_i64_arrays_barrier");
    run_comp_u32("cs_local_i64_arrays_w55", 16, 16, 16 * 4, "2080_comp_local_u64_i64_mutable_arrays");
    run_comp_u32("cs_i64_cmp_select_w55", 16, 16, 16 * 3, "2081_comp_i64_u64_cmp_select_sign_bounds");
    run_comp_u32("cs_i64_bitops_w55", 16, 16, 16 * 4, "2082_comp_i64_u64_clz_ctz_popcnt_revbits");
    run_comp_u32("cs_float_i64_conv_w55", 16, 16, 16 * 6, "2083_comp_float_i64_u64_conversions");
    run_comp_u32("cs_simd_ballot_vote_div_w55", 4, 4, 4 * 3, "2084_comp_simd_ballot_all_any_divergent");
    run_comp_u32("cs_simd_reduce_all_w55", 4, 4, 8, "2085_comp_simd_min_max_and_or_xor_all_types");
    run_comp_u32("cs_simd_shuf_vec2_w55", 4, 4, 4 * 5, "2086_comp_simd_broadcast_rotate_shuffle_vec2");

    // 2087: quad_sum/min/max/or in fragment shader
    run_fs("fs_quad_ops_frag_w55", "2087_frag_quad_sum_min_max_or");

    // 2088: texture1d<float> & texture1d_array<float> sample + read + get_width/get_array_size
    {
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor new];
        d1.textureType = MTLTextureType1D; d1.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d1.width = 16; d1.height = 1; d1.depth = 1; d1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:d1];
        uint8_t p1[16 * 4];
        for (int i = 0; i < 16; ++i) { p1[i*4+0] = (uint8_t)(i*16); p1[i*4+1] = (uint8_t)(255-i*16); p1[i*4+2] = (uint8_t)(60+i*12); p1[i*4+3] = 255; }
        [t1 replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 withBytes:p1 bytesPerRow:0];

        MTLTextureDescriptor *d1a = [MTLTextureDescriptor new];
        d1a.textureType = MTLTextureType1DArray; d1a.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d1a.width = 16; d1a.height = 1; d1a.depth = 1; d1a.arrayLength = 4; d1a.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1a = [dev newTextureWithDescriptor:d1a];
        for (int sl = 0; sl < 4; ++sl) {
            for (int i = 0; i < 16; ++i) {
                p1[i*4+0] = (uint8_t)(sl*60 + i*4); p1[i*4+1] = (uint8_t)(240 - sl*50 - i*3); p1[i*4+2] = (uint8_t)(sl*40 + 50); p1[i*4+3] = 255;
            }
            [t1a replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 slice:(NSUInteger)sl withBytes:p1 bytesPerRow:0 bytesPerImage:0];
        }
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1d_and_array_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        [re setFragmentTexture:t1 atIndex:0]; [re setFragmentTexture:t1a atIndex:1];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2088_frag_tex1d_and_tex1d_array_sample_read", rt, queue);
    }

    // 2089: texture1d<float, access::write> compute write -> fragment sample
    {
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor new];
        d1.textureType = MTLTextureType1D; d1.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d1.width = 16; d1.height = 1; d1.depth = 1;
        d1.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:d1];
        id<MTLComputePipelineState> cps = make_cps_w55(dev, lib, @"cs_write_tex1d_w55");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_tex1d_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t1 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t1 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2089_comp_write_tex1d_and_frag_sample", rt, queue);
    }

    // Helper: 16x16 mipmapped 2D texture with distinct solid colors per mip (4 levels)
    id<MTLTexture> (^mk_mip2d)(void) = ^{
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        const uint8_t cols[4][4] = { {230,40,40,255}, {40,230,40,255}, {40,60,235,255}, {235,220,40,255} };
        for (int m = 0; m < 4; ++m) {
            int sz = 16 >> m;
            uint8_t px[16 * 16 * 4];
            for (int i = 0; i < sz * sz; ++i) memcpy(&px[i*4], cols[m], 4);
            [t replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)sz, (NSUInteger)sz) mipmapLevel:(NSUInteger)m withBytes:px bytesPerRow:(NSUInteger)(sz*4)];
        }
        return t;
    };

    // 2090: texture2d sample with bias(2.0) and min_lod_clamp(2.0)
    {
        id<MTLTexture> t = mk_mip2d();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex2d_bias_minlod_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2090_frag_tex2d_sample_bias_and_min_lod_clamp", rt, queue);
    }

    // 2091: texture2d sample with explicit gradient2d(ddx, ddy)
    {
        id<MTLTexture> t = mk_mip2d();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex2d_grad_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2091_frag_tex2d_sample_explicit_gradient2d", rt, queue);
    }

    // 2092: texture2d_array<float> with mipmaps (3 levels x 4 slices)
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:YES];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 4; td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        for (int sl = 0; sl < 4; ++sl) {
            for (int m = 0; m < 3; ++m) {
                int sz = 8 >> m;
                uint8_t px[8 * 8 * 4];
                for (int i = 0; i < sz * sz; ++i) {
                    px[i*4+0] = (uint8_t)(40 + sl * 55);
                    px[i*4+1] = (uint8_t)(40 + m * 90);
                    px[i*4+2] = (uint8_t)(220 - sl * 45);
                    px[i*4+3] = 255;
                }
                [t replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)sz, (NSUInteger)sz) mipmapLevel:(NSUInteger)m slice:(NSUInteger)sl
                       withBytes:px bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
            }
        }
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex2da_lod_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2092_frag_tex2d_array_mipmapped_lod", rt, queue);
    }

    // 2093: texture3d<float> with mipmaps (3 levels: 8x8x8, 4x4x4, 2x2x2) + dims
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        for (int m = 0; m < 3; ++m) {
            int sz = 8 >> m;
            uint8_t px[8 * 8 * 8 * 4];
            for (int z = 0; z < sz; ++z) for (int y = 0; y < sz; ++y) for (int x = 0; x < sz; ++x) {
                int i = (z * sz + y) * sz + x;
                px[i*4+0] = (uint8_t)(m == 0 ? (x * 32) : 220);
                px[i*4+1] = (uint8_t)(m == 0 ? (y * 32) : (z * 120 + 40));
                px[i*4+2] = (uint8_t)(z * (255 / (sz > 1 ? sz - 1 : 1)));
                px[i*4+3] = 255;
            }
            [t replaceRegion:MTLRegionMake3D(0, 0, 0, (NSUInteger)sz, (NSUInteger)sz, (NSUInteger)sz) mipmapLevel:(NSUInteger)m slice:0
                   withBytes:px bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
        }
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex3d_lod_dims_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2093_frag_tex3d_mipmapped_lod_and_dims", rt, queue);
    }

    // 2094: texturecube<float> with mipmaps (3 levels across 6 faces)
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:YES];
        td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        for (int f = 0; f < 6; ++f) {
            for (int m = 0; m < 3; ++m) {
                int sz = 8 >> m;
                uint8_t px[8 * 8 * 4];
                for (int i = 0; i < sz * sz; ++i) {
                    px[i*4+0] = (uint8_t)(30 + f * 38);
                    px[i*4+1] = (uint8_t)(m == 0 ? 60 : 220);
                    px[i*4+2] = (uint8_t)(230 - f * 35);
                    px[i*4+3] = 255;
                }
                [t replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)sz, (NSUInteger)sz) mipmapLevel:(NSUInteger)m slice:(NSUInteger)f
                       withBytes:px bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
            }
        }
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_texcube_lod_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2094_frag_texcube_mipmapped_lod_6faces", rt, queue);
    }

    // 2095: texturecube_array<float> (2 cube slices = 12 faces)
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureTypeCubeArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 1; td.arrayLength = 2; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        for (int sl = 0; sl < 2; ++sl) {
            for (int f = 0; f < 6; ++f) {
                uint8_t px[8 * 8 * 4];
                for (int i = 0; i < 64; ++i) {
                    px[i*4+0] = (uint8_t)(sl == 0 ? (30 + f * 38) : (230 - f * 35));
                    px[i*4+1] = (uint8_t)(sl == 0 ? 90 : 210);
                    px[i*4+2] = (uint8_t)(40 + f * 32);
                    px[i*4+3] = 255;
                }
                [t replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:(NSUInteger)(sl * 6 + f)
                       withBytes:px bytesPerRow:32 bytesPerImage:256];
            }
        }
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_texcube_array_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2095_frag_texcube_array_2slices_12faces", rt, queue);
    }

    // 2096: depth2d<float> gather_compare(s, uv, 0.5f)
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:8 height:8 mipmapped:NO];
        dd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        float dpx[64];
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) dpx[y*8+x] = ((x + y) & 1) ? 0.25f : 0.75f;
        [dt replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:dpx bytesPerRow:32];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> csmp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_depth2d_gather_cmp_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dt atIndex:0]; [re setFragmentSamplerState:csmp atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2096_frag_depth2d_gather_compare", rt, queue);
    }

    // 2097: texture2d_ms<float> (MSAA 4x) get_num_samples + read(p, s)
    {
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample; md.sampleCount = 4;
        md.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:md];
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp0.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp0.rasterSampleCount = 4;
        id<MTLRenderPipelineState> pso0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        id<MTLRenderPipelineState> pso1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_msaa4_read_all_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.colorAttachments[0].texture = ms; rpd0.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd0.colorAttachments[0].storeAction = MTLStoreActionStore; rpd0.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,1);
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [re0 setRenderPipelineState:pso0]; [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0,0,0,1))];
        [re1 setRenderPipelineState:pso1]; [re1 setFragmentTexture:ms atIndex:0];
        [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2097_frag_tex2d_msaa4_num_samples_and_read", rt, queue);
    }

    // 2098: 6 float render target formats (R16F, RG16F, RGBA16F, R32F, RG32F, RGBA32F)
    {
        const MTLPixelFormat fmts[6] = {
            MTLPixelFormatR16Float, MTLPixelFormatRG16Float, MTLPixelFormatRGBA16Float,
            MTLPixelFormatR32Float, MTLPixelFormatRG32Float, MTLPixelFormatRGBA32Float
        };
        id<MTLTexture> rts[6];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int i = 0; i < 6; ++i) {
            rts[i] = make_rt_w55(dev, 32, 32, fmts[i]);
            id<MTLRenderPipelineState> pw = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", fmts[i], nil, nil);
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rts[i], MTLClearColorMake(0,0,0,1))];
            [re setRenderPipelineState:pw]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        }
        id<MTLRenderPipelineState> pc = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_6float_comp_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> out_rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(out_rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pc];
        for (int i = 0; i < 6; ++i) [re setFragmentTexture:rts[i] atIndex:(NSUInteger)i];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2098_rp_6_float_rt_formats_16f_32f", out_rt, queue);
    }

    // 2099: 4-MRT 8-bit & 16-bit integer attachments (R16Sint, RG16Uint, RGBA8Sint, RGBA8Uint)
    {
        id<MTLTexture> t0 = make_rt_w55(dev, 64, 64, MTLPixelFormatR16Sint);
        id<MTLTexture> t1 = make_rt_w55(dev, 64, 64, MTLPixelFormatRG16Uint);
        id<MTLTexture> t2 = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Sint);
        id<MTLTexture> t3 = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Uint);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_int4_mrt_subword_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatR16Sint;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRG16Uint;
        rp.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Sint;
        rp.colorAttachments[3].pixelFormat = MTLPixelFormatRGBA8Uint;
        id<MTLRenderPipelineState> pw = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> pr = make_pso(dev, lib, @"vs_fullscreen", @"fs_int4_mrt_read_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> ts[4] = {t0, t1, t2, t3};
        for (int i = 0; i < 4; ++i) {
            rpd.colorAttachments[i].texture = ts[i];
            rpd.colorAttachments[i].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[i].storeAction = MTLStoreActionStore;
        }
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [re0 setRenderPipelineState:pw]; [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0,0,0,1))];
        [re1 setRenderPipelineState:pr];
        for (int i = 0; i < 4; ++i) [re1 setFragmentTexture:ts[i] atIndex:(NSUInteger)i];
        [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2099_rp_4mrt_subword_int_r16s_rg16u_rgba8s_rgba8u", rt, queue);
    }

    // 2100: 4-MRT per-attachment MTLColorWriteMask over cleared background
    {
        id<MTLTexture> ts[4];
        for (int i = 0; i < 4; ++i) ts[i] = make_rt_w55(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_const_w55"];
        const MTLColorWriteMask masks[4] = {
            MTLColorWriteMaskRed | MTLColorWriteMaskBlue,
            MTLColorWriteMaskGreen | MTLColorWriteMaskAlpha,
            MTLColorWriteMaskNone,
            MTLColorWriteMaskAll
        };
        for (int i = 0; i < 4; ++i) {
            rp.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA8Unorm;
            rp.colorAttachments[i].writeMask = masks[i];
        }
        id<MTLRenderPipelineState> pw = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> pq = make_pso(dev, lib, @"vs_fullscreen", @"fs_mrt4_quadrant_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        for (int i = 0; i < 4; ++i) {
            rpd.colorAttachments[i].texture = ts[i];
            rpd.colorAttachments[i].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[i].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[i].clearColor = MTLClearColorMake(0.2, 0.3, 0.4, 1.0);
        }
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [re0 setRenderPipelineState:pw]; [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0,0,0,1))];
        [re1 setRenderPipelineState:pq];
        for (int i = 0; i < 4; ++i) [re1 setFragmentTexture:ts[i] atIndex:(NSUInteger)i];
        [re1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2100_rp_4mrt_per_attachment_write_mask", rt, queue);
    }

    // 2101: 4-MRT independent per-attachment blending (Alpha, Additive, Min, Max)
    {
        id<MTLTexture> ts[4];
        for (int i = 0; i < 4; ++i) ts[i] = make_rt_w55(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_const_w55"];
        for (int i = 0; i < 4; ++i) {
            rp.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA8Unorm;
            rp.colorAttachments[i].blendingEnabled = YES;
        }
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        rp.colorAttachments[1].rgbBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[1].sourceRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[1].destinationRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[2].rgbBlendOperation = MTLBlendOperationMin;
        rp.colorAttachments[2].sourceRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[2].destinationRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[3].rgbBlendOperation = MTLBlendOperationMax;
        rp.colorAttachments[3].sourceRGBBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[3].destinationRGBBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pw = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> pq = make_pso(dev, lib, @"vs_fullscreen", @"fs_mrt4_quadrant_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        for (int i = 0; i < 4; ++i) {
            rpd.colorAttachments[i].texture = ts[i];
            rpd.colorAttachments[i].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[i].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[i].clearColor = MTLClearColorMake(0.4, 0.5, 0.6, 1.0);
        }
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [re0 setRenderPipelineState:pw]; [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0,0,0,1))];
        [re1 setRenderPipelineState:pq];
        for (int i = 0; i < 4; ++i) [re1 setFragmentTexture:ts[i] atIndex:(NSUInteger)i];
        [re1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2101_rp_4mrt_independent_blend_modes", rt, queue);
    }

    // 2102: Depth bias + MTLDepthClipModeClamp on overlapping coplanar triangles
    {
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLessEqual; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        const float v0[6 * 4] = {
            -0.8f,-0.8f,0.5f,1,  0.2f,0.3f,0.9f,1,
             0.8f,-0.8f,0.5f,1,  0.2f,0.3f,0.9f,1,
             0.0f, 0.8f,0.5f,1,  0.2f,0.3f,0.9f,1,
        };
        const float v1[6 * 4] = {
            -0.5f,-0.5f,0.5f,1,  0.95f,0.75f,0.15f,1,
             0.5f,-0.5f,0.5f,1,  0.95f,0.75f,0.15f,1,
             0.0f, 0.5f,0.5f,1,  0.95f,0.75f,0.15f,1,
        };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:v0 length:sizeof(v0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:v1 length:sizeof(v1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w55(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear;
        rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setDepthStencilState:dss];
        [re setDepthClipMode:MTLDepthClipModeClamp];
        [re setVertexBuffer:b0 offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setDepthBias:-100.0f slopeScale:0.0f clamp:0.0f];
        [re setVertexBuffer:b1 offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2102_rp_depth_bias_and_depth_clip_clamp", rt, queue);
    }

    // 2103: Instanced drawIndexedPrimitives with baseVertex=3, baseInstance=2, stepRate=2
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 2;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_base_vtx_inst_w55"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd;
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float vtx[6 * 2] = { 0,0, 0,0, 0,0,  -1,-1, 1,-1, 0,1 }; // first 3 skipped via baseVertex=3
        const float icol[4 * 4] = {
            0.1f,0.1f,0.1f,1,  0.9f,0.2f,0.2f,1,  0.2f,0.8f,0.2f,1,  0.2f,0.3f,0.9f,1
        };
        const uint16_t idx[3] = { 0, 1, 2 };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vtx length:sizeof(vtx) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib_col = [dev newBufferWithBytes:icol length:sizeof(icol) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso];
        [re setVertexBuffer:vb offset:0 atIndex:0]; [re setVertexBuffer:ib_col offset:0 atIndex:1];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                      indexBuffer:ib indexBufferOffset:0 instanceCount:4 baseVertex:3 baseInstance:2];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2103_vert_base_vertex_base_instance_steprate2", rt, queue);
    }

    // 2104: Triangle strip with UInt16 primitive restart (0xFFFF) + index offset 4
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        const float vtx[8 * 8] = {
            -0.85f,-0.6f,0,1, 0.9f,0.2f,0.2f,1,  -0.15f,-0.6f,0,1, 0.9f,0.6f,0.2f,1,
            -0.85f, 0.6f,0,1, 0.9f,0.2f,0.6f,1,  -0.15f, 0.6f,0,1, 0.9f,0.8f,0.2f,1,
             0.15f,-0.6f,0,1, 0.2f,0.8f,0.3f,1,   0.85f,-0.6f,0,1, 0.2f,0.6f,0.9f,1,
             0.15f, 0.6f,0,1, 0.2f,0.9f,0.7f,1,   0.85f, 0.6f,0,1, 0.3f,0.4f,0.95f,1,
        };
        const uint16_t idx[11] = { 0, 0,  0, 1, 2, 3, 0xFFFFu, 4, 5, 6, 7 }; // offset 4 bytes skips first 2
        id<MTLBuffer> vb = [dev newBufferWithBytes:vtx length:sizeof(vtx) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:4];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2104_vert_u16_indexed_tristrip_restart_offset4", rt, queue);
    }

    // 2105: MTLPrimitiveTypeLineStrip + scissor rect
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        const float vtx[5 * 8] = {
            -0.8f,-0.8f,0,1, 1.0f,0.2f,0.2f,1,
             0.8f,-0.4f,0,1, 0.2f,1.0f,0.2f,1,
            -0.8f, 0.0f,0,1, 0.2f,0.4f,1.0f,1,
             0.8f, 0.4f,0,1, 1.0f,0.9f,0.2f,1,
            -0.8f, 0.8f,0,1, 1.0f,0.2f,0.9f,1,
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vtx length:sizeof(vtx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setCullMode:MTLCullModeNone];
        MTLScissorRect sc = { 8, 8, 48, 48 }; [re setScissorRect:sc];
        [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:5];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2105_rp_primitive_type_line_strip_and_scissor", rt, queue);
    }

    // 2106: Blit fillBuffer + copyFromBuffer:toBuffer + copyFromTexture:toTexture across mip & slice
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 64); memset(b1.contents, 0, 64);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:YES];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 2; td.mipmapLevelCount = 2;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLTexture> tb = [dev newTextureWithDescriptor:td];
        uint8_t src_mip1[4 * 4 * 4];
        for (int i = 0; i < 16; ++i) { src_mip1[i*4+0] = (uint8_t)(i*15+10); src_mip1[i*4+1] = (uint8_t)(240-i*12); src_mip1[i*4+2] = 0xAB; src_mip1[i*4+3] = 255; }
        [ta replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:1 slice:1 withBytes:src_mip1 bytesPerRow:16 bytesPerImage:64];
        id<MTLBuffer> tex_out = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(tex_out.contents, 0, 64);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(0, 32) value:0x5Au];
        [be fillBuffer:b0 range:NSMakeRange(32, 32) value:0xC3u];
        [be copyFromBuffer:b0 sourceOffset:16 toBuffer:b1 destinationOffset:0 size:32];
        [be copyFromTexture:ta sourceSlice:1 sourceLevel:1 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,4,1)
                  toTexture:tb destinationSlice:0 destinationLevel:1 destinationOrigin:MTLOriginMake(0,0,0)];
        [be copyFromTexture:tb sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,4,1)
                   toBuffer:tex_out destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:64];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> combined = [dev newBufferWithLength:96 options:MTLResourceStorageModeShared];
        memcpy(combined.contents, b1.contents, 32);
        memcpy((uint8_t *)combined.contents + 32, tex_out.contents, 64);
        dump_buf_u32(out_dir, "2106_blit_fill_copy_buf_and_tex2da_mip_slice", combined, 24);
    }

    // 2107: Multi-draw indirect at offsets 0, 16, 32 populated by compute shader
    {
        id<MTLComputePipelineState> cps = make_cps_w55(dev, lib, @"cs_gen_3draws_w55");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        const float vtx[9 * 8] = {
            -0.9f,-0.6f,0,1, 0.9f,0.2f,0.2f,1,  -0.3f,-0.6f,0,1, 0.9f,0.2f,0.2f,1,  -0.6f,0.6f,0,1, 0.9f,0.5f,0.2f,1,
            -0.3f,-0.6f,0,1, 0.2f,0.9f,0.3f,1,   0.3f,-0.6f,0,1, 0.2f,0.9f,0.3f,1,   0.0f,0.6f,0,1, 0.2f,0.9f,0.7f,1,
             0.3f,-0.6f,0,1, 0.2f,0.4f,0.95f,1,  0.9f,-0.6f,0,1, 0.2f,0.4f,0.95f,1,  0.6f,0.6f,0,1, 0.7f,0.3f,0.95f,1,
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vtx length:sizeof(vtx) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ind = [dev newBufferWithLength:48 options:MTLResourceStorageModeShared];
        memset(ind.contents, 0, 48);
        id<MTLTexture> rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ind offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(3, 1, 1) threadsPerThreadgroup:MTLSizeMake(3, 1, 1)];
        [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ind indirectBufferOffset:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ind indirectBufferOffset:16];
        [re drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ind indirectBufferOffset:32];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2107_rp_multi_draw_indirect_offsets_0_16_32", rt, queue);
    }

    // 2108: E2E Deferred Lighting Pipeline (G-Buffer MRT + Depth Shadow Compare -> Tonemapped Output)
    {
        id<MTLTexture> g_alb = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> g_nrm = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA16Float);
        id<MTLTexture> g_mat = make_rt_w55(dev, 64, 64, MTLPixelFormatRG32Uint);
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:16 height:16 mipmapped:NO];
        dd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> sh_map = [dev newTextureWithDescriptor:dd];
        float sh_px[16 * 16];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) sh_px[y*16+x] = (x + y < 14) ? 0.35f : 0.75f;
        [sh_map replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:sh_px bytesPerRow:64];

        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp0.fragmentFunction = [lib newFunctionWithName:@"fs_gbuffer_w55"];
        rp0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp0.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        rp0.colorAttachments[2].pixelFormat = MTLPixelFormatRG32Uint;
        id<MTLRenderPipelineState> pso0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        id<MTLRenderPipelineState> pso1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_light_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *csd = [MTLSamplerDescriptor new];
        csd.minFilter = MTLSamplerMinMagFilterLinear; csd.magFilter = MTLSamplerMinMagFilterLinear;
        csd.sAddressMode = MTLSamplerAddressModeClampToEdge; csd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        csd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> s_cmp = [dev newSamplerStateWithDescriptor:csd];
        id<MTLTexture> out_rt = make_rt_w55(dev, 64, 64, MTLPixelFormatRGBA8Unorm);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> gts[3] = {g_alb, g_nrm, g_mat};
        for (int i = 0; i < 3; ++i) {
            rpd0.colorAttachments[i].texture = gts[i];
            rpd0.colorAttachments[i].loadAction = MTLLoadActionClear;
            rpd0.colorAttachments[i].storeAction = MTLStoreActionStore;
        }
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [re0 setRenderPipelineState:pso0]; [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w55(out_rt, MTLClearColorMake(0,0,0,1))];
        [re1 setRenderPipelineState:pso1];
        [re1 setFragmentTexture:g_alb atIndex:0]; [re1 setFragmentTexture:g_nrm atIndex:1];
        [re1 setFragmentTexture:g_mat atIndex:2]; [re1 setFragmentTexture:sh_map atIndex:3];
        [re1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re1 setFragmentSamplerState:s_cmp atIndex:1];
        [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_w55(out_dir, "2108_e2e_deferred_gbuffer_mrt_shadow_lighting", out_rt, queue);
    }
}
