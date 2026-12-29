// Wave 50 (1869..1908): 40 differential tests (1,920 TOTAL — 50TH WAVE MILESTONE!)

static id<MTLComputePipelineState> make_cpso_w50(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}

static void run_wave50_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W50(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1869: as_type<half4>(uint2), short4(uint2), uchar4(uint), char4(int) ----
    if (!w_filter || strstr("1869_comp_astype_rev_half4_short4_uchar4_char4", w_filter)) {
        uint32_t in_u[32];
        uint16_t hs[4] = {0x3400, 0x3800, 0xBC00, 0x4000}; // 0.25, 0.5, -1.0, 2.0
        for (int i = 0; i < 16; ++i) {
            in_u[i*2+0] = (uint32_t)hs[i & 3] | ((uint32_t)hs[(i+1) & 3] << 16u);
            in_u[i*2+1] = (uint32_t)hs[(i+2) & 3] | ((uint32_t)hs[(i+3) & 3] << 16u);
        }
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_u length:sizeof(in_u) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w50(dev, lib, @"cs_astype_rev_w50");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1869_comp_astype_rev_half4_short4_uchar4_char4", ob, 16*4);
    }

    // ---- 1870: as_type<uint2>(half4) with +-Inf & -0.0h ----
    if (!w_filter || strstr("1870_comp_astype_uint2_half4_with_inf_and_negzero", w_filter)) {
        float inf = __builtin_inff();
        float in_f[16] = {
            0.5f, -1.0f, inf, -inf,
            -0.0f, 0.0f, 2.0f, -0.25f,
            inf, inf, -inf, -inf,
            1.5f, 3.0f, -4.0f, 0.125f
        };
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_f length:sizeof(in_f) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:8*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w50(dev, lib, @"cs_astype_half4_inf_w50");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1870_comp_astype_uint2_half4_with_inf_and_negzero", ob, 8);
    }

    // ---- 1871..1875: Subword vector mulhi/madhi, mul24+absdiff, sat/hadd/rot, bitops, bitfield ----
    {
        struct { const char *name; NSString *fn; uint32_t words; } ccs[5] = {
            {"1871_comp_subword_vec_mulhi_and_madhi",            @"cs_subword_vec_mulhi_w50",    16*4},
            {"1872_comp_vec_mul24_mad24_and_subword_absdiff",    @"cs_mul24_absdiff_w50",        16*5},
            {"1873_comp_subword_vec_rotate_addsat_subsat_hadd",  @"cs_subword_vec_sat_w50",      16*4},
            {"1874_comp_subword_vec_clz_ctz_popcount_revbits",   @"cs_subword_vec_bitops_w50",   16*4},
            {"1875_comp_subword_vec_extract_and_insert_bits",    @"cs_subword_vec_bitfield_w50", 16*4},
        };
        for (int i = 0; i < 5; ++i) {
            if (w_filter && !strstr(ccs[i].name, w_filter)) continue;
            id<MTLBuffer> ob = [dev newBufferWithLength:ccs[i].words*4 options:MTLResourceStorageModeShared];
            id<MTLComputePipelineState> cp = make_cpso_w50(dev, lib, ccs[i].fn);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, ccs[i].name, ob, ccs[i].words);
        }
    }

    // ---- 1876: int64_t / uint64_t in vertex shader ----
    if (!w_filter || strstr("1876_vert_int64_uint64_vertex_shader_arith", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_i64_vert_w50", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1876_vert_int64_uint64_vertex_shader_arith", rt, W, H);
    }

    // ---- 1877: local int64_t[4] & threadgroup int64_t[16] ----
    if (!w_filter || strstr("1877_comp_local_and_threadgroup_int64_arrays", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w50(dev, lib, @"cs_i64_local_and_tg_w50");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1877_comp_local_and_threadgroup_int64_arrays", ob, 32);
    }

    // ---- 1878..1880: dyn mat col/row, 4-level nested loops, const struct array ----
    RUN_FSQ_W50("1878_frag_matrix_dynamic_col_and_row_indexing", "fs_mat_dyn_col_row_w50", {});
    RUN_FSQ_W50("1879_frag_4_level_nested_loops_break_continue_switch", "fs_4level_nested_loops_w50", {});
    RUN_FSQ_W50("1880_frag_const_struct_array_lut_dynamic_index", "fs_const_struct_arr_w50", {});

    // ---- 1881: 6 SSBOs bound simultaneously ----
    if (!w_filter || strstr("1881_comp_6_ssbos_bound_simultaneously", w_filter)) {
        uint32_t d[4][16];
        for (int k = 0; k < 4; ++k) for (int i = 0; i < 16; ++i) d[k][i] = (uint32_t)((k+1)*100 + i*(k+3));
        id<MTLBuffer> bs[4];
        for (int k = 0; k < 4; ++k) bs[k] = [dev newBufferWithBytes:d[k] length:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> o0 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> o1 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w50(dev, lib, @"cs_6_ssbos_w50");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp];
        for (int k = 0; k < 4; ++k) [ce setBuffer:bs[k] offset:0 atIndex:k];
        [ce setBuffer:o0 offset:0 atIndex:4]; [ce setBuffer:o1 offset:0 atIndex:5];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t merged[32]; memcpy(merged, [o0 contents], 64); memcpy(merged + 16, [o1 contents], 64);
        id<MTLBuffer> om = [dev newBufferWithBytes:merged length:128 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "1881_comp_6_ssbos_bound_simultaneously", om, 32);
    }

    // ---- 1882: 8 textures bound simultaneously ----
    if (!w_filter || strstr("1882_frag_8_textures_bound_simultaneously", w_filter)) {
        id<MTLTexture> ts[8];
        uint8_t cols[8][3] = {{230,40,40},{40,220,40},{40,80,235},{230,220,40},{220,40,220},{40,220,220},{230,130,40},{150,150,230}};
        for (int k = 0; k < 8; ++k) {
            ts[k] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 4, 4, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[4*4*4];
            for (int i = 0; i < 16; ++i) { px[i*4+0]=cols[k][0]; px[i*4+1]=cols[k][1]; px[i*4+2]=cols[k][2]; px[i*4+3]=255; }
            [ts[k] replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 withBytes:px bytesPerRow:16];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W50("1882_frag_8_textures_bound_simultaneously", "fs_8_textures_w50", {
            for (int k = 0; k < 8; ++k) [_enc setFragmentTexture:ts[k] atIndex:k];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1883: Anisotropic sampler + lodMinClamp / lodMaxClamp ----
    if (!w_filter || strstr("1883_tex_sampler_anisotropy_and_lod_min_max_clamp", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 4, 1);
        uint8_t cols[4][3] = {{230,50,50},{50,220,50},{50,80,230},{230,220,50}};
        for (int m = 0; m < 4; ++m) {
            int sz = 16 >> m; uint8_t buf[16*16*4];
            for (int i = 0; i < sz*sz; ++i) { buf[i*4+0]=cols[m][0]; buf[i*4+1]=cols[m][1]; buf[i*4+2]=cols[m][2]; buf[i*4+3]=255; }
            [t replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m withBytes:buf bytesPerRow:sz*4];
        }
        MTLSamplerDescriptor *d0 = [MTLSamplerDescriptor new];
        d0.minFilter = MTLSamplerMinMagFilterLinear; d0.magFilter = MTLSamplerMinMagFilterLinear; d0.mipFilter = MTLSamplerMipFilterNearest;
        d0.maxAnisotropy = 4; d0.lodMinClamp = 1.0f; d0.lodMaxClamp = 1.0f;
        d0.sAddressMode = MTLSamplerAddressModeRepeat; d0.tAddressMode = MTLSamplerAddressModeRepeat;
        MTLSamplerDescriptor *d1 = [MTLSamplerDescriptor new];
        d1.minFilter = MTLSamplerMinMagFilterLinear; d1.magFilter = MTLSamplerMinMagFilterLinear; d1.mipFilter = MTLSamplerMipFilterNearest;
        d1.maxAnisotropy = 8; d1.lodMinClamp = 2.0f; d1.lodMaxClamp = 2.0f;
        d1.sAddressMode = MTLSamplerAddressModeRepeat; d1.tAddressMode = MTLSamplerAddressModeRepeat;
        id<MTLSamplerState> s0 = [dev newSamplerStateWithDescriptor:d0], s1 = [dev newSamplerStateWithDescriptor:d1];
        RUN_FSQ_W50("1883_tex_sampler_anisotropy_and_lod_min_max_clamp", "fs_aniso_lodclamp_w50", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:s0 atIndex:0]; [_enc setFragmentSamplerState:s1 atIndex:1];
        });
    }

    // ---- 1884..1887: Compute write() into 8/16 Sint & Uint textures + fragment read() ----
    {
        struct { const char *name; MTLPixelFormat f0, f1, f2; int is_signed; int32_t sc; float inv_sc; } wcs[4] = {
            {"1884_comp_write_r16s_rg16s_rgba16s_then_read", MTLPixelFormatR16Sint, MTLPixelFormatRG16Sint, MTLPixelFormatRGBA16Sint, 1, 2000, 1.0f/16000.0f},
            {"1885_comp_write_r8u_rg8u_rgba8u_then_read",    MTLPixelFormatR8Uint,  MTLPixelFormatRG8Uint,  MTLPixelFormatRGBA8Uint,  0, 15,   1.0f/240.0f},
            {"1886_comp_write_r8s_rg8s_rgba8s_then_read",    MTLPixelFormatR8Sint,  MTLPixelFormatRG8Sint,  MTLPixelFormatRGBA8Sint,  1, 14,   1.0f/128.0f},
            {"1887_comp_write_r16u_rg16u_rgba16u_then_read", MTLPixelFormatR16Uint, MTLPixelFormatRG16Uint, MTLPixelFormatRGBA16Uint, 0, 3000, 1.0f/48000.0f},
        };
        for (int ci = 0; ci < 4; ++ci) {
            if (w_filter && !strstr(wcs[ci].name, w_filter)) continue;
            id<MTLTexture> t0 = make_tex2d(dev, wcs[ci].f0, 8, 8, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
            id<MTLTexture> t1 = make_tex2d(dev, wcs[ci].f1, 8, 8, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
            id<MTLTexture> t2 = make_tex2d(dev, wcs[ci].f2, 8, 8, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
            id<MTLComputePipelineState> cp = make_cpso_w50(dev, lib, wcs[ci].is_signed ? @"cs_write_3sint_w50" : @"cs_write_3uint_w50");
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cp]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1]; [ce setTexture:t2 atIndex:2];
            int32_t sc = wcs[ci].sc; [ce setBytes:&sc length:4 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            float inv = wcs[ci].inv_sc;
            RUN_FSQ_W50(wcs[ci].name, wcs[ci].is_signed ? "fs_read_3sint_w50" : "fs_read_3uint_w50", {
                [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentTexture:t2 atIndex:2];
                [_enc setFragmentBytes:&inv length:4 atIndex:0];
            });
        }
    }

    // ---- 1888: Compute write() into R16Unorm, RG16Unorm, RGBA16Unorm ----
    if (!w_filter || strstr("1888_comp_write_r16unorm_rg16unorm_rgba16unorm_then_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Unorm,    8, 8, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Unorm,   8, 8, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA16Unorm, 8, 8, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLComputePipelineState> cp = make_cpso_w50(dev, lib, @"cs_write_3unorm16_w50");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1]; [ce setTexture:t2 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W50("1888_comp_write_r16unorm_rg16unorm_rgba16unorm_then_sample", "fs_f32_blend_comp_w48", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentTexture:t2 atIndex:2];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1889: Compute read_write texture2d_array R16Float & RGBA16Float ----
    if (!w_filter || strstr("1889_comp_read_write_tex2d_array_r16f_rgba16f", w_filter)) {
        MTLTextureDescriptor *d0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Float width:8 height:8 mipmapped:NO];
        d0.textureType = MTLTextureType2DArray; d0.arrayLength = 3; d0.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:8 height:8 mipmapped:NO];
        d1.textureType = MTLTextureType2DArray; d1.arrayLength = 3; d1.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:d0], t1 = [dev newTextureWithDescriptor:d1];
        uint16_t p0[64], p1[64*4];
        for (int s = 0; s < 3; ++s) {
            for (int i = 0; i < 64; ++i) { p0[i] = 0x3400; p1[i*4+0]=0x3800; p1[i*4+1]=0x3400; p1[i*4+2]=0x3000; p1[i*4+3]=0x3C00; }
            [t0 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:s withBytes:p0 bytesPerRow:8*2 bytesPerImage:64*2];
            [t1 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:s withBytes:p1 bytesPerRow:8*8 bytesPerImage:64*8];
        }
        id<MTLComputePipelineState> cp = make_cpso_w50(dev, lib, @"cs_rw_2da_f16_w50");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,3) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W50("1889_comp_read_write_tex2d_array_r16f_rgba16f", "fs_sample_2da_f16_w50", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1890: Compute write() into texture1d RGBA16Float & R32Uint ----
    if (!w_filter || strstr("1890_comp_write_tex1d_rgba16f_and_r32u_then_read", w_filter)) {
        MTLTextureDescriptor *df = [MTLTextureDescriptor new];
        df.textureType = MTLTextureType1D; df.pixelFormat = MTLPixelFormatRGBA16Float; df.width = 16; df.height = 1; df.depth = 1;
        df.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        MTLTextureDescriptor *du = [MTLTextureDescriptor new];
        du.textureType = MTLTextureType1D; du.pixelFormat = MTLPixelFormatR32Uint; du.width = 16; du.height = 1; du.depth = 1;
        du.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tf = [dev newTextureWithDescriptor:df], tu = [dev newTextureWithDescriptor:du];
        id<MTLComputePipelineState> cp = make_cpso_w50(dev, lib, @"cs_write_tex1d_w50");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:tf atIndex:0]; [ce setTexture:tu atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W50("1890_comp_write_tex1d_rgba16f_and_r32u_then_read", "fs_read_tex1d_w50", {
            [_enc setFragmentTexture:tf atIndex:0]; [_enc setFragmentTexture:tu atIndex:1];
        });
    }

    // ---- 1891: Compute write() into texture3d R32Uint & RGBA8Uint ----
    if (!w_filter || strstr("1891_comp_write_tex3d_r32u_and_rgba8u_then_read", w_filter)) {
        MTLTextureDescriptor *d0 = [MTLTextureDescriptor new];
        d0.textureType = MTLTextureType3D; d0.pixelFormat = MTLPixelFormatR32Uint; d0.width=4; d0.height=4; d0.depth=4;
        d0.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor new];
        d1.textureType = MTLTextureType3D; d1.pixelFormat = MTLPixelFormatRGBA8Uint; d1.width=4; d1.height=4; d1.depth=4;
        d1.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:d0], t1 = [dev newTextureWithDescriptor:d1];
        id<MTLComputePipelineState> cp = make_cpso_w50(dev, lib, @"cs_write_tex3d_u_w50");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,4,4)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W50("1891_comp_write_tex3d_r32u_and_rgba8u_then_read", "fs_read_tex3d_u_w50", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1892: depth2d sample_compare with 4 compare functions ----
    if (!w_filter || strstr("1892_tex_depth2d_sample_compare_4_compare_funcs", w_filter)) {
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, 8, 8, MTLTextureUsageShaderRead, 1, 1);
        float px[64];
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) px[y*8+x] = (x < 3) ? 0.25f : ((x < 5) ? 0.5f : 0.75f);
        [dt replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];
        MTLCompareFunction fns[4] = {MTLCompareFunctionLess, MTLCompareFunctionLessEqual, MTLCompareFunctionGreater, MTLCompareFunctionGreaterEqual};
        id<MTLSamplerState> smps[4];
        for (int i = 0; i < 4; ++i) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.compareFunction = fns[i];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            smps[i] = [dev newSamplerStateWithDescriptor:sd];
        }
        RUN_FSQ_W50("1892_tex_depth2d_sample_compare_4_compare_funcs", "fs_depth_4cmp_w50", {
            [_enc setFragmentTexture:dt atIndex:0];
            for (int i = 0; i < 4; ++i) [_enc setFragmentSamplerState:smps[i] atIndex:i];
        });
    }

    // ---- 1893: Manual 4x MSAA resolve via texture2d_ms::read + get_num_samples ----
    if (!w_filter || strstr("1893_msaa_4x_manual_tex2dms_read_and_get_num_samples", w_filter)) {
        MTLTextureDescriptor *msd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        msd.textureType = MTLTextureType2DMultisample; msd.sampleCount = 4;
        msd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:msd];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_msaa_sid_mask_w49"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.rasterSampleCount = 4;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.1,0.15,1); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W50("1893_msaa_4x_manual_tex2dms_read_and_get_num_samples", "fs_msaa_manual_resolve_w50", {
            [_enc setFragmentTexture:ms atIndex:0];
        });
    }

    // ---- 1894: 4-MRT with mixed LoadActionClear, LoadActionLoad, LoadActionDontCare ----
    if (!w_filter || strstr("1894_rp_4mrt_mixed_load_clear_load_dontcare", w_filter)) {
        id<MTLTexture> ts[4];
        for (int i = 0; i < 4; ++i) ts[i] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        uint8_t pre[32*32*4]; for (int i = 0; i < 1024; ++i) { pre[i*4+0]=220; pre[i*4+1]=50; pre[i*4+2]=180; pre[i*4+3]=255; }
        [ts[2] replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:pre bytesPerRow:32*4];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_blendops_w47"];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        MTLLoadAction las[4] = {MTLLoadActionClear, MTLLoadActionClear, MTLLoadActionLoad, MTLLoadActionDontCare};
        for (int i = 0; i < 4; ++i) {
            pd.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA8Unorm;
            if (i == 2) { pd.colorAttachments[i].writeMask = MTLColorWriteMaskNone; } // keep preloaded ts[2]!
            rp.colorAttachments[i].texture = ts[i]; rp.colorAttachments[i].loadAction = las[i];
            rp.colorAttachments[i].clearColor = MTLClearColorMake(0.1,0.2,0.3,1); rp.colorAttachments[i].storeAction = MTLStoreActionStore;
        }
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W50("1894_rp_4mrt_mixed_load_clear_load_dontcare", "fs_mrt4_blendops_comp_w47", {
            for (int i = 0; i < 4; ++i) [_enc setFragmentTexture:ts[i] atIndex:i];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1895: Half, Half2, Half3, Half4 vertex attributes ----
    if (!w_filter || strstr("1895_vert_half1_half2_half3_half4_vertex_attrs", w_filter)) {
        typedef struct __attribute__((packed)) {
            float pos[2]; uint16_t h1; uint16_t p1; uint16_t h2[2]; uint16_t h3[3]; uint16_t p3; uint16_t h4[4];
        } HV50;
        uint16_t h0=0x3000, h2=0x3400, h5=0x3800, h8=0x3A00, h1=0x3C00; // 0.125, 0.25, 0.5, 0.75, 1.0
        HV50 vs[6] = {
            {{-0.85f,-0.85f}, h2,0, {h2,0}, {0,h5,h2},0, {0,0,h2,h5}},
            {{ 0.85f,-0.85f}, h1,0, {h8,0}, {0,h1,h8},0, {0,0,h8,h1}},
            {{-0.85f, 0.85f}, h5,0, {h5,0}, {0,h8,h5},0, {0,0,h5,h8}},
            {{ 0.85f,-0.85f}, h1,0, {h8,0}, {0,h1,h8},0, {0,0,h8,h1}},
            {{ 0.85f, 0.85f}, h1,0, {h1,0}, {0,h1,h1},0, {0,0,h1,h1}},
            {{-0.85f, 0.85f}, h5,0, {h5,0}, {0,h8,h5},0, {0,0,h5,h8}},
        };
        (void)h0;
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatHalf;   vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatHalf2;  vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatHalf3;  vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatHalf4;  vd.attributes[4].offset = 24; vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(HV50);
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_half_vattr_w50", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1895_vert_half1_half2_half3_half4_vertex_attrs", rt, W, H);
    }

    // ---- 1896: All 8 scalar 8/16-bit vertex formats ----
    if (!w_filter || strstr("1896_vert_all_8_scalar_8bit_16bit_vertex_attrs", w_filter)) {
        typedef struct __attribute__((packed)) {
            float pos[2]; uint8_t u8; int8_t s8; uint16_t u16; int16_t s16;
            uint8_t u8n; int8_t s8n; uint16_t u16n; int16_t s16n;
        } SV50;
        SV50 vs[6] = {
            {{-0.85f,-0.85f}, 40, -90, 10000, -20000,  50, -80, 12000, -18000},
            {{ 0.85f,-0.85f}, 230, 95, 58000,  26000, 220,  90, 55000,  24000},
            {{-0.85f, 0.85f}, 120, 20, 32000,   4000, 140,  30, 30000,   6000},
            {{ 0.85f,-0.85f}, 230, 95, 58000,  26000, 220,  90, 55000,  24000},
            {{ 0.85f, 0.85f}, 250,120, 64000,  31000, 250, 120, 64000,  31000},
            {{-0.85f, 0.85f}, 120, 20, 32000,   4000, 140,  30, 30000,   6000},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2;           vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar;            vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar;             vd.attributes[2].offset = 9;  vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUShort;           vd.attributes[3].offset = 10; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatShort;            vd.attributes[4].offset = 12; vd.attributes[4].bufferIndex = 0;
        vd.attributes[5].format = MTLVertexFormatUCharNormalized;  vd.attributes[5].offset = 14; vd.attributes[5].bufferIndex = 0;
        vd.attributes[6].format = MTLVertexFormatCharNormalized;   vd.attributes[6].offset = 15; vd.attributes[6].bufferIndex = 0;
        vd.attributes[7].format = MTLVertexFormatUShortNormalized; vd.attributes[7].offset = 16; vd.attributes[7].bufferIndex = 0;
        vd.attributes[8].format = MTLVertexFormatShortNormalized;  vd.attributes[8].offset = 18; vd.attributes[8].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(SV50);
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_scalar816_vattr_w50", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1896_vert_all_8_scalar_8bit_16bit_vertex_attrs", rt, W, H);
    }

    // ---- 1897: Multi-buffer vertex descriptor (buf0, buf1 offset=16, buf2 PerInstance) ----
    if (!w_filter || strstr("1897_vert_multi_buffer_vdesc_with_offset_and_instance", w_filter)) {
        float b0d[24] = {-0.25f,-0.35f,0.2f,0.2f, 0.25f,-0.35f,0.9f,0.2f, -0.25f,0.35f,0.2f,0.9f,
                          0.25f,-0.35f,0.9f,0.2f, 0.25f, 0.35f,0.9f,0.9f, -0.25f,0.35f,0.2f,0.9f};
        float b1d[10] = {99,99,99,99, /* offset 16B: */ -0.45f,-0.35f, 0.45f,-0.35f, 0.0f,0.45f};
        float b2d[12] = {0.95f,0.25f,0.2f,1,  0.2f,0.95f,0.3f,1,  0.25f,0.45f,0.95f,1};
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatFloat2; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 1;
        vd.attributes[3].format = MTLVertexFormatFloat4; vd.attributes[3].offset = 0; vd.attributes[3].bufferIndex = 2;
        vd.layouts[0].stride = 16; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8;  vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLBuffer> b0 = [dev newBufferWithBytes:b0d length:sizeof(b0d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:b1d length:sizeof(b1d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:b2d length:sizeof(b2d) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_multibuf_vattr_w50", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:b0 offset:0 atIndex:0]; [enc setVertexBuffer:b1 offset:16 atIndex:1]; [enc setVertexBuffer:b2 offset:0 atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1897_vert_multi_buffer_vdesc_with_offset_and_instance", rt, W, H);
    }

    // ---- 1898: Non-indexed TriangleStrip with vertexStart=2, baseInstance=1 ----
    if (!w_filter || strstr("1898_vert_nonindexed_tristrip_vtxstart_baseinst", w_filter)) {
        typedef struct { float pos[2]; float col[2]; } V48;
        V48 vs[8] = {
            {{0,0},{0,0}}, {{0,0},{0,0}}, // skipped via vertexStart=2
            {{-0.8f,-0.25f},{0.9f,0.2f}}, {{-0.8f,0.25f},{0.2f,0.9f}},
            {{ 0.0f,-0.25f},{0.9f,0.9f}}, {{ 0.0f,0.25f},{0.3f,0.4f}},
            {{ 0.8f,-0.25f},{0.2f,0.8f}}, {{ 0.8f,0.25f},{0.9f,0.4f}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tristrip_inst_w50", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:2 vertexCount:6 instanceCount:2 baseInstance:1];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1898_vert_nonindexed_tristrip_vtxstart_baseinst", rt, W, H);
    }

    // ---- 1899: 4 BlendFactor combinations (OneMinusSrcColor, DstColor, OneMinusDstColor, DstAlpha) ----
    if (!w_filter || strstr("1899_blend_factors_srccolor_dstcolor_dstalpha", w_filter)) {
        MTLBlendFactor sfs[4] = {MTLBlendFactorOneMinusSourceColor, MTLBlendFactorDestinationColor, MTLBlendFactorOneMinusDestinationColor, MTLBlendFactorDestinationAlpha};
        MTLBlendFactor dfs[4] = {MTLBlendFactorSourceColor, MTLBlendFactorOneMinusDestinationColor, MTLBlendFactorDestinationColor, MTLBlendFactorOneMinusDestinationAlpha};
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.4, 0.6, 0.3, 0.7)];
        float col[4] = {0.8f, 0.3f, 0.7f, 0.6f}; [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
        for (int i = 0; i < 4; ++i) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs_strip_w47"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid_col_w49"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.colorAttachments[0].blendingEnabled = YES;
            pd.colorAttachments[0].sourceRGBBlendFactor = sfs[i]; pd.colorAttachments[0].destinationRGBBlendFactor = dfs[i];
            NSError *err = nil; [enc setRenderPipelineState:[dev newRenderPipelineStateWithDescriptor:pd error:&err]];
            float u[7] = {-1.0f + i*0.5f, -0.5f + i*0.5f, 0.5f, 0,0,0,0};
            [enc setVertexBytes:u length:sizeof(u) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1899_blend_factors_srccolor_dstcolor_dstalpha", rt, W, H);
    }

    // ---- 1900: Combined Depth32Float_Stencil8 attachment (depth + stencil active simultaneously) ----
    if (!w_filter || strstr("1900_depth_stencil_combined_d32f_s8_simultaneous", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_strip_w47"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_strip_w47"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 0.6; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 0; rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        // Draw 1: left half at z=0.4 (passes <0.6), writes stencil=1
        MTLStencilDescriptor *s1 = [MTLStencilDescriptor new]; s1.stencilCompareFunction = MTLCompareFunctionAlways; s1.depthStencilPassOperation = MTLStencilOperationReplace;
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new]; d1.depthCompareFunction = MTLCompareFunctionLess; d1.depthWriteEnabled = YES; d1.frontFaceStencil = s1; d1.backFaceStencil = s1;
        [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:d1]]; [enc setStencilReferenceValue:1];
        float u1[7] = {-0.9f, 0.1f, 0.4f, 0.25f, 0.5f, 0.9f, 0};
        [enc setVertexBytes:u1 length:sizeof(u1) atIndex:0]; [enc setFragmentBytes:u1 length:sizeof(u1) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Draw 2: full width at z=0.3 (closer than 0.4), requires stencil==1 -> only left half turns gold!
        MTLStencilDescriptor *s2 = [MTLStencilDescriptor new]; s2.stencilCompareFunction = MTLCompareFunctionEqual;
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new]; d2.depthCompareFunction = MTLCompareFunctionLess; d2.depthWriteEnabled = NO; d2.frontFaceStencil = s2; d2.backFaceStencil = s2;
        [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:d2]]; [enc setStencilReferenceValue:1];
        float u2[7] = {-0.9f, 0.9f, 0.3f, 0.95f, 0.75f, 0.2f, 0};
        [enc setVertexBytes:u2 length:sizeof(u2) atIndex:0]; [enc setFragmentBytes:u2 length:sizeof(u2) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1900_depth_stencil_combined_d32f_s8_simultaneous", rt, W, H);
    }

    // ---- 1901: 2x MSAA color + 2x MSAA Depth32Float + resolve ----
    if (!w_filter || strstr("1901_msaa_2x_color_and_depth_resolve", w_filter)) {
        MTLTextureDescriptor *mcd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        mcd.textureType = MTLTextureType2DMultisample; mcd.sampleCount = 2; mcd.usage = MTLTextureUsageRenderTarget;
        MTLTextureDescriptor *mdd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        mdd.textureType = MTLTextureType2DMultisample; mdd.sampleCount = 2; mdd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> mc = [dev newTextureWithDescriptor:mcd], md = [dev newTextureWithDescriptor:mdd];
        id<MTLTexture> res = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_strip_w47"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_strip_w47"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        pd.rasterSampleCount = 2;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = mc; rp.colorAttachments[0].resolveTexture = res;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08,0.08,0.12,1);
        rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rp.depthAttachment.texture = md; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:dsd]];
        float u1[7] = {-0.75f, 0.25f, 0.5f, 0.9f, 0.25f, 0.2f, 0};
        [enc setVertexBytes:u1 length:sizeof(u1) atIndex:0]; [enc setFragmentBytes:u1 length:sizeof(u1) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        float u2[7] = {-0.25f, 0.75f, 0.3f, 0.2f, 0.85f, 0.4f, 0};
        [enc setVertexBytes:u2 length:sizeof(u2) atIndex:0]; [enc setFragmentBytes:u2 length:sizeof(u2) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1901_msaa_2x_color_and_depth_resolve", res, W, H);
    }

    // ---- 1902: Blit copyFromTexture between 2DArray slices ----
    if (!w_filter || strstr("1902_blit_copy_between_tex2d_array_slices", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td], dst = [dev newTextureWithDescriptor:td];
        uint8_t cols[3][3] = {{230,40,40},{40,220,40},{40,80,235}};
        for (int s = 0; s < 3; ++s) {
            uint8_t buf[8*8*4];
            for (int i = 0; i < 64; ++i) { buf[i*4+0]=cols[s][0]; buf[i*4+1]=cols[s][1]; buf[i*4+2]=cols[s][2]; buf[i*4+3]=255; }
            [src replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:s withBytes:buf bytesPerRow:32 bytesPerImage:256];
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1) toTexture:dst destinationSlice:2 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl copyFromTexture:src sourceSlice:1 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1) toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl copyFromTexture:src sourceSlice:2 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1) toTexture:dst destinationSlice:1 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W50("1902_blit_copy_between_tex2d_array_slices", "fs_sample_2da_f16_w50", {
            [_enc setFragmentTexture:dst atIndex:0]; [_enc setFragmentTexture:dst atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1903 & 1904: 3D texture subvolume blit & buffer-to-3D blit ----
    if (!w_filter || strstr("1903_blit_copy_3d_texture_subvolume", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm; td.width=4; td.height=4; td.depth=4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td], dst = [dev newTextureWithDescriptor:td];
        uint8_t sbuf[64*4], dbuf[64*4];
        for (int z = 0; z < 4; ++z) for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
            int k = ((z*4+y)*4+x)*4;
            sbuf[k+0]=(uint8_t)(x*60+40); sbuf[k+1]=(uint8_t)(y*60+40); sbuf[k+2]=(uint8_t)(z*60+40); sbuf[k+3]=255;
            dbuf[k+0]=20; dbuf[k+1]=25; dbuf[k+2]=35; dbuf[k+3]=255;
        }
        [src replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:0 slice:0 withBytes:sbuf bytesPerRow:16 bytesPerImage:64];
        [dst replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:0 slice:0 withBytes:dbuf bytesPerRow:16 bytesPerImage:64];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(1,1,1) sourceSize:MTLSizeMake(2,2,2)
                  toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W50("1903_blit_copy_3d_texture_subvolume", "fs_sample_tex3d_w48", {
            [_enc setFragmentTexture:dst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    if (!w_filter || strstr("1904_blit_buf_to_tex3d_with_offset_and_strides", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm; td.width=4; td.height=4; td.depth=4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        uint8_t raw[32 + 4 * 4 * 32]; memset(raw, 0, sizeof(raw)); // offset=32, bpr=32 (16B+16B pad), bpi=128
        for (int z = 0; z < 4; ++z) for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
            int k = 32 + z*128 + y*32 + x*4;
            raw[k+0]=(uint8_t)(240 - z*50); raw[k+1]=(uint8_t)(x*60+30); raw[k+2]=(uint8_t)(y*60+30); raw[k+3]=255;
        }
        id<MTLBuffer> sb = [dev newBufferWithBytes:raw length:sizeof(raw) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:sb sourceOffset:32 sourceBytesPerRow:32 sourceBytesPerImage:128 sourceSize:MTLSizeMake(4,4,4)
                 toTexture:t3 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W50("1904_blit_buf_to_tex3d_with_offset_and_strides", "fs_sample_tex3d_w48", {
            [_enc setFragmentTexture:t3 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1905: Indirect compute dispatch with offset=16 ----
    if (!w_filter || strstr("1905_comp_indirect_dispatch_offset_16_gpu_filled", w_filter)) {
        id<MTLBuffer> args = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        memset([args contents], 0, 32); memset([ob contents], 0, 32*4);
        id<MTLComputePipelineState> cp1 = make_cpso_w50(dev, lib, @"cs_ind_setup_w50");
        id<MTLComputePipelineState> cp2 = make_cpso_w50(dev, lib, @"cs_ind_work_w50");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp1]; [ce setBuffer:args offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [ce setComputePipelineState:cp2]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:args indirectBufferOffset:16 threadsPerThreadgroup:MTLSizeMake(2,2,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1905_comp_indirect_dispatch_offset_16_gpu_filled", ob, 32);
    }

    // ---- 1906: simd_shuffle / up / down / xor ----
    if (!w_filter || strstr("1906_comp_simd_shuffle_up_down_xor_float_int", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:32*4*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w50(dev, lib, @"cs_simd_shuf_all_w50");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1906_comp_simd_shuffle_up_down_xor_float_int", ob, 32*4);
    }

    // ---- 1907: 16-element parallel bitonic sort ----
    if (!w_filter || strstr("1907_comp_parallel_bitonic_sort_16_elements", w_filter)) {
        uint32_t in_u[16] = {42, 7, 99, 13, 5, 88, 21, 64, 3, 77, 15, 50, 1, 92, 33, 19};
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_u length:sizeof(in_u) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w50(dev, lib, @"cs_bitonic16_w50");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1907_comp_parallel_bitonic_sort_16_elements", ob, 16);
    }

    // ---- 1908: E2E compute histogram -> prefix scan -> fragment bar-chart ----
    if (!w_filter || strstr("1908_e2e_compute_histogram_scan_to_barchart", w_filter)) {
        uint32_t data[64];
        for (int i = 0; i < 64; ++i) data[i] = (uint32_t)((i * 7 + (i >> 2) * 3) & 15);
        id<MTLBuffer> bd = [dev newBufferWithBytes:data length:sizeof(data) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bc = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset([bb contents], 0, 64); memset([bc contents], 0, 64);
        id<MTLComputePipelineState> cpH = make_cpso_w50(dev, lib, @"cs_hist16_w50");
        id<MTLComputePipelineState> cpS = make_cpso_w50(dev, lib, @"cs_scan16_w50");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpH]; [ce setBuffer:bd offset:0 atIndex:0]; [ce setBuffer:bb offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
        [ce setComputePipelineState:cpS]; [ce setBuffer:bb offset:0 atIndex:0]; [ce setBuffer:bc offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W50("1908_e2e_compute_histogram_scan_to_barchart", "fs_hist_chart_w50", {
            [_enc setFragmentBuffer:bb offset:0 atIndex:0]; [_enc setFragmentBuffer:bc offset:0 atIndex:1];
        });
    }

#undef RUN_FSQ_W50
}
