// Wave 52 (1949..1988, 2000 TOTAL MILESTONE!)

static id<MTLComputePipelineState> make_cps_w52(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w52] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w52] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave52_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;

    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, id<MTLBuffer>, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s,
          id<MTLBuffer> in_buf, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w52(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, name, 4);
    };

    // 1949..1952: 64-bit hadd/rhadd/minmax/clamp/abs, mulhi/madhi, min3/max3/median3, signed extract_bits & float2<->u64
    run_comp_u32("cs_i64_hadd_minmax_abs_w52", 16, 16, 80, nil, "1949_comp_i64_hadd_rhadd_minmax_clamp_abs");
    run_comp_u32("cs_i64_mulhi_madhi_w52",     16, 16, 64, nil, "1950_comp_i64_mulhi_madhi");
    run_comp_u32("cs_i64_minmax3_med3_w52",    16, 16, 64, nil, "1951_comp_i64_min3_max3_median3");
    run_comp_u32("cs_i64_sext_bits_and_f2_w52",16, 16, 64, nil, "1952_comp_i64_signed_extract_bits_and_astype_f2");

    // 1953..1955: half vec misc, ivec min3/max3/median3, subword vec min3/rotate/reverse_bits
    run_fs("fs_half_vec_misc_w52", "1953_frag_half_vec_median3_fma_smoothstep_copysign");
    run_comp_u32("cs_ivec_minmax3_med3_w52",        16, 16, 64, nil, "1954_comp_ivec_uvec_min3_max3_median3_clamp");
    run_comp_u32("cs_subword_vec_min3_rot_rev_w52", 16, 16, 64, nil, "1955_comp_subword_vec_min3_rotate_revbits");

    // 1956: frexp, ldexp, modf, fmod on float4 & half2
    {
        float inp[64];
        for (int i = 0; i < 64; ++i) inp[i] = ((i & 1) ? -1.0f : 1.0f) * (0.375f + (float)i * 0.21f);
        id<MTLBuffer> ib = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        run_comp_u32("cs_fp_frexp_ldexp_modf_w52", 16, 16, 80, ib, "1956_comp_frexp_ldexp_modf_fmod_f4_h2");
    }

    // 1957..1960: pack/unpack norm, RGB565/sRGB, as_type byte4/ushort2, sincos all
    run_comp_u32("cs_pack_unpack_norm_all_w52", 16, 16, 80, nil, "1957_comp_pack_unpack_unorm_snorm_4x8_2x16");
    run_comp_u32("cs_pack_rgb565_srgb_w52",     16, 16, 64, nil, "1958_comp_pack_unpack_rgb565_and_srgb4x8");
    {
        uint32_t inp[16];
        for (uint32_t i = 0; i < 16; ++i) inp[i] = 0x3F800000u ^ (i * 0x01030507u);
        id<MTLBuffer> ib = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        run_comp_u32("cs_astype_byte4_u16x2_w52", 16, 16, 48, ib, "1959_comp_astype_uchar4_char4_ushort2_float");
    }
    run_fs("fs_sincos_all_w52", "1960_frag_sincos_float_and_half_vectors");

    // 1961..1962: nested switch i64, noinline subword/i64/struct
    run_comp_u32("cs_nested_switch_i64_w52",    16, 16, 32, nil, "1961_comp_nested_switch_for_i64_acc");
    run_comp_u32("cs_noinline_subword_i64_w52", 16, 16, 64, nil, "1962_comp_noinline_half4_short4_i64_struct");

    // 1963: threadgroup 2D arrays float[4][4], half[4][4], uint[4][4]
    {
        id<MTLComputePipelineState> cps = make_cps_w52(dev, lib, @"cs_tg_2d_arrays_w52");
        if (cps) {
            id<MTLBuffer> ob = [dev newBufferWithLength:48 * 4 options:MTLResourceStorageModeShared];
            memset(ob.contents, 0, 48 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "1963_comp_tg_2d_arrays_float_half_uint", ob, 48);
        }
    }

    // 1964: threadgroup atomic_int full suite
    run_comp_u32("cs_tg_atomic_int_all_w52", 16, 16, 8, nil, "1964_comp_tg_atomic_int_all_ops_and_cas");

    // 1965: device atomic_int signed min/max + CAS float max
    {
        id<MTLComputePipelineState> cps = make_cps_w52(dev, lib, @"cs_dev_atomic_int_cas_fmax_w52");
        if (cps) {
            float vals[16] = { -12.5f, 3.25f, 19.75f, -42.0f, 7.5f, 31.125f, -8.0f, 15.0f,
                               22.5f, -19.25f, 5.0f, 28.75f, -3.5f, 11.25f, 0.5f, -25.0f };
            int32_t init_res[4] = { 1000000, -1000000, 0, 0 };
            id<MTLBuffer> ib = [dev newBufferWithBytes:vals length:sizeof(vals) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ob = [dev newBufferWithBytes:init_res length:sizeof(init_res) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "1965_comp_dev_atomic_int_minmax_and_cas_fmax", ob, 4);
        }
    }

    // 1966: constant 2D LUTs
    run_fs("fs_const_2d_luts_w52", "1966_frag_const_2d_float_and_int_luts");

    // 1967: packed structs device R/W
    {
        id<MTLComputePipelineState> cps = make_cps_w52(dev, lib, @"cs_packed_struct_rw_w52");
        if (cps) {
            struct __attribute__((packed)) { float p3[3]; uint16_t h4[4]; int16_t s2[2]; uint8_t u4[4]; } recs[16];
            for (int i = 0; i < 16; ++i) {
                recs[i].p3[0] = (float)i * 0.5f; recs[i].p3[1] = 1.25f + (float)i; recs[i].p3[2] = 3.0f - (float)i * 0.25f;
                recs[i].h4[0] = 0x3C00; recs[i].h4[1] = 0x4000; recs[i].h4[2] = 0x3800; recs[i].h4[3] = 0x4200;
                recs[i].s2[0] = (int16_t)(i * 10 - 50); recs[i].s2[1] = (int16_t)(80 - i * 7);
                recs[i].u4[0] = (uint8_t)(i * 15); recs[i].u4[1] = (uint8_t)(255 - i * 11);
                recs[i].u4[2] = (uint8_t)(i * 9 + 20); recs[i].u4[3] = (uint8_t)(200 - i * 5);
            }
            id<MTLBuffer> ib = [dev newBufferWithBytes:recs length:sizeof(recs) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ob = [dev newBufferWithLength:sizeof(recs) options:MTLResourceStorageModeShared];
            id<MTLBuffer> cb_chk = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
            memset(ob.contents, 0, sizeof(recs)); memset(cb_chk.contents, 0, 16 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1]; [ce setBuffer:cb_chk offset:0 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "1967_comp_packed_struct_device_rw", cb_chk, 16);
        }
    }

    // 1968: local mutable int64_t[4] array
    run_comp_u32("cs_local_i64_array_w52", 16, 16, 32, nil, "1968_comp_local_mutable_i64_array");

    // 1969: texture2d::gather all 4 components + offset
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex2d_gather_off_w52", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            id<MTLTexture> tex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[16 * 16 * 4];
            for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                int i = (y * 16 + x) * 4;
                px[i+0] = (uint8_t)(x * 16); px[i+1] = (uint8_t)(y * 16);
                px[i+2] = (uint8_t)(((x + y) & 15) * 16); px[i+3] = (uint8_t)(255 - x * 8);
            }
            [tex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16 * 4];
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "1969_frag_tex2d_gather_xyzw_with_offset", 4);
        }
    }

    // 1970: depth2d::gather_compare
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_depth_gather_cmp_w52", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, 16, 16, MTLTextureUsageShaderRead, 1, 1);
            float dpx[16 * 16];
            for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) dpx[y * 16 + x] = (float)(x + y) / 31.0f;
            [dt replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:dpx bytesPerRow:16 * 4];
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            sd.compareFunction = MTLCompareFunctionLessEqual;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:dt atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "1970_frag_depth2d_gather_compare", 4);
        }
    }

    // 1971 & 1972: texture2d gradient2d & bias/min_lod_clamp on distinct-colored mip levels
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t mip_cols[5][4] = { {230,40,40,255}, {40,220,60,255}, {40,80,235,255}, {230,210,40,255}, {210,50,220,255} };
        for (int m = 0; m < 5; ++m) {
            int sz = 16 >> m;
            uint8_t buf[16 * 16 * 4];
            for (int k = 0; k < sz * sz; ++k) memcpy(&buf[k * 4], mip_cols[m], 4);
            [tex replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:m withBytes:buf bytesPerRow:sz * 4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        const char *fns[2] = { "fs_tex2d_grad_mip_w52", "fs_tex2d_bias_minlod_w52" };
        const char *nms[2] = { "1971_frag_tex2d_sample_gradient2d_mip", "1972_frag_tex2d_sample_bias_and_min_lod_clamp" };
        for (int k = 0; k < 2; ++k) {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", [NSString stringWithUTF8String:fns[k]], MTLPixelFormatRGBA8Unorm, nil, nil);
            if (!pso) continue;
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, nms[k], 4);
        }
    }

    // 1973: texture2d_array mip 0/1 + get_array_size + get_num_mip_levels
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex2da_mip_meta_w52", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:YES];
            td.textureType = MTLTextureType2DArray; td.arrayLength = 3; td.mipmapLevelCount = 2; td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            for (int sl = 0; sl < 3; ++sl) {
                uint8_t m0[8 * 8 * 4], m1[4 * 4 * 4];
                for (int i = 0; i < 64; ++i) { m0[i*4+0] = (uint8_t)(sl * 80 + 40); m0[i*4+1] = 200; m0[i*4+2] = 60; m0[i*4+3] = 255; }
                for (int i = 0; i < 16; ++i) { m1[i*4+0] = 240; m1[i*4+1] = (uint8_t)(sl * 70 + 30); m1[i*4+2] = 180; m1[i*4+3] = 255; }
                [tex replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:sl withBytes:m0 bytesPerRow:8*4 bytesPerImage:0];
                [tex replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:1 slice:sl withBytes:m1 bytesPerRow:4*4 bytesPerImage:0];
            }
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "1973_frag_tex2d_array_mip_and_metadata", 4);
        }
    }

    // 1974: texturecube explicit level 0/1 across 6 faces
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_texcube_mip_w52", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:YES];
            td.mipmapLevelCount = 2; td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            uint8_t c0[6][4] = {{240,40,40,255},{40,240,40,255},{40,40,240,255},{240,240,40,255},{40,240,240,255},{240,40,240,255}};
            uint8_t c1[6][4] = {{120,20,20,255},{20,120,20,255},{20,20,120,255},{120,120,20,255},{20,120,120,255},{120,20,120,255}};
            for (int f = 0; f < 6; ++f) {
                uint8_t m0[8*8*4], m1[4*4*4];
                for (int i = 0; i < 64; ++i) memcpy(&m0[i*4], c0[f], 4);
                for (int i = 0; i < 16; ++i) memcpy(&m1[i*4], c1[f], 4);
                [tex replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:f withBytes:m0 bytesPerRow:8*4 bytesPerImage:0];
                [tex replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:1 slice:f withBytes:m1 bytesPerRow:4*4 bytesPerImage:0];
            }
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "1974_frag_texcube_explicit_mip_all_6_faces", 4);
        }
    }

    // 1975: texture3d explicit level 0/1 + dimensions
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex3d_mip_meta_w52", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor new];
            td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
            td.width = 8; td.height = 8; td.depth = 4; td.mipmapLevelCount = 2; td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            uint8_t m0[8*8*4*4], m1[4*4*2*4];
            for (int z = 0; z < 4; ++z) for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                int i = ((z*8 + y)*8 + x)*4;
                m0[i+0] = (uint8_t)(x * 32); m0[i+1] = (uint8_t)(y * 32); m0[i+2] = 100; m0[i+3] = 255;
            }
            for (int z = 0; z < 2; ++z) for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
                int i = ((z*4 + y)*4 + x)*4;
                m1[i+0] = (uint8_t)(220 - x * 40); m1[i+1] = (uint8_t)(60 + y * 40); m1[i+2] = 200; m1[i+3] = 255;
            }
            [tex replaceRegion:MTLRegionMake3D(0, 0, 0, 8, 8, 4) mipmapLevel:0 slice:0 withBytes:m0 bytesPerRow:8*4 bytesPerImage:8*8*4];
            [tex replaceRegion:MTLRegionMake3D(0, 0, 0, 4, 4, 2) mipmapLevel:1 slice:0 withBytes:m1 bytesPerRow:4*4 bytesPerImage:4*4*4];
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "1975_frag_tex3d_explicit_mip_and_dims", 4);
        }
    }

    // 1976: texture1d_array compute write + fragment read/sample
    {
        id<MTLComputePipelineState> cps = make_cps_w52(dev, lib, @"cs_write_tex1da_w52");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_read_tex1da_w52", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (cps && pso) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor new];
            td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
            td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4;
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(16, 4, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "1976_comp_write_tex1d_array_and_frag_read_sample", 4);
        }
    }

    // 1977: Constant blend color + ReverseSubtract blend op
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_blend_const_revsub_w52", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.colorAttachments[0].blendingEnabled = YES;
                d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
                d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
                d.colorAttachments[0].rgbBlendOperation = MTLBlendOperationReverseSubtract;
                d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
                d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
            });
        if (pso) {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.85, 0.9, 0.75, 1.0);
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso];
            [re setBlendColorRed:0.6f green:0.4f blue:0.8f alpha:0.25f];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "1977_rp_blend_const_color_and_reverse_subtract", 4);
        }
    }

    // 1978: 4-attachment mixed-format MRT + composite
    {
        id<MTLRenderPipelineState> pso_mrt = make_pso(dev, lib, @"vs_fullscreen", @"fs_mrt4_mixed_w52", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
                d.colorAttachments[2].pixelFormat = MTLPixelFormatR32Float;
                d.colorAttachments[3].pixelFormat = MTLPixelFormatRG16Float;
            });
        id<MTLRenderPipelineState> pso_cmp = make_pso(dev, lib, @"vs_fullscreen", @"fs_mrt4_comp_w52", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso_mrt && pso_cmp) {
            id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatR32Float, W, H, MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t3 = make_tex2d(dev, MTLPixelFormatRG16Float, W, H, MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            id<MTLTexture> ts[4] = {t0, t1, t2, t3};
            for (int i = 0; i < 4; ++i) {
                rp1.colorAttachments[i].texture = ts[i];
                rp1.colorAttachments[i].loadAction = MTLLoadActionClear;
                rp1.colorAttachments[i].storeAction = MTLStoreActionStore;
            }
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pso_mrt]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e1 endEncoding];
            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:pso_cmp];
            for (int i = 0; i < 4; ++i) [e2 setFragmentTexture:ts[i] atIndex:i];
            [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "1978_rp_mrt4_mixed_formats_and_composite", 4);
        }
    }

    // 1979: Per-attachment MTLColorWriteMask in MRT
    {
        id<MTLRenderPipelineState> pso_mrt = make_pso(dev, lib, @"vs_fullscreen", @"fs_mrt", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.colorAttachments[0].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskBlue;
                d.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
                d.colorAttachments[1].writeMask = MTLColorWriteMaskGreen | MTLColorWriteMaskAlpha;
            });
        id<MTLRenderPipelineState> pso_cmp = make_pso(dev, lib, @"vs_fullscreen", @"fs_mrt4_comp_w52", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso_mrt && pso_cmp) {
            id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = t0; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.9, 0.2, 1.0);
            rp1.colorAttachments[1].texture = t1; rp1.colorAttachments[1].loadAction = MTLLoadActionClear; rp1.colorAttachments[1].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[1].clearColor = MTLClearColorMake(0.8, 0.1, 0.7, 1.0);
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pso_mrt]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e1 endEncoding];
            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:pso_cmp];
            [e2 setFragmentTexture:t0 atIndex:0]; [e2 setFragmentTexture:t1 atIndex:1];
            [e2 setFragmentTexture:t0 atIndex:2]; [e2 setFragmentTexture:t1 atIndex:3];
            [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "1979_rp_mrt_per_attachment_color_write_mask", 4);
        }
    }

    // 1980: Stencil IncrementWrap & DecrementWrap
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.stencilAttachmentPixelFormat = MTLPixelFormatStencil8; });
        if (pso) {
            MTLDepthStencilDescriptor *d_inc = [MTLDepthStencilDescriptor new];
            d_inc.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
            d_inc.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
            d_inc.backFaceStencil = d_inc.frontFaceStencil;
            MTLDepthStencilDescriptor *d_dec = [MTLDepthStencilDescriptor new];
            d_dec.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
            d_dec.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationDecrementWrap;
            d_dec.backFaceStencil = d_dec.frontFaceStencil;
            MTLDepthStencilDescriptor *d_eq = [MTLDepthStencilDescriptor new];
            d_eq.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
            d_eq.backFaceStencil = d_eq.frontFaceStencil;
            id<MTLDepthStencilState> s_inc = [dev newDepthStencilStateWithDescriptor:d_inc];
            id<MTLDepthStencilState> s_dec = [dev newDepthStencilStateWithDescriptor:d_dec];
            id<MTLDepthStencilState> s_eq  = [dev newDepthStencilStateWithDescriptor:d_eq];
            float q_l[6*8] = { -1,-1,0,1, .2f,.2f,.2f,1,  .25f,-1,0,1, .2f,.2f,.2f,1,  -1,1,0,1, .2f,.2f,.2f,1,
                                .25f,-1,0,1, .2f,.2f,.2f,1, .25f,1,0,1, .2f,.2f,.2f,1,  -1,1,0,1, .2f,.2f,.2f,1 };
            float q_r[6*8] = { -.25f,-1,0,1, .3f,.3f,.3f,1,  1,-1,0,1, .3f,.3f,.3f,1,  -.25f,1,0,1, .3f,.3f,.3f,1,
                                1,-1,0,1, .3f,.3f,.3f,1,  1,1,0,1, .3f,.3f,.3f,1,  -.25f,1,0,1, .3f,.3f,.3f,1 };
            float q_all[6*8] = { -1,-1,0,1, 1,.8f,.1f,1,  1,-1,0,1, 1,.8f,.1f,1,  -1,1,0,1, 1,.8f,.1f,1,
                                  1,-1,0,1, 1,.8f,.1f,1,  1,1,0,1, 1,.8f,.1f,1,  -1,1,0,1, 1,.8f,.1f,1 };
            id<MTLBuffer> bl = [dev newBufferWithBytes:q_l length:sizeof(q_l) options:MTLResourceStorageModeShared];
            id<MTLBuffer> br = [dev newBufferWithBytes:q_r length:sizeof(q_r) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ba = [dev newBufferWithBytes:q_all length:sizeof(q_all) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLTexture> st = make_tex2d(dev, MTLPixelFormatStencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 255;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso];
            [re setDepthStencilState:s_inc]; [re setVertexBuffer:bl offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; // 255->0
            [re setDepthStencilState:s_dec]; [re setVertexBuffer:br offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; // 0->255 in overlap, 255->254 on right
            [re setDepthStencilState:s_eq]; [re setStencilReferenceValue:255]; [re setVertexBuffer:ba offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "1980_rp_stencil_increment_decrement_wrap", 4);
        }
    }

    // 1981: DepthClipModeClamp vs Clip
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_depth_clip_w52", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; });
        if (pso) {
            MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
            dsd.depthCompareFunction = MTLCompareFunctionLessEqual; dsd.depthWriteEnabled = YES;
            id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
            // Left quad has z=1.5 (clipped under Clip, clamped to 1.0 under Clamp); Right quad has z=-0.5
            float v[12 * 4] = {
                -0.9f,-0.8f, 1.5f, 0.9f,  -0.1f,-0.8f, 1.5f, 0.9f,  -0.9f, 0.8f, 1.5f, 0.9f,
                -0.1f,-0.8f, 1.5f, 0.9f,  -0.1f, 0.8f, 1.5f, 0.9f,  -0.9f, 0.8f, 1.5f, 0.9f,
                 0.1f,-0.8f,-0.5f, 0.2f,   0.9f,-0.8f,-0.5f, 0.2f,   0.1f, 0.8f,-0.5f, 0.2f,
                 0.9f,-0.8f,-0.5f, 0.2f,   0.9f, 0.8f,-0.5f, 0.2f,   0.1f, 0.8f,-0.5f, 0.2f,
            };
            id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.2, 1.0);
            rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setDepthStencilState:dss]; [re setVertexBuffer:vb offset:0 atIndex:0];
            [re setDepthClipMode:MTLDepthClipModeClamp];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; // clamped -> visible
            [re setDepthClipMode:MTLDepthClipModeClip];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:6 vertexCount:6]; // clipped -> invisible
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "1981_rp_depth_clip_mode_clamp_vs_clip", 4);
        }
    }

    // 1982: Indexed TriangleStrip with 0xFFFF primitive restart + baseVertex=1 + baseInstance=1
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tristrip_inst_w50", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            float v[9 * 4] = {
                0,0,0,0, // dummy skipped by baseVertex=1
                -0.8f,-0.25f, 0.9f,0.1f,  -0.2f,-0.25f, 0.9f,0.4f,  -0.8f, 0.25f, 0.2f,0.9f,  -0.2f, 0.25f, 0.2f,0.5f,
                 0.2f,-0.25f, 0.1f,0.9f,   0.8f,-0.25f, 0.5f,0.9f,   0.2f, 0.25f, 0.9f,0.8f,   0.8f, 0.25f, 0.9f,0.2f,
            };
            uint16_t idx[9] = { 0, 1, 2, 3, 0xFFFF, 4, 5, 6, 7 };
            id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt16
                          indexBuffer:ib indexBufferOffset:0 instanceCount:2 baseVertex:1 baseInstance:1];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "1982_vert_indexed_tristrip_restart_basev_basei", 4);
        }
    }

    // 1983: Vertex texture fetch (VTF) displacement
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vtf_displace_w52", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            id<MTLTexture> hm = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[8*8*4];
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                int i = (y*8+x)*4; px[i+0] = (uint8_t)(x * 32 + 16); px[i+1] = 0; px[i+2] = 0; px[i+3] = 255;
            }
            [hm replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:px bytesPerRow:8*4];
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            float v[6 * 4] = {
                -0.7f,-0.7f, 0.1f,0.2f,   0.7f,-0.7f, 0.9f,0.2f,  -0.7f, 0.2f, 0.1f,0.8f,
                 0.7f,-0.7f, 0.9f,0.2f,   0.7f, 0.2f, 0.9f,0.8f,  -0.7f, 0.2f, 0.1f,0.8f,
            };
            id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
            [re setVertexTexture:hm atIndex:0]; [re setVertexSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "1983_vert_texture_fetch_displacement", 4);
        }
    }

    // 1984: PerInstance vertex attribute with stepRate=2 across 4 instances
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 8; vd.attributes[2].bufferIndex = 1;
        vd.layouts[1].stride = 24; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 2;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_steprate2_w52", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, vd, nil);
        if (pso) {
            float q[6 * 2] = { -0.25f,-0.25f, 0.25f,-0.25f, -0.25f,0.25f,  0.25f,-0.25f, 0.25f,0.25f, -0.25f,0.25f };
            float inst[2 * 6] = { 0.0f,-0.45f, 0.9f,0.2f,0.2f,1.0f,  0.0f,0.45f, 0.2f,0.8f,0.9f,1.0f };
            id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b1 = [dev newBufferWithBytes:inst length:sizeof(inst) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "1984_vert_per_instance_steprate_2", 4);
        }
    }

    // 1985: Blit 2D-array slice-to-slice copy (slice 2 -> slice 0) + fillBuffer unaligned offset
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t s0[4*4*4], s2[4*4*4];
        memset(s0, 0x11, sizeof(s0));
        for (int i = 0; i < 64; ++i) s2[i] = (uint8_t)(0x40 + i);
        [tex replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 slice:0 withBytes:s0 bytesPerRow:16 bytesPerImage:0];
        [tex replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 slice:2 withBytes:s2 bytesPerRow:16 bytesPerImage:0];
        id<MTLBuffer> ob = [dev newBufferWithLength:96 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0x22, 96);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:tex sourceSlice:2 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,4,1)
                  toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,4,1)
                   toBuffer:ob destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:64];
        [be fillBuffer:ob range:NSMakeRange(67, 21) value:0xA5];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1985_blit_tex2da_slice_copy_and_unaligned_fillbuf", ob, 24);
    }

    // 1986: MTLLoadActionLoad preserving color + depth across 2 separate command buffers
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_depth_clip_w52", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; });
        if (pso) {
            MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
            dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
            id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
            float v1[6*4] = { -0.8f,-0.8f,0.4f,0.9f,  0.2f,-0.8f,0.4f,0.9f, -0.8f,0.8f,0.4f,0.9f,
                               0.2f,-0.8f,0.4f,0.9f,  0.2f,0.8f,0.4f,0.9f,  -0.8f,0.8f,0.4f,0.9f };
            float v2[6*4] = { -0.2f,-0.6f,0.6f,0.1f,  0.8f,-0.6f,0.6f,0.1f, -0.2f,0.6f,0.6f,0.1f,
                               0.8f,-0.6f,0.6f,0.1f,  0.8f,0.6f,0.6f,0.1f,  -0.2f,0.6f,0.6f,0.1f };
            id<MTLBuffer> b1 = [dev newBufferWithBytes:v1 length:sizeof(v1) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b2 = [dev newBufferWithBytes:v2 length:sizeof(v2) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
            // CB1: draw front quad at z=0.4
            id<MTLCommandBuffer> cb1 = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionStore; rp1.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> e1 = [cb1 renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pso]; [e1 setDepthStencilState:dss]; [e1 setVertexBuffer:b1 offset:0 atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e1 endEncoding]; [cb1 commit]; [cb1 waitUntilCompleted];
            // CB2: LoadActionLoad color + depth, draw farther quad at z=0.6 (occluded in overlap!)
            id<MTLCommandBuffer> cb2 = [queue commandBuffer];
            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionLoad; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp2.depthAttachment.texture = dt; rp2.depthAttachment.loadAction = MTLLoadActionLoad; rp2.depthAttachment.storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e2 = [cb2 renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:pso]; [e2 setDepthStencilState:dss]; [e2 setVertexBuffer:b2 offset:0 atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e2 endEncoding]; [cb2 commit]; [cb2 waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "1986_rp_load_action_load_color_and_depth_2cb", 4);
        }
    }

    // 1987: 4-thread simd_broadcast/min/max/and/or/xor
    run_comp_u32("cs_simd_reduce_bit_w52", 4, 4, 28, nil, "1987_comp_simd_broadcast_minmax_bitops_4threads");

    // 1988: 2000th TEST MILESTONE E2E — Compute PBR normal/height map -> Shadow pass -> Lit ACES tonemap
    {
        id<MTLComputePipelineState> cps = make_cps_w52(dev, lib, @"cs_pbr_hmap_w52");
        id<MTLRenderPipelineState> pso_sh = make_pso(dev, lib, @"vs_depth_clip_w52", nil, MTLPixelFormatInvalid, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; });
        id<MTLRenderPipelineState> pso_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_pbr_aces_w52", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (cps && pso_sh && pso_lit) {
            MTLTextureDescriptor *nd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:32 height:32 mipmapped:YES];
            nd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            id<MTLTexture> nmap = [dev newTextureWithDescriptor:nd];
            id<MTLTexture> smap = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> rt   = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
            dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
            id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
            float occ[6*4] = { -0.5f,-0.5f,0.3f,0,  0.3f,-0.5f,0.3f,0, -0.5f,0.4f,0.3f,0,
                                0.3f,-0.5f,0.3f,0,  0.3f,0.4f,0.3f,0,  -0.5f,0.4f,0.3f,0 };
            id<MTLBuffer> ob = [dev newBufferWithBytes:occ length:sizeof(occ) options:MTLResourceStorageModeShared];
            MTLSamplerDescriptor *sl = [MTLSamplerDescriptor new];
            sl.minFilter = MTLSamplerMinMagFilterLinear; sl.magFilter = MTLSamplerMinMagFilterLinear;
            MTLSamplerDescriptor *sc = [MTLSamplerDescriptor new];
            sc.minFilter = MTLSamplerMinMagFilterNearest; sc.magFilter = MTLSamplerMinMagFilterNearest;
            sc.compareFunction = MTLCompareFunctionLessEqual;
            id<MTLSamplerState> s_lin = [dev newSamplerStateWithDescriptor:sl];
            id<MTLSamplerState> s_cmp = [dev newSamplerStateWithDescriptor:sc];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:nmap atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32, 32, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be generateMipmapsForTexture:nmap];
            [be endEncoding];
            MTLRenderPassDescriptor *rp_sh = [MTLRenderPassDescriptor renderPassDescriptor];
            rp_sh.depthAttachment.texture = smap; rp_sh.depthAttachment.loadAction = MTLLoadActionClear;
            rp_sh.depthAttachment.storeAction = MTLStoreActionStore; rp_sh.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> es = [cb renderCommandEncoderWithDescriptor:rp_sh];
            [es setRenderPipelineState:pso_sh]; [es setDepthStencilState:dss]; [es setVertexBuffer:ob offset:0 atIndex:0];
            [es drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [es endEncoding];
            MTLRenderPassDescriptor *rp_lit = [MTLRenderPassDescriptor renderPassDescriptor];
            rp_lit.colorAttachments[0].texture = rt; rp_lit.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp_lit.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> el = [cb renderCommandEncoderWithDescriptor:rp_lit];
            [el setRenderPipelineState:pso_lit];
            [el setFragmentTexture:nmap atIndex:0]; [el setFragmentTexture:smap atIndex:1];
            [el setFragmentSamplerState:s_lin atIndex:0]; [el setFragmentSamplerState:s_cmp atIndex:1];
            [el drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [el endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "1988_e2e_2000th_pbr_shadow_aces_milestone", 4);
        }
    }
}
