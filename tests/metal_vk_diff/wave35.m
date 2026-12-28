// Wave 35 (1269..1308): 40 differential tests (1,320 total)

static id<MTLComputePipelineState> make_cpso_w35(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}
static void dump_raw_u32_w35(id<MTLDevice> dev, const char *out_dir, const char *name, const uint32_t *data, uint32_t count) {
    id<MTLBuffer> tmp = [dev newBufferWithBytes:data length:count * 4u options:MTLResourceStorageModeShared];
    dump_buf_u32(out_dir, name, tmp, count);
}

static void run_wave35_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W35(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1269..1277: Fragment shader / AIR edge cases ----
    RUN_FSQ_W35("1269_frag_int_vec_shift_asr_lsr_shl_and_rot", "fs_vec_shift_rot_w35", {});
    RUN_FSQ_W35("1270_frag_narrow_int_vec_arith_add_sub_mul_wrap", "fs_narrow_int_arith_w35", {});
    RUN_FSQ_W35("1271_frag_half_matrix_2x2_3x3_4x4_ops", "fs_half_mats_w35", {});
    RUN_FSQ_W35("1272_frag_int64_bitwise_shift_compare_select", "fs_i64_bitwise_cmp_w35", {});
    if (!w_filter || strstr("1273_frag_nan_inf_isnan_isinf_isfinite_signbit", w_filter)) {
        float z[4] = {0.0f, 1.0f, -0.0f, -2.5f};
        RUN_FSQ_W35("1273_frag_nan_inf_isnan_isinf_isfinite_signbit", "fs_nan_inf_pred_w35", {
            [_enc setFragmentBytes:z length:16 atIndex:0];
        });
    }
    RUN_FSQ_W35("1274_frag_smoothstep_mix_step_fma_half4_vec", "fs_half4_math_w35", {});
    RUN_FSQ_W35("1275_frag_recursion_like_4deep_noinline_chain", "fs_4deep_chain_w35", {});
    RUN_FSQ_W35("1276_frag_switch_sparse_large_constants_and_default", "fs_sparse_switch_w35", {});
    RUN_FSQ_W35("1277_frag_local_union_or_as_type_struct_reinterp", "fs_astype_64_half4_w35", {});

    // ---- 1278: stage_in mixing flat int4/uint2 + center_no_perspective ----
    if (!w_filter || strstr("1278_frag_stage_in_flat_noperspective_centroid_mix", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_interp_mix_w35", @"fs_interp_mix_w35", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1278_frag_stage_in_flat_noperspective_centroid_mix", rt, W, H);
    }

    // ---- 1279: discard_fragment inside nested loop + early return ----
    RUN_FSQ_W35("1279_frag_discard_fragment_inside_nested_loop", "fs_discard_nested_loop_w35", {});

    // ---- 1280: 4-attachment MRT with per-attachment colorWriteMask ----
    if (!w_filter || strstr("1280_frag_mrt_4_with_color_write_mask_per_attachment", w_filter)) {
        id<MTLTexture> ts[4];
        for (int i = 0; i < 4; ++i) ts[i] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_wmask_w35"];
        MTLColorWriteMask masks[4] = {
            MTLColorWriteMaskRed | MTLColorWriteMaskGreen,
            MTLColorWriteMaskBlue | MTLColorWriteMaskAlpha,
            MTLColorWriteMaskRed | MTLColorWriteMaskBlue,
            MTLColorWriteMaskAll
        };
        for (int i = 0; i < 4; ++i) {
            pd.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pd.colorAttachments[i].writeMask = masks[i];
        }
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        for (int i = 0; i < 4; ++i) {
            rp.colorAttachments[i].texture = ts[i];
            rp.colorAttachments[i].loadAction = MTLLoadActionClear;
            rp.colorAttachments[i].storeAction = MTLStoreActionStore;
            rp.colorAttachments[i].clearColor = MTLClearColorMake(0.15, 0.25, 0.35, 1.0);
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W35("1280_frag_mrt_4_with_color_write_mask_per_attachment", "fs_mrt4_wmask_comp_w35", {
            [_enc setFragmentTexture:ts[0] atIndex:0]; [_enc setFragmentTexture:ts[1] atIndex:1];
            [_enc setFragmentTexture:ts[2] atIndex:2]; [_enc setFragmentTexture:ts[3] atIndex:3];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1281: texture2d get_width/get_height/get_num_mip_levels ----
    if (!w_filter || strstr("1281_tex_2d_get_width_height_num_mip_levels_query", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 16, MTLTextureUsageShaderRead, 4, 1);
        RUN_FSQ_W35("1281_tex_2d_get_width_height_num_mip_levels_query", "fs_tex2d_query_w35", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1282: texture3d get_width/height/depth + read(uint3, lod) ----
    if (!w_filter || strstr("1282_tex_3d_get_width_height_depth_and_read_lod", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 8; td.mipmapLevelCount = 2; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t m0[16*16*8*4], m1[8*8*4*4];
        for (int z=0;z<8;++z) for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
            int o=((z*16+y)*16+x)*4; m0[o]=x*15+10; m0[o+1]=y*15+10; m0[o+2]=z*30+10; m0[o+3]=255;
        }
        for (int z=0;z<4;++z) for (int y=0;y<8;++y) for (int x=0;x<8;++x) {
            int o=((z*8+y)*8+x)*4; m1[o]=240-x*25; m1[o+1]=z*60+20; m1[o+2]=y*30+15; m1[o+3]=255;
        }
        [t replaceRegion:MTLRegionMake3D(0,0,0,16,16,8) mipmapLevel:0 slice:0 withBytes:m0 bytesPerRow:16*4 bytesPerImage:16*16*4];
        [t replaceRegion:MTLRegionMake3D(0,0,0,8,8,4)   mipmapLevel:1 slice:0 withBytes:m1 bytesPerRow:8*4  bytesPerImage:8*8*4];
        RUN_FSQ_W35("1282_tex_3d_get_width_height_depth_and_read_lod", "fs_tex3d_query_lod_w35", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1283: texture2d_array get_array_size() + dynamic slice read ----
    if (!w_filter || strstr("1283_tex_2d_array_get_array_size_and_dynamic_slice", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 5; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl = 0; sl < 5; ++sl) {
            uint8_t b[16*16*4];
            for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
                int o=(y*16+x)*4; b[o]=sl*50+20; b[o+1]=x*15; b[o+2]=y*15; b[o+3]=255;
            }
            [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:b bytesPerRow:64 bytesPerImage:0];
        }
        RUN_FSQ_W35("1283_tex_2d_array_get_array_size_and_dynamic_slice", "fs_t2da_query_read_w35", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1284: RG11B10Float RT & linear sample ----
    if (!w_filter || strstr("1284_tex_2d_rg11b10float_rt_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRG11B10Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p = make_pso(dev, lib, @"vs_fullscreen", @"fs_passthrough", MTLPixelFormatRG11B10Float, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [e setRenderPipelineState:p]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W35("1284_tex_2d_rg11b10float_rt_and_sample", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1285: RGB9E5Float upload & linear sample ----
    if (!w_filter || strstr("1285_tex_2d_rgb9e5float_upload_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGB9E5Float, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint32_t buf[16*16];
        // Shared exponent E=15 (scale = 2^(15-15-9) = 1/512): mantissas in [0..511] map cleanly to [0..1)
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
            uint32_t r = (uint32_t)(x * 30 + 20), g = (uint32_t)(y * 30 + 20), b = (uint32_t)(((x+y)&15)*28 + 30);
            buf[y*16+x] = (r & 0x1FFu) | ((g & 0x1FFu) << 9) | ((b & 0x1FFu) << 18) | (15u << 27);
        }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:buf bytesPerRow:16*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W35("1285_tex_2d_rgb9e5float_upload_and_sample", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1286: BGRA8Unorm_sRGB RT & sample ----
    if (!w_filter || strstr("1286_tex_2d_bgra8unorm_srgb_rt_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatBGRA8Unorm_sRGB, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p = make_pso(dev, lib, @"vs_fullscreen", @"fs_passthrough", MTLPixelFormatBGRA8Unorm_sRGB, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [e setRenderPipelineState:p]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W35("1286_tex_2d_bgra8unorm_srgb_rt_and_sample", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1287: R8Sint & RG8Sint RT write & read ----
    if (!w_filter || strstr("1287_tex_2d_r8sint_rg8sint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Sint,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_r8s_w35",  MTLPixelFormatR8Sint,  nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg8s_w35", MTLPixelFormatRG8Sint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W35("1287_tex_2d_r8sint_rg8sint_rt_and_read", "fs_read_r8s_rg8s_w35", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1288: R16Float & RG16Float RT write & sample ----
    if (!w_filter || strstr("1288_tex_2d_r16float_rg16float_rt_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Float,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_f16_neg_w35", MTLPixelFormatR16Float,  nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_f16_neg_w35", MTLPixelFormatRG16Float, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W35("1288_tex_2d_r16float_rg16float_rt_and_sample", "fs_sample_r16f_rg16f_w35", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1289: RGBA8Unorm texture viewed as RGBA8Uint ----
    if (!w_filter || strstr("1289_tex_2d_view_format_reinterpret_rgba8_to_rgba8uint", w_filter)) {
        id<MTLTexture> base = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
        uint8_t buf[16*16*4];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
            int o=(y*16+x)*4; buf[o]=x*16+5; buf[o+1]=y*16+5; buf[o+2]=(x^y)*15+10; buf[o+3]=255;
        }
        [base replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:buf bytesPerRow:64];
        id<MTLTexture> view = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Uint];
        RUN_FSQ_W35("1289_tex_2d_view_format_reinterpret_rgba8_to_rgba8uint", "fs_read_u8_view_w35", {
            [_enc setFragmentTexture:view atIndex:0];
        });
    }

    // ---- 1290: Sampler lodMinClamp=1, lodMaxClamp=2 ----
    if (!w_filter || strstr("1290_tex_2d_sampler_lod_clamp_min_max", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 4, 1);
        uint8_t cols[4][4] = {{230,30,30,255},{30,220,40,255},{40,70,235,255},{235,220,30,255}};
        for (NSUInteger m=0; m<4; ++m) {
            NSUInteger sz = 32 >> m; uint8_t b[32*32*4];
            for (NSUInteger i=0; i<sz*sz; ++i) memcpy(b+i*4, cols[m], 4);
            [t replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m withBytes:b bytesPerRow:sz*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest; sd.lodMinClamp = 1.0f; sd.lodMaxClamp = 2.0f;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W35("1290_tex_2d_sampler_lod_clamp_min_max", "fs_lod_clamp_w35", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1291: TriangleStrip with 0xFFFF primitive restart ----
    if (!w_filter || strstr("1291_vtx_primitive_triangle_strip_with_restart_u16", w_filter)) {
        float verts[8][4] = {
            {-0.85f,-0.8f,0,1},{-0.15f,-0.8f,0,1},{-0.85f,0.8f,0,1},{-0.15f,0.8f,0,1},
            { 0.15f,-0.8f,0,1},{ 0.85f,-0.8f,0,1},{ 0.15f,0.8f,0,1},{ 0.85f,0.8f,0,1},
        };
        uint16_t idx[9] = {0,1,2,3, 0xFFFF, 4,5,6,7};
        float col[4] = {0.25f, 0.85f, 0.55f, 1.0f};
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:verts length:sizeof(verts) atIndex:0];
        [enc setFragmentBytes:col length:16 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1291_vtx_primitive_triangle_strip_with_restart_u16", rt, W, H);
    }

    // ---- 1292: Line & LineStrip axis-aligned segments ----
    if (!w_filter || strstr("1292_vtx_primitive_line_and_line_strip", w_filter)) {
        // Pixel centers: (n + 0.5)/32 - 1.0 -> exact axis-aligned lines
        float lines[4][4] = {{-0.75f, 0.5f, 0, 1}, {0.75f, 0.5f, 0, 1}, {-0.5f, -0.75f, 0, 1}, {-0.5f, 0.75f, 0, 1}};
        float strip[4][4] = {{0.0f, -0.5f, 0, 1}, {0.5f, -0.5f, 0, 1}, {0.5f, 0.0f, 0, 1}, {0.0f, 0.0f, 0, 1}};
        float c0[4] = {0.95f, 0.3f, 0.2f, 1}, c1[4] = {0.2f, 0.9f, 0.85f, 1};
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:lines length:sizeof(lines) atIndex:0]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4];
        [enc setVertexBytes:strip length:sizeof(strip) atIndex:0]; [enc setFragmentBytes:c1 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1292_vtx_primitive_line_and_line_strip", rt, W, H);
    }

    // ---- 1293: Point primitive with point_size=8 & point_coord ----
    if (!w_filter || strstr("1293_vtx_primitive_point_with_point_size", w_filter)) {
        float pts[4][4] = {{-0.5f,-0.5f, 0.9f,0.2f},{0.5f,-0.5f, 0.2f,0.9f},{-0.5f,0.5f, 0.8f,0.8f},{0.5f,0.5f, 0.3f,0.6f}};
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_point_w35", @"fs_point_w35", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:pts length:sizeof(pts) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1293_vtx_primitive_point_with_point_size", rt, W, H);
    }

    // ---- 1294: Indirect drawPrimitives + drawIndexedPrimitives ----
    if (!w_filter || strstr("1294_vtx_indirect_draw_and_draw_indexed", w_filter)) {
        float v0[6][4] = {{-0.85f,-0.6f,0,1},{-0.1f,-0.6f,0,1},{-0.1f,0.6f,0,1},{-0.85f,-0.6f,0,1},{-0.1f,0.6f,0,1},{-0.85f,0.6f,0,1}};
        float v1[4][4] = {{ 0.1f,-0.6f,0,1},{ 0.85f,-0.6f,0,1},{ 0.85f,0.6f,0,1},{ 0.1f,0.6f,0,1}};
        uint16_t idx[6] = {0,1,2, 0,2,3};
        uint32_t ind0[4] = {6, 1, 0, 0};
        uint32_t ind1[5] = {6, 1, 0, 0, 0};
        float c0[4] = {0.9f,0.3f,0.2f,1}, c1[4] = {0.2f,0.4f,0.95f,1};
        id<MTLBuffer> bi0 = [dev newBufferWithBytes:ind0 length:sizeof(ind0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bi1 = [dev newBufferWithBytes:ind1 length:sizeof(ind1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib  = [dev newBufferWithBytes:idx  length:sizeof(idx)  options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:v0 length:sizeof(v0) atIndex:0]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:bi0 indirectBufferOffset:0];
        [enc setVertexBytes:v1 length:sizeof(v1) atIndex:0]; [enc setFragmentBytes:c1 length:16 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 indirectBuffer:bi1 indirectBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1294_vtx_indirect_draw_and_draw_indexed", rt, W, H);
    }

    // ---- 1295: DepthClipModeClamp vs DepthClipModeClip on z=1.25 ----
    if (!w_filter || strstr("1295_rp_depth_clip_mode_clamp_vs_clip", w_filter)) {
        float qL[6][4] = {{-0.85f,-0.6f,1.25f,1},{-0.1f,-0.6f,1.25f,1},{-0.1f,0.6f,1.25f,1},{-0.85f,-0.6f,1.25f,1},{-0.1f,0.6f,1.25f,1},{-0.85f,0.6f,1.25f,1}};
        float qR[6][4] = {{ 0.1f,-0.6f,1.25f,1},{ 0.85f,-0.6f,1.25f,1},{ 0.85f,0.6f,1.25f,1},{ 0.1f,-0.6f,1.25f,1},{ 0.85f,0.6f,1.25f,1},{ 0.1f,0.6f,1.25f,1}};
        float c0[4] = {0.2f,0.9f,0.3f,1}, c1[4] = {0.9f,0.2f,0.2f,1};
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setDepthClipMode:MTLDepthClipModeClamp];
        [enc setVertexBytes:qL length:sizeof(qL) atIndex:0]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthClipMode:MTLDepthClipModeClip];
        [enc setVertexBytes:qR length:sizeof(qR) atIndex:0]; [enc setFragmentBytes:c1 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1295_rp_depth_clip_mode_clamp_vs_clip", rt, W, H);
    }

    // ---- 1296: Viewport subrect + custom znear/zfar depth range ----
    if (!w_filter || strstr("1296_rp_viewport_flipped_and_subrect_depth_range", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        // Quad A at NDC z=0.5 with znear=0.25, zfar=0.75 -> depth=0.50; Quad B at NDC z=0.5 with znear=0.6, zfar=0.9 -> depth=0.75 (fails Less!)
        float qA[6][4] = {{-1,-1,0.5f,1},{1,-1,0.5f,1},{1,1,0.5f,1},{-1,-1,0.5f,1},{1,1,0.5f,1},{-1,1,0.5f,1}};
        float qB[6][4] = {{-0.5f,-0.5f,0.5f,1},{0.5f,-0.5f,0.5f,1},{0.5f,0.5f,0.5f,1},{-0.5f,-0.5f,0.5f,1},{0.5f,0.5f,0.5f,1},{-0.5f,0.5f,0.5f,1}};
        float cA[4] = {0.2f,0.85f,0.9f,1}, cB[4] = {0.95f,0.2f,0.2f,1};
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setViewport:(MTLViewport){8, 8, 48, 48, 0.25, 0.75}];
        [enc setVertexBytes:qA length:sizeof(qA) atIndex:0]; [enc setFragmentBytes:cA length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setViewport:(MTLViewport){8, 8, 48, 48, 0.6, 0.9}];
        [enc setVertexBytes:qB length:sizeof(qB) atIndex:0]; [enc setFragmentBytes:cB length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1296_rp_viewport_flipped_and_subrect_depth_range", rt, W, H);
    }

    // ---- 1297: Stencil readMask=0x0F & writeMask=0x05 ----
    if (!w_filter || strstr("1297_rp_stencil_read_write_mask_nonzero", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> st = make_tex2d(dev, MTLPixelFormatStencil8,   W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        // Clear stencil to 0xF0; replace with 0xFF under writeMask=0x05 -> becomes 0xF5!
        MTLDepthStencilDescriptor *dsd1 = [MTLDepthStencilDescriptor new];
        dsd1.frontFaceStencil = [MTLStencilDescriptor new];
        dsd1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsd1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dsd1.frontFaceStencil.writeMask = 0x05;
        dsd1.backFaceStencil = dsd1.frontFaceStencil;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:dsd1];
        // Test Equal with ref=0x05 & readMask=0x0F -> (0xF5 & 0x0F) == (0x05 & 0x0F) -> PASS!
        MTLDepthStencilDescriptor *dsd2 = [MTLDepthStencilDescriptor new];
        dsd2.frontFaceStencil = [MTLStencilDescriptor new];
        dsd2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dsd2.frontFaceStencil.readMask = 0x0F;
        dsd2.backFaceStencil = dsd2.frontFaceStencil;
        id<MTLDepthStencilState> dss2 = [dev newDepthStencilStateWithDescriptor:dsd2];
        float qI[6][4] = {{-0.5f,-0.5f,0,1},{0.5f,-0.5f,0,1},{0.5f,0.5f,0,1},{-0.5f,-0.5f,0,1},{0.5f,0.5f,0,1},{-0.5f,0.5f,0,1}};
        float qF[6][4] = {{-1,-1,0,1},{1,-1,0,1},{1,1,0,1},{-1,-1,0,1},{1,1,0,1},{-1,1,0,1}};
        float c0[4] = {0.2f,0.2f,0.2f,1}, cG[4] = {0.25f,0.95f,0.35f,1};
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0xF0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss1]; [enc setStencilReferenceValue:0xFF];
        [enc setVertexBytes:qI length:sizeof(qI) atIndex:0]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthStencilState:dss2]; [enc setStencilReferenceValue:0x05];
        [enc setVertexBytes:qF length:sizeof(qF) atIndex:0]; [enc setFragmentBytes:cG length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1297_rp_stencil_read_write_mask_nonzero", rt, W, H);
    }

    // ---- 1298: Blend DestinationAlpha / OneMinusDestinationAlpha ----
    if (!w_filter || strstr("1298_rp_blend_separate_rgb_alpha_and_dest_alpha", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorDestinationAlpha;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusDestinationAlpha;
        pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMax;
        pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        float src[4] = {0.9f, 0.2f, 0.8f, 0.75f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.2, 0.8, 0.2, 0.35)];
        [enc setRenderPipelineState:pso];
        [enc setFragmentBytes:src length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1298_rp_blend_separate_rgb_alpha_and_dest_alpha", rt, W, H);
    }

    // ---- 1299: Blit fillBuffer + copyFromBuffer with non-zero offsets ----
    if (!w_filter || strstr("1299_blit_fill_buffer_and_copy_buffer_unaligned_offset", w_filter)) {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset([b0 contents], 0, 64); memset([b1 contents], 0x11, 64);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl fillBuffer:b0 range:NSMakeRange(4, 24) value:0xA5];
        [bl fillBuffer:b0 range:NSMakeRange(28, 16) value:0x3C];
        [bl copyFromBuffer:b0 sourceOffset:8 toBuffer:b1 destinationOffset:12 size:32];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1299_blit_fill_buffer_and_copy_buffer_unaligned_offset", b1, 16);
    }

    // ---- 1300: Blit generateMipmapsForTexture + sample all 4 levels ----
    if (!w_filter || strstr("1300_blit_generate_mipmaps_and_sample_all_levels", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 4, 1);
        uint8_t buf[32*32*4];
        for (int y=0;y<32;++y) for (int x=0;x<32;++x) {
            int o=(y*32+x)*4;
            int chk = ((x/4)+(y/4)) & 1;
            buf[o]=chk?220:40; buf[o+1]=chk?50:210; buf[o+2]=(uint8_t)(x*7+15); buf[o+3]=255;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:buf bytesPerRow:32*4];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:t];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W35("1300_blit_generate_mipmaps_and_sample_all_levels", "fs_sample_4mips_w35", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1301: atomic_exchange & atomic_fetch_sub on device atomic_int ----
    if (!w_filter || strstr("1301_comp_atomic_exchange_and_fetch_sub_int", w_filter)) {
        int32_t init[4] = {100, 1234, 0, 0};
        id<MTLBuffer> buf = [dev newBufferWithBytes:init length:16 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w35(dev, lib, @"cs_atomic_xchg_sub_w35");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1301_comp_atomic_exchange_and_fetch_sub_int", buf, 4);
    }

    // ---- 1302: 8x8 TG matrix transpose ----
    if (!w_filter || strstr("1302_comp_tg_shared_mem_bank_transpose_8x8", w_filter)) {
        float src[64]; for (int i=0;i<64;++i) src[i] = (float)(i * 3 + 1);
        id<MTLBuffer> bs = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bd = [dev newBufferWithLength:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w35(dev, lib, @"cs_tg_transpose_8x8_w35");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bs offset:0 atIndex:0]; [ce setBuffer:bd offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t out[64]; const float *fd = (const float *)[bd contents];
        for (int i=0;i<64;++i) out[i] = (uint32_t)(fd[i] + 0.5f);
        dump_raw_u32_w35(dev, out_dir, "1302_comp_tg_shared_mem_bank_transpose_8x8", out, 64);
    }

    // ---- 1303: simd_sum, simd_min, simd_max, simd_product ----
    if (!w_filter || strstr("1303_comp_simd_sum_min_max_product_int_float", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:8*4 options:MTLResourceStorageModeShared];
        memset([buf contents], 0, 8*4);
        id<MTLComputePipelineState> cpso = make_cpso_w35(dev, lib, @"cs_simd_reduce_w35");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1303_comp_simd_sum_min_max_product_int_float", buf, 8);
    }

    // ---- 1304: simd_broadcast & simd_broadcast_first ----
    if (!w_filter || strstr("1304_comp_simd_broadcast_and_broadcast_first", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:8*4 options:MTLResourceStorageModeShared];
        memset([buf contents], 0, 8*4);
        id<MTLComputePipelineState> cpso = make_cpso_w35(dev, lib, @"cs_simd_bcast_w35");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1304_comp_simd_broadcast_and_broadcast_first", buf, 8);
    }

    // ---- 1305: Compute write RGBA16Float & RG11B10Float ----
    if (!w_filter || strstr("1305_comp_write_tex2d_rgba16float_and_rg11b10float", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA16Float, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG11B10Float,32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLComputePipelineState> cpso = make_cpso_w35(dev, lib, @"cs_write_hdr_tex_w35");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W35("1305_comp_write_tex2d_rgba16float_and_rg11b10float", "fs_read_hdr_pair_w35", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1306: 3D non-uniform dispatchThreads(5, 4, 3) ----
    if (!w_filter || strstr("1306_comp_3d_nonuniform_dispatch_5x4x3", w_filter)) {
        id<MTLBuffer> bcnt = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bout = [dev newBufferWithLength:60*4 options:MTLResourceStorageModeShared];
        memset([bcnt contents], 0, 4); memset([bout contents], 0, 60*4);
        id<MTLComputePipelineState> cpso = make_cpso_w35(dev, lib, @"cs_nonuniform_3d_w35");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bcnt offset:0 atIndex:0]; [ce setBuffer:bout offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(5,4,3) threadsPerThreadgroup:MTLSizeMake(4,4,2)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[61]; res[0] = *(const uint32_t *)[bcnt contents];
        memcpy(res + 1, [bout contents], 60*4);
        dump_raw_u32_w35(dev, out_dir, "1306_comp_3d_nonuniform_dispatch_5x4x3", res, 61);
    }

    // ---- 1307: setBufferOffset between two compute dispatches ----
    if (!w_filter || strstr("1307_comp_multi_buffer_offset_setBufferOffset", w_filter)) {
        uint32_t init[16]; for (int i=0;i<16;++i) init[i] = (uint32_t)(i * 10);
        id<MTLBuffer> buf = [dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w35(dev, lib, @"cs_add_const_w35");
        uint32_t k0 = 100u, k1 = 500u;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso];
        [ce setBuffer:buf offset:0 atIndex:0]; [ce setBytes:&k0 length:4 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [ce setBufferOffset:8*4 atIndex:0]; [ce setBytes:&k1 length:4 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1307_comp_multi_buffer_offset_setBufferOffset", buf, 16);
    }

    // ---- 1308: E2E GPU-driven compute particle sim -> indirect vertex render ----
    if (!w_filter || strstr("1308_e2e_compute_particle_sim_to_vertex_indirect_render", w_filter)) {
        id<MTLBuffer> vb  = [dev newBufferWithLength:24*32 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ind = [dev newBufferWithLength:16    options:MTLResourceStorageModeShared];
        memset([vb contents], 0, 24*32); memset([ind contents], 0, 16);
        id<MTLComputePipelineState> cpso = make_cpso_w35(dev, lib, @"cs_gen_particles_w35");
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> rpso = make_pso(dev, lib, @"vs_particle_w35", @"fs_passthrough", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:vb offset:0 atIndex:0]; [ce setBuffer:ind offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.06,0.06,0.12,1)];
        [re setRenderPipelineState:rpso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ind indirectBufferOffset:0];
        [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1308_e2e_compute_particle_sim_to_vertex_indirect_render", rt, W, H);
    }

#undef RUN_FSQ_W35
}
