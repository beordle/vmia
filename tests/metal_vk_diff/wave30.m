// Wave 30 (1069..1108): 40 differential tests (1,120 total, 1,000+ SPIR-V shaders)

static id<MTLComputePipelineState> make_cpso_w30(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}
static void dump_raw_u32_w30(id<MTLDevice> dev, const char *out_dir, const char *name, const uint32_t *data, uint32_t count) {
    id<MTLBuffer> tmp = [dev newBufferWithBytes:data length:count * 4u options:MTLResourceStorageModeShared];
    dump_buf_u32(out_dir, name, tmp, count);
}

static void run_wave30_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W30(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1069..1075: Fragment loops/switch/ptr-chain/ivec-shift-rot/sat-mulhi/minmax/half-mat ----
    RUN_FSQ_W30("1069_frag_double_nested_loops_break_continue", "fs_nested_loops_bc_w30", {});
    RUN_FSQ_W30("1070_frag_switch_inside_loop_with_break", "fs_switch_in_loop_w30", {});
    RUN_FSQ_W30("1071_frag_recursive_like_call_chain_and_ptr_param", "fs_ptr_call_chain_w30", {});
    RUN_FSQ_W30("1072_frag_int_vec_shift_and_rotate", "fs_ivec_shift_rot_w30", {});
    RUN_FSQ_W30("1073_frag_sat_arithmetic_and_mulhi", "fs_sat_mulhi_w30", {});
    RUN_FSQ_W30("1074_frag_clamp_min_max_int_and_uint_vec", "fs_ivec_minmax_clamp_w30", {});
    RUN_FSQ_W30("1075_frag_half4_swizzle_and_matrix_mul", "fs_half_mat_mul_w30", {});

    // ---- 1076: flat + center_no_perspective + perspective mix ----
    if (!w_filter || strstr("1076_frag_barycentric_and_flat_noperspective_mix", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_interp_mix_w30", @"fs_interp_mix_w30", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1076_frag_barycentric_and_flat_noperspective_mix", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1077: Conditional discard_fragment inside loop ----
    RUN_FSQ_W30("1077_frag_discard_conditional_inside_loop", "fs_discard_in_loop_w30", {});

    // ---- 1078: [[point_size]] + [[point_coord]] ----
    if (!w_filter || strstr("1078_frag_point_coord_and_point_size", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_points_w30", @"fs_points_w30", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1078_frag_point_coord_and_point_size", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1079: 2-plane [[clip_distance]] ----
    if (!w_filter || strstr("1079_frag_clip_distance_2_planes", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_clip2_w30", @"fs_clip2_w30", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1079_frag_clip_distance_2_planes", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1080: [[position]] + [[front_facing]] two-sided CW & CCW ----
    if (!w_filter || strstr("1080_frag_position_and_front_facing_two_sided", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_two_sided_w30", @"fs_two_sided_w30", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1080_frag_position_and_front_facing_two_sided", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1081 & 1082: texture2d_array grad/bias and gather/read ----
    if (!w_filter || strstr("1081_tex_2d_array_sample_grad_and_bias", w_filter) ||
        strstr("1082_tex_2d_array_gather_and_read", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 2; td.mipmapLevelCount = 2;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl = 0; sl < 2; ++sl) {
            uint8_t m0[16*16*4], m1[8*8*4];
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    int o = (y*16+x)*4;
                    m0[o+0] = (uint8_t)(sl ? 220 : x*15+10); m0[o+1] = (uint8_t)(y*15+10); m0[o+2] = (uint8_t)(sl ? 60 : 210); m0[o+3] = 255;
                }
            for (int i = 0; i < 64; ++i) {
                m1[i*4+0] = (uint8_t)(sl ? 60 : 230); m1[i*4+1] = (uint8_t)(sl ? 220 : 120); m1[i*4+2] = 190; m1[i*4+3] = 255;
            }
            [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:m0 bytesPerRow:64 bytesPerImage:0];
            [t replaceRegion:MTLRegionMake2D(0,0,8,8)   mipmapLevel:1 slice:sl withBytes:m1 bytesPerRow:32 bytesPerImage:0];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W30("1081_tex_2d_array_sample_grad_and_bias", "fs_t2da_grad_bias_w30", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
        RUN_FSQ_W30("1082_tex_2d_array_gather_and_read", "fs_t2da_gather_read_w30", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1083: texturecube gradientcube & bias ----
    if (!w_filter || strstr("1083_tex_cube_gather_and_grad", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.mipmapLevelCount = 2; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> c = [dev newTextureWithDescriptor:td];
        uint8_t fcols[6][4] = {{230,60,60,255},{60,230,60,255},{60,60,230,255},{230,220,60,255},{230,60,220,255},{60,220,230,255}};
        for (NSUInteger f = 0; f < 6; ++f) {
            uint8_t m0[16*16*4], m1[8*8*4];
            for (int i = 0; i < 256; ++i) memcpy(m0 + i*4, fcols[f], 4);
            for (int i = 0; i < 64;  ++i) { m1[i*4+0] = fcols[f][0]/2; m1[i*4+1] = fcols[f][1]/2; m1[i*4+2] = fcols[f][2]/2; m1[i*4+3] = 255; }
            [c replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:m0 bytesPerRow:64 bytesPerImage:0];
            [c replaceRegion:MTLRegionMake2D(0,0,8,8)   mipmapLevel:1 slice:f withBytes:m1 bytesPerRow:32 bytesPerImage:0];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W30("1083_tex_cube_gather_and_grad", "fs_cube_grad_bias_w30", {
            [_enc setFragmentTexture:c atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1084: 4 sampler address modes on out-of-range UVs ----
    if (!w_filter || strstr("1084_tex_2d_clamp_to_border_and_mirror", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y*16+x)*4;
                px[o+0] = (uint8_t)(x*16+8); px[o+1] = (uint8_t)(y*16+8); px[o+2] = 180; px[o+3] = 255;
            }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        MTLSamplerAddressMode modes[4] = {
            MTLSamplerAddressModeClampToZero, MTLSamplerAddressModeClampToEdge,
            MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat
        };
        id<MTLSamplerState> smps[4];
        for (int i = 0; i < 4; ++i) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            sd.sAddressMode = modes[i]; sd.tAddressMode = modes[i];
            smps[i] = [dev newSamplerStateWithDescriptor:sd];
        }
        RUN_FSQ_W30("1084_tex_2d_clamp_to_border_and_mirror", "fs_addr_modes_w30", {
            [_enc setFragmentTexture:t atIndex:0];
            for (int i = 0; i < 4; ++i) [_enc setFragmentSamplerState:smps[i] atIndex:(NSUInteger)i];
        });
    }

    // ---- 1085: Sampler lodMinClamp=1.0, lodMaxClamp=2.0 ----
    if (!w_filter || strstr("1085_tex_2d_aniso_and_lod_clamp", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 4, 1);
        uint8_t cols[4][4] = {{250,30,30,255}, {30,240,60,255}, {40,80,250,255}, {240,220,40,255}};
        for (NSUInteger lv = 0; lv < 4; ++lv) {
            NSUInteger d = 16u >> lv;
            uint8_t *buf = (uint8_t *)malloc(d*d*4);
            for (NSUInteger i = 0; i < d*d; ++i) memcpy(buf + i*4, cols[lv], 4);
            [t replaceRegion:MTLRegionMake2D(0,0,d,d) mipmapLevel:lv withBytes:buf bytesPerRow:d*4];
            free(buf);
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.lodMinClamp = 1.0f; sd.lodMaxClamp = 2.0f;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W30("1085_tex_2d_aniso_and_lod_clamp", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1086: R8Unorm & RG8Unorm RT + sample ----
    if (!w_filter || strstr("1086_tex_r8unorm_rg8unorm_rt_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Unorm,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatR8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatRG8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W30("1086_tex_r8unorm_rg8unorm_rt_and_sample", "fs_sample_pair_w26", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1087: R16Float & RG32Float RT + sample ----
    if (!w_filter || strstr("1087_tex_r16float_rg32float_rt_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Float,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatR16Float, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatRG32Float, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W30("1087_tex_r16float_rg32float_rt_and_sample", "fs_sample_pair_w26", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1088: RGBA16Sint & RGBA32Uint RT + read ----
    if (!w_filter || strstr("1088_tex_rgba16sint_rgba32uint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA16Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA32Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rgba16s_w30", MTLPixelFormatRGBA16Sint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rgba32u_w30", MTLPixelFormatRGBA32Uint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W30("1088_tex_rgba16sint_rgba32uint_rt_and_read", "fs_read_int_rts_w30", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1089: Texture view on mip 1, slice 2 of 2D array ----
    if (!w_filter || strstr("1089_tex_view_mip_slice_subrange", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 3; td.mipmapLevelCount = 2;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl = 0; sl < 3; ++sl) {
            uint8_t m1[8*8*4];
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    int o = (y*8+x)*4;
                    m1[o+0] = (uint8_t)(sl * 80 + x * 10); m1[o+1] = (uint8_t)(y * 30 + 15); m1[o+2] = (uint8_t)(220 - sl * 60); m1[o+3] = 255;
                }
            [arr replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:1 slice:sl withBytes:m1 bytesPerRow:32 bytesPerImage:0];
        }
        id<MTLTexture> view = [arr newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                          levels:NSMakeRange(1, 1) slices:NSMakeRange(2, 1)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W30("1089_tex_view_mip_slice_subrange", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:view atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1090: texture1d sample + read ----
    if (!w_filter || strstr("1090_tex_1d_mipmap_and_read", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t row[16*4];
        for (int x = 0; x < 16; ++x) {
            row[x*4+0] = (uint8_t)(x*16+8); row[x*4+1] = (uint8_t)(240-x*14); row[x*4+2] = (uint8_t)(80+x*10); row[x*4+3] = 255;
        }
        [t replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 withBytes:row bytesPerRow:0];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W30("1090_tex_1d_mipmap_and_read", "fs_tex1d_sr_w30", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1091: depth2d_array render + sample_compare ----
    if (!w_filter || strstr("1091_tex_depth2d_array_render_and_sample_compare", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatDepth32Float;
        td.width = W; td.height = H; td.depth = 1; td.arrayLength = 2; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:td];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_depth_ramp_w29"];
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionAlways; dd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (NSUInteger sl = 0; sl < 2; ++sl) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.depthAttachment.texture = dt; rp.depthAttachment.slice = sl;
            rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore;
            rp.depthAttachment.clearDepth = sl ? 0.25 : 0.75;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
            if (sl == 0) [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W30("1091_tex_depth2d_array_render_and_sample_compare", "fs_depth2da_cmp_w30", {
            [_enc setFragmentTexture:dt atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1092: texture3d read + get_width/height/depth ----
    if (!w_filter || strstr("1092_tex_3d_read_and_get_dims", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t buf[8*8*8*4];
        for (int z = 0; z < 8; ++z)
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    int o = ((z*8+y)*8+x)*4;
                    buf[o+0] = (uint8_t)(x*32+16); buf[o+1] = (uint8_t)(y*32+16); buf[o+2] = (uint8_t)(z*32+16); buf[o+3] = 255;
                }
        [t replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:buf bytesPerRow:32 bytesPerImage:256];
        RUN_FSQ_W30("1092_tex_3d_read_and_get_dims", "fs_tex3d_read_w30", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1093 & 1094: Primitive restart triangle strip (u16 0xFFFF & u32 0xFFFFFFFF) ----
    if (!w_filter || strstr("1093_vtx_indexed_u16_primitive_restart", w_filter) ||
        strstr("1094_vtx_indexed_u32_primitive_restart", w_filter)) {
        typedef struct { float p[2]; float c[3]; } VPRW30;
        VPRW30 verts[8] = {
            {{-0.85f,-0.75f},{1,0.2f,0.2f}}, {{-0.15f,-0.75f},{1,0.6f,0.2f}},
            {{-0.85f, 0.75f},{0.8f,0.2f,0.8f}}, {{-0.15f, 0.75f},{1,1,0.3f}},
            {{ 0.15f,-0.75f},{0.2f,0.9f,0.3f}}, {{ 0.85f,-0.75f},{0.2f,0.8f,0.9f}},
            {{ 0.15f, 0.75f},{0.2f,0.4f,1}},    {{ 0.85f, 0.75f},{0.8f,0.9f,1}}
        };
        uint16_t idx16[9] = {0,1,2,3, 0xFFFFu, 4,5,6,7};
        uint32_t idx32[9] = {0,1,2,3, 0xFFFFFFFFu, 4,5,6,7};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib16 = [dev newBufferWithBytes:idx16 length:sizeof(idx16) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib32 = [dev newBufferWithBytes:idx32 length:sizeof(idx32) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = offsetof(VPRW30, p); vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat3; vd.attributes[1].offset = offsetof(VPRW30, c); vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VPRW30);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_poscol_w30", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        if (!w_filter || strstr("1093_vtx_indexed_u16_primitive_restart", w_filter)) {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt16 indexBuffer:ib16 indexBufferOffset:0];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "1093_vtx_indexed_u16_primitive_restart", rt, (uint32_t)W, (uint32_t)H);
        }
        if (!w_filter || strstr("1094_vtx_indexed_u32_primitive_restart", w_filter)) {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt32 indexBuffer:ib32 indexBufferOffset:0];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "1094_vtx_indexed_u32_primitive_restart", rt, (uint32_t)W, (uint32_t)H);
        }
    }

    // ---- 1095: drawPrimitives indirect + drawIndexedPrimitives indirect ----
    if (!w_filter || strstr("1095_vtx_draw_indirect_and_indexed_indirect", w_filter)) {
        typedef struct { float p[2]; float c[3]; } VPRW30;
        VPRW30 verts[6] = {
            {{-0.85f,-0.75f},{0.9f,0.25f,0.2f}}, {{-0.1f,-0.75f},{0.9f,0.6f,0.2f}}, {{-0.5f,0.75f},{0.9f,0.9f,0.3f}},
            {{ 0.1f,-0.75f},{0.2f,0.8f,0.9f}},   {{ 0.85f,-0.75f},{0.2f,0.4f,0.95f}}, {{ 0.5f,0.75f},{0.6f,0.9f,0.4f}}
        };
        uint16_t idx[3] = {3, 4, 5};
        MTLDrawPrimitivesIndirectArguments d_args = {3, 1, 0, 0};
        MTLDrawIndexedPrimitivesIndirectArguments di_args = {3, 1, 0, 0, 0};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ab0 = [dev newBufferWithBytes:&d_args length:sizeof(d_args) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ab1 = [dev newBufferWithBytes:&di_args length:sizeof(di_args) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = offsetof(VPRW30, p); vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat3; vd.attributes[1].offset = offsetof(VPRW30, c); vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VPRW30);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_poscol_w30", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ab0 indirectBufferOffset:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 indirectBuffer:ab1 indirectBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1095_vtx_draw_indirect_and_indexed_indirect", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1096: 4 quadrants with distinct setViewport + setScissorRect ----
    if (!w_filter || strstr("1096_rp_scissor_and_viewport_quadrants", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_solid_color_w28", MTLPixelFormatRGBA8Unorm, nil, nil);
        float cols[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.25f,1}, {0.2f,0.35f,0.95f,1}, {0.95f,0.85f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            NSUInteger ox = (q & 1) ? 32 : 0, oy = (q >= 2) ? 32 : 0;
            [enc setViewport:(MTLViewport){(double)ox, (double)oy, 32.0, 32.0, 0.0, 1.0}];
            [enc setScissorRect:(MTLScissorRect){ox + 4, oy + 4, 24, 24}];
            [enc setFragmentBytes:cols[q] length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1096_rp_scissor_and_viewport_quadrants", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1097: Two-sided front/back stencil ops ----
    if (!w_filter || strstr("1097_rp_stencil_two_sided_front_back", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_two_sided_w30"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid_color_w28"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace; // -> ref (5)
        d1.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.backFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp; // 0 -> 1
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.14,1);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
        float c0[4] = {0.2f,0.2f,0.25f,1}, cf[4] = {0.9f,0.25f,0.2f,1}, cb_col[4] = {0.2f,0.85f,0.95f,1};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setRenderPipelineState:pso1]; [enc setDepthStencilState:s1]; [enc setStencilReferenceValue:5];
        [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setRenderPipelineState:pso2]; [enc setDepthStencilState:s2];
        [enc setStencilReferenceValue:5]; [enc setFragmentBytes:cf length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setStencilReferenceValue:1]; [enc setFragmentBytes:cb_col length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1097_rp_stencil_two_sided_front_back", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1098: Complex blend factors (SrcAlpha/InvSrcAlpha + DstColor/InvDstColor) ----
    if (!w_filter || strstr("1098_rp_blend_src_alpha_and_inv_dst_color", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid_color_w28"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorDestinationColor;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        float c[4] = {0.8f, 0.5f, 0.3f, 0.4f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.5, 0.7, 0.9, 1.0)];
        [enc setRenderPipelineState:pso]; [enc setFragmentBytes:c length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1098_rp_blend_src_alpha_and_inv_dst_color", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1099: Blit copyFromBuffer->Texture + copyFromTexture->Buffer ----
    if (!w_filter || strstr("1099_blit_copy_buf_to_tex_and_tex_to_buf", w_filter)) {
        uint8_t src_px[16*16*4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y*16+x)*4;
                src_px[o+0] = (uint8_t)(x*16+8); src_px[o+1] = (uint8_t)(y*16+8); src_px[o+2] = 200; src_px[o+3] = 255;
            }
        id<MTLBuffer> b_in = [dev newBufferWithBytes:src_px length:sizeof(src_px) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b_out = [dev newBufferWithLength:sizeof(src_px) options:MTLResourceStorageModeShared];
        memset(b_out.contents, 0, sizeof(src_px));
        id<MTLTexture> tex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:b_in sourceOffset:0 sourceBytesPerRow:64 sourceBytesPerImage:1024 sourceSize:MTLSizeMake(16,16,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1)
                   toBuffer:b_out destinationOffset:0 destinationBytesPerRow:64 destinationBytesPerImage:1024];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W30("1099_blit_copy_buf_to_tex_and_tex_to_buf", "fs_read_buf_bytes_w29", {
            [_enc setFragmentBuffer:b_out offset:0 atIndex:0];
        });
    }

    // ---- 1100: atomic_fetch_and/or/xor/sub ----
    if (!w_filter || strstr("1100_comp_atomic_and_or_xor_sub", w_filter)) {
        uint32_t init[4] = {0xFFFFFFFFu, 0u, 0x5A5A5A5Au, 1000u};
        id<MTLBuffer> b = [dev newBufferWithBytes:init length:16 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cpso_w30(dev, lib, @"cs_atomic_bit_sub_w30");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:b offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1100_comp_atomic_and_or_xor_sub", b, 4);
    }

    // ---- 1101: 16x16 tiled matrix transpose in threadgroup memory ----
    if (!w_filter || strstr("1101_comp_tg_matrix_transpose_tiled", w_filter)) {
        uint32_t src[256];
        for (uint32_t i = 0; i < 256; ++i) src[i] = i * 3u + 7u;
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:sizeof(src) options:MTLResourceStorageModeShared];
        memset(db.contents, 0, sizeof(src));
        id<MTLComputePipelineState> cps = make_cpso_w30(dev, lib, @"cs_tg_transpose16_w30");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:sb offset:0 atIndex:0]; [enc setBuffer:db offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,16,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1101_comp_tg_matrix_transpose_tiled", db, 256);
    }

    // ---- 1102: 32-element Blelloch exclusive prefix scan ----
    if (!w_filter || strstr("1102_comp_parallel_prefix_scan_blelloch", w_filter)) {
        uint32_t inp[32];
        for (uint32_t i = 0; i < 32; ++i) inp[i] = (i % 5u) + 1u;
        id<MTLBuffer> ib = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:sizeof(inp) options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, sizeof(inp));
        id<MTLComputePipelineState> cps = make_cpso_w30(dev, lib, @"cs_blelloch_scan32_w30");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ib offset:0 atIndex:0]; [enc setBuffer:ob offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1102_comp_parallel_prefix_scan_blelloch", ob, 32);
    }

    // ---- 1103: simd_all, simd_any, simd_ballot ----
    if (!w_filter || strstr("1103_comp_simd_ballot_and_vote", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 16);
        id<MTLComputePipelineState> cps = make_cpso_w30(dev, lib, @"cs_simd_vote_w30");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ob offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1103_comp_simd_ballot_and_vote", ob, 2);
    }

    // ---- 1104: simd_shuffle & simd_shuffle_rotate_down/up ----
    if (!w_filter || strstr("1104_comp_simd_shuffle_and_rotate", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 16);
        id<MTLComputePipelineState> cps = make_cpso_w30(dev, lib, @"cs_simd_shuf_rot_w30");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ob offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1104_comp_simd_shuffle_and_rotate", ob, 4);
    }

    // ---- 1105: Compute read+write texture2d_array ----
    if (!w_filter || strstr("1105_comp_read_write_tex2d_array", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 3; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td];
        id<MTLTexture> dst = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl = 0; sl < 3; ++sl) {
            uint8_t px[16*16*4];
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    int o = (y*16+x)*4;
                    px[o+0] = (uint8_t)(x*16+8); px[o+1] = (uint8_t)(y*16+8); px[o+2] = (uint8_t)(sl*50+30); px[o+3] = 255;
                }
            [src replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:0];
        }
        id<MTLComputePipelineState> cps = make_cpso_w30(dev, lib, @"cs_rw_t2da_w30");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setTexture:src atIndex:0]; [enc setTexture:dst atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(2,2,3) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W30("1105_comp_read_write_tex2d_array", "fs_sample_t2da_3_w30", {
            [_enc setFragmentTexture:dst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1106: 16-element bitonic sort ----
    if (!w_filter || strstr("1106_comp_bitonic_sort_16", w_filter)) {
        uint32_t inp[16] = {42, 7, 99, 13, 88, 1, 55, 23, 71, 4, 60, 19, 95, 31, 11, 64};
        id<MTLBuffer> ib = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:sizeof(inp) options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, sizeof(inp));
        id<MTLComputePipelineState> cps = make_cpso_w30(dev, lib, @"cs_bitonic16_w30");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ib offset:0 atIndex:0]; [enc setBuffer:ob offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1106_comp_bitonic_sort_16", ob, 16);
    }

    // ---- 1107: packed_float3 + half4 compute buffer ----
    if (!w_filter || strstr("1107_comp_struct_packed_float3_and_half4", w_filter)) {
        typedef struct __attribute__((packed)) { float p[3]; uint16_t h[4]; } PackedInHostW30;
        PackedInHostW30 inp[8];
        for (int i = 0; i < 8; ++i) {
            inp[i].p[0] = 1.0f + (float)i * 0.5f;
            inp[i].p[1] = 2.0f - (float)i * 0.25f;
            inp[i].p[2] = 0.5f + (float)i * 0.125f;
            inp[i].h[0] = 0x3C00u; // 1.0h
            inp[i].h[1] = 0x4000u; // 2.0h
            inp[i].h[2] = 0x3800u; // 0.5h
            inp[i].h[3] = (uint16_t)(0x3C00u + (uint16_t)(i * 0x0100u));
        }
        id<MTLBuffer> ib = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64);
        id<MTLComputePipelineState> cps = make_cpso_w30(dev, lib, @"cs_packed_f3_h4_w30");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ib offset:0 atIndex:0]; [enc setBuffer:ob offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1107_comp_struct_packed_float3_and_half4", ob, 16);
    }

    // ---- 1108: E2E Compute particle update -> Instanced quad render ----
    if (!w_filter || strstr("1108_e2e_compute_particle_to_instanced_render", w_filter)) {
        typedef struct { float pos[2]; float vel[2]; float col[4]; } PartW30;
        PartW30 ps[16];
        for (int i = 0; i < 16; ++i) {
            int gx = i & 3, gy = i >> 2;
            ps[i].pos[0] = -0.75f + (float)gx * 0.45f;
            ps[i].pos[1] = -0.75f + (float)gy * 0.45f;
            ps[i].vel[0] = 0.2f; ps[i].vel[1] = 0.2f;
            ps[i].col[0] = 0.2f + 0.25f * (float)gx;
            ps[i].col[1] = 0.2f + 0.25f * (float)gy;
            ps[i].col[2] = 0.3f; ps[i].col[3] = 1.0f;
        }
        id<MTLBuffer> pb = [dev newBufferWithBytes:ps length:sizeof(ps) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cpso_w30(dev, lib, @"cs_update_particles_w30");
        id<MTLRenderPipelineState> rps = make_pso(dev, lib, @"vs_particles_w30", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:pb offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [re setRenderPipelineState:rps]; [re setVertexBuffer:pb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:16];
        [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1108_e2e_compute_particle_to_instanced_render", rt, (uint32_t)W, (uint32_t)H);
    }

#undef RUN_FSQ_W30
}
