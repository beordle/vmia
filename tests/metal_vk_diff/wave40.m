// Wave 40 (1469..1508): 40 differential tests (1,520 total — 1,500+ MILESTONE!)

static id<MTLComputePipelineState> make_cpso_w40(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}
static void dump_raw_u32_w40(id<MTLDevice> dev, const char *out_dir, const char *name, const uint32_t *data, uint32_t count) {
    id<MTLBuffer> tmp = [dev newBufferWithBytes:data length:count * 4u options:MTLResourceStorageModeShared];
    dump_buf_u32(out_dir, name, tmp, count);
}

static void run_wave40_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W40(NAME, FN, SETUP_BLOCK) do { \
    if (!w_filter || strstr(NAME, w_filter)) { \
        id<MTLTexture> _rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1); \
        id<MTLRenderPipelineState> _pso = make_pso(dev, lib, @"vs_fullscreen", @FN, MTLPixelFormatRGBA8Unorm, nil, nil); \
        id<MTLCommandBuffer> _cb = [queue commandBuffer]; \
        id<MTLRenderCommandEncoder> _enc = [_cb renderCommandEncoderWithDescriptor:make_rpd_clear(_rt, 0.05,0.05,0.1,1)]; \
        [_enc setRenderPipelineState:_pso]; \
        SETUP_BLOCK \
        [_enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; \
        [_enc endEncoding]; [_cb commit]; [_cb waitUntilCompleted]; \
        dump_tex2d_rgba8(out_dir, NAME, _rt, (uint32_t)W, (uint32_t)H); \
    } \
} while (0)

    // ---- 1469..1479: Narrow cmp/casts, half classify, hyperbolic/exp/log, atan2/frexp/modf, matrices, pack/unpack, helper refs ----
    RUN_FSQ_W40("1469_frag_int_vec_cmp_eq_ne_lt_gt_le_ge_narrow", "fs_narrow_vec_cmp_w40", {});
    RUN_FSQ_W40("1470_frag_scalar_narrow_cmp_and_select_signed_unsigned", "fs_narrow_scalar_cmp_w40", {});
    RUN_FSQ_W40("1471_frag_int_vec_cast_narrow_to_float_and_float_to_narrow", "fs_narrow_vec_fcast_w40", {});
    RUN_FSQ_W40("1472_frag_int_vec_cast_between_narrow_widths", "fs_narrow_width_casts_w40", {});
    RUN_FSQ_W40("1473_frag_half_vec_cmp_select_and_nan_inf_checks", "fs_half_cmp_classify_w40", {});
    RUN_FSQ_W40("1474_frag_trig_hyperbolic_and_log_exp_all", "fs_hyperbolic_explog_w40", {});
    RUN_FSQ_W40("1475_frag_atan2_ldexp_frexp_modf_fract", "fs_atan2_frexp_modf_w40", {});
    RUN_FSQ_W40("1476_frag_matrix_3x3_and_4x4_transpose_determinant_mul", "fs_mat34_ops_w40", {});
    RUN_FSQ_W40("1477_frag_matrix_2x3_3x2_2x4_4x2_non_square_mul", "fs_mat_nonsq_w40", {});
    RUN_FSQ_W40("1478_frag_pack_unpack_unorm_snorm_2x16_4x8", "fs_pack_unpack_norm_w40", {});
    RUN_FSQ_W40("1479_frag_helper_functions_pass_by_ref_and_out_struct", "fs_helper_refs_w40", {});

    // ---- 1480: perspective vs noperspective vs flat interpolation ----
    if (!w_filter || strstr("1480_frag_barycentric_and_perspective_noperspective_centroid", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_interp_qual_w40", @"fs_interp_qual_w40", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1480_frag_barycentric_and_perspective_noperspective_centroid", rt, W, H);
    }

    // ---- 1481: texture1d & texture1d_array sample & read ----
    if (!w_filter || strstr("1481_tex_1d_and_1d_array_sample_and_read", w_filter)) {
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor new];
        d1.textureType = MTLTextureType1D; d1.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d1.width = 16; d1.height = 1; d1.depth = 1; d1.mipmapLevelCount = 1; d1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:d1];
        uint8_t b1[16*4]; for (int x=0;x<16;++x) { b1[x*4]=x*16; b1[x*4+1]=255-x*16; b1[x*4+2]=128; b1[x*4+3]=255; }
        [t1 replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 withBytes:b1 bytesPerRow:0];

        MTLTextureDescriptor *d1a = [MTLTextureDescriptor new];
        d1a.textureType = MTLTextureType1DArray; d1a.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d1a.width = 16; d1a.height = 1; d1a.depth = 1; d1a.arrayLength = 3; d1a.mipmapLevelCount = 1; d1a.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1a = [dev newTextureWithDescriptor:d1a];
        for (NSUInteger sl=0; sl<3; ++sl) {
            uint8_t ba[16*4]; for (int x=0;x<16;++x) { ba[x*4]=(uint8_t)(sl*90+20); ba[x*4+1]=(uint8_t)(x*16); ba[x*4+2]=(uint8_t)(240-sl*70); ba[x*4+3]=255; }
            [t1a replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 slice:sl withBytes:ba bytesPerRow:0 bytesPerImage:0];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W40("1481_tex_1d_and_1d_array_sample_and_read", "fs_tex1d_and_arr_w40", {
            [_enc setFragmentTexture:t1 atIndex:0]; [_enc setFragmentTexture:t1a atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1482: texture dimension & mip queries ----
    if (!w_filter || strstr("1482_tex_2d_get_width_height_num_mip_levels_query", w_filter)) {
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 4, 1);
        MTLTextureDescriptor *da = [MTLTextureDescriptor new];
        da.textureType = MTLTextureType2DArray; da.pixelFormat = MTLPixelFormatRGBA8Unorm;
        da.width = 8; da.height = 8; da.depth = 1; da.arrayLength = 3; da.mipmapLevelCount = 1; da.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t2a = [dev newTextureWithDescriptor:da];
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3.width = 8; d3.height = 8; d3.depth = 8; d3.mipmapLevelCount = 2; d3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        RUN_FSQ_W40("1482_tex_2d_get_width_height_num_mip_levels_query", "fs_tex_queries_w40", {
            [_enc setFragmentTexture:t2 atIndex:0]; [_enc setFragmentTexture:t2a atIndex:1]; [_enc setFragmentTexture:t3 atIndex:2];
        });
    }

    // ---- 1483 & 1484: R8/RG8/RGBA8 Uint & Sint RT & read ----
    if (!w_filter || strstr("1483_tex_2d_r8uint_rg8uint_rgba8uint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Uint,    32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Uint,   32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA8Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_int8u_w40", MTLPixelFormatR8Uint,    nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_int8u_w40", MTLPixelFormatRG8Uint,   nil, nil);
        id<MTLRenderPipelineState> p2 = make_pso(dev, lib, @"vs_fullscreen", @"fs_int8u_w40", MTLPixelFormatRGBA8Uint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLTexture> ts[3] = {t0,t1,t2}; id<MTLRenderPipelineState> ps[3] = {p0,p1,p2};
        for (int i=0;i<3;++i) {
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ts[i], 0,0,0,0)];
            [e setRenderPipelineState:ps[i]]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W40("1483_tex_2d_r8uint_rg8uint_rgba8uint_rt_and_read", "fs_read_u8_triple_w40", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentTexture:t2 atIndex:2];
        });
    }
    if (!w_filter || strstr("1484_tex_2d_r8sint_rg8sint_rgba8sint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Sint,    32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Sint,   32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA8Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_int8s_w40", MTLPixelFormatR8Sint,    nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_int8s_w40", MTLPixelFormatRG8Sint,   nil, nil);
        id<MTLRenderPipelineState> p2 = make_pso(dev, lib, @"vs_fullscreen", @"fs_int8s_w40", MTLPixelFormatRGBA8Sint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLTexture> ts[3] = {t0,t1,t2}; id<MTLRenderPipelineState> ps[3] = {p0,p1,p2};
        for (int i=0;i<3;++i) {
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ts[i], -30,-30,-30,0)];
            [e setRenderPipelineState:ps[i]]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W40("1484_tex_2d_r8sint_rg8sint_rgba8sint_rt_and_read", "fs_read_s8_triple_w40", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentTexture:t2 atIndex:2];
        });
    }

    // ---- 1485: RGBA32Float HDR RT & linear sample ----
    if (!w_filter || strstr("1485_tex_2d_rgba32float_rt_and_linear_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p = make_pso(dev, lib, @"vs_fullscreen", @"fs_hdr32_write_w40", MTLPixelFormatRGBA32Float, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [e setRenderPipelineState:p]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W40("1485_tex_2d_rgba32float_rt_and_linear_sample", "fs_hdr32_tonemap_w40", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1486: R16Float & RG16Float RT & linear sample ----
    if (!w_filter || strstr("1486_tex_2d_r16float_rg16float_rt_and_linear_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Float,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rg11b10f_w39", MTLPixelFormatR16Float,  nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rg11b10f_w39", MTLPixelFormatRG16Float, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W40("1486_tex_2d_r16float_rg16float_rt_and_linear_sample", "fs_f16_pair_comp_w40", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1487: BGRA8Unorm_sRGB RT & linear sample ----
    if (!w_filter || strstr("1487_tex_2d_srgb_bgra8_srgb_rt_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatBGRA8Unorm_sRGB, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p = make_pso(dev, lib, @"vs_fullscreen", @"fs_rg11b10f_w39", MTLPixelFormatBGRA8Unorm_sRGB, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [e setRenderPipelineState:p]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W40("1487_tex_2d_srgb_bgra8_srgb_rt_and_sample", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1488: Sampler lodMinClamp & lodMaxClamp ----
    if (!w_filter || strstr("1488_tex_2d_sampler_lod_min_max_clamp", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 4, 1);
        uint8_t mcols[4][4] = {{230,40,40,255},{40,220,50,255},{50,70,235,255},{235,220,40,255}};
        for (NSUInteger m=0; m<4; ++m) {
            NSUInteger sz = 32 >> m; uint8_t b[32*32*4];
            for (NSUInteger i=0;i<sz*sz;++i) memcpy(b+i*4, mcols[m], 4);
            [t replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m withBytes:b bytesPerRow:sz*4];
        }
        MTLSamplerDescriptor *sd0 = [MTLSamplerDescriptor new];
        sd0.minFilter = MTLSamplerMinMagFilterNearest; sd0.magFilter = MTLSamplerMinMagFilterNearest; sd0.mipFilter = MTLSamplerMipFilterNearest;
        sd0.lodMinClamp = 2.0f; sd0.lodMaxClamp = 3.0f;
        MTLSamplerDescriptor *sd1 = [MTLSamplerDescriptor new];
        sd1.minFilter = MTLSamplerMinMagFilterNearest; sd1.magFilter = MTLSamplerMinMagFilterNearest; sd1.mipFilter = MTLSamplerMipFilterNearest;
        sd1.lodMinClamp = 0.0f; sd1.lodMaxClamp = 1.0f;
        id<MTLSamplerState> s0 = [dev newSamplerStateWithDescriptor:sd0], s1 = [dev newSamplerStateWithDescriptor:sd1];
        RUN_FSQ_W40("1488_tex_2d_sampler_lod_min_max_clamp", "fs_lod_clamp_w40", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:s0 atIndex:0]; [_enc setFragmentSamplerState:s1 atIndex:1];
        });
    }

    // ---- 1489: MirrorRepeat vs ClampToEdge vs Repeat ----
    if (!w_filter || strstr("1489_tex_2d_sampler_mirror_repeat_and_clamp_to_edge", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t b[16*16*4];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) { int o=(y*16+x)*4; b[o]=x*16; b[o+1]=y*16; b[o+2]=60; b[o+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:b bytesPerRow:64];
        MTLSamplerAddressMode ms[3] = {MTLSamplerAddressModeMirrorRepeat, MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeRepeat};
        id<MTLSamplerState> smps[3];
        for (int i=0;i<3;++i) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            sd.sAddressMode = ms[i]; sd.tAddressMode = ms[i];
            smps[i] = [dev newSamplerStateWithDescriptor:sd];
        }
        RUN_FSQ_W40("1489_tex_2d_sampler_mirror_repeat_and_clamp_to_edge", "fs_addr_modes_w40", {
            [_enc setFragmentTexture:t atIndex:0];
            [_enc setFragmentSamplerState:smps[0] atIndex:0]; [_enc setFragmentSamplerState:smps[1] atIndex:1]; [_enc setFragmentSamplerState:smps[2] atIndex:2];
        });
    }

    // ---- 1490: gather all 4 components with int2(1, 0) offset ----
    if (!w_filter || strstr("1490_tex_2d_gather_rgba_4_components_with_offset", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t b[16*16*4];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) { int o=(y*16+x)*4; b[o]=x*16; b[o+1]=y*16; b[o+2]=((x+y)&15)*16; b[o+3]=200; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:b bytesPerRow:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeRepeat; sd.tAddressMode = MTLSamplerAddressModeRepeat;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W40("1490_tex_2d_gather_rgba_4_components_with_offset", "fs_gather_rgba_off_w40", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1491: TriangleStrip with 0xFFFF primitive restart ----
    if (!w_filter || strstr("1491_vtx_primitive_triangle_strip_with_restart_index", w_filter)) {
        float vs[8][4] = {
            {-0.875f,-0.5f,0,1}, {-0.125f,-0.5f,0,1}, {-0.875f,0.5f,0,1}, {-0.125f,0.5f,0,1},
            { 0.125f,-0.5f,0,1}, { 0.875f,-0.5f,0,1}, { 0.125f,0.5f,0,1}, { 0.875f,0.5f,0,1},
        };
        uint16_t idx[9] = {0,1,2,3, 0xFFFF, 4,5,6,7};
        float col[4] = {0.25f, 0.85f, 0.55f, 1.0f};
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:vs length:sizeof(vs) atIndex:0]; [enc setFragmentBytes:col length:16 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1491_vtx_primitive_triangle_strip_with_restart_index", rt, W, H);
    }

    // ---- 1492: Line list & Line strip ----
    if (!w_filter || strstr("1492_vtx_primitive_line_list_and_line_strip", w_filter)) {
        // Horizontal and vertical pixel-center aligned lines
        float ll[4][4] = {{-0.75f,-0.5f,0,1},{0.75f,-0.5f,0,1}, {-0.5f,-0.75f,0,1},{-0.5f,0.75f,0,1}};
        float ls[4][4] = {{0.25f,-0.5f,0,1},{0.75f,-0.5f,0,1},{0.75f,0.5f,0,1},{0.25f,0.5f,0,1}};
        float c0[4] = {0.95f,0.3f,0.2f,1}, c1[4] = {0.2f,0.9f,0.85f,1};
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:ll length:sizeof(ll) atIndex:0]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4];
        [enc setVertexBytes:ls length:sizeof(ls) atIndex:0]; [enc setFragmentBytes:c1 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1492_vtx_primitive_line_list_and_line_strip", rt, W, H);
    }

    // ---- 1493: Indirect draw & drawIndexed ----
    if (!w_filter || strstr("1493_vtx_indirect_draw_and_draw_indexed_buffers", w_filter)) {
        float qL[6][4] = {{-0.875f,-0.5f,0,1},{-0.125f,-0.5f,0,1},{-0.125f,0.5f,0,1},{-0.875f,-0.5f,0,1},{-0.125f,0.5f,0,1},{-0.875f,0.5f,0,1}};
        float qR[4][4] = {{ 0.125f,-0.5f,0,1},{ 0.875f,-0.5f,0,1},{ 0.875f,0.5f,0,1},{ 0.125f,0.5f,0,1}};
        uint16_t idx[6] = {0,1,2, 0,2,3};
        MTLDrawPrimitivesIndirectArguments da = {6, 1, 0, 0};
        MTLDrawIndexedPrimitivesIndirectArguments dia = {6, 1, 0, 0, 0};
        id<MTLBuffer> bda = [dev newBufferWithBytes:&da length:sizeof(da) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bdia = [dev newBufferWithBytes:&dia length:sizeof(dia) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        float c0[4] = {0.9f,0.35f,0.2f,1}, c1[4] = {0.25f,0.85f,0.35f,1};
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:qL length:sizeof(qL) atIndex:0]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:bda indirectBufferOffset:0];
        [enc setVertexBytes:qR length:sizeof(qR) atIndex:0]; [enc setFragmentBytes:c1 length:16 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 indirectBuffer:bdia indirectBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1493_vtx_indirect_draw_and_draw_indexed_buffers", rt, W, H);
    }

    // ---- 1494: 4 Viewports + Scissor rects with non-zero znear/zfar ----
    if (!w_filter || strstr("1494_rp_multiple_viewports_and_scissor_rects_sequence", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rg11b10f_w39", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLViewport vps[4] = {
            {0, 0, 32, 32, 0.1, 0.5}, {32, 0, 32, 32, 0.2, 0.8},
            {0, 32, 32, 32, 0.0, 0.9}, {32, 32, 32, 32, 0.3, 1.0}
        };
        MTLScissorRect scs[4] = {{4,4,24,24},{36,4,24,24},{4,36,24,24},{36,36,24,24}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.08,0.08,0.12,1)];
        [enc setRenderPipelineState:pso];
        for (int i=0;i<4;++i) {
            [enc setViewport:vps[i]]; [enc setScissorRect:scs[i]];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1494_rp_multiple_viewports_and_scissor_rects_sequence", rt, W, H);
    }

    // ---- 1495: DepthClipMode Clamp vs Clip ----
    if (!w_filter || strstr("1495_rp_depth_clip_mode_clamp_vs_clip", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float,W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionLessEqual; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        float qL[6][4] = {{-0.875f,-0.5f,1.5f,1},{-0.125f,-0.5f,1.5f,1},{-0.125f,0.5f,1.5f,1},{-0.875f,-0.5f,1.5f,1},{-0.125f,0.5f,1.5f,1},{-0.875f,0.5f,1.5f,1}};
        float qR[6][4] = {{ 0.125f,-0.5f,1.5f,1},{ 0.875f,-0.5f,1.5f,1},{ 0.875f,0.5f,1.5f,1},{ 0.125f,-0.5f,1.5f,1},{ 0.875f,0.5f,1.5f,1},{ 0.125f,0.5f,1.5f,1}};
        float cL[4] = {0.9f,0.25f,0.2f,1}, cR[4] = {0.2f,0.9f,0.3f,1};
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        // Left: Clip (z=1.5 clipped away -> background)
        [enc setDepthClipMode:MTLDepthClipModeClip];
        [enc setVertexBytes:qL length:sizeof(qL) atIndex:0]; [enc setFragmentBytes:cL length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Right: Clamp (z=1.5 clamped to 1.0 <= clearDepth 1.0 -> green!)
        [enc setDepthClipMode:MTLDepthClipModeClamp];
        [enc setVertexBytes:qR length:sizeof(qR) atIndex:0]; [enc setFragmentBytes:cR length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1495_rp_depth_clip_mode_clamp_vs_clip", rt, W, H);
    }

    // ---- 1496: Combined Depth32Float_Stencil8 pass ----
    if (!w_filter || strstr("1496_rp_depth_24_unorm_stencil_8_combined_pass", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.depthCompareFunction = MTLCompareFunctionLess; d1.depthWriteEnabled = YES;
        d1.frontFaceStencil = [MTLStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthFailureOperation = MTLStencilOperationKeep;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil = d1.frontFaceStencil;
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.depthCompareFunction = MTLCompareFunctionAlways; d2.depthWriteEnabled = NO;
        d2.frontFaceStencil = [MTLStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:d1], dss2 = [dev newDepthStencilStateWithDescriptor:d2];
        float q1[6][4] = {{-0.625f,-0.625f,0.3f,1},{0.625f,-0.625f,0.3f,1},{0.625f,0.625f,0.3f,1},{-0.625f,-0.625f,0.3f,1},{0.625f,0.625f,0.3f,1},{-0.625f,0.625f,0.3f,1}};
        float q2[6][4] = {{-0.375f,-0.375f,0.7f,1},{0.375f,-0.375f,0.7f,1},{0.375f,0.375f,0.7f,1},{-0.375f,-0.375f,0.7f,1},{0.375f,0.375f,0.7f,1},{-0.375f,0.375f,0.7f,1}};
        float qF[6][4] = {{-1,-1,0,1},{1,-1,0,1},{1,1,0,1},{-1,-1,0,1},{1,1,0,1},{-1,1,0,1}};
        float c0[4]={0.2f,0.2f,0.25f,1}, c5[4]={0.95f,0.75f,0.2f,1};
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss1];
        [enc setStencilReferenceValue:5]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc setVertexBytes:q1 length:sizeof(q1) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // q2 at z=0.7 fails depth test against q1 (z=0.3), so stencil stays 5 (depthFailureOperation=Keep)
        [enc setStencilReferenceValue:9];
        [enc setVertexBytes:q2 length:sizeof(q2) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthStencilState:dss2]; [enc setStencilReferenceValue:5];
        [enc setVertexBytes:qF length:sizeof(qF) atIndex:0]; [enc setFragmentBytes:c5 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1496_rp_depth_24_unorm_stencil_8_combined_pass", rt, W, H);
    }

    // ---- 1497: Blit fillBuffer + copyFromBuffer subranges ----
    if (!w_filter || strstr("1497_blit_fill_buffer_and_copy_buffer_subranges", w_filter)) {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl fillBuffer:b0 range:NSMakeRange(0, 64) value:0x11];
        [bl fillBuffer:b0 range:NSMakeRange(12, 20) value:0xAB];
        [bl fillBuffer:b1 range:NSMakeRange(0, 64) value:0x33];
        [bl copyFromBuffer:b0 sourceOffset:8 toBuffer:b1 destinationOffset:16 size:28];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1497_blit_fill_buffer_and_copy_buffer_subranges", b1, 16);
    }

    // ---- 1498: Blit copyFromTexture mip 1 -> mip 0 subregion ----
    if (!w_filter || strstr("1498_blit_copy_tex_2d_mip_to_mip_and_subregion", w_filter)) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 2, 1);
        uint8_t m1[16*16*4];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) { int o=(y*16+x)*4; m1[o]=x*16; m1[o+1]=y*16; m1[o+2]=220; m1[o+3]=255; }
        [src replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:1 withBytes:m1 bytesPerRow:64];
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 1, 1);
        uint8_t bg[32*32*4]; for (int i=0;i<32*32;++i) { bg[i*4]=30; bg[i*4+1]=40; bg[i*4+2]=50; bg[i*4+3]=255; }
        [dst replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:bg bytesPerRow:128];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:src sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(2,2,0) sourceSize:MTLSizeMake(12,12,1)
                  toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(10,10,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W40("1498_blit_copy_tex_2d_mip_to_mip_and_subregion", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:dst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1499: Compute 64-bit int/uint ops ----
    if (!w_filter || strstr("1499_comp_device_64bit_int_arith_and_bitwise", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:8*4*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w40(dev, lib, @"cs_i64_ops_w40");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1499_comp_device_64bit_int_arith_and_bitwise", bo, 32);
    }

    // ---- 1500: 16x16 threadgroup 2D 5-point stencil blur (TEST #1500!) ----
    if (!w_filter || strstr("1500_comp_tg_2d_stencil_blur_5point_16x16", w_filter)) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        uint8_t b[W*H*4];
        for (int y=0;y<H;++y) for (int x=0;x<W;++x) {
            int o=(y*W+x)*4; int chk=((x/4+y/4)&1);
            b[o]=chk?230:30; b[o+1]=chk?60:210; b[o+2]=(uint8_t)(x*4); b[o+3]=255;
        }
        [src replaceRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0 withBytes:b bytesPerRow:W*4];
        id<MTLComputePipelineState> cpso = make_cpso_w40(dev, lib, @"cs_tg_blur5_w40");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setTexture:src atIndex:0]; [ce setTexture:dst atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(W/16, H/16, 1) threadsPerThreadgroup:MTLSizeMake(16,16,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1500_comp_tg_2d_stencil_blur_5point_16x16", dst, W, H);
    }

    // ---- 1501..1503: Blelloch scan 32, simd prefix uint/int, simd product ----
    if (!w_filter || strstr("1501_comp_tg_prefix_scan_blelloch_32", w_filter)) {
        uint32_t inp[32]; for (int i=0;i<32;++i) inp[i] = (uint32_t)((i * 7) % 13 + 1);
        id<MTLBuffer> bi = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w40(dev, lib, @"cs_tg_blelloch32_w40");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1501_comp_tg_prefix_scan_blelloch_32", bo, 32);
    }
    if (!w_filter || strstr("1502_comp_simd_prefix_inclusive_exclusive_uint_and_int", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w40(dev, lib, @"cs_simd_prefix_ui_w40");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1502_comp_simd_prefix_inclusive_exclusive_uint_and_int", bo, 16);
    }
    if (!w_filter || strstr("1503_comp_simd_product_float_and_int_4lane", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w40(dev, lib, @"cs_simd_prod_w40");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1503_comp_simd_product_float_and_int_4lane", bo, 16);
    }

    // ---- 1504: Compute read_write RGBA16Float in-place ----
    if (!w_filter || strstr("1504_comp_read_write_tex2d_rgba16float_inplace", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA16Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLRenderPipelineState> rp = make_pso(dev, lib, @"vs_fullscreen", @"fs_rg11b10f_w39", MTLPixelFormatRGBA16Float, nil, nil);
        id<MTLComputePipelineState> cp = make_cpso_w40(dev, lib, @"cs_rw_rgba16f_w40");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [re setRenderPipelineState:rp]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W40("1504_comp_read_write_tex2d_rgba16float_inplace", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1505: Compute write RGBA32Uint + fragment read ----
    if (!w_filter || strstr("1505_comp_write_tex2d_rgba32uint_and_frag_read", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA32Uint, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLComputePipelineState> cp = make_cpso_w40(dev, lib, @"cs_write_rgba32u_w40");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W40("1505_comp_write_tex2d_rgba32uint_and_frag_read", "fs_read_rgba32u_w40", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1506: Compute function constants specialization (2 variants) ----
    if (!w_filter || strstr("1506_comp_function_constants_specialization_multi_type", w_filter)) {
        id<MTLBuffer> b0 = [dev newBufferWithLength:8*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:8*4 options:MTLResourceStorageModeShared];
        MTLFunctionConstantValues *cv0 = [MTLFunctionConstantValues new];
        bool en0 = true; int bias0 = 5; uint32_t sc0 = 3; float gn0 = 2.5f;
        [cv0 setConstantValue:&en0 type:MTLDataTypeBool atIndex:400];
        [cv0 setConstantValue:&bias0 type:MTLDataTypeInt atIndex:401];
        [cv0 setConstantValue:&sc0 type:MTLDataTypeUInt atIndex:402];
        [cv0 setConstantValue:&gn0 type:MTLDataTypeFloat atIndex:403];
        MTLFunctionConstantValues *cv1 = [MTLFunctionConstantValues new];
        bool en1 = false; int bias1 = 10; uint32_t sc1 = 7; float gn1 = 9.0f;
        [cv1 setConstantValue:&en1 type:MTLDataTypeBool atIndex:400];
        [cv1 setConstantValue:&bias1 type:MTLDataTypeInt atIndex:401];
        [cv1 setConstantValue:&sc1 type:MTLDataTypeUInt atIndex:402];
        [cv1 setConstantValue:&gn1 type:MTLDataTypeFloat atIndex:403];
        NSError *err = nil;
        id<MTLFunction> f0 = [lib newFunctionWithName:@"cs_func_const_w40" constantValues:cv0 error:&err];
        id<MTLFunction> f1 = [lib newFunctionWithName:@"cs_func_const_w40" constantValues:cv1 error:&err];
        id<MTLComputePipelineState> cp0 = [dev newComputePipelineStateWithFunction:f0 error:&err];
        id<MTLComputePipelineState> cp1 = [dev newComputePipelineStateWithFunction:f1 error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp0]; [ce setBuffer:b0 offset:0 atIndex:0]; [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [ce setComputePipelineState:cp1]; [ce setBuffer:b1 offset:0 atIndex:0]; [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[16]; memcpy(res, [b0 contents], 32); memcpy(res+8, [b1 contents], 32);
        dump_raw_u32_w40(dev, out_dir, "1506_comp_function_constants_specialization_multi_type", res, 16);
    }

    // ---- 1507: Fragment function constants specialization ----
    if (!w_filter || strstr("1507_frag_function_constants_specialization_render", w_filter)) {
        MTLFunctionConstantValues *cv0 = [MTLFunctionConstantValues new];
        bool inv0 = false; float gn0 = 1.0f; uint32_t ch0 = 1;
        [cv0 setConstantValue:&inv0 type:MTLDataTypeBool atIndex:410];
        [cv0 setConstantValue:&gn0 type:MTLDataTypeFloat atIndex:411];
        [cv0 setConstantValue:&ch0 type:MTLDataTypeUInt atIndex:412];
        MTLFunctionConstantValues *cv1 = [MTLFunctionConstantValues new];
        bool inv1 = true; float gn1 = 0.8f; uint32_t ch1 = 0;
        [cv1 setConstantValue:&inv1 type:MTLDataTypeBool atIndex:410];
        [cv1 setConstantValue:&gn1 type:MTLDataTypeFloat atIndex:411];
        [cv1 setConstantValue:&ch1 type:MTLDataTypeUInt atIndex:412];
        NSError *err = nil;
        MTLRenderPipelineDescriptor *pd0 = [MTLRenderPipelineDescriptor new];
        pd0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd0.fragmentFunction = [lib newFunctionWithName:@"fs_func_const_w40" constantValues:cv0 error:&err];
        pd0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd1.fragmentFunction = [lib newFunctionWithName:@"fs_func_const_w40" constantValues:cv1 error:&err];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd0 error:&err];
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:&err];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:p0]; [enc setScissorRect:(MTLScissorRect){0,0,32,64}]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setRenderPipelineState:p1]; [enc setScissorRect:(MTLScissorRect){32,0,32,64}]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1507_frag_function_constants_specialization_render", rt, W, H);
    }

    // ---- 1508: E2E Shadow Mapping (Pass 1 caster -> Pass 2 PCF sample_compare + gather_compare) ----
    if (!w_filter || strstr("1508_e2e_shadow_map_pass_plus_pcf_lit_scene", w_filter)) {
        id<MTLTexture> smap = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"];
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil; id<MTLRenderPipelineState> dpso = [dev newRenderPipelineStateWithDescriptor:dpd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        float caster[6][4] = {{-0.5f,-0.5f,0.35f,1},{0.5f,-0.5f,0.35f,1},{0.5f,0.5f,0.35f,1},{-0.5f,-0.5f,0.35f,1},{0.5f,0.5f,0.35f,1},{-0.5f,0.5f,0.35f,1}};
        MTLRenderPassDescriptor *drp = [MTLRenderPassDescriptor new];
        drp.depthAttachment.texture = smap; drp.depthAttachment.loadAction = MTLLoadActionClear; drp.depthAttachment.storeAction = MTLStoreActionStore; drp.depthAttachment.clearDepth = 0.85;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> de = [cb renderCommandEncoderWithDescriptor:drp];
        [de setRenderPipelineState:dpso]; [de setDepthStencilState:dss];
        [de setVertexBytes:caster length:sizeof(caster) atIndex:0];
        [de drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [de endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> cs = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W40("1508_e2e_shadow_map_pass_plus_pcf_lit_scene", "fs_shadow_lit_w40", {
            [_enc setFragmentTexture:smap atIndex:0]; [_enc setFragmentSamplerState:cs atIndex:0];
        });
    }
}
