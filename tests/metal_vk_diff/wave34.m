// Wave 34 (1229..1268): 40 differential tests (1,280 total)

static id<MTLComputePipelineState> make_cpso_w34(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}
static void dump_raw_u32_w34(id<MTLDevice> dev, const char *out_dir, const char *name, const uint32_t *data, uint32_t count) {
    id<MTLBuffer> tmp = [dev newBufferWithBytes:data length:count * 4u options:MTLResourceStorageModeShared];
    dump_buf_u32(out_dir, name, tmp, count);
}

static void run_wave34_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W34(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1229: Signed narrow int vectors (char4, short4) min/max/abs/clamp ----
    RUN_FSQ_W34("1229_frag_narrow_signed_int_vec_min_max_abs_clamp", "fs_narrow_signed_vec_w34", {});

    // ---- 1230: bool4 logic (!, &, |, ^, any, all, select) ----
    RUN_FSQ_W34("1230_frag_bool_vec_logic_not_and_or_select", "fs_bool4_logic_w34", {});

    // ---- 1231: [[noinline]] helper taking thread pointer/reference out params ----
    RUN_FSQ_W34("1231_frag_deep_call_chain_out_param_thread_ptr", "fs_thread_ptr_out_w34", {});

    // ---- 1232: packed_char4, packed_uchar4, packed_short4, packed_ushort4 device buffers ----
    if (!w_filter || strstr("1232_frag_packed_char4_uchar4_short4_device_buf", w_filter)) {
        int8_t   c4[8][4];  uint8_t  uc4[8][4];
        int16_t  s4[8][4];  uint16_t us4[8][4];
        for (int i = 0; i < 8; ++i) {
            for (int k = 0; k < 4; ++k) {
                c4[i][k]  = (int8_t)(i * 28 - 100 + k * 7);
                uc4[i][k] = (uint8_t)(i * 30 + k * 11 + 10);
                s4[i][k]  = (int16_t)(i * 7000 - 25000 + k * 1200);
                us4[i][k] = (uint16_t)(i * 8000 + k * 1500 + 2000);
            }
        }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:c4  length:sizeof(c4)  options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:uc4 length:sizeof(uc4) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:s4  length:sizeof(s4)  options:MTLResourceStorageModeShared];
        id<MTLBuffer> b3 = [dev newBufferWithBytes:us4 length:sizeof(us4) options:MTLResourceStorageModeShared];
        RUN_FSQ_W34("1232_frag_packed_char4_uchar4_short4_device_buf", "fs_packed_int_bufs_w34", {
            [_enc setFragmentBuffer:b0 offset:0 atIndex:0];
            [_enc setFragmentBuffer:b1 offset:0 atIndex:1];
            [_enc setFragmentBuffer:b2 offset:0 atIndex:2];
            [_enc setFragmentBuffer:b3 offset:0 atIndex:3];
        });
    }

    // ---- 1233: Constant struct array with float3 (16-byte aligned) + float + half2 ----
    if (!w_filter || strstr("1233_frag_float3_struct_array_stride_16_cbuf", w_filter)) {
        struct { float rgb[3]; float scale; uint16_t bias[2]; uint16_t pad[2]; float _pad[2]; } items[4];
        // Note: Metal struct Float3ItemW34 layout: float3(16B, offset 0..11) + float(offset 12..15) + half2(offset 16..19) + half2(offset 20..23) -> stride 32B (align 16)
        typedef struct __attribute__((aligned(16))) {
            float rgb[3]; float scale; uint16_t bias[2]; uint16_t pad[2]; uint32_t pad2[2];
        } Item32;
        Item32 arr[4] = {
            {{0.8f, 0.2f, 0.1f}, 0.5f, {0x3000, 0x2C00}, {0,0}, {0,0}}, // 0.125h, 0.0625h
            {{0.2f, 0.8f, 0.3f}, 0.45f,{0x2C00, 0x3000}, {0,0}, {0,0}},
            {{0.1f, 0.3f, 0.9f}, 0.55f,{0x3200, 0x2800}, {0,0}, {0,0}},
            {{0.7f, 0.6f, 0.2f}, 0.4f, {0x2800, 0x3200}, {0,0}, {0,0}},
        };
        (void)items;
        RUN_FSQ_W34("1233_frag_float3_struct_array_stride_16_cbuf", "fs_cbuf_float3_arr_w34", {
            [_enc setFragmentBytes:arr length:sizeof(arr) atIndex:0];
        });
    }

    // ---- 1234: Signed & unsigned 32-bit div/rem with negative operands ----
    RUN_FSQ_W34("1234_frag_int32_div_rem_neg_and_zero_guard", "fs_int_div_rem_w34", {});

    // ---- 1235: Bitfield insert/extract/reverse/clz/ctz/popcount ----
    RUN_FSQ_W34("1235_frag_bitfield_insert_extract_reverse_clz_ctz_popcount", "fs_bitfield_ops_w34", {});

    // ---- 1236: frexp, ldexp, modf, fract, rint, round ----
    RUN_FSQ_W34("1236_frag_frexp_ldexp_modf_fract_rint_round", "fs_frexp_modf_w34", {});

    // ---- 1237: atan2, sinh, cosh, tanh, asinh, acosh, atanh ----
    RUN_FSQ_W34("1237_frag_atan2_sinh_cosh_tanh_asinh_acosh_atanh", "fs_hyperbolic_w34", {});

    // ---- 1238: 2-level nested loops with continue + inner/outer dynamic break + multi-PHI ----
    RUN_FSQ_W34("1238_frag_nested_loops_continue_break_inner_outer", "fs_nested_loop_phi_w34", {});

    // ---- 1239: float3x3 determinant, transpose, cofactor inverse, mat*vec ----
    if (!w_filter || strstr("1239_frag_matrix_inverse_and_outer_product_3x3", w_filter)) {
        float rows[3][4] = {
            { 1.5f,  0.3f, -0.2f, 0.0f},
            {-0.2f,  1.2f,  0.4f, 0.0f},
            { 0.1f, -0.3f,  1.4f, 0.0f},
        };
        RUN_FSQ_W34("1239_frag_matrix_inverse_and_outer_product_3x3", "fs_mat3_inv_w34", {
            [_enc setFragmentBytes:rows length:sizeof(rows) atIndex:0];
        });
    }

    // ---- 1240: 4-attachment mixed MRT (RGBA8Unorm, RGBA16Float, RGBA16Uint, RGBA16Sint) ----
    if (!w_filter || strstr("1240_frag_mrt_4_mixed_float_uint_sint_unorm", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,  W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA16Uint,  W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t3 = make_tex2d(dev, MTLPixelFormatRGBA16Sint,  W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction   = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_mixed_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA16Uint;
        pd.colorAttachments[3].pixelFormat = MTLPixelFormatRGBA16Sint;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        id<MTLTexture> ts[4] = {t0, t1, t2, t3};
        for (int i = 0; i < 4; ++i) {
            rp.colorAttachments[i].texture = ts[i];
            rp.colorAttachments[i].loadAction = MTLLoadActionClear;
            rp.colorAttachments[i].storeAction = MTLStoreActionStore;
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W34("1240_frag_mrt_4_mixed_float_uint_sint_unorm", "fs_mrt4_composite_w34", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
            [_enc setFragmentTexture:t2 atIndex:2]; [_enc setFragmentTexture:t3 atIndex:3];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1241: texture2d sample with bias() and gradient2d() ----
    if (!w_filter || strstr("1241_tex_2d_bias_and_explicit_gradient_sample", w_filter)) {
        id<MTLTexture> tex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 4, 1);
        uint8_t mcols[4][4] = {{230,40,40,255},{40,220,40,255},{40,60,230,255},{230,220,40,255}};
        for (NSUInteger m = 0; m < 4; ++m) {
            NSUInteger sz = 32 >> m;
            uint8_t buf[32*32*4];
            for (NSUInteger i = 0; i < sz*sz; ++i) memcpy(buf + i*4, mcols[m], 4);
            [tex replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m withBytes:buf bytesPerRow:sz*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W34("1241_tex_2d_bias_and_explicit_gradient_sample", "fs_bias_grad_w34", {
            [_enc setFragmentTexture:tex atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1242: texture2d_array explicit level() + gather(component::g) ----
    if (!w_filter || strstr("1242_tex_2d_array_level_and_gather_components", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 3; td.mipmapLevelCount = 2;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl = 0; sl < 3; ++sl) {
            uint8_t m0[16*16*4], m1[8*8*4];
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    int o = (y*16+x)*4;
                    m0[o+0]=(uint8_t)(sl*80+40); m0[o+1]=(uint8_t)(x*15+sl*10); m0[o+2]=(uint8_t)(y*15); m0[o+3]=255;
                }
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    int o = (y*8+x)*4;
                    m1[o+0]=(uint8_t)(220-sl*70); m1[o+1]=(uint8_t)(x*30+20); m1[o+2]=(uint8_t)(y*30+20); m1[o+3]=255;
                }
            [arr replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:m0 bytesPerRow:64 bytesPerImage:0];
            [arr replaceRegion:MTLRegionMake2D(0,0,8,8)   mipmapLevel:1 slice:sl withBytes:m1 bytesPerRow:32 bytesPerImage:0];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W34("1242_tex_2d_array_level_and_gather_components", "fs_t2da_lod_gather_w34", {
            [_enc setFragmentTexture:arr atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1243: Cubemap explicit level() across 4 mips ----
    if (!w_filter || strstr("1243_tex_cube_explicit_lod_4_mips", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:32 mipmapped:YES];
        td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:td];
        for (NSUInteger m = 0; m < 4; ++m) {
            NSUInteger sz = 32 >> m;
            uint8_t buf[32*32*4];
            for (NSUInteger f = 0; f < 6; ++f) {
                uint8_t c[4] = {(uint8_t)(40 + f*35), (uint8_t)(40 + m*60), (uint8_t)(220 - f*30), 255};
                for (NSUInteger i = 0; i < sz*sz; ++i) memcpy(buf + i*4, c, 4);
                [cube replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m slice:f withBytes:buf bytesPerRow:sz*4 bytesPerImage:0];
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W34("1243_tex_cube_explicit_lod_4_mips", "fs_cube_lod_w34", {
            [_enc setFragmentTexture:cube atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1244: texture1d_array sample & read ----
    if (!w_filter || strstr("1244_tex_1d_array_sample_and_read", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1da = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl = 0; sl < 4; ++sl) {
            uint8_t row[16*4];
            for (int x = 0; x < 16; ++x) {
                row[x*4+0]=(uint8_t)(x*15+10); row[x*4+1]=(uint8_t)(sl*65+25); row[x*4+2]=(uint8_t)(240-x*12); row[x*4+3]=255;
            }
            [t1da replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 slice:sl withBytes:row bytesPerRow:0 bytesPerImage:0];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W34("1244_tex_1d_array_sample_and_read", "fs_tex1d_arr_w34", {
            [_enc setFragmentTexture:t1da atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1245: R32Uint & RG32Uint RT write & read ----
    if (!w_filter || strstr("1245_tex_2d_r32uint_rg32uint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Uint,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG32Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_r32u_w34",  MTLPixelFormatR32Uint,  nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg32u_w34", MTLPixelFormatRG32Uint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W34("1245_tex_2d_r32uint_rg32uint_rt_and_read", "fs_read_r32u_rg32u_w34", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1246: RGBA16Snorm upload & linear sample (SwiftShader does not support RGBA16Snorm RT) ----
    if (!w_filter || strstr("1246_tex_2d_rgba16snorm_rt_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA16Snorm, 32, 32, MTLTextureUsageShaderRead, 1, 1);
        int16_t buf[32*32*4];
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                int o = (y*32+x)*4;
                buf[o+0] = (int16_t)((x * 2 - 31) * 1000);
                buf[o+1] = (int16_t)((y * 2 - 31) * 1000);
                buf[o+2] = (int16_t)((x - y) * 900);
                buf[o+3] = 32767;
            }
        [t replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:buf bytesPerRow:32*8];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W34("1246_tex_2d_rgba16snorm_rt_and_sample", "fs_sample_snorm16_w34", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1247: RGB10A2Uint upload & read ----
    if (!w_filter || strstr("1247_tex_2d_rgb10a2uint_upload_and_read", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGB10A2Uint, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint32_t buf[16*16];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                uint32_t r = (uint32_t)(x * 64 + 15);
                uint32_t g = (uint32_t)(y * 64 + 15);
                uint32_t b = (uint32_t)(((x + y) & 15) * 60 + 20);
                uint32_t a = (uint32_t)((x ^ y) & 3);
                buf[y*16+x] = (r & 0x3FFu) | ((g & 0x3FFu) << 10) | ((b & 0x3FFu) << 20) | ((a & 3u) << 30);
            }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:buf bytesPerRow:16*4];
        RUN_FSQ_W34("1247_tex_2d_rgb10a2uint_upload_and_read", "fs_read_rgb10a2u_w34", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1248: Texture view mip subrange (levels 1..2 of 4-mip tex) ----
    if (!w_filter || strstr("1248_tex_2d_view_mip_subrange_level_offset", w_filter)) {
        id<MTLTexture> base = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 4, 1);
        uint8_t mcols[4][4] = {{255,0,0,255},{30,220,70,255},{40,90,235,255},{240,210,30,255}};
        for (NSUInteger m = 0; m < 4; ++m) {
            NSUInteger sz = 32 >> m;
            uint8_t buf[32*32*4];
            for (NSUInteger i = 0; i < sz*sz; ++i) memcpy(buf + i*4, mcols[m], 4);
            [base replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m withBytes:buf bytesPerRow:sz*4];
        }
        id<MTLTexture> view = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                           levels:NSMakeRange(1, 2) slices:NSMakeRange(0, 1)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W34("1248_tex_2d_view_mip_subrange_level_offset", "fs_sample_view_mip_w34", {
            [_enc setFragmentTexture:view atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1249: 4x MSAA texture2d_ms individual sample read(coord, s) ----
    if (!w_filter || strstr("1249_tex_2d_multisample_4x_read_each_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.textureType = MTLTextureType2DMultisample; td.sampleCount = 4;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:td];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.rasterSampleCount = 4;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        // Axis-aligned quad so sample coverage is 0 or 4 (avoids subpixel MSAA sample position differences)
        float q[6][4] = {
            {-0.5f,-0.5f,0.5f,1},{0.5f,-0.5f,0.5f,1},{0.5f,0.5f,0.5f,1},
            {-0.5f,-0.5f,0.5f,1},{0.5f,0.5f,0.5f,1},{-0.5f,0.5f,0.5f,1},
        };
        float col[4] = {0.2f, 0.85f, 0.45f, 1.0f};
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = ms;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.15, 0.1, 0.35, 1.0);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso];
        [e setVertexBytes:q length:sizeof(q) atIndex:0];
        [e setFragmentBytes:col length:16 atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W34("1249_tex_2d_multisample_4x_read_each_sample", "fs_msaa_read_samples_w34", {
            [_enc setFragmentTexture:ms atIndex:0];
        });
    }

    // ---- 1250: 3D RGBA16Float trilinear sample ----
    if (!w_filter || strstr("1250_tex_3d_rgba16float_upload_and_trilinear_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA16Float;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint16_t buf[8*8*8*4];
        for (int z = 0; z < 8; ++z)
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    int o = ((z*8+y)*8+x)*4;
                    _Float16 r = (_Float16)((float)x / 7.0f), g = (_Float16)((float)y / 7.0f), b = (_Float16)((float)z / 7.0f), a = (_Float16)1.0f;
                    memcpy(&buf[o+0], &r, 2); memcpy(&buf[o+1], &g, 2); memcpy(&buf[o+2], &b, 2); memcpy(&buf[o+3], &a, 2);
                }
        [t replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:buf bytesPerRow:8*8 bytesPerImage:8*8*8];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W34("1250_tex_3d_rgba16float_upload_and_trilinear_sample", "fs_sample_3d_f16_w34", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1251: Unnormalized integer vertex formats (UShort4, Short4, UChar4, Char4) ----
    if (!w_filter || strstr("1251_vtx_format_ushort4_short4_uchar4_char4_unnormalized", w_filter)) {
        typedef struct { float x, y; uint16_t us[4]; int16_t ss[4]; uint8_t uc[4]; int8_t sc[4]; } VInt4;
        VInt4 vs[6] = {
            {-0.85f,-0.85f, {100,200,300,400}, {-400,-200,-300,100}, {20,40,60,80},   {-80,-40,20,-60}},
            { 0.85f,-0.85f, {900,100,200,300}, { 400,-100, 300,200}, {200,80,120,40}, { 60,-20,40, 80}},
            { 0.85f, 0.85f, {800,800,700,600}, { 300, 400, 450,300}, {220,240,180,90},{ 80, 70,50, 90}},
            {-0.85f,-0.85f, {100,200,300,400}, {-400,-200,-300,100}, {20,40,60,80},   {-80,-40,20,-60}},
            { 0.85f, 0.85f, {800,800,700,600}, { 300, 400, 450,300}, {220,240,180,90},{ 80, 70,50, 90}},
            {-0.85f, 0.85f, {200,900,500,100}, {-300, 350, 100,-50}, {50,230,100,200},{-50, 80,-30,70}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2;  vd.attributes[0].offset = offsetof(VInt4, x);  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUShort4; vd.attributes[1].offset = offsetof(VInt4, us); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatShort4;  vd.attributes[2].offset = offsetof(VInt4, ss); vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUChar4;  vd.attributes[3].offset = offsetof(VInt4, uc); vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatChar4;   vd.attributes[4].offset = offsetof(VInt4, sc); vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VInt4);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_int4_w34", @"fs_passthrough", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:vs length:sizeof(vs) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1251_vtx_format_ushort4_short4_uchar4_char4_unnormalized", rt, W, H);
    }

    // ---- 1252: Per-instance stepRate=2 across 4 instances ----
    if (!w_filter || strstr("1252_vtx_multi_buffer_interleaved_and_per_instance_step2", w_filter)) {
        float quad[6][2] = {{-1,-1},{1,-1},{1,1},{-1,-1},{1,1},{-1,1}};
        float icols[2][4] = {{0.9f, 0.25f, 0.2f, 1.0f}, {0.2f, 0.85f, 0.9f, 1.0f}};
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8;  vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 2;
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_step2_w34", @"fs_passthrough", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:quad length:sizeof(quad) atIndex:0];
        [enc setVertexBytes:icols length:sizeof(icols) atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1252_vtx_multi_buffer_interleaved_and_per_instance_step2", rt, W, H);
    }

    // ---- 1253: Indexed u16 with baseVertex=3 & baseInstance=2 ----
    if (!w_filter || strstr("1253_vtx_indexed_u16_base_vertex_and_base_instance", w_filter)) {
        float verts[7][2] = {
            {0,0},{0,0},{0,0}, // skipped by baseVertex=3
            {-0.8f,-0.8f},{0.8f,-0.8f},{0.8f,0.8f},{-0.8f,0.8f}
        };
        uint16_t idx[6] = {0,1,2, 0,2,3};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx   length:sizeof(idx)   options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_base_vtx_inst_w34", @"fs_passthrough", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
                       indexBuffer:ib indexBufferOffset:0 instanceCount:2 baseVertex:3 baseInstance:2];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1253_vtx_indexed_u16_base_vertex_and_base_instance", rt, W, H);
    }

    // ---- 1254: 4 clip_distance planes forming an inner box ----
    if (!w_filter || strstr("1254_vtx_4_clip_distances_box_clip", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_clip4_box_w34", @"fs_clip4_box_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.08,0.06,0.14,1)];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1254_vtx_4_clip_distances_box_clip", rt, W, H);
    }

    // ---- 1255: Single render pass with 4 sequential setScissorRect draws ----
    if (!w_filter || strstr("1255_rp_multi_scissor_sequential_draws", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLScissorRect sc[4] = {{4,4,24,24},{36,4,24,24},{4,36,24,24},{36,36,24,24}};
        float cols[4][4] = {{0.9f,0.2f,0.2f,1},{0.2f,0.9f,0.2f,1},{0.2f,0.3f,0.95f,1},{0.95f,0.85f,0.15f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        for (int i = 0; i < 4; ++i) {
            [enc setScissorRect:sc[i]];
            [enc setFragmentBytes:cols[i] length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1255_rp_multi_scissor_sequential_draws", rt, W, H);
    }

    // ---- 1256: Depth bias polygon offset on coplanar quads ----
    if (!w_filter || strstr("1256_rp_depth_bias_polygon_offset_coplanar", w_filter)) {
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
        float q0[6][4] = {{-0.8f,-0.8f,0.5f,1},{0.8f,-0.8f,0.5f,1},{0.8f,0.8f,0.5f,1},{-0.8f,-0.8f,0.5f,1},{0.8f,0.8f,0.5f,1},{-0.8f,0.8f,0.5f,1}};
        float q1[6][4] = {{-0.4f,-0.4f,0.5f,1},{0.4f,-0.4f,0.5f,1},{0.4f,0.4f,0.5f,1},{-0.4f,-0.4f,0.5f,1},{0.4f,0.4f,0.5f,1},{-0.4f,0.4f,0.5f,1}};
        float c0[4] = {0.85f,0.2f,0.2f,1}, c1[4] = {0.2f,0.9f,0.35f,1};
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBytes:q0 length:sizeof(q0) atIndex:0]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthBias:-4.0f slopeScale:-2.0f clamp:0.0f];
        [enc setVertexBytes:q1 length:sizeof(q1) atIndex:0]; [enc setFragmentBytes:c1 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1256_rp_depth_bias_polygon_offset_coplanar", rt, W, H);
    }

    // ---- 1257: Blend operations Min, Max, Subtract, ReverseSubtract ----
    if (!w_filter || strstr("1257_rp_blend_min_max_subtract_reverse_subtract", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLBlendOperation ops[4] = {MTLBlendOperationMin, MTLBlendOperationMax, MTLBlendOperationSubtract, MTLBlendOperationReverseSubtract};
        MTLScissorRect sc[4] = {{0,0,32,32},{32,0,32,32},{0,32,32,32},{32,32,32,32}};
        float srcCol[4] = {0.75f, 0.30f, 0.60f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.40, 0.70, 0.30, 1.0)];
        for (int i = 0; i < 4; ++i) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
            pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pd.colorAttachments[0].blendingEnabled = YES;
            pd.colorAttachments[0].rgbBlendOperation = ops[i];
            pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
            pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
            pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
            pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
            pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
            NSError *err = nil;
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            [enc setRenderPipelineState:pso];
            [enc setScissorRect:sc[i]];
            [enc setFragmentBytes:srcCol length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1257_rp_blend_min_max_subtract_reverse_subtract", rt, W, H);
    }

    // ---- 1258: Separate front vs back stencil ops ----
    if (!w_filter || strstr("1258_rp_separate_front_back_stencil_ops", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> st = make_tex2d(dev, MTLPixelFormatStencil8,   W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        // Pass 1: front-facing increments stencil (0->1), back-facing sets stencil to 2 (replace with ref=2)
        MTLDepthStencilDescriptor *dsd1 = [MTLDepthStencilDescriptor new];
        dsd1.frontFaceStencil = [MTLStencilDescriptor new];
        dsd1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsd1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
        dsd1.backFaceStencil = [MTLStencilDescriptor new];
        dsd1.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsd1.backFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:dsd1];

        // Pass 2: draw where stencil == 1 (green) and where stencil == 2 (blue)
        MTLDepthStencilDescriptor *dsd2 = [MTLDepthStencilDescriptor new];
        dsd2.frontFaceStencil = [MTLStencilDescriptor new];
        dsd2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dsd2.backFaceStencil = dsd2.frontFaceStencil;
        id<MTLDepthStencilState> dss2 = [dev newDepthStencilStateWithDescriptor:dsd2];

        // Left quad CCW (front when frontFacingWinding=CCW), Right quad CW (back)
        float qL[6][4] = {{-0.8f,-0.6f,0,1},{-0.1f,-0.6f,0,1},{-0.1f,0.6f,0,1},{-0.8f,-0.6f,0,1},{-0.1f,0.6f,0,1},{-0.8f,0.6f,0,1}};
        float qR[6][4] = {{ 0.1f,-0.6f,0,1},{ 0.8f, 0.6f,0,1},{ 0.8f,-0.6f,0,1},{ 0.1f,-0.6f,0,1},{ 0.1f,0.6f,0,1},{ 0.8f,0.6f,0,1}};
        float qF[6][4] = {{-1,-1,0,1},{1,-1,0,1},{1,1,0,1},{-1,-1,0,1},{1,1,0,1},{-1,1,0,1}};
        float c0[4]={0.2f,0.2f,0.2f,1}, cG[4]={0.15f,0.9f,0.25f,1}, cB[4]={0.2f,0.4f,0.95f,1};

        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setCullMode:MTLCullModeNone];
        [enc setDepthStencilState:dss1]; [enc setStencilReferenceValue:2];
        [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc setVertexBytes:qL length:sizeof(qL) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setVertexBytes:qR length:sizeof(qR) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthStencilState:dss2];
        [enc setStencilReferenceValue:1]; [enc setFragmentBytes:cG length:16 atIndex:0];
        [enc setVertexBytes:qF length:sizeof(qF) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setStencilReferenceValue:2]; [enc setFragmentBytes:cB length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1258_rp_separate_front_back_stencil_ops", rt, W, H);
    }

    // ---- 1259: Blit copyFromBuffer:toTexture: (3D) + copyFromTexture:toBuffer: ----
    if (!w_filter || strstr("1259_blit_copy_buffer_to_tex_3d_and_tex_to_buffer", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 4; td.height = 4; td.depth = 4; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:td];
        uint8_t srcData[16 + 4*4*4*4]; // 16-byte leading offset
        memset(srcData, 0xCC, 16);
        for (int z = 0; z < 4; ++z)
            for (int y = 0; y < 4; ++y)
                for (int x = 0; x < 4; ++x) {
                    int o = 16 + ((z*4+y)*4+x)*4;
                    srcData[o+0]=(uint8_t)(x*60+10); srcData[o+1]=(uint8_t)(y*60+20);
                    srcData[o+2]=(uint8_t)(z*60+30); srcData[o+3]=255;
                }
        id<MTLBuffer> srcBuf = [dev newBufferWithBytes:srcData length:sizeof(srcData) options:MTLResourceStorageModeShared];
        id<MTLBuffer> dstBuf = [dev newBufferWithLength:4*4*4*4 options:MTLResourceStorageModeShared];
        memset([dstBuf contents], 0, 4*4*4*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:srcBuf sourceOffset:16 sourceBytesPerRow:16 sourceBytesPerImage:64
                sourceSize:MTLSizeMake(4,4,4) toTexture:t3d destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl copyFromTexture:t3d sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,4,4)
                   toBuffer:dstBuf destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:64];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1259_blit_copy_buffer_to_tex_3d_and_tex_to_buffer", dstBuf, 64);
    }

    // ---- 1260: Compute atomic min/max/and/or/xor on device atomic_uint ----
    if (!w_filter || strstr("1260_comp_atomic_min_max_and_or_xor_uint", w_filter)) {
        uint32_t init[5] = {0xFFFFFFFFu, 0u, 0xFFFFFFFFu, 0u, 0u};
        id<MTLBuffer> buf = [dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w34(dev, lib, @"cs_atomic_bitwise_minmax_w34");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1260_comp_atomic_min_max_and_or_xor_uint", buf, 5);
    }

    // ---- 1261: Threadgroup atomic histogram (16 bins, 64 threads) ----
    if (!w_filter || strstr("1261_comp_tg_atomic_histogram_16_bins", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        memset([buf contents], 0, 16*4);
        id<MTLComputePipelineState> cpso = make_cpso_w34(dev, lib, @"cs_tg_atomic_hist_w34");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1261_comp_tg_atomic_histogram_16_bins", buf, 16);
    }

    // ---- 1262: simd_prefix_inclusive_sum & simd_prefix_exclusive_sum (4-thread TG) ----
    if (!w_filter || strstr("1262_comp_simd_prefix_inclusive_exclusive_sum", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:8*4 options:MTLResourceStorageModeShared];
        memset([buf contents], 0, 8*4);
        id<MTLComputePipelineState> cpso = make_cpso_w34(dev, lib, @"cs_simd_prefix_w34");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1262_comp_simd_prefix_inclusive_exclusive_sum", buf, 8);
    }

    // ---- 1263: Dynamic device pointer select struct load/store ----
    if (!w_filter || strstr("1263_comp_device_ptr_select_struct_load_store", w_filter)) {
        typedef struct { float x, y; uint32_t tag; int32_t delta; } Rec;
        Rec a[8], b[8];
        for (int i = 0; i < 8; ++i) {
            a[i] = (Rec){(float)i + 1.0f, (float)i * 2.0f, (uint32_t)(i * 17 + 3), i * 5 - 10};
            b[i] = (Rec){(float)i + 10.0f,(float)i * 3.0f, (uint32_t)(i * 23 + 9), i * 7 - 20};
        }
        id<MTLBuffer> ba = [dev newBufferWithBytes:a length:sizeof(a) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithBytes:b length:sizeof(b) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:8*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w34(dev, lib, @"cs_dev_ptr_select_struct_w34");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso];
        [ce setBuffer:ba offset:0 atIndex:0]; [ce setBuffer:bb offset:0 atIndex:1]; [ce setBuffer:bo offset:0 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t combined[16];
        memcpy(combined, [bo contents], 8*4);
        const Rec *ra = (const Rec *)[ba contents], *rb = (const Rec *)[bb contents];
        for (int i = 0; i < 4; ++i) { combined[8+i] = ra[2*i+1].tag; combined[12+i] = rb[2*i].tag; }
        dump_raw_u32_w34(dev, out_dir, "1263_comp_device_ptr_select_struct_load_store", combined, 16);
    }

    // ---- 1264: 2D non-uniform dispatchThreads(19, 13, 1) ----
    if (!w_filter || strstr("1264_comp_2d_nonuniform_dispatch_19x13", w_filter)) {
        id<MTLBuffer> bcnt = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bout = [dev newBufferWithLength:19*13*4 options:MTLResourceStorageModeShared];
        memset([bcnt contents], 0, 4); memset([bout contents], 0, 19*13*4);
        id<MTLComputePipelineState> cpso = make_cpso_w34(dev, lib, @"cs_nonuniform_2d_w34");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso];
        [ce setBuffer:bcnt offset:0 atIndex:0]; [ce setBuffer:bout offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(19,13,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[1 + 19*13];
        res[0] = *(const uint32_t *)[bcnt contents];
        memcpy(res + 1, [bout contents], 19*13*4);
        dump_raw_u32_w34(dev, out_dir, "1264_comp_2d_nonuniform_dispatch_19x13", res, 1 + 19*13);
    }

    // ---- 1265: Compute write texture2d_array & texture3d ----
    if (!w_filter || strstr("1265_comp_write_tex2d_array_and_tex3d", w_filter)) {
        MTLTextureDescriptor *td2 = [MTLTextureDescriptor new];
        td2.textureType = MTLTextureType2DArray; td2.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td2.width = 16; td2.height = 16; td2.depth = 1; td2.arrayLength = 3; td2.mipmapLevelCount = 1;
        td2.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        id<MTLTexture> t2da = [dev newTextureWithDescriptor:td2];

        MTLTextureDescriptor *td3 = [MTLTextureDescriptor new];
        td3.textureType = MTLTextureType3D; td3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td3.width = 16; td3.height = 16; td3.depth = 4; td3.mipmapLevelCount = 1;
        td3.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:td3];

        id<MTLComputePipelineState> cpso = make_cpso_w34(dev, lib, @"cs_write_t2da_t3d_w34");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso];
        [ce setTexture:t2da atIndex:0]; [ce setTexture:t3d atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(4,4,4) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W34("1265_comp_write_tex2d_array_and_tex3d", "fs_read_t2da_t3d_w34", {
            [_enc setFragmentTexture:t2da atIndex:0]; [_enc setFragmentTexture:t3d atIndex:1];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1266: Compute read_write texture2d<uint, access::read_write> in-place ----
    if (!w_filter || strstr("1266_comp_read_write_tex2d_r32uint_inplace", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatR32Uint, 32, 32, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        uint32_t init[32*32];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) init[y*32+x] = (uint32_t)(x * 3 + y * 5 + 1);
        [t replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:init bytesPerRow:32*4];
        id<MTLComputePipelineState> cpso = make_cpso_w34(dev, lib, @"cs_rw_tex2d_r32u_w34");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setTexture:t atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W34("1266_comp_read_write_tex2d_r32uint_inplace", "fs_read_rw_r32u_w34", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1267: Compute indirect dispatch generated by previous kernel ----
    if (!w_filter || strstr("1267_comp_indirect_dispatch_from_prev_kernel", w_filter)) {
        id<MTLBuffer> ind = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> out = [dev newBufferWithLength:48*4 options:MTLResourceStorageModeShared];
        memset([ind contents], 0, 16); memset([out contents], 0, 48*4);
        id<MTLComputePipelineState> p0 = make_cpso_w34(dev, lib, @"cs_gen_indirect_w34");
        id<MTLComputePipelineState> p1 = make_cpso_w34(dev, lib, @"cs_consume_indirect_w34");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e0 = [cb computeCommandEncoder];
        [e0 setComputePipelineState:p0]; [e0 setBuffer:ind offset:0 atIndex:0];
        [e0 dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [e0 endEncoding];
        id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
        [e1 setComputePipelineState:p1]; [e1 setBuffer:out offset:0 atIndex:0];
        [e1 dispatchThreadgroupsWithIndirectBuffer:ind indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(4,2,1)];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1267_comp_indirect_dispatch_from_prev_kernel", out, 48);
    }

    // ---- 1268: E2E Deferred G-Buffer MRT (albedo + normal + depth) + lighting ----
    if (!w_filter || strstr("1268_e2e_deferred_gbuffer_mrt_plus_lighting", w_filter)) {
        id<MTLTexture> gAlb = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,  W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> gNrm = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> gDep = make_tex2d(dev, MTLPixelFormatDepth32Float,W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_gbuffer_pass_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = gAlb; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[1].texture = gNrm; rp.colorAttachments[1].loadAction = MTLLoadActionClear; rp.colorAttachments[1].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = gDep; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W34("1268_e2e_deferred_gbuffer_mrt_plus_lighting", "fs_deferred_light_w34", {
            [_enc setFragmentTexture:gAlb atIndex:0];
            [_enc setFragmentTexture:gNrm atIndex:1];
            [_enc setFragmentTexture:gDep atIndex:2];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

#undef RUN_FSQ_W34
}
