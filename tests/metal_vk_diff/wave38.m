// Wave 38 (1389..1428): 40 differential tests (1,440 total)

static id<MTLComputePipelineState> make_cpso_w38(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}
static void dump_raw_u32_w38(id<MTLDevice> dev, const char *out_dir, const char *name, const uint32_t *data, uint32_t count) {
    id<MTLBuffer> tmp = [dev newBufferWithBytes:data length:count * 4u options:MTLResourceStorageModeShared];
    dump_buf_u32(out_dir, name, tmp, count);
}

static void run_wave38_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W38(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1389..1395: Narrow bitwise, vec concat, invtrig/pi, half4 round, geom, scalar minmax, local arrays ----
    RUN_FSQ_W38("1389_frag_int_vec_bitwise_not_and_or_xor_narrow", "fs_narrow_bitwise_w38", {});
    RUN_FSQ_W38("1390_frag_vector_shuffle_and_concat_constructors", "fs_vec_concat_shuf_w38", {});
    RUN_FSQ_W38("1391_frag_acos_asin_atan_sinpi_cospi_tanpi", "fs_invtrig_pi_w38", {});
    RUN_FSQ_W38("1392_frag_floor_ceil_trunc_fract_sign_abs_half4", "fs_half4_round_w38", {});
    RUN_FSQ_W38("1393_frag_distance_reflect_refract_faceforward_cross", "fs_geom_f3_w38", {});
    RUN_FSQ_W38("1394_frag_clamp_min_max_mix_int_uint_scalars", "fs_scalar_minmax_all_w38", {});
    RUN_FSQ_W38("1395_frag_local_array_of_int4_and_half4_dyn_rw", "fs_local_i4_h4_arr_w38", {});

    // ---- 1396: 3-level nested cbuf struct ----
    if (!w_filter || strstr("1396_frag_cbuf_nested_struct_of_structs_and_arrays", w_filter)) {
        typedef struct __attribute__((aligned(8))) { float xy[2]; uint16_t tint[4]; } LeafH;
        typedef struct __attribute__((aligned(8))) { LeafH leaves[2]; int32_t flag; int32_t pad; } MidH;
        typedef struct __attribute__((aligned(8))) { MidH mids[2]; float gain; float pad[3]; } RootH;
        RootH r = {
            .mids = {
                { .leaves = { {{0.8f,0.2f}, {0x3A66,0x3266,0x3800,0x3C00}}, {{0.2f,0.8f}, {0x3266,0x3A66,0x3800,0x3C00}} }, .flag = 1, .pad = 0 },
                { .leaves = { {{0.3f,0.7f}, {0x3800,0x3266,0x3A66,0x3C00}}, {{0.9f,0.6f}, {0x3A66,0x3A66,0x3266,0x3C00}} }, .flag = 0, .pad = 0 },
            },
            .gain = 0.85f, .pad = {0,0,0}
        };
        RUN_FSQ_W38("1396_frag_cbuf_nested_struct_of_structs_and_arrays", "fs_nested_cbuf_w38", {
            [_enc setFragmentBytes:&r length:sizeof(r) atIndex:0];
        });
    }

    // ---- 1397: Fragment atomic_fetch_add + SSBO store ----
    if (!w_filter || strstr("1397_frag_ssbo_write_from_fragment_atomic_and_store", w_filter)) {
        id<MTLBuffer> bcnt = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bout = [dev newBufferWithLength:256*4 options:MTLResourceStorageModeShared];
        memset([bcnt contents], 0, 4); memset([bout contents], 0, 256*4);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_frag_atomic_ssbo_w38", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setFragmentBuffer:bcnt offset:0 atIndex:0]; [enc setFragmentBuffer:bout offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[257]; res[0] = *(const uint32_t *)[bcnt contents];
        memcpy(res + 1, [bout contents], 256*4);
        dump_raw_u32_w38(dev, out_dir, "1397_frag_ssbo_write_from_fragment_atomic_and_store", res, 257);
    }

    // ---- 1398: while loop with break + checkerboard discard ----
    RUN_FSQ_W38("1398_frag_while_loop_with_break_and_early_discard", "fs_while_discard_w38", {});

    // ---- 1399: 6 varyings mixed float & flat int/uint ----
    if (!w_filter || strstr("1399_frag_stage_in_6_varyings_mixed_types", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_6varyings_w38", @"fs_6varyings_w38", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1399_frag_stage_in_6_varyings_mixed_types", rt, W, H);
    }

    // ---- 1400: 4-attachment MRT scrambled order (sint, f16, uint, unorm8) ----
    if (!w_filter || strstr("1400_frag_mrt_4_mixed_sint_float_uint_unorm_order", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA16Sint,  W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA16Uint,  W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t3 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,  W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_scrambled_w38"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Sint;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA16Uint;
        pd.colorAttachments[3].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        id<MTLTexture> ts[4] = {t0, t1, t2, t3};
        for (int i=0;i<4;++i) { rp.colorAttachments[i].texture = ts[i]; rp.colorAttachments[i].loadAction = MTLLoadActionClear; rp.colorAttachments[i].storeAction = MTLStoreActionStore; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W38("1400_frag_mrt_4_mixed_sint_float_uint_unorm_order", "fs_mrt4_scrambled_comp_w38", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
            [_enc setFragmentTexture:t2 atIndex:2]; [_enc setFragmentTexture:t3 atIndex:3];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1401: Diagonal gradient2d across 4 mips ----
    if (!w_filter || strstr("1401_tex_2d_sample_grad_aniso_diagonal", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 4, 1);
        uint8_t cols[4][4] = {{230,40,40,255},{40,220,50,255},{50,70,235,255},{235,220,40,255}};
        for (NSUInteger m=0; m<4; ++m) {
            NSUInteger sz = 32 >> m; uint8_t b[32*32*4];
            for (NSUInteger i=0;i<sz*sz;++i) memcpy(b+i*4, cols[m], 4);
            [t replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m withBytes:b bytesPerRow:sz*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W38("1401_tex_2d_sample_grad_aniso_diagonal", "fs_diag_grad_w38", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1402: texture2d_array read across 3 slices x 3 mips ----
    if (!w_filter || strstr("1402_tex_2d_array_read_multiple_mips_and_slices", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 3; td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl=0; sl<3; ++sl) for (NSUInteger m=0; m<3; ++m) {
            NSUInteger sz = 16 >> m; uint8_t b[16*16*4];
            for (NSUInteger y=0;y<sz;++y) for (NSUInteger x=0;x<sz;++x) {
                NSUInteger o=(y*sz+x)*4; b[o]=(uint8_t)(sl*80+35); b[o+1]=(uint8_t)(m*80+35); b[o+2]=(uint8_t)((x*220)/sz+20); b[o+3]=255;
            }
            [t replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m slice:sl withBytes:b bytesPerRow:sz*4 bytesPerImage:0];
        }
        RUN_FSQ_W38("1402_tex_2d_array_read_multiple_mips_and_slices", "fs_t2da_read_mips_w38", { [_enc setFragmentTexture:t atIndex:0]; });
    }

    // ---- 1403: texturecube sample with bias & gradientcube ----
    if (!w_filter || strstr("1403_tex_cube_sample_bias_and_grad", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:32 mipmapped:YES];
        td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:td];
        uint8_t mcols[4][4] = {{230,40,40,255},{40,220,50,255},{50,70,235,255},{235,220,40,255}};
        for (NSUInteger m=0; m<4; ++m) {
            NSUInteger sz = 32 >> m; uint8_t b[32*32*4];
            for (NSUInteger i=0;i<sz*sz;++i) memcpy(b+i*4, mcols[m], 4);
            for (NSUInteger f=0; f<6; ++f) [cube replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m slice:f withBytes:b bytesPerRow:sz*4 bytesPerImage:0];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W38("1403_tex_cube_sample_bias_and_grad", "fs_cube_bias_grad_w38", {
            [_enc setFragmentTexture:cube atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1404: texturecube_array sample 2 cubes (12 slices) ----
    if (!w_filter || strstr("1404_tex_cube_array_sample_2_cubes", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureTypeCubeArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 1; td.arrayLength = 2; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ca = [dev newTextureWithDescriptor:td];
        uint8_t cols[12][4] = {
            {230,40,40,255},{40,220,40,255},{40,60,230,255},{220,220,40,255},{220,40,220,255},{40,220,220,255},
            {240,140,40,255},{140,240,120,255},{120,140,240,255},{240,200,150,255},{200,120,240,255},{120,240,200,255},
        };
        for (NSUInteger sl=0; sl<12; ++sl) {
            uint8_t b[8*8*4]; for (int i=0;i<64;++i) memcpy(b+i*4, cols[sl], 4);
            [ca replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:sl withBytes:b bytesPerRow:32 bytesPerImage:0];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W38("1404_tex_cube_array_sample_2_cubes", "fs_cube_arr_w38", {
            [_enc setFragmentTexture:ca atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1405: RGBA8Snorm upload & linear sample ----
    if (!w_filter || strstr("1405_tex_2d_rgba8snorm_upload_and_linear_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Snorm, 32, 32, MTLTextureUsageShaderRead, 1, 1);
        int8_t b[32*32*4];
        for (int y=0;y<32;++y) for (int x=0;x<32;++x) {
            int o=(y*32+x)*4; b[o]=(int8_t)(x*8-124); b[o+1]=(int8_t)(y*8-124); b[o+2]=(int8_t)((x-y)*4); b[o+3]=127;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:b bytesPerRow:32*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W38("1405_tex_2d_rgba8snorm_upload_and_linear_sample", "fs_sample_snorm16_w34", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1406: R16Snorm & RG16Snorm upload & linear sample ----
    if (!w_filter || strstr("1406_tex_2d_r16snorm_rg16snorm_upload_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Snorm,  32, 32, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Snorm, 32, 32, MTLTextureUsageShaderRead, 1, 1);
        int16_t b0[32*32], b1[32*32*2];
        for (int y=0;y<32;++y) for (int x=0;x<32;++x) {
            b0[y*32+x] = (int16_t)((x*2-31)*1000);
            b1[(y*32+x)*2+0] = (int16_t)((y*2-31)*1000);
            b1[(y*32+x)*2+1] = (int16_t)((x-y)*900);
        }
        [t0 replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:b0 bytesPerRow:32*2];
        [t1 replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:b1 bytesPerRow:32*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W38("1406_tex_2d_r16snorm_rg16snorm_upload_and_sample", "fs_sample_snorm_pair_w38", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1407: R8Snorm & RG8Snorm upload & linear sample ----
    if (!w_filter || strstr("1407_tex_2d_r8snorm_rg8snorm_upload_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Snorm,  32, 32, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Snorm, 32, 32, MTLTextureUsageShaderRead, 1, 1);
        int8_t b0[32*32], b1[32*32*2];
        for (int y=0;y<32;++y) for (int x=0;x<32;++x) {
            b0[y*32+x] = (int8_t)(x*8-124);
            b1[(y*32+x)*2+0] = (int8_t)(y*8-124);
            b1[(y*32+x)*2+1] = (int8_t)((x-y)*4);
        }
        [t0 replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:b0 bytesPerRow:32];
        [t1 replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:b1 bytesPerRow:32*2];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W38("1407_tex_2d_r8snorm_rg8snorm_upload_and_sample", "fs_sample_snorm_pair_w38", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1408 & 1409: BGR10A2Unorm & RGB10A2Unorm RT & sample ----
    if (!w_filter || strstr("1408_tex_2d_bgr10a2unorm_rt_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatBGR10A2Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p = make_pso(dev, lib, @"vs_fullscreen", @"fs_passthrough", MTLPixelFormatBGR10A2Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [e setRenderPipelineState:p]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W38("1408_tex_2d_bgr10a2unorm_rt_and_sample", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }
    if (!w_filter || strstr("1409_tex_2d_rgb10a2unorm_rt_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGB10A2Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p = make_pso(dev, lib, @"vs_fullscreen", @"fs_passthrough", MTLPixelFormatRGB10A2Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [e setRenderPipelineState:p]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W38("1409_tex_2d_rgb10a2unorm_rt_and_sample", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1410: depth2d_array.read(uint2, slice) ----
    if (!w_filter || strstr("1410_tex_depth2d_array_read_3_slices", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatDepth32Float;
        td.width = 32; td.height = 32; td.depth = 1; td.arrayLength = 3; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        double dvals[3] = {0.2, 0.55, 0.85};
        for (NSUInteger sl=0; sl<3; ++sl) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.depthAttachment.texture = dt; rp.depthAttachment.slice = sl;
            rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = dvals[sl];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp]; [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W38("1410_tex_depth2d_array_read_3_slices", "fs_depth_arr_read_w38", { [_enc setFragmentTexture:dt atIndex:0]; });
    }

    // ---- 1411: Char4Normalized & Short4Normalized signed vertex formats ----
    if (!w_filter || strstr("1411_vtx_format_char4norm_short4norm_signed", w_filter)) {
        typedef struct { float x, y; int8_t c4[4]; int16_t s4[4]; } VSnorm4;
        VSnorm4 vs[6] = {
            {-0.85f,-0.85f, {-100, 60,-40,127}, {-25000, 15000,-10000,32767}},
            { 0.85f,-0.85f, { 100,-60, 80,127}, { 25000,-15000, 20000,32767}},
            { 0.85f, 0.85f, {  60,100,110,127}, { 18000, 28000, 25000,32767}},
            {-0.85f,-0.85f, {-100, 60,-40,127}, {-25000, 15000,-10000,32767}},
            { 0.85f, 0.85f, {  60,100,110,127}, { 18000, 28000, 25000,32767}},
            {-0.85f, 0.85f, { -60, 90, 50,127}, {-18000, 24000, 12000,32767}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2;           vd.attributes[0].offset = offsetof(VSnorm4, x);  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatChar4Normalized;  vd.attributes[1].offset = offsetof(VSnorm4, c4); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatShort4Normalized; vd.attributes[2].offset = offsetof(VSnorm4, s4); vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VSnorm4);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_snorm4_w38", @"fs_passthrough", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:vs length:sizeof(vs) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1411_vtx_format_char4norm_short4norm_signed", rt, W, H);
    }

    // ---- 1412: 2 vertex buffers (per-vertex + per-instance stepRate=1) ----
    if (!w_filter || strstr("1412_vtx_2_vertex_buffers_step_vertex_and_instance_rate1", w_filter)) {
        float quad[6][2] = {{-1,-1},{1,-1},{1,1},{-1,-1},{1,1},{-1,1}};
        typedef struct { float ox, oy; float r, g, b, a; } Inst1;
        Inst1 insts[4] = {{-0.5f,-0.5f, 0.9f,0.2f,0.2f,1},{0.5f,-0.5f, 0.2f,0.9f,0.2f,1},{-0.5f,0.5f, 0.2f,0.3f,0.95f,1},{0.5f,0.5f, 0.95f,0.85f,0.15f,1}};
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 8; vd.attributes[2].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = sizeof(Inst1); vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate1_w38", @"fs_passthrough", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:quad length:sizeof(quad) atIndex:0]; [enc setVertexBytes:insts length:sizeof(insts) atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1412_vtx_2_vertex_buffers_step_vertex_and_instance_rate1", rt, W, H);
    }

    // ---- 1413: Single render pass mixing UInt16 & UInt32 indexed draws ----
    if (!w_filter || strstr("1413_vtx_multi_draw_indexed_different_index_types_u16_u32", w_filter)) {
        float vL[4][4] = {{-0.85f,-0.6f,0,1},{-0.1f,-0.6f,0,1},{-0.1f,0.6f,0,1},{-0.85f,0.6f,0,1}};
        float vR[4][4] = {{ 0.1f,-0.6f,0,1},{ 0.85f,-0.6f,0,1},{ 0.85f,0.6f,0,1},{ 0.1f,0.6f,0,1}};
        uint16_t i16[6] = {0,1,2, 0,2,3};
        uint32_t i32[6] = {0,1,2, 0,2,3};
        float c0[4] = {0.9f,0.3f,0.2f,1}, c1[4] = {0.2f,0.85f,0.9f,1};
        id<MTLBuffer> b16 = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b32 = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:vL length:sizeof(vL) atIndex:0]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:b16 indexBufferOffset:0];
        [enc setVertexBytes:vR length:sizeof(vR) atIndex:0]; [enc setFragmentBytes:c1 length:16 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32 indexBuffer:b32 indexBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1413_vtx_multi_draw_indexed_different_index_types_u16_u32", rt, W, H);
    }

    // ---- 1414: Depth compare Never, LessEqual, NotEqual, Always ----
    if (!w_filter || strstr("1414_rp_depth_compare_never_less_equal_not_equal_always", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float,W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLCompareFunction funcs[4] = {MTLCompareFunctionNever, MTLCompareFunctionLessEqual, MTLCompareFunctionNotEqual, MTLCompareFunctionAlways};
        MTLScissorRect sc[4] = {{0,0,32,32},{32,0,32,32},{0,32,32,32},{32,32,32,32}};
        float cols[4][4] = {{0.9f,0.2f,0.2f,1},{0.2f,0.9f,0.2f,1},{0.2f,0.4f,0.95f,1},{0.95f,0.85f,0.2f,1}};
        float q[6][4] = {{-1,-1,0.5f,1},{1,-1,0.5f,1},{1,1,0.5f,1},{-1,-1,0.5f,1},{1,1,0.5f,1},{-1,1,0.5f,1}};
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 0.5;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:q length:sizeof(q) atIndex:0];
        for (int i=0;i<4;++i) {
            MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new]; d.depthCompareFunction = funcs[i]; d.depthWriteEnabled = NO;
            [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:d]];
            [enc setScissorRect:sc[i]]; [enc setFragmentBytes:cols[i] length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1414_rp_depth_compare_never_less_equal_not_equal_always", rt, W, H);
    }

    // ---- 1415: Separate front/back stencil reference values ----
    if (!w_filter || strstr("1415_rp_stencil_ref_front_back_separate", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> st = make_tex2d(dev, MTLPixelFormatStencil8,   W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil = [MTLStencilDescriptor new]; d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways; d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil = d1.frontFaceStencil;
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil = [MTLStencilDescriptor new]; d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:d1], dss2 = [dev newDepthStencilStateWithDescriptor:d2];
        float qL[6][4] = {{-0.8f,-0.6f,0,1},{-0.1f,-0.6f,0,1},{-0.1f,0.6f,0,1},{-0.8f,-0.6f,0,1},{-0.1f,0.6f,0,1},{-0.8f,0.6f,0,1}};
        float qR[6][4] = {{ 0.1f,-0.6f,0,1},{ 0.8f, 0.6f,0,1},{ 0.8f,-0.6f,0,1},{ 0.1f,-0.6f,0,1},{ 0.1f,0.6f,0,1},{ 0.8f,0.6f,0,1}};
        float qF[6][4] = {{-1,-1,0,1},{1,-1,0,1},{1,1,0,1},{-1,-1,0,1},{1,1,0,1},{-1,1,0,1}};
        float c0[4]={0.2f,0.2f,0.2f,1}, c3[4]={0.2f,0.9f,0.3f,1}, c7[4]={0.9f,0.3f,0.85f,1};
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setFrontFacingWinding:MTLWindingCounterClockwise]; [enc setCullMode:MTLCullModeNone];
        [enc setDepthStencilState:dss1]; [enc setStencilFrontReferenceValue:3 backReferenceValue:7];
        [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc setVertexBytes:qL length:sizeof(qL) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setVertexBytes:qR length:sizeof(qR) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthStencilState:dss2]; [enc setVertexBytes:qF length:sizeof(qF) atIndex:0];
        [enc setStencilReferenceValue:3]; [enc setFragmentBytes:c3 length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setStencilReferenceValue:7]; [enc setFragmentBytes:c7 length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1415_rp_stencil_ref_front_back_separate", rt, W, H);
    }

    // ---- 1416: Blend factors SourceColor / OneMinusSourceColor / DestinationColor / OneMinusDestinationColor ----
    if (!w_filter || strstr("1416_rp_blend_zero_one_src_color_one_minus_src_color", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLBlendFactor sf[4] = {MTLBlendFactorSourceColor, MTLBlendFactorOneMinusSourceColor, MTLBlendFactorDestinationColor, MTLBlendFactorOneMinusDestinationColor};
        MTLBlendFactor df[4] = {MTLBlendFactorOneMinusDestinationColor, MTLBlendFactorDestinationColor, MTLBlendFactorOneMinusSourceColor, MTLBlendFactorSourceColor};
        MTLScissorRect sc[4] = {{0,0,32,32},{32,0,32,32},{0,32,32,32},{32,32,32,32}};
        float src[4] = {0.8f, 0.35f, 0.6f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.3, 0.7, 0.4, 1.0)];
        for (int i=0;i<4;++i) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.colorAttachments[0].blendingEnabled = YES;
            pd.colorAttachments[0].sourceRGBBlendFactor = sf[i]; pd.colorAttachments[0].destinationRGBBlendFactor = df[i];
            pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
            NSError *err = nil; [enc setRenderPipelineState:[dev newRenderPipelineStateWithDescriptor:pd error:&err]];
            [enc setScissorRect:sc[i]]; [enc setFragmentBytes:src length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1416_rp_blend_zero_one_src_color_one_minus_src_color", rt, W, H);
    }

    // ---- 1417: Blit copyFromTexture:toBuffer: with offset & row padding ----
    if (!w_filter || strstr("1417_blit_copy_tex_2d_to_buffer_and_verify_u32", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[8*8*4];
        for (int y=0;y<8;++y) for (int x=0;x<8;++x) { int o=(y*8+x)*4; px[o]=x*30+5; px[o+1]=y*30+10; px[o+2]=(x^y)*20+15; px[o+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];
        // destinationOffset=16, destinationBytesPerRow=64 (32B data + 32B padding per row)
        id<MTLBuffer> dst = [dev newBufferWithLength:16 + 8*64 options:MTLResourceStorageModeShared];
        memset([dst contents], 0x55, 16 + 8*64);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:dst destinationOffset:16 destinationBytesPerRow:64 destinationBytesPerImage:0];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1417_blit_copy_tex_2d_to_buffer_and_verify_u32", dst, (16 + 8*64) / 4);
    }

    // ---- 1418: Blit copyFromTexture cubemap face 3 -> 2D texture ----
    if (!w_filter || strstr("1418_blit_copy_tex_cube_face_to_2d_tex", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:td];
        for (NSUInteger f=0; f<6; ++f) {
            uint8_t b[16*16*4];
            for (int y=0;y<16;++y) for (int x=0;x<16;++x) { int o=(y*16+x)*4; b[o]=(uint8_t)(f*40+20); b[o+1]=(uint8_t)(x*15+10); b[o+2]=(uint8_t)(y*15+10); b[o+3]=255; }
            [cube replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:b bytesPerRow:64 bytesPerImage:0];
        }
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:cube sourceSlice:3 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1)
                  toTexture:dst  destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W38("1418_blit_copy_tex_cube_face_to_2d_tex", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:dst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1419..1423: Compute CAS float add, 8x8 matmul, simd sint, simd fprefix, ptr pingpong ----
    if (!w_filter || strstr("1419_comp_atomic_cas_loop_float_add_emulation", w_filter)) {
        uint32_t zero = 0u;
        id<MTLBuffer> buf = [dev newBufferWithBytes:&zero length:4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w38(dev, lib, @"cs_cas_float_add_w38");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        float f = *(const float *)[buf contents]; uint32_t outv = (uint32_t)(f * 100.0f + 0.5f);
        dump_raw_u32_w38(dev, out_dir, "1419_comp_atomic_cas_loop_float_add_emulation", &outv, 1);
    }
    if (!w_filter || strstr("1420_comp_tg_2d_matmul_8x8_float", w_filter)) {
        float A[64], B[64];
        for (int i=0;i<64;++i) { A[i] = (float)((i % 7) + 1); B[i] = (float)(((i * 3) % 5) + 1); }
        id<MTLBuffer> ba = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bc = [dev newBufferWithLength:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w38(dev, lib, @"cs_tg_matmul_8x8_w38");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:ba offset:0 atIndex:0]; [ce setBuffer:bb offset:0 atIndex:1]; [ce setBuffer:bc offset:0 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t out[64]; const float *fc = (const float *)[bc contents];
        for (int i=0;i<64;++i) out[i] = (uint32_t)(fc[i] + 0.5f);
        dump_raw_u32_w38(dev, out_dir, "1420_comp_tg_2d_matmul_8x8_float", out, 64);
    }
    if (!w_filter || strstr("1421_comp_simd_min_max_signed_int_4lane", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:12 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w38(dev, lib, @"cs_simd_sint_w38");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1421_comp_simd_min_max_signed_int_4lane", buf, 3);
    }
    if (!w_filter || strstr("1422_comp_simd_prefix_sum_float_4lane", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:8*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w38(dev, lib, @"cs_simd_fprefix_w38");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1422_comp_simd_prefix_sum_float_4lane", buf, 8);
    }
    if (!w_filter || strstr("1423_comp_device_ptr_select_in_loop_pingpong", w_filter)) {
        uint32_t a[8], b[8]; for (int i=0;i<8;++i) { a[i]=i*10+1; b[i]=i*20+5; }
        id<MTLBuffer> ba = [dev newBufferWithBytes:a length:32 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithBytes:b length:32 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w38(dev, lib, @"cs_ptr_pingpong_w38");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:ba offset:0 atIndex:0]; [ce setBuffer:bb offset:0 atIndex:1]; [ce setBuffer:bo offset:0 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1423_comp_device_ptr_select_in_loop_pingpong", bo, 8);
    }

    // ---- 1424: Compute write R16Unorm & RG16Unorm ----
    if (!w_filter || strstr("1424_comp_write_tex2d_r16unorm_and_rg16unorm", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Unorm,  32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Unorm, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLComputePipelineState> cpso = make_cpso_w38(dev, lib, @"cs_write_unorm16_w38");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W38("1424_comp_write_tex2d_r16unorm_and_rg16unorm", "fs_sample_r8_rg8_w36", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1425: Compute read_write R32Sint in-place ----
    if (!w_filter || strstr("1425_comp_read_write_tex2d_r32sint_inplace", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatR32Sint, 32, 32, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        int32_t init[32*32]; for (int y=0;y<32;++y) for (int x=0;x<32;++x) init[y*32+x] = (x - 16) * 80 + (y - 16) * 40;
        [t replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:init bytesPerRow:32*4];
        id<MTLComputePipelineState> cpso = make_cpso_w38(dev, lib, @"cs_rw_r32s_w38");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setTexture:t atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W38("1425_comp_read_write_tex2d_r32sint_inplace", "fs_read_r32s_single_w38", { [_enc setFragmentTexture:t atIndex:0]; });
    }

    // ---- 1426: Two dynamic threadgroup memory arguments (index 0 & 1) ----
    if (!w_filter || strstr("1426_comp_multiple_tg_mem_slots_index_0_and_1", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w38(dev, lib, @"cs_two_dyn_tg_w38");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce setThreadgroupMemoryLength:64 atIndex:0]; [ce setThreadgroupMemoryLength:64 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1426_comp_multiple_tg_mem_slots_index_0_and_1", buf, 16);
    }

    // ---- 1427: threads_per_grid & threads_per_threadgroup builtins ----
    if (!w_filter || strstr("1427_comp_dispatch_threads_1d_and_2d_threads_per_grid_builtin", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:28*4 options:MTLResourceStorageModeShared];
        memset([buf contents], 0, 28*4);
        id<MTLComputePipelineState> cpso = make_cpso_w38(dev, lib, @"cs_tpg_tptg_w38");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(3,2,1) threadsPerThreadgroup:MTLSizeMake(2,2,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1427_comp_dispatch_threads_1d_and_2d_threads_per_grid_builtin", buf, 28);
    }

    // ---- 1428: E2E Compute 2D-rotated skinned quads -> depth + shaded render ----
    if (!w_filter || strstr("1428_e2e_compute_skinned_mesh_to_depth_and_shaded_render", w_filter)) {
        id<MTLBuffer> vb = [dev newBufferWithLength:18*32 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w38(dev, lib, @"cs_skin_quads_w38");
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float,W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_skin_w38"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_skin_w38"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil; id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:vb offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)]; [ce endEncoding];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.06,0.06,0.12,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:rpso]; [re setDepthStencilState:dss]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:18]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1428_e2e_compute_skinned_mesh_to_depth_and_shaded_render", rt, W, H);
    }

#undef RUN_FSQ_W38
}
