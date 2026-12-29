// ============================================================================
// Wave 25 (869..908): 40 Metal->Vulkan differential tests
// ============================================================================

static id<MTLComputePipelineState> make_cpso_w25(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}

static void run_wave25_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir,
                             const char *w_filter) {
#define RUN_FSQ_W25(NAME, FNAME, BIND_BLOCK) do { \
    if (!w_filter || strstr(NAME, w_filter)) { \
        id<MTLTexture> _rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1); \
        id<MTLRenderPipelineState> _pso = make_pso(dev, lib, @"vs_fullscreen", @FNAME, MTLPixelFormatRGBA8Unorm, nil, nil); \
        id<MTLCommandBuffer> _cb = [queue commandBuffer]; \
        id<MTLRenderCommandEncoder> _enc = [_cb renderCommandEncoderWithDescriptor:make_rpd_clear(_rt, 0,0,0,1)]; \
        [_enc setRenderPipelineState:_pso]; \
        BIND_BLOCK; \
        [_enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; \
        [_enc endEncoding]; [_cb commit]; [_cb waitUntilCompleted]; \
        dump_tex2d_rgba8(out_dir, NAME, _rt, (uint32_t)W, (uint32_t)H); \
    } \
} while (0)

    // ---- 869..875: Fragment math, half trig/exp, hadd/rhadd, addsat/subsat, rotate, bitfield, bitcounts ----
    RUN_FSQ_W25("869_frag_mat_transpose_determinant_ops", "fs_mat_trans_det_w25", {});
    RUN_FSQ_W25("870_frag_half_trig_exp_log_pow", "fs_half_trig_exp_w25", {});
    RUN_FSQ_W25("871_frag_int_uint_hadd_rhadd_vecs", "fs_hadd_rhadd_w25", {});
    RUN_FSQ_W25("872_frag_int_uint_short_addsat_subsat", "fs_addsat_subsat_w25", {});
    RUN_FSQ_W25("873_frag_rotate_u32_u16_u8_vecs", "fs_rotate_vecs_w25", {});
    RUN_FSQ_W25("874_frag_extract_insert_bits_signed_dyn", "fs_bitfield_dyn_w25", {});
    RUN_FSQ_W25("875_frag_revbits_clz_ctz_popcnt_vecs", "fs_bitcnt_vecs_w25", {});

    // ---- 876: packed_float3 / packed_half4 / packed_int3 struct array ----
    if (!w_filter || strstr("876_frag_packed_struct_array_cbuf", w_filter)) {
        typedef struct __attribute__((packed)) {
            float pos[3];
            uint16_t col[4];
            int32_t tag[3];
        } PackedRecHostW25; // 12 + 8 + 12 = 32 bytes
        PackedRecHostW25 recs[4] = {
            {{0.8f, 0.2f, 0.5f}, {0x3800, 0x3C00, 0x3400, 0x3C00}, {10, 5, 2}},
            {{0.3f, 0.9f, 0.4f}, {0x3400, 0x3800, 0x3C00, 0x3C00}, {4, 15, 8}},
            {{0.5f, 0.4f, 0.9f}, {0x3C00, 0x3400, 0x3800, 0x3C00}, {12, 6, 18}},
            {{0.9f, 0.7f, 0.2f}, {0x3A00, 0x3A00, 0x3600, 0x3C00}, {7, 11, 9}},
        };
        id<MTLBuffer> buf = [dev newBufferWithBytes:recs length:sizeof(recs) options:MTLResourceStorageModeShared];
        RUN_FSQ_W25("876_frag_packed_struct_array_cbuf", "fs_packed_arr_w25", {
            [_enc setFragmentBuffer:buf offset:0 atIndex:0];
        });
    }

    // ---- 877: [[sample_id]] + [[sample_mask]] input in 4x MSAA ----
    if (!w_filter || strstr("877_frag_msaa_sample_id_and_mask_in", w_filter)) {
        id<MTLTexture> ms = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 4);
        id<MTLTexture> res = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_msaa_sid_smask_w25"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.rasterSampleCount = 4;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = ms;
        rp.colorAttachments[0].resolveTexture = res;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "877_frag_msaa_sample_id_and_mask_in", res, (uint32_t)W, (uint32_t)H);
    }

    // ---- 878..879: vec derivatives & nested switch inside for-loop ----
    RUN_FSQ_W25("878_frag_dfdx_dfdy_fwidth_vec234", "fs_vec_derivs_w25", {});
    RUN_FSQ_W25("879_frag_nested_switch_in_loop_break_cont", "fs_switch_in_loop_w25", {});

    // ---- 880: dynamic pointer select between two constant buffers + GEP ----
    if (!w_filter || strstr("880_frag_ptr_select_two_cbufs", w_filter)) {
        float c0[8] = {0.9f, 0.15f, 0.2f, 1.0f,  0.2f, 0.85f, 0.25f, 1.0f};
        float c1[8] = {0.2f, 0.3f, 0.9f, 1.0f,   0.9f, 0.8f, 0.15f, 1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:c0 length:sizeof(c0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:c1 length:sizeof(c1) options:MTLResourceStorageModeShared];
        RUN_FSQ_W25("880_frag_ptr_select_two_cbufs", "fs_ptr_select_cbufs_w25", {
            [_enc setFragmentBuffer:b0 offset:0 atIndex:0];
            [_enc setFragmentBuffer:b1 offset:0 atIndex:1];
        });
    }

    // ---- 881: texture2d gather with int2 offset & component::x/y/z/w ----
    if (!w_filter || strstr("881_tex_2d_gather_offset_components", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                px[o+0] = (uint8_t)(x * 16 + 8);
                px[o+1] = (uint8_t)(y * 16 + 8);
                px[o+2] = (uint8_t)(((x + y) * 8) & 255);
                px[o+3] = (uint8_t)(255 - x * 12);
            }
        [t replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16 * 4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W25("881_tex_2d_gather_offset_components", "fs_tex2d_gather_off_w25", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 882: texture2d_array gather with component::x/y/z ----
    if (!w_filter || strstr("882_tex_2d_array_gather_components", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            uint8_t px[16 * 16 * 4];
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    int o = (y * 16 + x) * 4;
                    px[o+0] = (uint8_t)(sl * 60 + 20);
                    px[o+1] = (uint8_t)(x * 15 + 10);
                    px[o+2] = (uint8_t)(y * 15 + 10);
                    px[o+3] = 255;
                }
            [ta replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W25("882_tex_2d_array_gather_components", "fs_tex2da_gather_comp_w25", {
            [_enc setFragmentTexture:ta atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 883: texturecube gather with component::x/y/z ----
    if (!w_filter || strstr("883_tex_cube_gather_components", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        for (uint32_t f = 0; f < 6; ++f) {
            uint8_t px[16 * 16 * 4];
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    int o = (y * 16 + x) * 4;
                    px[o+0] = (uint8_t)(x * 14 + 20);
                    px[o+1] = (uint8_t)(y * 14 + 20);
                    px[o+2] = (uint8_t)(f * 40 + 30);
                    px[o+3] = 255;
                }
            [tc replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W25("883_tex_cube_gather_components", "fs_texcube_gather_comp_w25", {
            [_enc setFragmentTexture:tc atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 884: texture2d sample with positive & negative bias() ----
    if (!w_filter || strstr("884_tex_2d_sample_lod_bias", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 4, 1);
        uint8_t cols[4][3] = {{220, 40, 40}, {40, 220, 40}, {40, 60, 220}, {220, 200, 40}};
        for (uint32_t mip = 0; mip < 4; ++mip) {
            uint32_t sz = 32u >> mip;
            uint8_t px[32 * 32 * 4];
            for (uint32_t i = 0; i < sz * sz; ++i) {
                px[i*4+0] = cols[mip][0]; px[i*4+1] = cols[mip][1]; px[i*4+2] = cols[mip][2]; px[i*4+3] = 255;
            }
            [t replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:mip withBytes:px bytesPerRow:sz * 4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W25("884_tex_2d_sample_lod_bias", "fs_tex2d_bias_w25", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 885: texture2d_array sample with bias() ----
    if (!w_filter || strstr("885_tex_2d_array_sample_lod_bias", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 3; td.arrayLength = 2;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        for (uint32_t sl = 0; sl < 2; ++sl) {
            for (uint32_t mip = 0; mip < 3; ++mip) {
                uint32_t sz = 32u >> mip;
                uint8_t px[32 * 32 * 4];
                for (uint32_t i = 0; i < sz * sz; ++i) {
                    px[i*4+0] = (uint8_t)(sl ? 40 : 210);
                    px[i*4+1] = (uint8_t)(mip * 90 + 30);
                    px[i*4+2] = (uint8_t)(sl ? 200 : 60);
                    px[i*4+3] = 255;
                }
                [ta replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:mip slice:sl withBytes:px bytesPerRow:sz * 4 bytesPerImage:sz * sz * 4];
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W25("885_tex_2d_array_sample_lod_bias", "fs_tex2da_bias_w25", {
            [_enc setFragmentTexture:ta atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 886: texture3d sample with bias() & gradient3d() ----
    if (!w_filter || strstr("886_tex_3d_sample_bias_and_grad", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 16; td.mipmapLevelCount = 3;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        for (uint32_t mip = 0; mip < 3; ++mip) {
            uint32_t sz = 16u >> mip;
            uint8_t px[16 * 16 * 16 * 4];
            for (uint32_t i = 0; i < sz * sz * sz; ++i) {
                px[i*4+0] = (uint8_t)(mip == 0 ? 220 : 50);
                px[i*4+1] = (uint8_t)(mip == 1 ? 220 : 50);
                px[i*4+2] = (uint8_t)(mip == 2 ? 220 : 50);
                px[i*4+3] = 255;
            }
            [t3 replaceRegion:MTLRegionMake3D(0, 0, 0, sz, sz, sz) mipmapLevel:mip slice:0 withBytes:px bytesPerRow:sz * 4 bytesPerImage:sz * sz * 4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W25("886_tex_3d_sample_bias_and_grad", "fs_tex3d_bias_grad_w25", {
            [_enc setFragmentTexture:t3 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 887: texture2d get_width/height(mip) + get_num_mip_levels ----
    if (!w_filter || strstr("887_tex_2d_get_size_per_mip", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 16, MTLTextureUsageShaderRead, 4, 1);
        RUN_FSQ_W25("887_tex_2d_get_size_per_mip", "fs_tex2d_mip_query_w25", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 888: texture3d get_width/height/depth(mip) ----
    if (!w_filter || strstr("888_tex_3d_get_size_per_mip", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 8; td.depth = 8; td.mipmapLevelCount = 3;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        RUN_FSQ_W25("888_tex_3d_get_size_per_mip", "fs_tex3d_mip_query_w25", {
            [_enc setFragmentTexture:t3 atIndex:0];
        });
    }

    // ---- 889: RG32Float & RGBA16Float RT + linear sample ----
    if (!w_filter || strstr("889_tex_rg32f_rgba16f_rt_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRG32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA16Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg32f_w25", MTLPixelFormatRG32Float, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg32f_w25", MTLPixelFormatRGBA16Float, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W25("889_tex_rg32f_rgba16f_rt_and_sample", "fs_sample_rg32_rgba16_w25", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 890: R32Uint & RG16Uint RT + read ----
    if (!w_filter || strstr("890_tex_r32uint_rg16uint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_r32u_rg16u_w25", MTLPixelFormatR32Uint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_r32u_rg16u_w25", MTLPixelFormatRG16Uint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W25("890_tex_r32uint_rg16uint_rt_and_read", "fs_read_r32u_rg16u_w25", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 891: Blit copyFromTexture 2D array slice-to-slice & mip-to-mip ----
    if (!w_filter || strstr("891_blit_copy_tex2d_array_slice_and_mip", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.mipmapLevelCount = 2; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td];
        id<MTLTexture> dst = [dev newTextureWithDescriptor:td];
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                px[o+0] = (uint8_t)(x * 16 + 4); px[o+1] = (uint8_t)(y * 16 + 4); px[o+2] = 180; px[o+3] = 255;
            }
        [src replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:2 withBytes:px bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        uint8_t m1[8 * 8 * 4];
        for (int i = 0; i < 64; ++i) { m1[i*4+0] = 60; m1[i*4+1] = 220; m1[i*4+2] = 90; m1[i*4+3] = 255; }
        [src replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:1 slice:1 withBytes:m1 bytesPerRow:8 * 4 bytesPerImage:8 * 8 * 4];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:src sourceSlice:2 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1)
                  toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl copyFromTexture:src sourceSlice:1 sourceLevel:1 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:dst destinationSlice:0 destinationLevel:1 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W25("891_blit_copy_tex2d_array_slice_and_mip", "fs_2da_read_mips_w24", {
            [_enc setFragmentTexture:dst atIndex:0];
        });
    }

    // ---- 892: Blit buffer -> tex3d -> tex3d sub-region -> buffer ----
    if (!w_filter || strstr("892_blit_buf_to_tex3d_to_tex3d_to_buf", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 4; td.height = 4; td.depth = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tA = [dev newTextureWithDescriptor:td];
        id<MTLTexture> tB = [dev newTextureWithDescriptor:td];
        uint32_t src_data[64];
        for (uint32_t i = 0; i < 64; ++i) src_data[i] = 0xFF000000u | ((i * 3u) << 16) | ((i * 5u) << 8) | (i * 7u);
        id<MTLBuffer> bIn = [dev newBufferWithBytes:src_data length:sizeof(src_data) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:sizeof(src_data) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, sizeof(src_data));
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:bIn sourceOffset:0 sourceBytesPerRow:16 sourceBytesPerImage:64 sourceSize:MTLSizeMake(4,4,4)
                 toTexture:tA destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl copyFromTexture:tA sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,4,4)
                  toTexture:tB destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl copyFromTexture:tB sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,4,4)
                   toBuffer:bOut destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:64];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "892_blit_buf_to_tex3d_to_tex3d_to_buf", bOut, 64);
    }

    // ---- 893: UChar4Normalized, Char4Normalized, UShort4Normalized, Short4Normalized ----
    if (!w_filter || strstr("893_vtx_format_uchar4n_char4n_ushort4n_short4n", w_filter)) {
        typedef struct {
            float pos[2];
            uint8_t uc4[4];
            int8_t  sc4[4];
            uint16_t us4[4];
            int16_t  ss4[4];
        } VNorm4W25;
        VNorm4W25 verts[3] = {
            {{-0.9f, -0.9f}, {220, 40, 80, 255}, {100, -50, 30, 127}, {50000, 10000, 30000, 60000}, {20000, -15000, 5000, 32000}},
            {{ 0.9f, -0.9f}, {40, 220, 160, 255}, {-80, 90, -20, 127}, {15000, 55000, 40000, 20000}, {-10000, 25000, -5000, 32000}},
            {{ 0.0f,  0.9f}, {80, 100, 240, 255}, {40, 40, 110, 127},   {35000, 35000, 62000, 45000}, {12000, 12000, 28000, 32000}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = offsetof(VNorm4W25, pos); vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = offsetof(VNorm4W25, uc4); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar4Normalized; vd.attributes[2].offset = offsetof(VNorm4W25, sc4); vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUShort4Normalized; vd.attributes[3].offset = offsetof(VNorm4W25, us4); vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatShort4Normalized; vd.attributes[4].offset = offsetof(VNorm4W25, ss4); vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VNorm4W25);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_norm4_w25", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "893_vtx_format_uchar4n_char4n_ushort4n_short4n", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 894: Half2/Half4 + Int1010102Normalized + UInt1010102Normalized ----
    if (!w_filter || strstr("894_vtx_format_half24_int1010102n_uint1010102n", w_filter)) {
        typedef struct {
            float pos[2];
            uint16_t h2[2];
            uint16_t h4[4];
            uint32_t i10;
            uint32_t u10;
        } VHalf10W25;
        auto uint32_t (^pack_u10)(uint32_t, uint32_t, uint32_t, uint32_t) = ^(uint32_t x, uint32_t y, uint32_t z, uint32_t w) {
            return (x & 0x3FFu) | ((y & 0x3FFu) << 10) | ((z & 0x3FFu) << 20) | ((w & 3u) << 30);
        };
        auto uint32_t (^pack_i10)(int32_t, int32_t, int32_t, int32_t) = ^(int32_t x, int32_t y, int32_t z, int32_t w) {
            return ((uint32_t)x & 0x3FFu) | (((uint32_t)y & 0x3FFu) << 10) | (((uint32_t)z & 0x3FFu) << 20) | (((uint32_t)w & 3u) << 30);
        };
        VHalf10W25 verts[3] = {
            {{-0.9f, -0.9f}, {0x3800, 0x3400}, {0x3B00, 0x3400, 0x3800, 0x3C00}, pack_i10(400, -200, 100, 1), pack_u10(900, 200, 300, 3)},
            {{ 0.9f, -0.9f}, {0x3400, 0x3800}, {0x3400, 0x3B00, 0x3800, 0x3C00}, pack_i10(-300, 450, -100, 1), pack_u10(200, 900, 500, 3)},
            {{ 0.0f,  0.9f}, {0x3A00, 0x3A00}, {0x3600, 0x3800, 0x3C00, 0x3C00}, pack_i10(150, 150, 480, 1), pack_u10(400, 400, 950, 3)},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = offsetof(VHalf10W25, pos); vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatHalf2;  vd.attributes[1].offset = offsetof(VHalf10W25, h2);  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatHalf4;  vd.attributes[2].offset = offsetof(VHalf10W25, h4);  vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatInt1010102Normalized;  vd.attributes[3].offset = offsetof(VHalf10W25, i10); vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatUInt1010102Normalized; vd.attributes[4].offset = offsetof(VHalf10W25, u10); vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VHalf10W25);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_half10_w25", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "894_vtx_format_half24_int1010102n_uint1010102n", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 895: TriangleStrip with uint16 primitive restart (0xFFFF) ----
    if (!w_filter || strstr("895_vtx_tristrip_primitive_restart_u16", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VCW25;
        VCW25 verts[8] = {
            {{-0.85f, -0.75f, 0}, {0.9f, 0.2f, 0.2f, 1}}, {{-0.15f, -0.75f, 0}, {0.9f, 0.5f, 0.2f, 1}},
            {{-0.85f,  0.75f, 0}, {0.9f, 0.2f, 0.5f, 1}}, {{-0.15f,  0.75f, 0}, {0.9f, 0.8f, 0.2f, 1}},
            {{ 0.15f, -0.75f, 0}, {0.2f, 0.4f, 0.9f, 1}}, {{ 0.85f, -0.75f, 0}, {0.2f, 0.8f, 0.9f, 1}},
            {{ 0.15f,  0.75f, 0}, {0.3f, 0.9f, 0.4f, 1}}, {{ 0.85f,  0.75f, 0}, {0.8f, 0.9f, 0.3f, 1}},
        };
        uint16_t idx[9] = {0, 1, 2, 3, 0xFFFF, 4, 5, 6, 7};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VCW25);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_pos3_col_w25", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "895_vtx_tristrip_primitive_restart_u16", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 896: LineStrip indexed (uint32) on exact pixel centers ----
    if (!w_filter || strstr("896_vtx_linestrip_indexed_u32", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VCW25;
        float x0 = -1.05f, xm = (32.5f / 32.0f) - 1.0f, x2 = 1.05f;
        float y0 = 1.0f - (16.5f / 32.0f), y1 = 1.0f - (47.5f / 32.0f);
        VCW25 verts[4] = {
            {{x0, y0, 0}, {1.0f, 0.2f, 0.2f, 1}},
            {{xm, y0, 0}, {0.2f, 1.0f, 0.2f, 1}},
            {{xm, y1, 0}, {0.2f, 0.4f, 1.0f, 1}},
            {{x2, y1, 0}, {1.0f, 0.9f, 0.2f, 1}},
        };
        uint32_t idx[4] = {0, 1, 2, 3};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VCW25);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_pos3_col_w25", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeLineStrip indexCount:4 indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "896_vtx_linestrip_indexed_u32", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 897: Multiple setScissorRect switches within a single render pass ----
    if (!w_filter || strstr("897_rp_scissor_4_rects_one_pass", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_solid_color", MTLPixelFormatRGBA8Unorm, nil, nil);
        float cols[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.9f,1}, {0.9f,0.8f,0.2f,1}};
        MTLScissorRect sc[4] = {{4, 4, 24, 24}, {36, 4, 24, 24}, {4, 36, 24, 24}, {36, 36, 24, 24}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.1,0.1,0.15,1)];
        [enc setRenderPipelineState:pso];
        for (int i = 0; i < 4; ++i) {
            [enc setScissorRect:sc[i]];
            [enc setFragmentBytes:cols[i] length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "897_rp_scissor_4_rects_one_pass", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 898: setDepthBias resolving coplanar triangles ----
    if (!w_filter || strstr("898_rp_depth_bias_coplanar", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VCW25;
        VCW25 bg[3] = {{{-0.9f,-0.9f,0.5f},{0.9f,0.2f,0.2f,1}}, {{0.9f,-0.9f,0.5f},{0.9f,0.2f,0.2f,1}}, {{0.0f,0.9f,0.5f},{0.9f,0.2f,0.2f,1}}};
        VCW25 fg[3] = {{{-0.5f,-0.5f,0.5f},{0.2f,0.9f,0.3f,1}}, {{0.5f,-0.5f,0.5f},{0.2f,0.9f,0.3f,1}}, {{0.0f,0.5f,0.5f},{0.2f,0.9f,0.3f,1}}};
        id<MTLBuffer> vb0 = [dev newBufferWithBytes:bg length:sizeof(bg) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vb1 = [dev newBufferWithBytes:fg length:sizeof(fg) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VCW25);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w25"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w25"];
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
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
        [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBuffer:vb0 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setDepthBias:-50.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBuffer:vb1 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "898_rp_depth_bias_coplanar", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 899: MTLColorWriteMask per-channel masking ----
    if (!w_filter || strstr("899_rp_color_write_mask_channels", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLColorWriteMask masks[3] = {MTLColorWriteMaskRed, MTLColorWriteMaskGreen, MTLColorWriteMaskBlue};
        float cols[3][4] = {{0.85f, 0.1f, 0.1f, 1}, {0.1f, 0.65f, 0.1f, 1}, {0.1f, 0.1f, 0.95f, 1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.1, 0.2, 0.3, 1)];
        for (int i = 0; i < 3; ++i) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
            pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid_color"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pd.colorAttachments[0].writeMask = masks[i];
            NSError *err = nil;
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            [enc setRenderPipelineState:pso];
            [enc setFragmentBytes:cols[i] length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "899_rp_color_write_mask_channels", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 900: 4-MRT mixed formats (RGBA8, RGBA16F, R32F, RG16Unorm) ----
    if (!w_filter || strstr("900_rp_mrt4_mixed_formats", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA16Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatR32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t3 = make_tex2d(dev, MTLPixelFormatRG16Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_mixed_w25"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatR32Float;
        pd.colorAttachments[3].pixelFormat = MTLPixelFormatRG16Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> ts[4] = {t0, t1, t2, t3};
        for (int i = 0; i < 4; ++i) {
            rp.colorAttachments[i].texture = ts[i];
            rp.colorAttachments[i].loadAction = MTLLoadActionClear;
            rp.colorAttachments[i].storeAction = MTLStoreActionStore;
            rp.colorAttachments[i].clearColor = MTLClearColorMake(0, 0, 0, 1);
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W25("900_rp_mrt4_mixed_formats", "fs_mrt4_combine_w25", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
            [_enc setFragmentTexture:t2 atIndex:2]; [_enc setFragmentTexture:t3 atIndex:3];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 901: atomic_fetch_min/max (signed & unsigned) + compare_exchange_weak ----
    if (!w_filter || strstr("901_comp_atomic_minmax_signed_and_cas", w_filter)) {
        int32_t s_init[2] = {10000, -10000};
        uint32_t u_init[3] = {0xFFFFFFFFu, 0u, 0u};
        id<MTLBuffer> bs = [dev newBufferWithBytes:s_init length:sizeof(s_init) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bu = [dev newBufferWithBytes:u_init length:sizeof(u_init) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:5 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 5 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w25(dev, lib, @"cs_atomic_minmax_cas_w25");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:bs offset:0 atIndex:0]; [ce setBuffer:bu offset:0 atIndex:1]; [ce setBuffer:bo offset:0 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "901_comp_atomic_minmax_signed_and_cas", bo, 5);
    }

    // ---- 902: threadgroup 2D array tile transpose ----
    if (!w_filter || strstr("902_comp_tg_2d_array_transpose", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 64 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w25(dev, lib, @"cs_tg_2d_transpose_w25");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "902_comp_tg_2d_array_transpose", bo, 64);
    }

    // ---- 903: simd_min/max/and/or/xor on signed int, uint, float ----
    if (!w_filter || strstr("903_comp_simd_minmax_and_or_xor", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:7 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 7 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w25(dev, lib, @"cs_simd_minmax_bit_w25");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "903_comp_simd_minmax_and_or_xor", bo, 7);
    }

    // ---- 904: simd_shuffle_rotate_up/down + simd_broadcast_first ----
    if (!w_filter || strstr("904_comp_simd_rotate_and_bcast_first", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:12 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 12 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w25(dev, lib, @"cs_simd_rot_bcast_w25");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "904_comp_simd_rotate_and_bcast_first", bo, 12);
    }

    // ---- 905: quad_broadcast + quad_shuffle_xor + quad_sum ----
    if (!w_filter || strstr("905_comp_quad_bcast_xor_sum", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:20 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 20 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w25(dev, lib, @"cs_quad_bcast_xor_sum_w25");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "905_comp_quad_bcast_xor_sum", bo, 20);
    }

    // ---- 906: int64_t & uint64_t mul, add, sub, shl, ashr, lshr, cmp ----
    if (!w_filter || strstr("906_comp_i64_arith_and_shifts", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 16 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w25(dev, lib, @"cs_i64_arith_shift_w25");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "906_comp_i64_arith_and_shifts", bo, 16);
    }

    // ---- 907: Compute uint storage texture write (RGBA8Uint & R32Uint) ----
    if (!w_filter || strstr("907_comp_write_uint_storage_textures", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Uint, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatR32Uint, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLComputePipelineState> cps = make_cpso_w25(dev, lib, @"cs_write_uint_tex_w25");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(32, 32, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W25("907_comp_write_uint_storage_textures", "fs_vis_uint_tex_w25", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 908: E2E compute->graphics generated mesh + depth lighting ----
    if (!w_filter || strstr("908_e2e_compute_to_gfx_mesh_depth", w_filter)) {
        id<MTLBuffer> vbuf = [dev newBufferWithLength:6 * 32 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = make_cpso_w25(dev, lib, @"cs_gen_mesh_w25");
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_gen_mesh_w25"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w25"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08, 0.08, 0.14, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:vbuf offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(6, 1, 1) threadsPerThreadgroup:MTLSizeMake(6, 1, 1)];
        [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:rpso]; [re setDepthStencilState:dss];
        [re setVertexBuffer:vbuf offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "908_e2e_compute_to_gfx_mesh_depth", rt, (uint32_t)W, (uint32_t)H);
    }

#undef RUN_FSQ_W25
}
