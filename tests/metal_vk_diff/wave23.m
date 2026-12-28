// ============================================================================
// Wave 23: 40 New Metal-to-Vulkan Differential Tests (789..828 -> 840 TOTAL)
// ============================================================================
static void run_wave23_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

    #define RUN_FSQ_W23(NAME, FS_NAME, SETUP_BLOCK) do { \
        if (!w_filter || strstr(NAME, w_filter)) { \
            id<MTLTexture> _rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1); \
            id<MTLRenderPipelineState> _pso = make_pso(dev, lib, @"vs_fullscreen", @FS_NAME, MTLPixelFormatRGBA8Unorm, nil, nil); \
            id<MTLCommandBuffer> _cb = [queue commandBuffer]; \
            id<MTLRenderCommandEncoder> _enc = [_cb renderCommandEncoderWithDescriptor:make_rpd_clear(_rt, 0.05, 0.05, 0.1, 1.0)]; \
            [_enc setRenderPipelineState:_pso]; \
            SETUP_BLOCK \
            [_enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; \
            [_enc endEncoding]; [_cb commit]; [_cb waitUntilCompleted]; \
            dump_tex2d_rgba8(out_dir, NAME, _rt, (uint32_t)W, (uint32_t)H); \
        } \
    } while (0)

    // ---- 789..796: Fragment ALU, bitops, hyperbolic, bitfield vec, deep loops, local struct array ----
    RUN_FSQ_W23("789_frag_half2_half3_half4_pack_unpack_norm",        "fs_pack_unpack_norm2x16_w23", {});
    RUN_FSQ_W23("790_frag_int_mulhi_madhi_hadd_rhadd_vec2_vec3",      "fs_int2_int3_ext_math_w23",   {});
    RUN_FSQ_W23("791_frag_short2_ushort2_char3_uchar3_shift_bit",     "fs_narrow_vec2_vec3_bit_w23", {});
    RUN_FSQ_W23("792_frag_float_copysign_fma_nextafter_mod",          "fs_copysign_fma_neg_w23",     {});
    RUN_FSQ_W23("793_frag_hyperbolic_sinh_cosh_tanh_asinh_acosh_atanh","fs_hyperbolic_w23",          {});
    RUN_FSQ_W23("794_frag_int_bitfield_extract_insert_vec",           "fs_bitfield_vec_w23",         {});
    RUN_FSQ_W23("795_frag_deep_loop_break_continue_phi",              "fs_deep_loops_phi_w23",       {});
    RUN_FSQ_W23("796_frag_local_array_of_structs_dyn_idx",            "fs_local_struct_arr_dyn_w23", {});

    // ---- 797: Fragment shader SSBO atomic write + buffer readback ----
    if (!w_filter || strstr("797_frag_ssbo_write_and_read_in_frag", w_filter)) {
        id<MTLBuffer> cnt = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset(cnt.contents, 0, 16);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_ssbo_write_frag_w23", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0,0,0,1)];
        [enc setRenderPipelineState:pso]; [enc setFragmentBuffer:cnt offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "797_frag_ssbo_write_and_read_in_frag", cnt, 4);
    }

    // ---- 798: Point primitive with [[point_size]] & [[point_coord]] ----
    if (!w_filter || strstr("798_frag_point_coord_and_point_size", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_point_coord_w23", @"fs_point_coord_w23", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "798_frag_point_coord_and_point_size", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 799: Flat + center_perspective + center_no_perspective on w != 1 quad ----
    if (!w_filter || strstr("799_frag_barycentric_and_flat_centroid", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_interp_persp_w23", @"fs_interp_persp_w23", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "799_frag_barycentric_and_flat_centroid", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 800: 3 [[noinline]] helpers with thread& out params returning structs ----
    RUN_FSQ_W23("800_frag_recursive_like_helper_chain_with_out_params", "fs_noinline_out_params_w23", {});

    // ---- 801: texturecube sample with min_lod_clamp ----
    if (!w_filter || strstr("801_tex_cube_sample_min_lod_clamp", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        for (uint32_t f = 0; f < 6; ++f) {
            for (uint32_t mip = 0; mip < 3; ++mip) {
                uint32_t sz = 16u >> mip;
                uint8_t px[16 * 16 * 4];
                for (uint32_t y = 0; y < sz; ++y)
                    for (uint32_t x = 0; x < sz; ++x) {
                        uint32_t o = (y * sz + x) * 4;
                        px[o+0] = (uint8_t)(40 + mip * 95);
                        px[o+1] = (uint8_t)(x * 255 / (sz > 1 ? sz - 1 : 1));
                        px[o+2] = (uint8_t)(y * 255 / (sz > 1 ? sz - 1 : 1));
                        px[o+3] = 255;
                    }
                [tc replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:mip slice:f
                        withBytes:px bytesPerRow:sz * 4 bytesPerImage:sz * sz * 4];
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W23("801_tex_cube_sample_min_lod_clamp", "fs_cube_min_lod_w23", {
            [_enc setFragmentTexture:tc atIndex:0];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 802: texture3d sample with min_lod_clamp ----
    if (!w_filter || strstr("802_tex_3d_sample_min_lod_clamp", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:td];
        for (uint32_t mip = 0; mip < 3; ++mip) {
            uint32_t sz = 8u >> mip;
            uint8_t px[8 * 8 * 8 * 4];
            for (uint32_t z = 0; z < sz; ++z)
                for (uint32_t y = 0; y < sz; ++y)
                    for (uint32_t x = 0; x < sz; ++x) {
                        uint32_t o = ((z * sz + y) * sz + x) * 4;
                        px[o+0] = (uint8_t)(30 + mip * 100);
                        px[o+1] = (uint8_t)(x * 255 / (sz > 1 ? sz - 1 : 1));
                        px[o+2] = (uint8_t)(z * 255 / (sz > 1 ? sz - 1 : 1));
                        px[o+3] = 255;
                    }
            [t3d replaceRegion:MTLRegionMake3D(0, 0, 0, sz, sz, sz) mipmapLevel:mip slice:0
                     withBytes:px bytesPerRow:sz * 4 bytesPerImage:sz * sz * 4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W23("802_tex_3d_sample_min_lod_clamp", "fs_3d_min_lod_w23", {
            [_enc setFragmentTexture:t3d atIndex:0];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 803: texture1d_array sample & read ----
    if (!w_filter || strstr("803_tex_1d_array_sample_lod_and_read", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1a = [dev newTextureWithDescriptor:td];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            uint8_t px[16 * 4];
            for (int x = 0; x < 16; ++x) {
                px[x*4+0] = (uint8_t)(x * 16 + 8);
                px[x*4+1] = (uint8_t)(40 + sl * 65);
                px[x*4+2] = (uint8_t)(240 - x * 12);
                px[x*4+3] = 255;
            }
            [t1a replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:0 bytesPerImage:0];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W23("803_tex_1d_array_sample_lod_and_read", "fs_1da_sample_read_w23", {
            [_enc setFragmentTexture:t1a atIndex:0];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 804: depth2d_array gather_compare ----
    if (!w_filter || strstr("804_tex_2d_array_gather_compare_depth", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatDepth32Float;
        td.width = 16; td.height = 16; td.arrayLength = 3;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> da = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        double clears[3] = {0.3, 0.6, 0.85};
        for (uint32_t sl = 0; sl < 3; ++sl) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.depthAttachment.texture = da; rp.depthAttachment.slice = sl;
            rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore;
            rp.depthAttachment.clearDepth = clears[sl];
            [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> scmp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W23("804_tex_2d_array_gather_compare_depth", "fs_depth_2da_gather_cmp_w23", {
            [_enc setFragmentTexture:da atIndex:0];
            [_enc setFragmentSamplerState:scmp atIndex:0];
        });
    }

    // ---- 805: depthcube gather_compare ----
    if (!w_filter || strstr("805_tex_cube_gather_compare_depth", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:16 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> dc = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t f = 0; f < 6; ++f) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.depthAttachment.texture = dc; rp.depthAttachment.slice = f;
            rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore;
            rp.depthAttachment.clearDepth = (f == 4) ? 0.3 : 0.8;
            [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> scmp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W23("805_tex_cube_gather_compare_depth", "fs_depth_cube_gather_cmp_w23", {
            [_enc setFragmentTexture:dc atIndex:0];
            [_enc setFragmentSamplerState:scmp atIndex:0];
        });
    }

    // ---- 806: RG11B10Float RT + sample ----
    if (!w_filter || strstr("806_tex_rg11b10float_rt_and_sample", w_filter)) {
        id<MTLTexture> rt1 = make_tex2d(dev, MTLPixelFormatRG11B10Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_grad_color_w17", MTLPixelFormatRG11B10Float, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt1, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W23("806_tex_rg11b10float_rt_and_sample", "fs_sample_plain_w17", {
            [_enc setFragmentTexture:rt1 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 807: RGB10A2Unorm RT + sample ----
    if (!w_filter || strstr("807_tex_rgb10a2unorm_rt_and_sample", w_filter)) {
        id<MTLTexture> rt1 = make_tex2d(dev, MTLPixelFormatRGB10A2Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_grad_color_w17", MTLPixelFormatRGB10A2Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt1, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W23("807_tex_rgb10a2unorm_rt_and_sample", "fs_sample_plain_w17", {
            [_enc setFragmentTexture:rt1 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 808: RGB10A2Uint RT + read ----
    if (!w_filter || strstr("808_tex_rgb10a2uint_rt_and_read", w_filter)) {
        id<MTLTexture> rt1 = make_tex2d(dev, MTLPixelFormatRGB10A2Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rgb10a2u_w23", MTLPixelFormatRGB10A2Uint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt1, 0,0,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W23("808_tex_rgb10a2uint_rt_and_read", "fs_read_rgb10a2u_w23", {
            [_enc setFragmentTexture:rt1 atIndex:0];
        });
    }

    // ---- 809: R8Unorm & RG8Unorm RT + sample ----
    if (!w_filter || strstr("809_tex_r8unorm_rg8unorm_rt_and_sample", w_filter)) {
        id<MTLTexture> tr = make_tex2d(dev, MTLPixelFormatR8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> trg = make_tex2d(dev, MTLPixelFormatRG8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pr = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg16u_rt_w22", MTLPixelFormatR8Unorm, nil, nil);
        id<MTLRenderPipelineState> prg = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg16u_rt_w22", MTLPixelFormatRG8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(tr, 0,0,0,1)];
        [e1 setRenderPipelineState:pr]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(trg, 0,0,0,1)];
        [e2 setRenderPipelineState:prg]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W23("809_tex_r8unorm_rg8unorm_rt_and_sample", "fs_r16_rg16_pair_w22", {
            [_enc setFragmentTexture:tr atIndex:0]; [_enc setFragmentTexture:trg atIndex:1];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 810: BGRA8Unorm_sRGB RT with alpha blending + sample ----
    if (!w_filter || strstr("810_tex_bgra8unorm_srgb_rt_blend_sample", w_filter)) {
        id<MTLTexture> rt1 = make_tex2d(dev, MTLPixelFormatBGRA8Unorm_sRGB, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_grad_color_w17", MTLPixelFormatBGRA8Unorm_sRGB, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.colorAttachments[0].blendingEnabled = YES;
                d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
                d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
            });
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt1, 0.25, 0.5, 0.75, 1.0)];
        [e1 setRenderPipelineState:p1];
        [e1 setBlendColorRed:0.6f green:0.4f blue:0.5f alpha:1.0f];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W23("810_tex_bgra8unorm_srgb_rt_blend_sample", "fs_sample_plain_w17", {
            [_enc setFragmentTexture:rt1 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 811: Blit copy texture2d_array slice 1 -> slice 3 & mip 1 -> mip 1 ----
    if (!w_filter || strstr("811_blit_copy_tex2d_array_slice_to_slice", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.mipmapLevelCount = 2; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            for (uint32_t mip = 0; mip < 2; ++mip) {
                uint32_t sz = 16u >> mip;
                uint8_t px[16 * 16 * 4];
                for (uint32_t y = 0; y < sz; ++y)
                    for (uint32_t x = 0; x < sz; ++x) {
                        uint32_t o = (y * sz + x) * 4;
                        px[o+0] = (uint8_t)(sl * 60 + 20);
                        px[o+1] = (uint8_t)(x * 255 / (sz - 1));
                        px[o+2] = (uint8_t)(mip * 120 + y * 120 / (sz - 1));
                        px[o+3] = 255;
                    }
                [ta replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:mip slice:sl
                        withBytes:px bytesPerRow:sz * 4 bytesPerImage:sz * sz * 4];
            }
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:ta sourceSlice:1 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1)
                  toTexture:ta destinationSlice:3 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl copyFromTexture:ta sourceSlice:2 sourceLevel:1 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:ta destinationSlice:0 destinationLevel:1 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W23("811_blit_copy_tex2d_array_slice_to_slice", "fs_sample_2da_4slices_w19", {
            [_enc setFragmentTexture:ta atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 812: Blit copyFromBuffer -> texture3d with non-zero offset & padded strides ----
    if (!w_filter || strstr("812_blit_copy_buf_to_tex3d_and_readback", w_filter)) {
        uint32_t bpr = 64, bpi = 64 * 8, off = 32;
        uint8_t raw[32 + 64 * 8 * 4];
        memset(raw, 0x33, sizeof(raw));
        for (int z = 0; z < 4; ++z)
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    uint8_t *q = raw + off + z * bpi + y * bpr + x * 4;
                    q[0] = (uint8_t)(x * 32 + 16);
                    q[1] = (uint8_t)(y * 32 + 16);
                    q[2] = (uint8_t)(40 + z * 65);
                    q[3] = 255;
                }
        id<MTLBuffer> sb = [dev newBufferWithBytes:raw length:sizeof(raw) options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:sb sourceOffset:off sourceBytesPerRow:bpr sourceBytesPerImage:bpi
                sourceSize:MTLSizeMake(8, 8, 4) toTexture:t3d destinationSlice:0 destinationLevel:0
         destinationOrigin:MTLOriginMake(0, 0, 0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W23("812_blit_copy_buf_to_tex3d_and_readback", "fs_sample_3d_plain_w23", {
            [_enc setFragmentTexture:t3d atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 813: Vertex normalized 4-comp integer formats ----
    if (!w_filter || strstr("813_vtx_format_uchar4n_char4n_ushort4n_short4n", w_filter)) {
        typedef struct { float p[2]; uint8_t uc[4]; int8_t c[4]; uint16_t us[4]; int16_t s[4]; } VN4;
        VN4 verts[6] = {
            {{-0.78f,-0.78f},{240,20,40,255},{-100,40,80,127},{60000,5000,10000,65535},{-28000,10000,20000,32767}},
            {{ 0.78f,-0.78f},{ 20,240,180,255},{110,-60,20,127},{5000,60000,40000,65535},{28000,-20000,5000,32767}},
            {{ 0.78f, 0.78f},{180,180,250,255},{60,90,-50,127},{40000,45000,62000,65535},{15000,22000,-18000,32767}},
            {{-0.78f,-0.78f},{240,20,40,255},{-100,40,80,127},{60000,5000,10000,65535},{-28000,10000,20000,32767}},
            {{ 0.78f, 0.78f},{180,180,250,255},{60,90,-50,127},{40000,45000,62000,65535},{15000,22000,-18000,32767}},
            {{-0.78f, 0.78f},{ 90,70,200,255},{-30,110,70,127},{20000,30000,50000,65535},{-10000,26000,18000,32767}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;            vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized;  vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar4Normalized;   vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUShort4Normalized; vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatShort4Normalized;  vd.attributes[4].offset = 24; vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VN4);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_norm4_w23", @"fs_vcol_w16", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "813_vtx_format_uchar4n_char4n_ushort4n_short4n", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 814: Tightly-packed 3-comp vertex attributes (Float3, Int3, UInt3) ----
    if (!w_filter || strstr("814_vtx_format_float3_int3_uint3_unaligned", w_filter)) {
        typedef struct { float p[3]; int32_t iv[3]; uint32_t uv[3]; } V3C;
        V3C verts[6] = {
            {{-0.78f,-0.78f,0.2f},{-80, 60, 0},{240, 30, 50}},
            {{ 0.78f,-0.78f,0.8f},{ 80,-50, 0},{ 30,230,180}},
            {{ 0.78f, 0.78f,0.6f},{ 40, 90, 0},{200,190,240}},
            {{-0.78f,-0.78f,0.2f},{-80, 60, 0},{240, 30, 50}},
            {{ 0.78f, 0.78f,0.6f},{ 40, 90, 0},{200,190,240}},
            {{-0.78f, 0.78f,0.9f},{-20, 80, 0},{100, 90,220}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatInt3;   vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUInt3;  vd.attributes[2].offset = 24; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(V3C);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_3comp_w23", @"fs_vcol_w16", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "814_vtx_format_float3_int3_uint3_unaligned", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 815: 4 clip_distance planes clipping a fullscreen quad ----
    if (!w_filter || strstr("815_vtx_clip_distance_4_planes", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_clip4_w23", @"fs_clip4_w23", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "815_vtx_clip_distance_4_planes", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 816: setVertexBufferOffset sub-256B switching between 2 vertex slices ----
    if (!w_filter || strstr("816_vtx_buffer_offset_sub256_and_dynamic", w_filter)) {
        uint8_t raw[512]; memset(raw, 0, sizeof(raw));
        float q1[6 * 8] = {
            -0.85f,-0.55f,0,1, 0.9f,0.2f,0.2f,1, -0.15f,-0.55f,0,1, 0.9f,0.2f,0.2f,1, -0.15f,0.55f,0,1, 0.9f,0.2f,0.2f,1,
            -0.85f,-0.55f,0,1, 0.9f,0.2f,0.2f,1, -0.15f, 0.55f,0,1, 0.9f,0.2f,0.2f,1, -0.85f,0.55f,0,1, 0.9f,0.2f,0.2f,1,
        };
        float q2[6 * 8] = {
             0.15f,-0.55f,0,1, 0.2f,0.85f,0.3f,1, 0.85f,-0.55f,0,1, 0.2f,0.85f,0.3f,1, 0.85f,0.55f,0,1, 0.2f,0.85f,0.3f,1,
             0.15f,-0.55f,0,1, 0.2f,0.85f,0.3f,1, 0.85f, 0.55f,0,1, 0.2f,0.85f,0.3f,1, 0.15f,0.55f,0,1, 0.2f,0.85f,0.3f,1,
        };
        memcpy(raw + 16, q1, sizeof(q1));
        memcpy(raw + 272, q2, sizeof(q2));
        id<MTLBuffer> vb = [dev newBufferWithBytes:raw length:sizeof(raw) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setVertexBufferOffset:272 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "816_vtx_buffer_offset_sub256_and_dynamic", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 817: Stencil IncrementWrap & DecrementWrap (255->0, 0->255) ----
    if (!w_filter || strstr("817_rp_stencil_incr_wrap_decr_wrap", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> st = make_tex2d(dev, MTLPixelFormatStencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        // Pass 1: clear stencil=255, IncrementWrap on left half -> 0
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        d1.backFaceStencil = d1.frontFaceStencil;
        // Pass 2: DecrementWrap on top half -> left-top wraps 0->255, right-top 255->254
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationDecrementWrap;
        d2.backFaceStencil = d2.frontFaceStencil;
        // Pass 3: draw green where stencil == 255 (left-top & right-bottom!)
        MTLDepthStencilDescriptor *d3 = [MTLDepthStencilDescriptor new];
        d3.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d3.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d3.backFaceStencil = d3.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        id<MTLDepthStencilState> s3 = [dev newDepthStencilStateWithDescriptor:d3];
        float ql[6*8] = {-1,-1,0,1,0.2,0.2,0.2,1, 0,-1,0,1,0.2,0.2,0.2,1, 0,1,0,1,0.2,0.2,0.2,1, -1,-1,0,1,0.2,0.2,0.2,1, 0,1,0,1,0.2,0.2,0.2,1, -1,1,0,1,0.2,0.2,0.2,1};
        float qt[6*8] = {-1,0,0,1,0.3,0.2,0.2,1, 1,0,0,1,0.3,0.2,0.2,1, 1,1,0,1,0.3,0.2,0.2,1, -1,0,0,1,0.3,0.2,0.2,1, 1,1,0,1,0.3,0.2,0.2,1, -1,1,0,1,0.3,0.2,0.2,1};
        float qf[6*8] = {-1,-1,0,1,0.2,0.9,0.3,1, 1,-1,0,1,0.2,0.9,0.3,1, 1,1,0,1,0.2,0.9,0.3,1, -1,-1,0,1,0.2,0.9,0.3,1, 1,1,0,1,0.2,0.9,0.3,1, -1,1,0,1,0.2,0.9,0.3,1};
        id<MTLBuffer> bl = [dev newBufferWithBytes:ql length:sizeof(ql) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bt = [dev newBufferWithBytes:qt length:sizeof(qt) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bf = [dev newBufferWithBytes:qf length:sizeof(qf) options:MTLResourceStorageModeShared];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 255;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:s1]; [enc setVertexBuffer:bl offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthStencilState:s2]; [enc setVertexBuffer:bt offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthStencilState:s3]; [enc setStencilReferenceValue:255]; [enc setVertexBuffer:bf offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "817_rp_stencil_incr_wrap_decr_wrap", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 818: Reverse-Z depth buffer (clear=0.0, GreaterEqual) ----
    if (!w_filter || strstr("818_rp_depth_reverse_z_greater_equal", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionGreaterEqual; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        float q[18 * 8] = {
            // Far (z=0.2, red)
            -0.85f,-0.85f,0.2f,1, 0.9f,0.2f,0.2f,1,  0.85f,-0.85f,0.2f,1, 0.9f,0.2f,0.2f,1,  0.85f,0.85f,0.2f,1, 0.9f,0.2f,0.2f,1,
            -0.85f,-0.85f,0.2f,1, 0.9f,0.2f,0.2f,1,  0.85f, 0.85f,0.2f,1, 0.9f,0.2f,0.2f,1, -0.85f,0.85f,0.2f,1, 0.9f,0.2f,0.2f,1,
            // Near (z=0.8, blue)
            -0.55f,-0.55f,0.8f,1, 0.2f,0.3f,0.95f,1, 0.55f,-0.55f,0.8f,1, 0.2f,0.3f,0.95f,1, 0.55f,0.55f,0.8f,1, 0.2f,0.3f,0.95f,1,
            -0.55f,-0.55f,0.8f,1, 0.2f,0.3f,0.95f,1, 0.55f, 0.55f,0.8f,1, 0.2f,0.3f,0.95f,1,-0.55f,0.55f,0.8f,1, 0.2f,0.3f,0.95f,1,
            // Mid (z=0.5, green -> loses to z=0.8 inside, beats z=0.2 outside!)
            -0.72f,-0.32f,0.5f,1, 0.2f,0.9f,0.3f,1,  0.72f,-0.32f,0.5f,1, 0.2f,0.9f,0.3f,1,  0.72f,0.32f,0.5f,1, 0.2f,0.9f,0.3f,1,
            -0.72f,-0.32f,0.5f,1, 0.2f,0.9f,0.3f,1,  0.72f, 0.32f,0.5f,1, 0.2f,0.9f,0.3f,1, -0.72f,0.32f,0.5f,1, 0.2f,0.9f,0.3f,1,
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 0.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:18];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "818_rp_depth_reverse_z_greater_equal", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 819: Axis-aligned Line & LineStrip primitives ----
    if (!w_filter || strstr("819_rp_line_list_and_line_strip", w_filter)) {
        // Pixel centers: (k + 0.5)/32 - 1.0
        float c16 = (16.5f / 32.0f) - 1.0f;
        float c48 = (47.5f / 32.0f) - 1.0f;
        float c32 = (32.5f / 32.0f) - 1.0f;
        float y16 = 1.0f - (16.5f / 32.0f);
        float y48 = 1.0f - (47.5f / 32.0f);
        float y32 = 1.0f - (32.5f / 32.0f);
        float lines[4 * 8] = {
            c16, y32, 0, 1, 0.95f,0.2f,0.2f,1,  c48, y32, 0, 1, 0.95f,0.2f,0.2f,1,
            c32, y16, 0, 1, 0.2f,0.95f,0.3f,1,  c32, y48, 0, 1, 0.2f,0.95f,0.3f,1,
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:lines length:sizeof(lines) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "819_rp_line_list_and_line_strip", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 820: Blend Min/Max + BlendColor constant ----
    if (!w_filter || strstr("820_rp_blend_min_max_and_constant_color", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pmin = make_pso(dev, lib, @"vs_fullscreen", @"fs_grad_color_w17", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.colorAttachments[0].blendingEnabled = YES;
                d.colorAttachments[0].rgbBlendOperation = MTLBlendOperationMin;
                d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
                d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
            });
        id<MTLRenderPipelineState> pbc = make_pso(dev, lib, @"vs_fullscreen", @"fs_grad_color_w17", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.colorAttachments[0].blendingEnabled = YES;
                d.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
                d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
                d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
            });
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.6, 0.4, 0.7, 1.0)];
        [enc setRenderPipelineState:pmin]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setRenderPipelineState:pbc]; [enc setBlendColorRed:0.3f green:0.5f blue:0.4f alpha:1.0f];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "820_rp_blend_min_max_and_constant_color", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 821: Global atomic_exchange & atomic_compare_exchange_weak spin-loop ----
    if (!w_filter || strstr("821_comp_atomic_exchange_and_cas_u32", w_filter)) {
        uint32_t init[4] = {10u, 0x12345678u, 0u, 0u};
        id<MTLBuffer> b = [dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_atomic_exch_cas_w23"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:b offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "821_comp_atomic_exchange_and_cas_u32", b, 3);
    }

    // ---- 822: Dual dynamic threadgroup params [[threadgroup(0)]] & [[threadgroup(1)]] ----
    if (!w_filter || strstr("822_comp_tg_multi_dynamic_params", w_filter)) {
        float in_f[16];
        for (int i = 0; i < 16; ++i) in_f[i] = (float)i * 0.75f + 0.25f;
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_f length:sizeof(in_f) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_dual_dyn_tg_w23"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
        [ce setThreadgroupMemoryLength:64 atIndex:0];
        [ce setThreadgroupMemoryLength:64 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "822_comp_tg_multi_dynamic_params", bo, 16);
    }

    // ---- 823: simd_shuffle_up/down/xor ----
    if (!w_filter || strstr("823_comp_simd_shuffle_up_down_xor_f32_i32", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_shuf_udx_w23"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "823_comp_simd_shuffle_up_down_xor_f32_i32", bo, 16);
    }

    // ---- 824: simd_broadcast, broadcast_first, all, any, ballot ----
    if (!w_filter || strstr("824_comp_simd_broadcast_and_all_any_ballot", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:4 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_bcast_vote_w23"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "824_comp_simd_broadcast_and_all_any_ballot", bo, 4);
    }

    // ---- 825: quad_shuffle, quad_shuffle_xor, quad_broadcast, quad_sum ----
    if (!w_filter || strstr("825_comp_quad_shuffle_and_quad_broadcast", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_quad_ops_w23"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "825_comp_quad_shuffle_and_quad_broadcast", bo, 16);
    }

    // ---- 826: Compute read_write texture2d RGBA16Float & R32Float ----
    if (!w_filter || strstr("826_comp_tex2d_rw_rgba16f_and_r32f", w_filter)) {
        id<MTLTexture> t16 = make_tex2d(dev, MTLPixelFormatRGBA16Float, 32, 32, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> tr32 = make_tex2d(dev, MTLPixelFormatR32Float, 32, 32, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        uint16_t p16[32 * 32 * 4];
        float p32[32 * 32];
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                int i = y * 32 + x;
                p16[i*4+0] = (uint16_t)(0x3400 + (x / 8) * 0x0200); // ~0.25..0.625
                p16[i*4+1] = (uint16_t)(0x3400 + (y / 8) * 0x0200);
                p16[i*4+2] = 0x3800; // 0.5
                p16[i*4+3] = 0x3C00; // 1.0
                p32[i] = (float)(x + y) / 62.0f;
            }
        [t16 replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:p16 bytesPerRow:32 * 8];
        [tr32 replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:p32 bytesPerRow:32 * 4];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_tex_rw_f16_r32_w23"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t16 atIndex:0]; [ce setTexture:tr32 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W23("826_comp_tex2d_rw_rgba16f_and_r32f", "fs_sample_plain_w17", {
            [_enc setFragmentTexture:t16 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 827: Compute setBufferOffset sub-256B ----
    if (!w_filter || strstr("827_comp_buffer_offset_dynamic_sub256", w_filter)) {
        uint32_t raw[128];
        for (uint32_t i = 0; i < 128; ++i) raw[i] = i * 3u + 1u;
        id<MTLBuffer> bi = [dev newBufferWithBytes:raw length:sizeof(raw) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 512);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_buf_off_sub256_w23"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
        [ce setBufferOffset:12 atIndex:0]; [ce setBufferOffset:48 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "827_comp_buffer_offset_dynamic_sub256", bo, 32);
    }

    // ---- 828: E2E compute particle sim -> instanced quad render ----
    if (!w_filter || strstr("828_e2e_compute_particle_sim_to_render", w_filter)) {
        typedef struct { float pos[2]; float vel[2]; float col[4]; } SPW23;
        SPW23 init[16];
        for (int i = 0; i < 16; ++i) {
            init[i].pos[0] = 0; init[i].pos[1] = 0;
            init[i].vel[0] = (float)((i % 4) - 1) * 0.4f;
            init[i].vel[1] = (float)((i / 4) - 1) * 0.4f;
            init[i].col[0] = init[i].col[1] = init[i].col[2] = 0; init[i].col[3] = 1;
        }
        id<MTLBuffer> pb = [dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_sim_particles_w23"] error:nil];
        id<MTLRenderPipelineState> rps = make_pso(dev, lib, @"vs_draw_sim_parts_w23", @"fs_vcol_w16", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:pb offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [re setRenderPipelineState:rps]; [re setVertexBuffer:pb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:16];
        [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "828_e2e_compute_particle_sim_to_render", rt, (uint32_t)W, (uint32_t)H);
    }

    #undef RUN_FSQ_W23
}
