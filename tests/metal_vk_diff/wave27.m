// ============================================================================
// Wave 27 (949..988 -> 1,000 TOTAL!): 40 Metal->Vulkan differential tests
// ============================================================================

static id<MTLComputePipelineState> make_cpso_w27(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}

static void run_wave27_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir,
                             const char *w_filter) {
#define RUN_FSQ_W27(NAME, FNAME, BIND_BLOCK) do { \
    if (!w_filter || strstr(NAME, w_filter)) { \
        id<MTLTexture> _rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1); \
        id<MTLRenderPipelineState> _pso = make_pso(dev, lib, @"vs_fullscreen", @FNAME, MTLPixelFormatRGBA8Unorm, nil, nil); \
        id<MTLCommandBuffer> _cb = [queue commandBuffer]; \
        id<MTLRenderCommandEncoder> _enc = [_cb renderCommandEncoderWithDescriptor:make_rpd_clear(_rt, 0.05,0.05,0.1,1)]; \
        [_enc setRenderPipelineState:_pso]; \
        BIND_BLOCK; \
        [_enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; \
        [_enc endEncoding]; [_cb commit]; [_cb waitUntilCompleted]; \
        dump_tex2d_rgba8(out_dir, NAME, _rt, (uint32_t)W, (uint32_t)H); \
    } \
} while (0)

    // ---- 949..955: bitcasts, pack/unpack, rounding/fmod, exp/log/powr, sincos/fast, int vecs, narrow div/rem ----
    RUN_FSQ_W27("949_frag_as_type_bitcasts", "fs_as_type_bitcasts_w27", {});
    RUN_FSQ_W27("950_frag_pack_unpack_unorm_snorm", "fs_pack_unpack_norm_w27", {});
    RUN_FSQ_W27("951_frag_fmod_trunc_rint_round_ceil", "fs_float_rounding_fmod_w27", {});
    RUN_FSQ_W27("952_frag_exp10_log10_powr_vecs", "fs_exp_log_pow_vecs_w27", {});
    RUN_FSQ_W27("953_frag_sincos_precise_fma_fast_math", "fs_sincos_fast_math_w27", {});
    RUN_FSQ_W27("954_frag_int_uint_vec_minmax_clamp_abs", "fs_int_vec_minmax_abs_w27", {});
    RUN_FSQ_W27("955_frag_narrow_short_char_mul_div_rem", "fs_narrow_mul_div_rem_w27", {});

    // ---- 956: Nested struct-in-struct with array inside constant buffer ----
    if (!w_filter || strstr("956_frag_nested_struct_array_cbuf", w_filter)) {
        typedef struct { float a[2]; int32_t b; float c; } InnerHostW27;
        typedef struct { InnerHostW27 items[4]; float scale[4]; } OuterHostW27;
        OuterHostW27 o = {
            { {{0.9f, 0.2f}, 4, 0.3f}, {{0.3f, 0.8f}, 8, 0.5f},
              {{0.6f, 0.5f}, 12, 0.2f}, {{0.8f, 0.9f}, 6, 0.7f} },
            {0.9f, 0.85f, 0.7f, 1.0f}
        };
        id<MTLBuffer> buf = [dev newBufferWithBytes:&o length:sizeof(o) options:MTLResourceStorageModeShared];
        RUN_FSQ_W27("956_frag_nested_struct_array_cbuf", "fs_nested_struct_cbuf_w27", {
            [_enc setFragmentBuffer:buf offset:0 atIndex:0];
        });
    }

    // ---- 957..959: 2D constant table, do-while/while, local struct array ----
    RUN_FSQ_W27("957_frag_const_2d_table_lookup", "fs_const_2d_table_w27", {});
    RUN_FSQ_W27("958_frag_dowhile_and_while_break_cont", "fs_dowhile_while_w27", {});
    RUN_FSQ_W27("959_frag_local_mutable_struct_array", "fs_local_struct_arr_w27", {});

    // ---- 960: Point sprites with [[point_size]] & [[point_coord]] ----
    if (!w_filter || strstr("960_frag_point_sprites_point_coord", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_point_sprite_w27", @"fs_point_sprite_w27", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "960_frag_point_sprites_point_coord", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 961: texture2d_ms<float> read(coord, sample) + get_num_samples() ----
    if (!w_filter || strstr("961_tex_2d_ms_read_and_num_samples", w_filter)) {
        id<MTLTexture> ms = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 4);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_write_rg32f_w25"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.rasterSampleCount = 4;
        NSError *err = nil;
        id<MTLRenderPipelineState> pms = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ms, 0,0,0,1)];
        [e1 setRenderPipelineState:pms]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W27("961_tex_2d_ms_read_and_num_samples", "fs_tex2d_ms_read_w27", {
            [_enc setFragmentTexture:ms atIndex:0];
        });
    }

    // ---- 962: depth2d<float> read + sample + sample_compare ----
    if (!w_filter || strstr("962_tex_depth2d_read_sample_compare", w_filter)) {
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_depth_out_gt_w24"];
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pdp = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 0.8;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp];
        [e1 setRenderPipelineState:pdp]; [e1 setDepthStencilState:dss];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd0 = [MTLSamplerDescriptor new];
        sd0.minFilter = MTLSamplerMinMagFilterNearest; sd0.magFilter = MTLSamplerMinMagFilterNearest;
        MTLSamplerDescriptor *sd1 = [MTLSamplerDescriptor new];
        sd1.minFilter = MTLSamplerMinMagFilterNearest; sd1.magFilter = MTLSamplerMinMagFilterNearest;
        sd1.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> s0 = [dev newSamplerStateWithDescriptor:sd0];
        id<MTLSamplerState> s1 = [dev newSamplerStateWithDescriptor:sd1];
        RUN_FSQ_W27("962_tex_depth2d_read_sample_compare", "fs_depth2d_all_w27", {
            [_enc setFragmentTexture:dt atIndex:0];
            [_enc setFragmentSamplerState:s0 atIndex:0];
            [_enc setFragmentSamplerState:s1 atIndex:1];
        });
    }

    // ---- 963: depth2d_array<float> sample + read ----
    if (!w_filter || strstr("963_tex_depth2d_array_sample_and_read", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatDepth32Float;
        td.width = 16; td.height = 16; td.arrayLength = 4;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> da = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.depthAttachment.texture = da; rp.depthAttachment.slice = sl;
            rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore;
            rp.depthAttachment.clearDepth = 0.2 + 0.2 * sl;
            [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W27("963_tex_depth2d_array_sample_and_read", "fs_depth2da_all_w27", {
            [_enc setFragmentTexture:da atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 964: texturecube<float> sample with level() & gradientcube() ----
    if (!w_filter || strstr("964_tex_cube_sample_level_and_grad", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.mipmapLevelCount = 2; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        for (uint32_t f = 0; f < 6; ++f) {
            uint8_t m0[16 * 16 * 4], m1[8 * 8 * 4];
            for (int i = 0; i < 256; ++i) { m0[i*4+0] = (uint8_t)(40 + f * 35); m0[i*4+1] = 200; m0[i*4+2] = 60; m0[i*4+3] = 255; }
            for (int i = 0; i < 64; ++i)  { m1[i*4+0] = 220; m1[i*4+1] = (uint8_t)(40 + f * 35); m1[i*4+2] = 180; m1[i*4+3] = 255; }
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:m0 bytesPerRow:16*4 bytesPerImage:16*16*4];
            [tc replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:1 slice:f withBytes:m1 bytesPerRow:8*4 bytesPerImage:8*8*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W27("964_tex_cube_sample_level_and_grad", "fs_cube_lod_grad_w27", {
            [_enc setFragmentTexture:tc atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 965: Non-cubic 16x8x4 texture3d read + sample + size ----
    if (!w_filter || strstr("965_tex_3d_noncubic_read_sample_size", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 8; td.depth = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        uint8_t px[16 * 8 * 4 * 4];
        for (int z = 0; z < 4; ++z)
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 16; ++x) {
                    int o = ((z * 8 + y) * 16 + x) * 4;
                    px[o+0] = (uint8_t)(x * 16 + 8); px[o+1] = (uint8_t)(y * 32 + 16);
                    px[o+2] = (uint8_t)(z * 64 + 32); px[o+3] = 255;
                }
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,16,8,4) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:16*4 bytesPerImage:16*8*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W27("965_tex_3d_noncubic_read_sample_size", "fs_tex3d_noncubic_w27", {
            [_enc setFragmentTexture:t3 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 966: BGRA8Unorm_sRGB & RGBA8Unorm_sRGB RT + linear sample ----
    if (!w_filter || strstr("966_tex_srgb_bgra_rgba_rt_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatBGRA8Unorm_sRGB, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm_sRGB, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatBGRA8Unorm_sRGB, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatRGBA8Unorm_sRGB, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W27("966_tex_srgb_bgra_rgba_rt_and_sample", "fs_sample_pair_w26", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 967: R8Unorm & RG8Unorm & R16Unorm RTs + sample ----
    if (!w_filter || strstr("967_tex_r8_rg8_r16_unorm_rt_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatR16Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatR8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatRG8Unorm, nil, nil);
        id<MTLRenderPipelineState> p2 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatR16Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t2, 0,0,0,1)];
        [e2 setRenderPipelineState:p2]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W27("967_tex_r8_rg8_r16_unorm_rt_and_sample", "fs_sample_snorm_trio_w27", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
            [_enc setFragmentTexture:t2 atIndex:2]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 968: R8Snorm, RG8Snorm, RGBA8Snorm upload + sample ----
    if (!w_filter || strstr("968_tex_r8_rg8_rgba8_snorm_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Snorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Snorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA8Snorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        int8_t p0[256], p1[512], p2[1024];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int i = y * 16 + x;
                p0[i] = (int8_t)(x * 16 - 120);
                p1[i*2+0] = (int8_t)(x * 15 - 110); p1[i*2+1] = (int8_t)(y * 16 - 120);
                p2[i*4+0] = (int8_t)(x * 14 - 100); p2[i*4+1] = (int8_t)(y * 14 - 100);
                p2[i*4+2] = (int8_t)((x - y) * 8); p2[i*4+3] = 127;
            }
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:16];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:32];
        [t2 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p2 bytesPerRow:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W27("968_tex_r8_rg8_rgba8_snorm_sample", "fs_sample_snorm_trio_w27", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
            [_enc setFragmentTexture:t2 atIndex:2]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 969: R16Snorm, RG16Snorm, RGBA16Snorm upload + sample ----
    if (!w_filter || strstr("969_tex_r16_rg16_rgba16_snorm_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Snorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Snorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA16Snorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        int16_t p0[256], p1[512], p2[1024];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int i = y * 16 + x;
                p0[i] = (int16_t)(x * 4000 - 30000);
                p1[i*2+0] = (int16_t)(x * 3800 - 28000); p1[i*2+1] = (int16_t)(y * 4000 - 30000);
                p2[i*4+0] = (int16_t)(x * 3500 - 25000); p2[i*4+1] = (int16_t)(y * 3500 - 25000);
                p2[i*4+2] = (int16_t)((x - y) * 2000); p2[i*4+3] = 32767;
            }
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:32];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        [t2 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p2 bytesPerRow:128];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W27("969_tex_r16_rg16_rgba16_snorm_sample", "fs_sample_snorm_trio_w27", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
            [_enc setFragmentTexture:t2 atIndex:2]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 970: Blit copyFromTexture 2D sub-rect with non-zero src & dst origins ----
    if (!w_filter || strstr("970_blit_copy_tex2d_subrect_origins", w_filter)) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16 * 16 * 4], bg[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                px[o+0] = (uint8_t)(x * 16 + 8); px[o+1] = (uint8_t)(y * 16 + 8); px[o+2] = 200; px[o+3] = 255;
                bg[o+0] = 30; bg[o+1] = 30; bg[o+2] = 50; bg[o+3] = 255;
            }
        [src replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        [dst replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:bg bytesPerRow:64];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4,4,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,6,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W27("970_blit_copy_tex2d_subrect_origins", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:dst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 971: Blit padded buffer -> tex2d -> buffer with non-zero offsets ----
    if (!w_filter || strstr("971_blit_padded_buf_tex2d_roundtrip", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 4, 4, MTLTextureUsageShaderRead, 1, 1);
        uint32_t raw[64];
        for (uint32_t i = 0; i < 64; ++i) raw[i] = 0xFF000000u | (i * 0x030507u);
        id<MTLBuffer> bIn = [dev newBufferWithBytes:raw length:sizeof(raw) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:sizeof(raw) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, sizeof(raw));
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:bIn sourceOffset:16 sourceBytesPerRow:32 sourceBytesPerImage:128 sourceSize:MTLSizeMake(4,4,1)
                 toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,4,1)
                   toBuffer:bOut destinationOffset:32 destinationBytesPerRow:32 destinationBytesPerImage:128];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "971_blit_padded_buf_tex2d_roundtrip", bOut, 64);
    }

    // ---- 972: Blit cube face-to-face copy ----
    if (!w_filter || strstr("972_blit_copy_cube_face_to_face", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t f0[8*8*4], fz[8*8*4];
        memset(fz, 20, sizeof(fz));
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) {
                int o = (y * 8 + x) * 4;
                f0[o+0] = (uint8_t)(x * 32 + 16); f0[o+1] = (uint8_t)(y * 32 + 16); f0[o+2] = 220; f0[o+3] = 255;
            }
        for (uint32_t f = 0; f < 6; ++f)
            [tc replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:f withBytes:(f == 0 ? f0 : fz) bytesPerRow:32 bytesPerImage:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:tc sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:tc destinationSlice:4 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W27("972_blit_copy_cube_face_to_face", "fs_cube_lod_grad_w27", {
            [_enc setFragmentTexture:tc atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 973: Unnormalized UInt/UInt2/Int/Int2 vertex attributes ----
    if (!w_filter || strstr("973_vtx_format_uint_int_unnorm", w_filter)) {
        typedef struct { float p[2]; uint32_t u1; uint32_t u2[2]; int32_t i1; int32_t i2[2]; } VIW27;
        VIW27 verts[3] = {
            {{-0.9f,-0.9f}, 120, {100, 200}, -80, {40, 120}},
            {{ 0.9f,-0.9f}, 40,  {180, 60},   90, {-30, 80}},
            {{ 0.0f, 0.9f}, 200, {50,  150},  10, {70, -60}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = offsetof(VIW27, p);  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUInt;   vd.attributes[1].offset = offsetof(VIW27, u1); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUInt2;  vd.attributes[2].offset = offsetof(VIW27, u2); vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatInt;    vd.attributes[3].offset = offsetof(VIW27, i1); vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatInt2;   vd.attributes[4].offset = offsetof(VIW27, i2); vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VIW27);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_int_unnorm_w27", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "973_vtx_format_uint_int_unnorm", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 974: Unnormalized UShort2/Short2/UChar4/Char4 vertex attributes ----
    if (!w_filter || strstr("974_vtx_format_narrow_int_unnorm", w_filter)) {
        typedef struct { float p[2]; uint16_t us2[2]; int16_t ss2[2]; uint8_t uc4[4]; int8_t sc4[4]; } VNW27;
        VNW27 verts[3] = {
            {{-0.9f,-0.9f}, {200, 100}, {-50, 120}, {180, 40, 220, 255}, {60, -80, 20, 100}},
            {{ 0.9f,-0.9f}, {80,  260}, {100, -60}, {60, 200, 120, 255}, {-40, 90, -30, 100}},
            {{ 0.0f, 0.9f}, {300, 180}, {20,   40}, {120, 120, 240, 255}, {30, 30, 80, 100}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;  vd.attributes[0].offset = offsetof(VNW27, p);   vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUShort2; vd.attributes[1].offset = offsetof(VNW27, us2); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatShort2;  vd.attributes[2].offset = offsetof(VNW27, ss2); vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUChar4;  vd.attributes[3].offset = offsetof(VNW27, uc4); vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatChar4;   vd.attributes[4].offset = offsetof(VNW27, sc4); vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VNW27);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_narrow_unnorm_w27", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "974_vtx_format_narrow_int_unnorm", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 975: drawIndexedPrimitives with non-zero indexBufferOffset ----
    if (!w_filter || strstr("975_vtx_indexed_nonzero_ib_offset", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VCW27;
        VCW27 verts[6] = {
            {{-0.85f,-0.6f,0},{0.9f,0.2f,0.2f,1}}, {{-0.1f,-0.6f,0},{0.9f,0.7f,0.2f,1}}, {{-0.45f,0.6f,0},{0.9f,0.2f,0.7f,1}},
            {{ 0.1f, -0.6f,0},{0.2f,0.4f,0.9f,1}}, {{ 0.85f,-0.6f,0},{0.2f,0.9f,0.7f,1}}, {{ 0.45f,0.6f,0},{0.6f,0.3f,0.9f,1}},
        };
        uint16_t idx[8] = {0, 0, 0, 1, 2, 3, 4, 5};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VCW27);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_pos3_col_w25", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:4];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:10];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "975_vtx_indexed_nonzero_ib_offset", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 976: Multi-pass color + depth LoadActionLoad / StoreActionStore ----
    if (!w_filter || strstr("976_rp_multipass_load_store_color_depth", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VCW27;
        VCW27 q1[6] = {
            {{-0.75f,-0.75f,0.4f},{0.9f,0.2f,0.2f,1}}, {{0.25f,-0.75f,0.4f},{0.9f,0.2f,0.2f,1}}, {{0.25f,0.75f,0.4f},{0.9f,0.2f,0.2f,1}},
            {{-0.75f,-0.75f,0.4f},{0.9f,0.2f,0.2f,1}}, {{0.25f, 0.75f,0.4f},{0.9f,0.2f,0.2f,1}}, {{-0.75f,0.75f,0.4f},{0.9f,0.2f,0.2f,1}},
        };
        VCW27 q2[6] = {
            {{-0.25f,-0.75f,0.6f},{0.2f,0.9f,0.3f,1}}, {{0.75f,-0.75f,0.2f},{0.2f,0.9f,0.3f,1}}, {{0.75f,0.75f,0.2f},{0.2f,0.9f,0.3f,1}},
            {{-0.25f,-0.75f,0.6f},{0.2f,0.9f,0.3f,1}}, {{0.75f, 0.75f,0.2f},{0.2f,0.9f,0.3f,1}}, {{-0.25f,0.75f,0.6f},{0.2f,0.9f,0.3f,1}},
        };
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VCW27);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w25"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w25"];
        pd.vertexDescriptor = vd; pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.storeAction = MTLStoreActionStore; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso]; [e1 setDepthStencilState:dss]; [e1 setVertexBuffer:b1 offset:0 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e1 endEncoding];
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionLoad; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp2.depthAttachment.texture = dt; rp2.depthAttachment.loadAction = MTLLoadActionLoad; rp2.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso]; [e2 setDepthStencilState:dss]; [e2 setVertexBuffer:b2 offset:0 atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "976_rp_multipass_load_store_color_depth", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 977: Depth compare GreaterEqual & NotEqual ----
    if (!w_filter || strstr("977_rp_depth_compare_ge_and_ne", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VCW27;
        VCW27 q0[6] = {
            {{-0.75f,-0.75f,0.5f},{0.9f,0.2f,0.2f,1}}, {{0.75f,-0.75f,0.5f},{0.9f,0.2f,0.2f,1}}, {{0.75f,0.75f,0.5f},{0.9f,0.2f,0.2f,1}},
            {{-0.75f,-0.75f,0.5f},{0.9f,0.2f,0.2f,1}}, {{0.75f, 0.75f,0.5f},{0.9f,0.2f,0.2f,1}}, {{-0.75f,0.75f,0.5f},{0.9f,0.2f,0.2f,1}},
        };
        VCW27 q1[6] = {
            {{-0.5f,-0.5f,0.5f},{0.2f,0.9f,0.3f,1}}, {{0.5f,-0.5f,0.5f},{0.2f,0.9f,0.3f,1}}, {{0.5f,0.5f,0.5f},{0.2f,0.9f,0.3f,1}},
            {{-0.5f,-0.5f,0.5f},{0.2f,0.9f,0.3f,1}}, {{0.5f, 0.5f,0.5f},{0.2f,0.9f,0.3f,1}}, {{-0.5f,0.5f,0.5f},{0.2f,0.9f,0.3f,1}},
        };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VCW27);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w25"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w25"];
        pd.vertexDescriptor = vd; pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *d_alw = [MTLDepthStencilDescriptor new];
        d_alw.depthCompareFunction = MTLCompareFunctionAlways; d_alw.depthWriteEnabled = YES;
        MTLDepthStencilDescriptor *d_ge = [MTLDepthStencilDescriptor new];
        d_ge.depthCompareFunction = MTLCompareFunctionGreaterEqual; d_ge.depthWriteEnabled = NO;
        MTLDepthStencilDescriptor *d_ne = [MTLDepthStencilDescriptor new];
        d_ne.depthCompareFunction = MTLCompareFunctionNotEqual; d_ne.depthWriteEnabled = NO;
        id<MTLDepthStencilState> s_alw = [dev newDepthStencilStateWithDescriptor:d_alw];
        id<MTLDepthStencilState> s_ge  = [dev newDepthStencilStateWithDescriptor:d_ge];
        id<MTLDepthStencilState> s_ne  = [dev newDepthStencilStateWithDescriptor:d_ne];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 0.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:s_alw]; [enc setVertexBuffer:b0 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setScissorRect:(MTLScissorRect){0, 0, W / 2, H}];
        [enc setDepthStencilState:s_ge]; [enc setVertexBuffer:b1 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setScissorRect:(MTLScissorRect){W / 2, 0, W / 2, H}];
        [enc setDepthStencilState:s_ne]; [enc setVertexBuffer:b1 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "977_rp_depth_compare_ge_and_ne", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 978: Stencil IncrementWrap, DecrementWrap, Invert ----
    if (!w_filter || strstr("978_rp_stencil_incwrap_decwrap_invert", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> st = make_tex2d(dev, MTLPixelFormatStencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid_color"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *d_inc = [MTLDepthStencilDescriptor new];
        d_inc.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d_inc.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        d_inc.backFaceStencil = d_inc.frontFaceStencil;
        MTLDepthStencilDescriptor *d_inv = [MTLDepthStencilDescriptor new];
        d_inv.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d_inv.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationInvert;
        d_inv.backFaceStencil = d_inv.frontFaceStencil;
        MTLDepthStencilDescriptor *d_eq = [MTLDepthStencilDescriptor new];
        d_eq.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d_eq.backFaceStencil = d_eq.frontFaceStencil;
        id<MTLDepthStencilState> s_inc = [dev newDepthStencilStateWithDescriptor:d_inc];
        id<MTLDepthStencilState> s_inv = [dev newDepthStencilStateWithDescriptor:d_inv];
        id<MTLDepthStencilState> s_eq  = [dev newDepthStencilStateWithDescriptor:d_eq];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.1,0.1,0.15,1);
        rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 255;
        float c0[4] = {0.2f,0.2f,0.3f,1}, c1[4] = {0.95f,0.3f,0.2f,1}, c2[4] = {0.2f,0.9f,0.4f,1};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        // Left half: 255 + 1 (wrap) -> 0
        [enc setScissorRect:(MTLScissorRect){0, 0, W / 2, H}];
        [enc setDepthStencilState:s_inc]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        // Right half: ~255 -> 0, then invert again -> 255? No, single invert -> 0; let's invert top-right only -> 0
        [enc setScissorRect:(MTLScissorRect){W / 2, 0, W / 2, H / 2}];
        [enc setDepthStencilState:s_inv]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        // Draw where stencil == 0 -> red, where stencil == 255 -> green
        [enc setScissorRect:(MTLScissorRect){0, 0, W, H}];
        [enc setDepthStencilState:s_eq]; [enc setStencilReferenceValue:0];
        [enc setFragmentBytes:c1 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setStencilReferenceValue:255];
        [enc setFragmentBytes:c2 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "978_rp_stencil_incwrap_decwrap_invert", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 979: Viewport znear=0.25, zfar=0.75 depth remapping ----
    if (!w_filter || strstr("979_rp_viewport_znear_zfar_remap", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VCW27;
        VCW27 q[6] = {
            {{-0.75f,-0.75f,0.5f},{0.9f,0.2f,0.2f,1}}, {{0.75f,-0.75f,0.5f},{0.9f,0.2f,0.2f,1}}, {{0.75f,0.75f,0.5f},{0.9f,0.2f,0.2f,1}},
            {{-0.75f,-0.75f,0.5f},{0.9f,0.2f,0.2f,1}}, {{0.75f, 0.75f,0.5f},{0.9f,0.2f,0.2f,1}}, {{-0.75f,0.75f,0.5f},{0.9f,0.2f,0.2f,1}},
        };
        VCW27 q2[6] = {
            {{-0.5f,-0.5f,0.8f},{0.2f,0.9f,0.4f,1}}, {{0.5f,-0.5f,0.8f},{0.2f,0.9f,0.4f,1}}, {{0.5f,0.5f,0.8f},{0.2f,0.9f,0.4f,1}},
            {{-0.5f,-0.5f,0.8f},{0.2f,0.9f,0.4f,1}}, {{0.5f, 0.5f,0.8f},{0.2f,0.9f,0.4f,1}}, {{-0.5f,0.5f,0.8f},{0.2f,0.9f,0.4f,1}},
        };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VCW27);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w25"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w25"];
        pd.vertexDescriptor = vd; pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        // Draw 1: z_ndc=0.5 in [0.5, 1.0] -> z_win = 0.75
        [enc setViewport:(MTLViewport){0, 0, W, H, 0.5, 1.0}];
        [enc setVertexBuffer:b0 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Draw 2: z_ndc=0.8 in [0.0, 0.5] -> z_win = 0.40 < 0.75 (wins depth test!)
        [enc setViewport:(MTLViewport){0, 0, W, H, 0.0, 0.5}];
        [enc setVertexBuffer:b1 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "979_rp_viewport_znear_zfar_remap", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 980: Dynamic setBlendColorRed:green:blue:alpha: across two draws ----
    if (!w_filter || strstr("980_rp_dynamic_blend_color_switch", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid_color"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.1, 0.2, 0.3, 1.0)];
        [enc setRenderPipelineState:pso]; [enc setFragmentBytes:white length:16 atIndex:0];
        [enc setScissorRect:(MTLScissorRect){0, 0, W / 2, H}];
        [enc setBlendColorRed:0.8f green:0.2f blue:0.4f alpha:1.0f];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setScissorRect:(MTLScissorRect){W / 2, 0, W / 2, H}];
        [enc setBlendColorRed:0.2f green:0.9f blue:0.7f alpha:1.0f];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "980_rp_dynamic_blend_color_switch", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 981: Compute device atomic bitops & signed add/sub ----
    if (!w_filter || strstr("981_comp_atomic_dev_bitops_signed", w_filter)) {
        uint32_t u_init[3] = {0u, 0xFFFFFFFFu, 0x12345678u};
        int32_t  s_init[2] = {100, 1000};
        id<MTLBuffer> bu = [dev newBufferWithBytes:u_init length:sizeof(u_init) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bs = [dev newBufferWithBytes:s_init length:sizeof(s_init) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:5 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 5 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w27(dev, lib, @"cs_atomic_dev_bit_signed_w27");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:bu offset:0 atIndex:0]; [ce setBuffer:bs offset:0 atIndex:1]; [ce setBuffer:bo offset:0 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "981_comp_atomic_dev_bitops_signed", bo, 5);
    }

    // ---- 982: Threadgroup tree reduction (64 threads -> 1 sum) ----
    if (!w_filter || strstr("982_comp_tg_tree_reduction_64", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 4);
        id<MTLComputePipelineState> cps = make_cpso_w27(dev, lib, @"cs_tg_tree_reduce_w27");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "982_comp_tg_tree_reduction_64", bo, 1);
    }

    // ---- 983: simd_sum + simd_product ----
    if (!w_filter || strstr("983_comp_simd_sum_and_product", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:5 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 5 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w27(dev, lib, @"cs_simd_sum_prod_w27");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "983_comp_simd_sum_and_product", bo, 5);
    }

    // ---- 984: simd_shuffle, simd_shuffle_up, simd_shuffle_down ----
    if (!w_filter || strstr("984_comp_simd_shuffle_up_down", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:12 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 12 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w27(dev, lib, @"cs_simd_shuf_ops_w27");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "984_comp_simd_shuffle_up_down", bo, 12);
    }

    // ---- 985: 64-bit integer udiv, urem, sdiv, srem ----
    if (!w_filter || strstr("985_comp_i64_udiv_urem_sdiv_srem", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 16 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w27(dev, lib, @"cs_i64_div_rem_w27");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "985_comp_i64_udiv_urem_sdiv_srem", bo, 16);
    }

    // ---- 986: Compute texture2d_array + texture3d storage writes ----
    if (!w_filter || strstr("986_comp_write_2da_and_3d_textures", w_filter)) {
        MTLTextureDescriptor *d2a = [MTLTextureDescriptor new];
        d2a.textureType = MTLTextureType2DArray; d2a.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d2a.width = 8; d2a.height = 8; d2a.arrayLength = 4;
        d2a.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        MTLTextureDescriptor *d3d = [MTLTextureDescriptor new];
        d3d.textureType = MTLTextureType3D; d3d.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3d.width = 8; d3d.height = 8; d3d.depth = 4;
        d3d.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        id<MTLTexture> t2a = [dev newTextureWithDescriptor:d2a];
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:d3d];
        id<MTLComputePipelineState> cps = make_cpso_w27(dev, lib, @"cs_write_2da_3d_w27");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t2a atIndex:0]; [ce setTexture:t3d atIndex:1];
        [ce dispatchThreads:MTLSizeMake(8, 8, 4) threadsPerThreadgroup:MTLSizeMake(4, 4, 2)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W27("986_comp_write_2da_and_3d_textures", "fs_vis_2da_3d_w27", {
            [_enc setFragmentTexture:t2a atIndex:0]; [_enc setFragmentTexture:t3d atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 987: Sequential compute-to-compute buffer RMW ----
    if (!w_filter || strstr("987_comp_sequential_compute_rmw_barrier", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo  = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        memset(buf.contents, 0, 32 * 4); memset(bo.contents, 0, 32 * 4);
        id<MTLComputePipelineState> p1 = make_cpso_w27(dev, lib, @"cs_rmw_pass1_w27");
        id<MTLComputePipelineState> p2 = make_cpso_w27(dev, lib, @"cs_rmw_pass2_w27");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
        [e1 setComputePipelineState:p1]; [e1 setBuffer:buf offset:0 atIndex:0];
        [e1 dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [e1 endEncoding];
        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        [e2 setComputePipelineState:p2]; [e2 setBuffer:buf offset:0 atIndex:0]; [e2 setBuffer:bo offset:0 atIndex:1];
        [e2 dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "987_comp_sequential_compute_rmw_barrier", bo, 32);
    }

    // ---- 988 (TEST #1000!): E2E 3-pass Shadow-Mapped Lit Scene ----
    if (!w_filter || strstr("988_e2e_1000th_shadow_mapped_scene", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VCW27;
        VCW27 occ[6] = {
            {{-0.5f,-0.5f,0.3f},{1,1,1,1}}, {{0.5f,-0.5f,0.3f},{1,1,1,1}}, {{0.5f,0.5f,0.3f},{1,1,1,1}},
            {{-0.5f,-0.5f,0.3f},{1,1,1,1}}, {{0.5f, 0.5f,0.3f},{1,1,1,1}}, {{-0.5f,0.5f,0.3f},{1,1,1,1}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:occ length:sizeof(occ) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VCW27);
        id<MTLTexture> smap = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> alb  = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> out_rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w25"];
        dpd.fragmentFunction = nil;
        dpd.vertexDescriptor = vd;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> p_smap = [dev newRenderPipelineStateWithDescriptor:dpd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLComputePipelineState> p_alb = make_cpso_w27(dev, lib, @"cs_proc_albedo_w27");
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_shadow_lit_w27", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sc_d = [MTLSamplerDescriptor new];
        sc_d.minFilter = MTLSamplerMinMagFilterNearest; sc_d.magFilter = MTLSamplerMinMagFilterNearest;
        sc_d.compareFunction = MTLCompareFunctionLess;
        MTLSamplerDescriptor *sl_d = [MTLSamplerDescriptor new];
        sl_d.minFilter = MTLSamplerMinMagFilterNearest; sl_d.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> scmp = [dev newSamplerStateWithDescriptor:sc_d];
        id<MTLSamplerState> slin = [dev newSamplerStateWithDescriptor:sl_d];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        // Pass 1: depth-only shadow map
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.depthAttachment.texture = smap; rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.storeAction = MTLStoreActionStore; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> r1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [r1 setRenderPipelineState:p_smap]; [r1 setDepthStencilState:dss]; [r1 setVertexBuffer:vb offset:0 atIndex:0];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [r1 endEncoding];
        // Pass 2: compute procedural albedo
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:p_alb]; [ce setTexture:alb atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32, 32, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        // Pass 3: lit scene sampling shadow map + albedo
        id<MTLRenderCommandEncoder> r3 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(out_rt, 0,0,0,1)];
        [r3 setRenderPipelineState:p_lit];
        [r3 setFragmentTexture:smap atIndex:0]; [r3 setFragmentTexture:alb atIndex:1];
        [r3 setFragmentSamplerState:scmp atIndex:0]; [r3 setFragmentSamplerState:slin atIndex:1];
        [r3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r3 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "988_e2e_1000th_shadow_mapped_scene", out_rt, (uint32_t)W, (uint32_t)H);
    }

#undef RUN_FSQ_W27
}
