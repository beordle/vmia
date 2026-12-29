// Wave 32 (1149..1188): 40 differential tests (1,200 TOTAL MILESTONE!)

static id<MTLComputePipelineState> make_cpso_w32(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}
static void dump_raw_u32_w32(id<MTLDevice> dev, const char *out_dir, const char *name, const uint32_t *data, uint32_t count) {
    id<MTLBuffer> tmp = [dev newBufferWithBytes:data length:count * 4u options:MTLResourceStorageModeShared];
    dump_buf_u32(out_dir, name, tmp, count);
}

static void run_wave32_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W32(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1149: Fragment device pointer arithmetic with dynamic stride ----
    if (!w_filter || strstr("1149_frag_device_ptr_loop_stride", w_filter)) {
        float arr[16 * 4];
        for (int i = 0; i < 16; ++i) {
            arr[i*4+0] = (float)(i % 5) * 0.22f; arr[i*4+1] = (float)((i * 3) % 7) * 0.14f;
            arr[i*4+2] = (float)(15 - i) * 0.06f; arr[i*4+3] = 1.0f;
        }
        id<MTLBuffer> b = [dev newBufferWithBytes:arr length:sizeof(arr) options:MTLResourceStorageModeShared];
        RUN_FSQ_W32("1149_frag_device_ptr_loop_stride", "fs_dev_ptr_stride_w32", {
            [_enc setFragmentBuffer:b offset:0 atIndex:0];
        });
    }

    // ---- 1150: Misaligned/mixed-width constant struct array ----
    if (!w_filter || strstr("1150_frag_nonuniform_struct_array_stride", w_filter)) {
        typedef struct { uint16_t h[2]; float f; uint8_t u; uint8_t pad0[3]; int16_t s[2]; float v[2]; } MixedHostW32;
        // Metal layout: half2(4,align4) @0, float(4,align4) @4, uchar(1) @8, pad @9, short2(4,align4) @12, float2(8,align8) @16 -> stride 24
        uint8_t raw[4 * 24];
        memset(raw, 0, sizeof(raw));
        for (int i = 0; i < 4; ++i) {
            uint8_t *p = raw + i * 24;
            uint16_t h[2] = {(uint16_t)(0x3800u + i * 0x0200u), 0x3C00u};
            float f = 0.2f + (float)i * 0.25f;
            uint8_t u = (uint8_t)(40 + i * 60);
            int16_t s[2] = {(int16_t)(-50 + i * 70), (int16_t)(30 + i * 20)};
            float v[2] = {0.15f + (float)i * 0.2f, 0.85f - (float)i * 0.2f};
            memcpy(p + 0, h, 4); memcpy(p + 4, &f, 4); p[8] = u;
            memcpy(p + 12, s, 4); memcpy(p + 16, v, 8);
        }
        id<MTLBuffer> b = [dev newBufferWithBytes:raw length:sizeof(raw) options:MTLResourceStorageModeShared];
        RUN_FSQ_W32("1150_frag_nonuniform_struct_array_stride", "fs_mixed_struct_arr_w32", {
            [_enc setFragmentBuffer:b offset:0 atIndex:0];
        });
    }

    // ---- 1151..1157: Fragment control flow, bool vec, bitcast, half trans, div/mod, matmul ----
    RUN_FSQ_W32("1151_frag_deep_if_else_chain_8_branches", "fs_8branch_switch_w32", {});
    RUN_FSQ_W32("1152_frag_bool_vec_all_any_not_eq", "fs_bool_vec_ops_w32", {});
    RUN_FSQ_W32("1153_frag_float_bitcast_and_denorm_ops", "fs_float_bits_round_w32", {});
    RUN_FSQ_W32("1154_frag_half_trig_exp_log_pow", "fs_half_trans_w32", {});
    RUN_FSQ_W32("1155_frag_int_div_mod_negative", "fs_sdiv_srem_w32", {});
    RUN_FSQ_W32("1156_frag_uint_div_mod_highbit", "fs_udiv_urem_hi_w32", {});
    RUN_FSQ_W32("1157_frag_matrix_2x4_4x2_3x4_4x3_mul", "fs_nonsq_matmul_w32", {});

    // ---- 1158 & 1159: MSAA 4x [[sample_mask]] out & [[sample_id]] ----
    if (!w_filter || strstr("1158_frag_sample_mask_out_checkerboard", w_filter) ||
        strstr("1159_frag_sample_id_per_sample_shading", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.textureType = MTLTextureType2DMultisample; td.sampleCount = 4; td.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:td];
        const char *names[2] = {"1158_frag_sample_mask_out_checkerboard", "1159_frag_sample_id_per_sample_shading"};
        NSString *fns[2] = {@"fs_sample_mask_out_w32", @"fs_sample_id_w32"};
        for (int k = 0; k < 2; ++k) {
            if (w_filter && !strstr(names[k], w_filter)) continue;
            id<MTLTexture> res = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
            pd.fragmentFunction = [lib newFunctionWithName:fns[k]];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pd.rasterSampleCount = 4;
            NSError *err = nil;
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].resolveTexture = res;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.4, 1.0);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, names[k], res, (uint32_t)W, (uint32_t)H);
        }
    }

    // ---- 1160: 6 constant buffers (0..5) with non-zero offsets ----
    if (!w_filter || strstr("1160_frag_multiple_constant_buffers_0_to_5", w_filter)) {
        float data[12 * 4];
        for (int i = 0; i < 12; ++i) {
            data[i*4+0] = (float)(i % 4) * 0.3f + 0.1f;
            data[i*4+1] = (float)((i + 1) % 4) * 0.25f + 0.15f;
            data[i*4+2] = (float)((i + 2) % 4) * 0.28f + 0.1f;
            data[i*4+3] = 1.0f;
        }
        id<MTLBuffer> b = [dev newBufferWithBytes:data length:sizeof(data) options:MTLResourceStorageModeShared];
        RUN_FSQ_W32("1160_frag_multiple_constant_buffers_0_to_5", "fs_6_cbufs_w32", {
            for (NSUInteger i = 0; i < 6; ++i) {
                [_enc setFragmentBuffer:b offset:0 atIndex:i];
                [_enc setFragmentBufferOffset:(i + 1) * 16 atIndex:i];
            }
        });
    }

    // ---- 1161: depth2d.sample_compare with 4 compare functions ----
    if (!w_filter || strstr("1161_tex_2d_depth_compare_all_4_funcs", w_filter)) {
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_depth_ramp_w29"];
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionAlways; dd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dd];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLCompareFunction fns[4] = {MTLCompareFunctionLess, MTLCompareFunctionGreater, MTLCompareFunctionLessEqual, MTLCompareFunctionGreaterEqual};
        id<MTLSamplerState> smps[4];
        for (int i = 0; i < 4; ++i) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            sd.compareFunction = fns[i];
            smps[i] = [dev newSamplerStateWithDescriptor:sd];
        }
        RUN_FSQ_W32("1161_tex_2d_depth_compare_all_4_funcs", "fs_depth_cmp4_w32", {
            [_enc setFragmentTexture:dt atIndex:0];
            for (int i = 0; i < 4; ++i) [_enc setFragmentSamplerState:smps[i] atIndex:(NSUInteger)i];
        });
    }

    // ---- 1162: depthcube<float> render 6 faces + sample_compare ----
    if (!w_filter || strstr("1162_tex_cube_depth_sample_compare", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:16 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> dc = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (NSUInteger f = 0; f < 6; ++f) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.depthAttachment.texture = dc; rp.depthAttachment.slice = f;
            rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore;
            rp.depthAttachment.clearDepth = (f & 1) ? 0.8 : 0.2;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W32("1162_tex_cube_depth_sample_compare", "fs_depthcube_cmp_w32", {
            [_enc setFragmentTexture:dc atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1163: RGBA8Snorm upload + sample ----
    if (!w_filter || strstr("1163_tex_2d_rgba8snorm_upload_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Snorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        int8_t px[16*16*4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y*16+x)*4;
                px[o+0] = (int8_t)(x * 16 - 120); px[o+1] = (int8_t)(y * 16 - 120);
                px[o+2] = (int8_t)(120 - x * 16); px[o+3] = 127;
            }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W32("1163_tex_2d_rgba8snorm_upload_and_sample", "fs_sample_snorm_w32", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1164: R8Snorm & RG8Snorm upload + sample ----
    if (!w_filter || strstr("1164_tex_2d_r8snorm_rg8snorm_upload_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Snorm,  16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Snorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        int8_t p0[16*16], p1[16*16*2];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                p0[y*16+x] = (int8_t)(x * 16 - 120);
                p1[(y*16+x)*2+0] = (int8_t)(y * 16 - 120);
                p1[(y*16+x)*2+1] = (int8_t)(120 - x * 16);
            }
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:16];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:32];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W32("1164_tex_2d_r8snorm_rg8snorm_upload_and_sample", "fs_sample_snorm_pair_w32", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1165: R16Snorm & RG16Snorm upload + sample ----
    if (!w_filter || strstr("1165_tex_2d_r16snorm_rg16snorm_upload_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Snorm,  16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Snorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        int16_t p0[16*16], p1[16*16*2];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                p0[y*16+x] = (int16_t)(x * 4000 - 30000);
                p1[(y*16+x)*2+0] = (int16_t)(y * 4000 - 30000);
                p1[(y*16+x)*2+1] = (int16_t)(30000 - x * 4000);
            }
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:32];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W32("1165_tex_2d_r16snorm_rg16snorm_upload_and_sample", "fs_sample_snorm_pair_w32", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1166: R32Sint & RG32Sint RT + read ----
    if (!w_filter || strstr("1166_tex_2d_r32sint_rg32sint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Sint,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG32Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_r32s_w32", MTLPixelFormatR32Sint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg32s_w32", MTLPixelFormatRG32Sint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W32("1166_tex_2d_r32sint_rg32sint_rt_and_read", "fs_read_s32_rts_w32", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1167: R32Uint & RG32Uint RT + read ----
    if (!w_filter || strstr("1167_tex_2d_r32uint_rg32uint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Uint,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG32Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_r32u_w32", MTLPixelFormatR32Uint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg32u_w32", MTLPixelFormatRG32Uint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W32("1167_tex_2d_r32uint_rg32uint_rt_and_read", "fs_read_u32_rts_w32", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1168: BGR10A2Unorm upload + sample ----
    if (!w_filter || strstr("1168_tex_2d_bgra10_xr_or_bgr10a2_unorm", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatBGR10A2Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint32_t px[16*16];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                uint32_t b = (uint32_t)(x * 64 + 32);
                uint32_t g = (uint32_t)(y * 64 + 32);
                uint32_t r = (uint32_t)(1000 - x * 60);
                px[y*16+x] = (b & 0x3FFu) | ((g & 0x3FFu) << 10u) | ((r & 0x3FFu) << 20u) | (3u << 30u);
            }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W32("1168_tex_2d_bgra10_xr_or_bgr10a2_unorm", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1169: generateMipmapsForTexture on 2D texture ----
    if (!w_filter || strstr("1169_tex_2d_generate_mipmaps_blit", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 5, 1);
        uint8_t m0[32*32*4];
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                int o = (y*32+x)*4;
                m0[o+0] = (uint8_t)(((x ^ y) & 4) ? 240 : 40);
                m0[o+1] = (uint8_t)(y * 8); m0[o+2] = (uint8_t)(x * 8); m0[o+3] = 255;
            }
        [t replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:m0 bytesPerRow:128];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:t];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W32("1169_tex_2d_generate_mipmaps_blit", "fs_sample_4mips_w32", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1170: generateMipmapsForTexture on 2D array ----
    if (!w_filter || strstr("1170_tex_2d_array_generate_mipmaps_blit", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 2; td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl = 0; sl < 2; ++sl) {
            uint8_t m0[16*16*4];
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    int o = (y*16+x)*4;
                    m0[o+0] = (uint8_t)(sl ? 40 : 220); m0[o+1] = (uint8_t)(y * 16); m0[o+2] = (uint8_t)(sl ? 220 : 60); m0[o+3] = 255;
                }
            [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:m0 bytesPerRow:64 bytesPerImage:0];
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:t];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W32("1170_tex_2d_array_generate_mipmaps_blit", "fs_sample_t2da_mip1_w32", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1171: Sample with negative & positive int2 offsets ----
    if (!w_filter || strstr("1171_tex_2d_sample_offset_negative_and_positive", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y*16+x)*4;
                px[o+0] = (uint8_t)(x*16+8); px[o+1] = (uint8_t)(y*16+8); px[o+2] = (uint8_t)(((x+y)*8)&0xFF); px[o+3] = 255;
            }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeRepeat; sd.tAddressMode = MTLSamplerAddressModeRepeat;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W32("1171_tex_2d_sample_offset_negative_and_positive", "fs_sample_offsets_w32", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1172: 3D RGBA16Float upload + sample ----
    if (!w_filter || strstr("1172_tex_3d_rgba16float_upload_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA16Float;
        td.width = 4; td.height = 4; td.depth = 4; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint16_t buf[4*4*4*4];
        uint16_t vals[4] = {0xBC00u /*-1.0*/, 0xB400u /*-0.25*/, 0x3400u /*0.25*/, 0x3C00u /*1.0*/};
        for (int z = 0; z < 4; ++z)
            for (int y = 0; y < 4; ++y)
                for (int x = 0; x < 4; ++x) {
                    int o = ((z*4+y)*4+x)*4;
                    buf[o+0] = vals[x]; buf[o+1] = vals[y]; buf[o+2] = vals[z]; buf[o+3] = 0x3C00u;
                }
        [t replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:0 slice:0 withBytes:buf bytesPerRow:32 bytesPerImage:128];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W32("1172_tex_3d_rgba16float_upload_and_sample", "fs_sample_3d_f16_w32", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1173: Non-zero vertexStart + baseInstance with vertex attributes ----
    if (!w_filter || strstr("1173_vtx_non_zero_vertex_start_and_instance_base", w_filter)) {
        typedef struct { float p[2]; float c[3]; } V73W32;
        V73W32 verts[6] = {
            {{0,0},{0,0,0}}, {{0,0},{0,0,0}}, {{0,0},{0,0,0}},
            {{-0.75f,-0.75f},{1,0.2f,0.2f}}, {{0.75f,-0.75f},{0.2f,1,0.3f}}, {{0.0f,0.75f},{0.2f,0.4f,1}}
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = offsetof(V73W32, p); vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat3; vd.attributes[1].offset = offsetof(V73W32, c); vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(V73W32);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_poscol_w30", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:3 vertexCount:3 instanceCount:1 baseInstance:5];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1173_vtx_non_zero_vertex_start_and_instance_base", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1174: Indexed draw with NEGATIVE baseVertex (-2) ----
    if (!w_filter || strstr("1174_vtx_indexed_base_vertex_negative", w_filter)) {
        typedef struct { float p[2]; float c[3]; } V74W32;
        V74W32 verts[3] = { {{-0.8f,-0.8f},{0.9f,0.3f,0.2f}}, {{0.8f,-0.8f},{0.2f,0.9f,0.4f}}, {{0.0f,0.8f},{0.3f,0.4f,0.95f}} };
        uint16_t idx[3] = {2, 3, 4}; // baseVertex = -2 -> {0, 1, 2}
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = offsetof(V74W32, p); vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat3; vd.attributes[1].offset = offsetof(V74W32, c); vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(V74W32);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_poscol_w30", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 instanceCount:1 baseVertex:-2 baseInstance:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1174_vtx_indexed_base_vertex_negative", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1175: Half2 + Half4 + Float3 interleaved vertex format ----
    if (!w_filter || strstr("1175_vtx_format_half2_half4_float3", w_filter)) {
        typedef struct { float p[3]; uint16_t h2[2]; uint16_t h4[4]; } VHF3W32;
        VHF3W32 verts[3] = {
            {{-0.9f,-0.9f,0}, {0x3800,0x3400}, {0x3B00,0x3400,0x3800,0x3C00}},
            {{ 0.9f,-0.9f,0}, {0x3400,0x3800}, {0x3400,0x3B00,0x3800,0x3C00}},
            {{ 0.0f, 0.9f,0}, {0x3800,0x3800}, {0x3800,0x3800,0x3C00,0x3C00}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = offsetof(VHF3W32, p);  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatHalf2;  vd.attributes[1].offset = offsetof(VHF3W32, h2); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatHalf4;  vd.attributes[2].offset = offsetof(VHF3W32, h4); vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VHF3W32);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_hf3_w32", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1175_vtx_format_half2_half4_float3", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1176: Int2, Int3, UInt2, UInt3 vertex attributes ----
    if (!w_filter || strstr("1176_vtx_format_int2_int3_uint2_uint3", w_filter)) {
        typedef struct { float p[2]; int32_t i2[2]; int32_t i3[3]; uint32_t u2[2]; uint32_t u3[3]; } VI23W32;
        VI23W32 verts[3] = {
            {{-0.9f,-0.9f}, {100,-50}, {80,40,60},   {120,180}, {90,120,150}},
            {{ 0.9f,-0.9f}, {-80,100}, {-60,120,30}, {200,80},  {150,220,90}},
            {{ 0.0f, 0.9f}, {40,40},   {100,100,120},{160,160}, {180,100,200}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = offsetof(VI23W32, p);  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatInt2;   vd.attributes[1].offset = offsetof(VI23W32, i2); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatInt3;   vd.attributes[2].offset = offsetof(VI23W32, i3); vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUInt2;  vd.attributes[3].offset = offsetof(VI23W32, u2); vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatUInt3;  vd.attributes[4].offset = offsetof(VI23W32, u3); vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VI23W32);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_int23_w32", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1176_vtx_format_int2_int3_uint2_uint3", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1177: Stencil readMask & writeMask ----
    if (!w_filter || strstr("1177_rp_stencil_read_write_masks", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid_color_w28"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.frontFaceStencil.writeMask = 0x05u; // writing ref=0xFF only sets bits 0x05!
        d1.backFaceStencil = d1.frontFaceStencil;
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.frontFaceStencil.readMask = 0x0Fu; // ref=0xF5 & 0x0F == 0x05 -> PASS!
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.14,1);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
        float c1[4] = {0.4f,0.2f,0.2f,1}, c2[4] = {0.2f,0.9f,0.5f,1};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setScissorRect:(MTLScissorRect){12,12,40,40}]; [enc setDepthStencilState:s1]; [enc setStencilReferenceValue:0xFF];
        [enc setFragmentBytes:c1 length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setScissorRect:(MTLScissorRect){0,0,W,H}]; [enc setDepthStencilState:s2]; [enc setStencilReferenceValue:0xF5];
        [enc setFragmentBytes:c2 length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1177_rp_stencil_read_write_masks", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1178: Reverse-Z (clearDepth=0.0, MTLCompareFunctionGreater) ----
    if (!w_filter || strstr("1178_rp_depth_reverse_z_greater_clear_0", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_tri_z_w32"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w25"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionGreater; dd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dd];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.14,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 0.0;
        float tris[3][4] = {{-0.8f,-0.6f,0.4f, 0.3f}, {-0.4f,-0.4f,0.8f, 0.7f}, {-0.6f,-0.5f,0.6f, 0.5f}};
        float cols[3][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.3f,1}, {0.2f,0.4f,0.95f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        for (int i = 0; i < 3; ++i) {
            [enc setVertexBytes:tris[i] length:16 atIndex:0];
            [enc setVertexBytes:cols[i] length:16 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1178_rp_depth_reverse_z_greater_clear_0", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1179: 3-step blit buffer copy chain + fill ----
    if (!w_filter || strstr("1179_blit_copy_buffer_overlapping_or_chain", w_filter)) {
        id<MTLBuffer> ba = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bc = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl fillBuffer:ba range:NSMakeRange(0, 64) value:0x22];
        [bl fillBuffer:ba range:NSMakeRange(12, 20) value:0xDD];
        [bl fillBuffer:bb range:NSMakeRange(0, 64) value:0x66];
        [bl fillBuffer:bc range:NSMakeRange(0, 64) value:0xAA];
        [bl copyFromBuffer:ba sourceOffset:8 toBuffer:bb destinationOffset:16 size:28];
        [bl copyFromBuffer:bb sourceOffset:12 toBuffer:bc destinationOffset:20 size:32];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W32("1179_blit_copy_buffer_overlapping_or_chain", "fs_read_buf_bytes_w29", {
            [_enc setFragmentBuffer:bc offset:0 atIndex:0];
        });
    }

    // ---- 1180: Compute 3-way device pointer select ----
    if (!w_filter || strstr("1180_comp_device_ptr_select_3_buffers", w_filter)) {
        uint32_t d0[12], d1[12], d2[12];
        for (uint32_t i = 0; i < 12; ++i) { d0[i] = 100u + i; d1[i] = 200u + i; d2[i] = 300u + i; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:48 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:48 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:d2 length:48 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:48 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 48);
        id<MTLComputePipelineState> cps = make_cpso_w32(dev, lib, @"cs_ptr_sel3_w32");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps];
        [enc setBuffer:b0 offset:0 atIndex:0]; [enc setBuffer:b1 offset:0 atIndex:1];
        [enc setBuffer:b2 offset:0 atIndex:2]; [enc setBuffer:bo offset:0 atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(12,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1180_comp_device_ptr_select_3_buffers", bo, 12);
    }

    // ---- 1181: threadgroup struct with uint + half2 ----
    if (!w_filter || strstr("1181_comp_tg_struct_with_half_and_uint", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64);
        id<MTLComputePipelineState> cps = make_cpso_w32(dev, lib, @"cs_tg_struct_half_w32");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ob offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1181_comp_tg_struct_with_half_and_uint", ob, 16);
    }

    // ---- 1182: Non-uniform 2D dispatchThreads (17 x 13) ----
    if (!w_filter || strstr("1182_comp_nonuniform_2d_dispatch_17x13", w_filter)) {
        id<MTLBuffer> cb0 = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob  = [dev newBufferWithLength:17*4 options:MTLResourceStorageModeShared];
        memset(cb0.contents, 0, 16); memset(ob.contents, 0, 17*4);
        id<MTLComputePipelineState> cps = make_cpso_w32(dev, lib, @"cs_nonuniform_2d_w32");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:cb0 offset:0 atIndex:0]; [enc setBuffer:ob offset:0 atIndex:1];
        [enc dispatchThreads:MTLSizeMake(17,13,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[18];
        res[0] = *(uint32_t *)cb0.contents;
        memcpy(res + 1, ob.contents, 17*4);
        dump_raw_u32_w32(dev, out_dir, "1182_comp_nonuniform_2d_dispatch_17x13", res, 18);
    }

    // ---- 1183: Compute sampling texture2d with sampler + writing storage texture ----
    if (!w_filter || strstr("1183_comp_1d_and_2d_texture_copy_and_filter", w_filter)) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        uint8_t px[16*16*4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y*16+x)*4;
                px[o+0] = (uint8_t)(x*16+8); px[o+1] = (uint8_t)(y*16+8); px[o+2] = 200; px[o+3] = 255;
            }
        [src replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLComputePipelineState> cps = make_cpso_w32(dev, lib, @"cs_sample_and_write_w32");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setTexture:src atIndex:0]; [enc setSamplerState:smp atIndex:0]; [enc setTexture:dst atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W32("1183_comp_1d_and_2d_texture_copy_and_filter", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:dst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1184: Compute quad ops ----
    if (!w_filter || strstr("1184_comp_quad_ops_in_compute", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 32);
        id<MTLComputePipelineState> cps = make_cpso_w32(dev, lib, @"cs_quad_ops_w32");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ob offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1184_comp_quad_ops_in_compute", ob, 8);
    }

    // ---- 1185: Compute sequential uchar + short subword RMW ----
    if (!w_filter || strstr("1185_comp_subword_i8_i16_atomic_or_rmw", w_filter)) {
        id<MTLBuffer> b8 = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b16 = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset(b8.contents, 0, 16); memset(b16.contents, 0, 16);
        id<MTLComputePipelineState> cps = make_cpso_w32(dev, lib, @"cs_subword_rmw_w32");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:b8 offset:0 atIndex:0]; [enc setBuffer:b16 offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[8];
        memcpy(res, b8.contents, 16); memcpy(res + 4, b16.contents, 16);
        dump_raw_u32_w32(dev, out_dir, "1185_comp_subword_i8_i16_atomic_or_rmw", res, 8);
    }

    // ---- 1186: Compute signed i64 div/rem with negative operands ----
    if (!w_filter || strstr("1186_comp_int64_signed_div_rem_neg", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 128);
        id<MTLComputePipelineState> cps = make_cpso_w32(dev, lib, @"cs_i64_sdiv_srem_w32");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ob offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1186_comp_int64_signed_div_rem_neg", ob, 32);
    }

    // ---- 1187: Compute 4 buffers with non-zero byte offsets ----
    if (!w_filter || strstr("1187_comp_multi_buffer_offsets_0_to_3", w_filter)) {
        uint32_t d[32];
        for (uint32_t i = 0; i < 32; ++i) d[i] = i + 1u;
        id<MTLBuffer> bi = [dev newBufferWithBytes:d length:sizeof(d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 128);
        id<MTLComputePipelineState> cps = make_cpso_w32(dev, lib, @"cs_4buf_offsets_w32");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps];
        [enc setBuffer:bi offset:16 atIndex:0];
        [enc setBuffer:bi offset:32 atIndex:1];
        [enc setBuffer:bi offset:48 atIndex:2];
        [enc setBuffer:bo offset:64 atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_raw_u32_w32(dev, out_dir, "1187_comp_multi_buffer_offsets_0_to_3", ((const uint32_t *)bo.contents) + 16, 8);
    }

    // ---- 1188: E2E 1,200th test: HDR Render -> Compute 3x3 Blur -> Fragment Tonemap ----
    if (!w_filter || strstr("1188_e2e_1200th_compute_blur_and_tonemap", w_filter)) {
        id<MTLTexture> hdr  = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> blur = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLRenderPipelineState> p_hdr = make_pso(dev, lib, @"vs_fullscreen", @"fs_hdr_scene_w32", MTLPixelFormatRGBA16Float, nil, nil);
        id<MTLComputePipelineState> p_blur = make_cpso_w32(dev, lib, @"cs_blur3x3_hdr_w32");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(hdr, 0,0,0,1)];
        [e0 setRenderPipelineState:p_hdr]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:p_blur]; [ce setTexture:hdr atIndex:0]; [ce setTexture:blur atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(8,8,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W32("1188_e2e_1200th_compute_blur_and_tonemap", "fs_tonemap_w32", {
            [_enc setFragmentTexture:blur atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

#undef RUN_FSQ_W32
}
