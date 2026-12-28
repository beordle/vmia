// Wave 9 differential tests (Tests 229..268, +40 subtests -> 280 total).
// Included by tests/metal_vk_diff/runner.m.

static void run_fs_simple_w9(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *tname, NSString *vs_name, NSString *fs_name) {
    id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, vs_name, fs_name,
                                                 MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
    if (!pso || !rt) return;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.1, 0.15, 0.2, 1.0)];
    [enc setRenderPipelineState:pso];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
    dump_tex2d_rgba8(out_dir, tname, rt, W, H);
}

static void run_wave9_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                            const char *out_dir, const char *filter) {
    NSError *err = nil;
    #define WANT9(name) (!filter || strncmp((name), filter, strlen(filter)) == 0)

    // ---- 229..237: Fragment CFG, struct refs, half/subword, non-square mat, atan2/ldexp, dyn vec, discard in loop ----
    if (WANT9("229_frag_switch_fallthrough_default"))
        run_fs_simple_w9(dev, queue, lib, out_dir, "229_frag_switch_fallthrough_default", @"vs_fullscreen", @"fs_switch_fallthrough_w9");
    if (WANT9("230_frag_nested_loop_break_continue"))
        run_fs_simple_w9(dev, queue, lib, out_dir, "230_frag_nested_loop_break_continue", @"vs_fullscreen", @"fs_nested_loop_bc_w9");
    if (WANT9("231_frag_struct_pass_by_ref"))
        run_fs_simple_w9(dev, queue, lib, out_dir, "231_frag_struct_pass_by_ref", @"vs_fullscreen", @"fs_struct_ref_w9");
    if (WANT9("232_frag_half_vec_ops_clamp_mix"))
        run_fs_simple_w9(dev, queue, lib, out_dir, "232_frag_half_vec_ops_clamp_mix", @"vs_fullscreen", @"fs_half_vec_ops_w9");
    if (WANT9("233_frag_short_ushort_char_arith"))
        run_fs_simple_w9(dev, queue, lib, out_dir, "233_frag_short_ushort_char_arith", @"vs_fullscreen", @"fs_subword_frag_w9");
    if (WANT9("234_frag_mat2x3_mat3x2_mat3x4_ops"))
        run_fs_simple_w9(dev, queue, lib, out_dir, "234_frag_mat2x3_mat3x2_mat3x4_ops", @"vs_fullscreen", @"fs_nonsq_mat_w9");
    if (WANT9("235_frag_atan2_ldexp_frexp_fract"))
        run_fs_simple_w9(dev, queue, lib, out_dir, "235_frag_atan2_ldexp_frexp_fract", @"vs_fullscreen", @"fs_atan2_ldexp_w9");
    if (WANT9("236_frag_vec_swizzle_dynamic_write"))
        run_fs_simple_w9(dev, queue, lib, out_dir, "236_frag_vec_swizzle_dynamic_write", @"vs_fullscreen", @"fs_dyn_vec_arr_w9");
    if (WANT9("237_frag_discard_inside_loop"))
        run_fs_simple_w9(dev, queue, lib, out_dir, "237_frag_discard_inside_loop", @"vs_fullscreen", @"fs_discard_loop_w9");

    // ---- 238: [[front_facing]] + [[position]] FragCoord ----
    if (WANT9("238_frag_front_facing_and_coord")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_two_tri_winding_w9", @"fs_front_facing_w9",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [enc setRenderPipelineState:pso];
            [enc setFrontFacingWinding:MTLWindingCounterClockwise];
            [enc setCullMode:MTLCullModeNone];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "238_frag_front_facing_and_coord", rt, W, H);
        }
    }

    // ---- 239: texture2d_array.gather with offset ----
    if (WANT9("239_tex_2d_array_gather_offset")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t px[16 * 16 * 4];
        for (int sl = 0; sl < 3; ++sl) {
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    int o = (y * 16 + x) * 4;
                    px[o+0] = (uint8_t)((x * 16 + sl * 40) & 255);
                    px[o+1] = (uint8_t)((y * 16 + sl * 60) & 255);
                    px[o+2] = (uint8_t)(80 + sl * 70);
                    px[o+3] = 255;
                }
            [tex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:(NSUInteger)sl withBytes:px bytesPerRow:16*4 bytesPerImage:sizeof(px)];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_2da_gather_off_w9", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && tex && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:tex atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "239_tex_2d_array_gather_offset", rt, W, H);
        }
    }

    // ---- 240: texturecube.gather with component::g / component::b ----
    if (WANT9("240_tex_cube_gather_component")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t px[16 * 16 * 4];
        for (int f = 0; f < 6; ++f) {
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    int o = (y * 16 + x) * 4;
                    px[o+0] = (uint8_t)(30 + f * 35);
                    px[o+1] = (uint8_t)((x * 15 + f * 20) & 255);
                    px[o+2] = (uint8_t)((y * 15 + (5 - f) * 20) & 255);
                    px[o+3] = 255;
                }
            [tex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:(NSUInteger)f withBytes:px bytesPerRow:16*4 bytesPerImage:sizeof(px)];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_cube_gather_g_w9", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && tex && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:tex atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "240_tex_cube_gather_component", rt, W, H);
        }
    }

    // ---- 241: texture2d.sample with min_lod_clamp ----
    if (WANT9("241_tex_2d_sample_min_lod_clamp")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        const uint8_t mip_cols[4][3] = {{230, 50, 50}, {50, 220, 60}, {60, 80, 235}, {230, 210, 40}};
        for (int m = 0; m < 4; ++m) {
            int sz = 32 >> m;
            uint8_t *buf = (uint8_t *)malloc((size_t)(sz * sz * 4));
            for (int i = 0; i < sz * sz; ++i) {
                buf[i*4+0] = mip_cols[m][0]; buf[i*4+1] = mip_cols[m][1]; buf[i*4+2] = mip_cols[m][2]; buf[i*4+3] = 255;
            }
            [tex replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)sz, (NSUInteger)sz) mipmapLevel:(NSUInteger)m withBytes:buf bytesPerRow:(NSUInteger)(sz*4)];
            free(buf);
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_min_lod_w9", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && tex && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:tex atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "241_tex_2d_sample_min_lod_clamp", rt, W, H);
        }
    }

    // ---- 242: texture2d.read explicit mip levels 0..3 ----
    if (WANT9("242_tex_2d_read_mip_levels")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        for (int m = 0; m < 4; ++m) {
            int sz = 32 >> m;
            uint8_t *buf = (uint8_t *)malloc((size_t)(sz * sz * 4));
            for (int y = 0; y < sz; ++y)
                for (int x = 0; x < sz; ++x) {
                    int o = (y * sz + x) * 4;
                    buf[o+0] = (uint8_t)(40 + m * 60);
                    buf[o+1] = (uint8_t)((x * 255) / (sz > 1 ? sz - 1 : 1));
                    buf[o+2] = (uint8_t)((y * 255) / (sz > 1 ? sz - 1 : 1));
                    buf[o+3] = 255;
                }
            [tex replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)sz, (NSUInteger)sz) mipmapLevel:(NSUInteger)m withBytes:buf bytesPerRow:(NSUInteger)(sz*4)];
            free(buf);
        }
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_mip_levels_w9", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && tex) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:tex atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "242_tex_2d_read_mip_levels", rt, W, H);
        }
    }

    // ---- 243: texture2d_array render to 4 slices + read(px, slice, 0) ----
    if (WANT9("243_tex_2d_array_read_write_rt")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 4;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:td];
        id<MTLRenderPipelineState> pso_fill = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_fill_slice_w9", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> pso_vis = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_2da_slices_w9", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (arr && pso_fill && pso_vis && rt) {
            const float tints[4][4] = {{0.9f, 0.2f, 0.2f, 1}, {0.2f, 0.9f, 0.3f, 1}, {0.2f, 0.3f, 0.95f, 1}, {0.85f, 0.8f, 0.2f, 1}};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (int sl = 0; sl < 4; ++sl) {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = arr;
                rp.colorAttachments[0].slice = (NSUInteger)sl;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                [e setRenderPipelineState:pso_fill];
                [e setFragmentBytes:tints[sl] length:16 atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e endEncoding];
            }
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:pso_vis];
            [e2 setFragmentTexture:arr atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "243_tex_2d_array_read_write_rt", rt, W, H);
        }
    }

    // ---- 244: texture3d.read explicit lod 0 and 1 ----
    if (WANT9("244_tex_3d_read_explicit_lod")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 2;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        for (int m = 0; m < 2; ++m) {
            int sz = 8 >> m;
            uint8_t *buf = (uint8_t *)malloc((size_t)(sz * sz * sz * 4));
            for (int z = 0; z < sz; ++z)
                for (int y = 0; y < sz; ++y)
                    for (int x = 0; x < sz; ++x) {
                        int o = ((z * sz + y) * sz + x) * 4;
                        buf[o+0] = (uint8_t)(m == 0 ? (x * 32) : (255 - x * 60));
                        buf[o+1] = (uint8_t)(y * (m == 0 ? 32 : 60));
                        buf[o+2] = (uint8_t)(z * (m == 0 ? 32 : 60));
                        buf[o+3] = 255;
                    }
            [tex replaceRegion:MTLRegionMake3D(0, 0, 0, (NSUInteger)sz, (NSUInteger)sz, (NSUInteger)sz)
                   mipmapLevel:(NSUInteger)m slice:0 withBytes:buf bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
            free(buf);
        }
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_3d_lod_w9", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && tex) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:tex atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "244_tex_3d_read_explicit_lod", rt, W, H);
        }
    }

    // ---- 245: RGBA8Sint RT write & read ----
    if (WANT9("245_tex_rgba8sint_rt_read")) {
        id<MTLTexture> rt_s = make_tex2d(dev, MTLPixelFormatRGBA8Sint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_rgba8sint_w9", MTLPixelFormatRGBA8Sint, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> pso2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_rgba8sint_w9", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (rt_s && rt && pso1 && pso2) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt_s, 0, 0, 0, 0)];
            [e1 setRenderPipelineState:pso1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:pso2]; [e2 setFragmentTexture:rt_s atIndex:0]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "245_tex_rgba8sint_rt_read", rt, W, H);
        }
    }

    // ---- 246: RG16Uint RT write & read ----
    if (WANT9("246_tex_rg16uint_rt_read")) {
        id<MTLTexture> rt_u = make_tex2d(dev, MTLPixelFormatRG16Uint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_rg16uint_w9", MTLPixelFormatRG16Uint, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> pso2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_rg16uint_w9", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (rt_u && rt && pso1 && pso2) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt_u, 0, 0, 0, 0)];
            [e1 setRenderPipelineState:pso1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:pso2]; [e2 setFragmentTexture:rt_u atIndex:0]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "246_tex_rg16uint_rt_read", rt, W, H);
        }
    }

    // ---- 247: BGRA8Unorm viewed as BGRA8Unorm_sRGB ----
    if (WANT9("247_tex_bgra8unorm_srgb_view")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> base = [dev newTextureWithDescriptor:td];
        uint8_t px[32 * 32 * 4];
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                int o = (y * 32 + x) * 4;
                px[o+0] = (uint8_t)(40 + y * 6);  // B
                px[o+1] = (uint8_t)(128);          // G
                px[o+2] = (uint8_t)(30 + x * 7);  // R
                px[o+3] = 255;
            }
        [base replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:px bytesPerRow:32*4];
        id<MTLTexture> view = [base newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_plain", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (view && pso && rt && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:view atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "247_tex_bgra8unorm_srgb_view", rt, W, H);
        }
    }

    // ---- 248: Texture view with Zero/One swizzle channels ----
    if (WANT9("248_tex_swizzle_rgba_01_view")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> base = [dev newTextureWithDescriptor:td];
        uint8_t px[32 * 32 * 4];
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                int o = (y * 32 + x) * 4;
                px[o+0] = (uint8_t)(x * 8);
                px[o+1] = (uint8_t)(y * 8);
                px[o+2] = (uint8_t)(220 - x * 6);
                px[o+3] = 255;
            }
        [base replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:px bytesPerRow:32*4];
        MTLTextureSwizzleChannels swz = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleZero, MTLTextureSwizzleRed, MTLTextureSwizzleOne);
        id<MTLTexture> view = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                          levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:swz];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_plain", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (view && pso && rt && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:view atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "248_tex_swizzle_rgba_01_view", rt, W, H);
        }
    }

    // ---- 249: Per-channel colorWriteMask (Red / Green / Blue) ----
    if (WANT9("249_rp_color_write_mask_channels")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLColorWriteMask masks[3] = { MTLColorWriteMaskRed, MTLColorWriteMaskGreen, MTLColorWriteMaskBlue };
        id<MTLRenderPipelineState> psos[3];
        for (int i = 0; i < 3; ++i) {
            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
            rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
            rpd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w8"];
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            rpd.colorAttachments[0].writeMask = masks[i];
            psos[i] = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        }
        if (rt && psos[0] && psos[1] && psos[2]) {
            const float cols[3][4] = {{0.85f, 0.99f, 0.99f, 1.0f}, {0.99f, 0.65f, 0.99f, 1.0f}, {0.99f, 0.99f, 0.45f, 1.0f}};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.2, 0.3, 0.4, 1.0)];
            for (int i = 0; i < 3; ++i) {
                MTLScissorRect sc = {(NSUInteger)(i * 16), 8, 32, 48};
                [enc setScissorRect:sc];
                [enc setRenderPipelineState:psos[i]];
                [enc setFragmentBytes:cols[i] length:16 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "249_rp_color_write_mask_channels", rt, W, H);
        }
    }

    // ---- 250: Multiplicative & screen blend (DstColor / OneMinusDstColor) ----
    if (WANT9("250_rp_blend_src_alpha_dst_color")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rpd1.fragmentFunction = [lib newFunctionWithName:@"fs_color_uv"];
        rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd1.colorAttachments[0].blendingEnabled = YES;
        rpd1.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorDestinationColor;
        rpd1.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceColor;
        rpd1.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        rpd1.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        rpd1.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];
        if (rt && pso1) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.7, 0.5, 0.8, 1.0)];
            [enc setRenderPipelineState:pso1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "250_rp_blend_src_alpha_dst_color", rt, W, H);
        }
    }

    // ---- 251: Stencil readMask / writeMask + Invert / IncrementWrap ----
    if (WANT9("251_rp_stencil_mask_read_write")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w8"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        rpd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        MTLDepthStencilDescriptor *dsd1 = [MTLDepthStencilDescriptor new];
        dsd1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsd1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationInvert;
        dsd1.frontFaceStencil.writeMask = 0x33;
        dsd1.backFaceStencil = dsd1.frontFaceStencil;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:dsd1];
        MTLDepthStencilDescriptor *dsd2 = [MTLDepthStencilDescriptor new];
        dsd2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dsd2.frontFaceStencil.readMask = 0x0F;
        dsd2.backFaceStencil = dsd2.frontFaceStencil;
        id<MTLDepthStencilState> dss2 = [dev newDepthStencilStateWithDescriptor:dsd2];
        if (rt && ds && pso && dss1 && dss2) {
            float c1[4] = {0.2f, 0.3f, 0.7f, 1.0f};
            float c2[4] = {0.9f, 0.75f, 0.2f, 1.0f};
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.1, 0.1, 0.15, 1.0);
            rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 0x05;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            // Invert bits 0x33 of 0x05 -> 0x36 (low nibble = 0x06) inside left half
            [enc setScissorRect:(MTLScissorRect){0, 0, 32, 64}];
            [enc setDepthStencilState:dss1]; [enc setFragmentBytes:c1 length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            // Test (stencil & 0x0F) == (0xF6 & 0x0F) == 0x06 across full screen -> only left half passes!
            [enc setScissorRect:(MTLScissorRect){0, 0, 64, 64}];
            [enc setDepthStencilState:dss2]; [enc setStencilReferenceValue:0xF6];
            [enc setFragmentBytes:c2 length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "251_rp_stencil_mask_read_write", rt, W, H);
        }
    }

    // ---- 252: Reverse-Z depth buffer (clearDepth = 0.0, CompareFunctionGreater) ----
    if (WANT9("252_rp_depth_reverse_z_greater")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dp = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, vd);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionGreater;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        if (rt && dp && pso && dss) {
            typedef struct { float p[4]; float c[4]; } MV;
            // Near quad at z=0.8 (drawn first), far quad at z=0.3 (drawn second -> must lose to z=0.8 in reverse-Z!)
            MV q_near[6] = {
                {{-0.6f,-0.6f,0.8f,1},{0.9f,0.25f,0.2f,1}}, {{ 0.4f,-0.6f,0.8f,1},{0.9f,0.25f,0.2f,1}}, {{ 0.4f, 0.4f,0.8f,1},{0.9f,0.25f,0.2f,1}},
                {{-0.6f,-0.6f,0.8f,1},{0.9f,0.25f,0.2f,1}}, {{ 0.4f, 0.4f,0.8f,1},{0.9f,0.25f,0.2f,1}}, {{-0.6f, 0.4f,0.8f,1},{0.9f,0.25f,0.2f,1}},
            };
            MV q_far[6] = {
                {{-0.2f,-0.2f,0.3f,1},{0.2f,0.85f,0.35f,1}}, {{ 0.8f,-0.2f,0.3f,1},{0.2f,0.85f,0.35f,1}}, {{ 0.8f, 0.8f,0.3f,1},{0.2f,0.85f,0.35f,1}},
                {{-0.2f,-0.2f,0.3f,1},{0.2f,0.85f,0.35f,1}}, {{ 0.8f, 0.8f,0.3f,1},{0.2f,0.85f,0.35f,1}}, {{-0.2f, 0.8f,0.3f,1},{0.2f,0.85f,0.35f,1}},
            };
            id<MTLBuffer> b1 = [dev newBufferWithBytes:q_near length:sizeof(q_near) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b2 = [dev newBufferWithBytes:q_far length:sizeof(q_far) options:MTLResourceStorageModeShared];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08, 0.08, 0.15, 1.0);
            rp.depthAttachment.texture = dp; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 0.0;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
            [enc setVertexBuffer:b1 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setVertexBuffer:b2 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "252_rp_depth_reverse_z_greater", rt, W, H);
        }
    }

    // ---- 253: TriangleStrip with 0xFFFF primitive restart ----
    if (WANT9("253_rp_triangle_fan_strip_restart")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        if (rt && pso) {
            typedef struct { float p[4]; float c[4]; } MV;
            MV verts[8] = {
                {{-0.8f,-0.7f,0,1},{0.9f,0.2f,0.2f,1}}, {{-0.2f,-0.7f,0,1},{0.9f,0.2f,0.2f,1}},
                {{-0.8f,-0.1f,0,1},{0.9f,0.5f,0.2f,1}}, {{-0.2f,-0.1f,0,1},{0.9f,0.5f,0.2f,1}},
                {{ 0.2f, 0.1f,0,1},{0.2f,0.8f,0.9f,1}}, {{ 0.8f, 0.1f,0,1},{0.2f,0.8f,0.9f,1}},
                {{ 0.2f, 0.7f,0,1},{0.2f,0.4f,0.9f,1}}, {{ 0.8f, 0.7f,0,1},{0.2f,0.4f,0.9f,1}},
            };
            uint16_t idx[9] = { 0, 1, 2, 3, 0xFFFF, 4, 5, 6, 7 };
            id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [enc setRenderPipelineState:pso];
            [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "253_rp_triangle_fan_strip_restart", rt, W, H);
        }
    }

    // ---- 254: Packed/normalized vertex attribute formats ----
    if (WANT9("254_vtx_attrib_formats_snorm_half")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatShort2Normalized;  vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUShort2Normalized; vd.attributes[1].offset = 4;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatHalf2;             vd.attributes[2].offset = 8;  vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUChar4Normalized;  vd.attributes[3].offset = 12; vd.attributes[3].bufferIndex = 0;
        vd.layouts[0].stride = 16; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_packed_vfmt_w9"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_uv_w9"];
        rpd.vertexDescriptor = vd;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            typedef struct { int16_t px, py; uint16_t ux, uy; uint16_t hx, hy; uint8_t r, g, b, a; } PV;
            // IEEE-754 float16: 0.25=0x3400, 0.5=0x3800, 0.75=0x3A00, 1.0=0x3C00
            PV v[6] = {
                {-26214,-26214,     0,     0, 0x3400, 0x3800, 220,  40,  40, 255},
                { 26214,-26214, 65535,     0, 0x3C00, 0x3400,  40, 220,  60, 255},
                { 26214, 26214, 65535, 65535, 0x3A00, 0x3C00,  50,  80, 230, 255},
                {-26214,-26214,     0,     0, 0x3400, 0x3800, 220,  40,  40, 255},
                { 26214, 26214, 65535, 65535, 0x3A00, 0x3C00,  50,  80, 230, 255},
                {-26214, 26214,     0, 65535, 0x3800, 0x3A00, 220, 200,  40, 255},
            };
            id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "254_vtx_attrib_formats_snorm_half", rt, W, H);
        }
    }

    // ---- 255: drawPrimitives with baseInstance ----
    if (WANT9("255_vtx_base_instance_offset")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_base_inst_w9", @"fs_vcol_uv_w9", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (rt && pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [enc setRenderPipelineState:pso];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4 baseInstance:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "255_vtx_base_instance_offset", rt, W, H);
        }
    }

    // ---- 256: Multi viewport + scissor rect in single pass ----
    if (WANT9("256_rp_scissor_multi_rect_clear")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_color_uv", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (rt && pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.08, 0.08, 0.12, 1.0)];
            [enc setRenderPipelineState:pso];
            for (int qy = 0; qy < 2; ++qy) {
                for (int qx = 0; qx < 2; ++qx) {
                    MTLViewport vp = { qx * 32.0, qy * 32.0, 32.0, 32.0, 0.0, 1.0 };
                    MTLScissorRect sc = { (NSUInteger)(qx * 32 + 4), (NSUInteger)(qy * 32 + 4), 24, 24 };
                    [enc setViewport:vp]; [enc setScissorRect:sc];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                }
            }
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "256_rp_scissor_multi_rect_clear", rt, W, H);
        }
    }

    // ---- 257: SIMD prefix sum (inclusive/exclusive) + sum/min/max ----
    if (WANT9("257_comp_simd_prefix_sum_incl_excl")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_simd_prefix_w9"];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
        id<MTLBuffer> outb = [dev newBufferWithLength:32 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        if (cps && outb) {
            memset(outb.contents, 0, 32 * sizeof(uint32_t));
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps]; [enc setBuffer:outb offset:0 atIndex:0];
            [enc dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "257_comp_simd_prefix_sum_incl_excl", outb, 32);
        }
    }

    // ---- 258: SIMD vote / broadcast / shuffle_xor ----
    if (WANT9("258_comp_simd_ballot_any_all_broad")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_simd_vote_broad_w9"];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
        id<MTLBuffer> outb = [dev newBufferWithLength:32 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        if (cps && outb) {
            memset(outb.contents, 0, 32 * sizeof(uint32_t));
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps]; [enc setBuffer:outb offset:0 atIndex:0];
            [enc dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "258_comp_simd_ballot_any_all_broad", outb, 32);
        }
    }

    // ---- 259: atomic_exchange + CAS loop ----
    if (WANT9("259_comp_atomic_exchange_cas_loop")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_atomic_exch_cas_w9"];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
        uint32_t init_st[33];
        init_st[0] = 0x3F800000u; // 1.0f
        for (uint32_t i = 0; i < 32; ++i) init_st[1 + i] = 100u + i;
        id<MTLBuffer> stb = [dev newBufferWithBytes:init_st length:sizeof(init_st) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:32 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        if (cps && stb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps];
            [enc setBuffer:stb offset:0 atIndex:0]; [enc setBuffer:outb offset:0 atIndex:1];
            [enc dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            uint32_t res[65];
            memcpy(res, stb.contents, 33 * sizeof(uint32_t));
            memcpy(res + 33, outb.contents, 32 * sizeof(uint32_t));
            id<MTLBuffer> comb = [dev newBufferWithBytes:res length:sizeof(res) options:MTLResourceStorageModeShared];
            dump_buf_u32(out_dir, "259_comp_atomic_exchange_cas_loop", comb, 65);
        }
    }

    // ---- 260: Simultaneous threadgroup + device atomics ----
    if (WANT9("260_comp_atomic_tg_and_device_mix")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_atomic_tg_dev_w9"];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
        uint32_t in_d[128];
        for (uint32_t i = 0; i < 128; ++i) in_d[i] = (i * 5u + 3u) & 7u;
        id<MTLBuffer> inb = [dev newBufferWithBytes:in_d length:sizeof(in_d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:8 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        if (cps && inb && outb) {
            memset(outb.contents, 0, 8 * sizeof(uint32_t));
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps];
            [enc setBuffer:inb offset:0 atIndex:0]; [enc setBuffer:outb offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "260_comp_atomic_tg_and_device_mix", outb, 8);
        }
    }

    // ---- 261: 64-bit integer compute ----
    if (WANT9("261_comp_int64_bitops_mul_shift")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_int64_ops_w9"];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
        uint32_t in_d[64];
        for (uint32_t i = 0; i < 64; ++i) in_d[i] = (i + 1u) * 0x01020305u;
        id<MTLBuffer> inb = [dev newBufferWithBytes:in_d length:sizeof(in_d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        if (cps && inb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps];
            [enc setBuffer:inb offset:0 atIndex:0]; [enc setBuffer:outb offset:0 atIndex:1];
            [enc dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "261_comp_int64_bitops_mul_shift", outb, 64);
        }
    }

    // ---- 262: Signed & unsigned extract_bits / insert_bits ----
    if (WANT9("262_comp_bitfield_insert_extract_s")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_bitfield_sext_ins_w9"];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
        uint32_t in_d[32];
        for (uint32_t i = 0; i < 32; ++i) in_d[i] = 0xA55A0000u ^ (i * 0x13579BDFu);
        id<MTLBuffer> inb = [dev newBufferWithBytes:in_d length:sizeof(in_d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:32 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        if (cps && inb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps];
            [enc setBuffer:inb offset:0 atIndex:0]; [enc setBuffer:outb offset:0 atIndex:1];
            [enc dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "262_comp_bitfield_insert_extract_s", outb, 32);
        }
    }

    // ---- 263: Float specials (NaN, Inf, -0.0, copysign, fma) ----
    if (WANT9("263_comp_float_specials_nan_inf")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_float_specials_w9"];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
        float in_f[16] = { 0.0f, -0.0f, 1.0f, -1.0f, 2.5f, -3.25f, INFINITY, -INFINITY, NAN, -NAN, 0.5f, -0.5f, 10.0f, -10.0f, 0.125f, -0.125f };
        id<MTLBuffer> inb = [dev newBufferWithBytes:in_f length:sizeof(in_f) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:16 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        if (cps && inb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps];
            [enc setBuffer:inb offset:0 atIndex:0]; [enc setBuffer:outb offset:0 atIndex:1];
            [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "263_comp_float_specials_nan_inf", outb, 16);
        }
    }

    // ---- 264: 8-iteration threadgroup barrier ping-pong ----
    if (WANT9("264_comp_tg_barrier_pingpong_8")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_tg_pingpong8_w9"];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
        id<MTLBuffer> outb = [dev newBufferWithLength:32 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        if (cps && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps]; [enc setBuffer:outb offset:0 atIndex:0];
            [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "264_comp_tg_barrier_pingpong_8", outb, 32);
        }
    }

    // ---- 265: Indirect compute dispatch chain with non-zero offset ----
    if (WANT9("265_comp_indirect_dispatch_chain")) {
        id<MTLComputePipelineState> cps1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_indirect_setup_w9"] error:&err];
        id<MTLComputePipelineState> cps2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_indirect_work_w9"] error:&err];
        id<MTLBuffer> ind = [dev newBufferWithLength:16 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        if (cps1 && cps2 && ind && outb) {
            memset(outb.contents, 0, 64 * sizeof(uint32_t));
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
            [e1 setComputePipelineState:cps1]; [e1 setBuffer:ind offset:0 atIndex:0];
            [e1 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [e1 endEncoding];
            id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
            [e2 setComputePipelineState:cps2]; [e2 setBuffer:outb offset:0 atIndex:0];
            [e2 dispatchThreadgroupsWithIndirectBuffer:ind indirectBufferOffset:16 threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "265_comp_indirect_dispatch_chain", outb, 64);
        }
    }

    // ---- 266: Compute read/write RGBA32Float 3x3 box blur ----
    if (WANT9("266_comp_tex2d_rw_rgba32f_blur")) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA32Float, W, H, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA32Float, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_blur_rgba32f_w9"] error:&err];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_plain", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (src && dst && rt && cps && pso && smp) {
            float *px = (float *)malloc((size_t)(W * H * 4 * sizeof(float)));
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    int o = (y * W + x) * 4;
                    int chk = (((x / 8) ^ (y / 8)) & 1);
                    px[o+0] = chk ? 0.9f : 0.1f;
                    px[o+1] = (float)x / 63.0f;
                    px[o+2] = chk ? 0.2f : 0.85f;
                    px[o+3] = 1.0f;
                }
            [src replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px bytesPerRow:(NSUInteger)(W * 16)];
            free(px);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:src atIndex:0]; [ce setTexture:dst atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(W / 8, H / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:dst atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "266_comp_tex2d_rw_rgba32f_blur", rt, W, H);
        }
    }

    // ---- 267: Blit fillBuffer + copyFromBuffer with non-zero offsets ----
    if (WANT9("267_comp_buffer_copy_fill_offset")) {
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        if (b1 && b2) {
            memset(b1.contents, 0x11, 256);
            memset(b2.contents, 0x22, 256);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl fillBuffer:b1 range:NSMakeRange(32, 96) value:0xA5];
            [bl fillBuffer:b1 range:NSMakeRange(128, 64) value:0x5C];
            [bl copyFromBuffer:b1 sourceOffset:16 toBuffer:b2 destinationOffset:24 size:192];
            [bl endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "267_comp_buffer_copy_fill_offset", b2, 64);
        }
    }

    // ---- 268: E2E 2-pass shadow map + 3x3 PCF scene ----
    if (WANT9("268_e2e_shadow_map_pcf_scene")) {
        id<MTLTexture> smap = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_shadow_depth_w9"];
        rpd1.fragmentFunction = nil;
        rpd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> pso2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_shadow_pcf_w9", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionLessEqual;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> cmp_s = [dev newSamplerStateWithDescriptor:sd];
        if (smap && rt && pso1 && dss && pso2 && cmp_s) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.depthAttachment.texture = smap; rp1.depthAttachment.loadAction = MTLLoadActionClear;
            rp1.depthAttachment.storeAction = MTLStoreActionStore; rp1.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pso1]; [e1 setDepthStencilState:dss];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:pso2];
            [e2 setFragmentTexture:smap atIndex:0]; [e2 setFragmentSamplerState:cmp_s atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "268_e2e_shadow_map_pcf_scene", rt, W, H);
        }
    }

    #undef WANT9
}
