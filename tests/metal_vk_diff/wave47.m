// Wave 47 (1749..1788): 40 differential tests (1,800 TOTAL MILESTONE!)

static id<MTLComputePipelineState> make_cpso_w47(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}

static void run_wave47_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W47(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1749: Local uchar4[4] & char4[4] array memcpy + dynamic index/modify ----
    if (!w_filter || strstr("1749_frag_local_uchar4_and_char4_array_memcpy_and_dyn_idx", w_filter)) {
        struct { uint8_t ua[16]; int8_t sa[16]; } u;
        for (int i = 0; i < 16; ++i) { u.ua[i] = (uint8_t)(20 + i * 14); u.sa[i] = (int8_t)(-100 + i * 13); }
        RUN_FSQ_W47("1749_frag_local_uchar4_and_char4_array_memcpy_and_dyn_idx", "fs_local_uc4_arr_w47", {
            [_enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        });
    }

    // ---- 1750: Local scalar short[8] & half[8] array dynamic read/write ----
    if (!w_filter || strstr("1750_frag_local_scalar_short8_and_half8_array_dyn_rw", w_filter)) {
        struct { int16_t sa[8]; uint16_t ha[8]; } u;
        uint16_t hv[8] = {0x3000, 0x3400, 0x3800, 0x3A00, 0x3C00, 0x3E00, 0x4000, 0x4200}; // 0.125..3.0
        for (int i = 0; i < 8; ++i) { u.sa[i] = (int16_t)(-700 + i * 200); u.ha[i] = hv[i]; }
        RUN_FSQ_W47("1750_frag_local_scalar_short8_and_half8_array_dyn_rw", "fs_local_sh_scalar_w47", {
            [_enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        });
    }

    // ---- 1751..1753: Subword scalar bitops, satops, bitfield ----
    {
        struct { const char *name; NSString *fn; uint32_t words; } bcs[3] = {
            {"1751_comp_subword_abs_clz_ctz_popcount_reverse_bits",  @"cs_subword_bitops_w47",   16*8},
            {"1752_comp_subword_rotate_addsat_subsat_hadd_rhadd",    @"cs_subword_satops_w47",   16*8},
            {"1753_comp_subword_extract_bits_and_insert_bits",       @"cs_subword_bitfield_w47", 16*4},
        };
        for (int i = 0; i < 3; ++i) {
            if (w_filter && !strstr(bcs[i].name, w_filter)) continue;
            id<MTLBuffer> ob = [dev newBufferWithLength:bcs[i].words * 4 options:MTLResourceStorageModeShared];
            memset([ob contents], 0, bcs[i].words * 4);
            id<MTLComputePipelineState> cp = make_cpso_w47(dev, lib, bcs[i].fn);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, bcs[i].name, ob, bcs[i].words);
        }
    }

    // ---- 1754..1758: half exp/log, pi trig, mat det/trans, switch neg/char, 8-branch discard/ret ----
    RUN_FSQ_W47("1754_frag_half_and_half2_exp_exp2_exp10_log_log2_log10_pow_powr", "fs_half_explog_w47", {});
    RUN_FSQ_W47("1755_frag_float_exp10_log10_sinpi_cospi_tanpi_asinpi_acospi_atanpi", "fs_pi_trig_w47", {});
    RUN_FSQ_W47("1756_frag_transpose_and_determinant_2x2_3x3_4x4", "fs_mat_det_trans_w47", {});
    RUN_FSQ_W47("1757_frag_switch_negative_int_cases_and_char_selector", "fs_switch_neg_char_w47", {});
    RUN_FSQ_W47("1758_frag_8_branch_ifelse_with_conditional_discard_and_early_return", "fs_8branch_discard_ret_w47", {});

    // ---- 1759: [[flat]] vs [[center_no_perspective]] vs [[center_perspective]] on foreshortened quad ----
    if (!w_filter || strstr("1759_frag_flat_vs_noperspective_vs_perspective_w_1_to_4", w_filter)) {
        typedef struct { float pos[4]; float uv[2]; float tag; float pad; } IV;
        // Foreshortened quad: left side w=1, right side w=4 (clip coords = ndc * w)
        IV vs[6] = {
            {{-0.9f*1.0f, -0.9f*1.0f, 0.2f*1.0f, 1.0f}, {0.0f, 0.0f}, 0.25f, 0.0f},
            {{ 0.9f*4.0f, -0.9f*4.0f, 0.8f*4.0f, 4.0f}, {1.0f, 0.0f}, 0.55f, 0.0f},
            {{-0.9f*1.0f,  0.9f*1.0f, 0.2f*1.0f, 1.0f}, {0.0f, 1.0f}, 0.85f, 0.0f},
            {{ 0.9f*4.0f, -0.9f*4.0f, 0.8f*4.0f, 4.0f}, {1.0f, 0.0f}, 0.55f, 0.0f},
            {{ 0.9f*4.0f,  0.9f*4.0f, 0.8f*4.0f, 4.0f}, {1.0f, 1.0f}, 0.95f, 0.0f},
            {{-0.9f*1.0f,  0.9f*1.0f, 0.2f*1.0f, 1.0f}, {0.0f, 1.0f}, 0.85f, 0.0f},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_interp_quals_w47", @"fs_interp_quals_w47", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1759_frag_flat_vs_noperspective_vs_perspective_w_1_to_4", rt, W, H);
    }

    // ---- 1760: 4-MRT with Add/Subtract/ReverseSubtract/Min/Max per attachment ----
    if (!w_filter || strstr("1760_frag_mrt_4_with_add_sub_revsub_min_max_blend_ops", w_filter)) {
        id<MTLTexture> ts[4];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_blendops_w47"];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        MTLBlendOperation ops[4] = {MTLBlendOperationAdd, MTLBlendOperationSubtract, MTLBlendOperationReverseSubtract, MTLBlendOperationMin};
        for (int i = 0; i < 4; ++i) {
            ts[i] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
            pd.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pd.colorAttachments[i].blendingEnabled = YES;
            pd.colorAttachments[i].rgbBlendOperation = ops[i];
            pd.colorAttachments[i].alphaBlendOperation = MTLBlendOperationMax;
            pd.colorAttachments[i].sourceRGBBlendFactor = MTLBlendFactorOne;
            pd.colorAttachments[i].destinationRGBBlendFactor = MTLBlendFactorOne;
            rp.colorAttachments[i].texture = ts[i];
            rp.colorAttachments[i].loadAction = MTLLoadActionClear;
            rp.colorAttachments[i].clearColor = MTLClearColorMake(0.4, 0.45, 0.35, 0.8);
            rp.colorAttachments[i].storeAction = MTLStoreActionStore;
        }
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W47("1760_frag_mrt_4_with_add_sub_revsub_min_max_blend_ops", "fs_mrt4_blendops_comp_w47", {
            for (int i = 0; i < 4; ++i) [_enc setFragmentTexture:ts[i] atIndex:i];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1761: R16Float/RG16Float/RGBA16Float render target (negative + HDR) & linear sample ----
    if (!w_filter || strstr("1761_tex_r16float_rg16float_rgba16float_hdr_rt_and_linear_sample", w_filter)) {
        MTLPixelFormat fs[3] = {MTLPixelFormatR16Float, MTLPixelFormatRG16Float, MTLPixelFormatRGBA16Float};
        id<MTLTexture> ts[3];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int i = 0; i < 3; ++i) {
            ts[i] = make_tex2d(dev, fs[i], 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_hdr_f16_rt_w47", fs[i], nil, nil);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ts[i], 0,0,0,0)];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W47("1761_tex_r16float_rg16float_rgba16float_hdr_rt_and_linear_sample", "fs_hdr_f16_comp_w47", {
            for (int i = 0; i < 3; ++i) [_enc setFragmentTexture:ts[i] atIndex:i];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1762: R8Unorm/RG8Unorm render target & sample ----
    if (!w_filter || strstr("1762_tex_r8unorm_rg8unorm_render_target_and_sample", w_filter)) {
        MTLPixelFormat fs[2] = {MTLPixelFormatR8Unorm, MTLPixelFormatRG8Unorm};
        id<MTLTexture> ts[2];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int i = 0; i < 2; ++i) {
            ts[i] = make_tex2d(dev, fs[i], 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_r8_rg8_rt_w47", fs[i], nil, nil);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ts[i], 0,0,0,0)];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W47("1762_tex_r8unorm_rg8unorm_render_target_and_sample", "fs_r8_rg8_comp_w47", {
            [_enc setFragmentTexture:ts[0] atIndex:0]; [_enc setFragmentTexture:ts[1] atIndex:1];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1763: BGR10A2Unorm upload + render target + sample ----
    if (!w_filter || strstr("1763_tex_bgr10a2unorm_upload_rt_and_sample", w_filter)) {
        id<MTLTexture> tu = make_tex2d(dev, MTLPixelFormatBGR10A2Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint32_t px[16*16];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            uint32_t b = (uint32_t)(x * 64), g = (uint32_t)(y * 64), r = (uint32_t)((15 - x) * 64), a = 3u;
            px[y*16 + x] = (a << 30u) | (r << 20u) | (g << 10u) | b;
        }
        [tu replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];
        id<MTLTexture> tr = make_tex2d(dev, MTLPixelFormatBGR10A2Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_bgr10a2_rt_w47", MTLPixelFormatBGR10A2Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(tr, 0,0,0,1)];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W47("1763_tex_bgr10a2unorm_upload_rt_and_sample", "fs_bgr10a2_comp_w47", {
            [_enc setFragmentTexture:tu atIndex:0]; [_enc setFragmentTexture:tr atIndex:1];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1764: A8Unorm upload & sample ----
    if (!w_filter || strstr("1764_tex_a8unorm_upload_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) px[y*16 + x] = (uint8_t)((x * 12 + y * 5) & 255);
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:16];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W47("1764_tex_a8unorm_upload_and_sample", "fs_a8unorm_w47", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1765: texture2d_array gradient2d + level on 4-slice mipmapped array ----
    if (!w_filter || strstr("1765_tex_2d_array_gradient2d_and_level_4_slices", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 4; td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t cols[4][3] = {{230,40,40}, {40,220,50}, {50,80,235}, {230,200,40}};
        for (int s = 0; s < 4; ++s) {
            for (int m = 0; m < 4; ++m) {
                int sz = 16 >> m; uint8_t buf[16*16*4];
                for (int y = 0; y < sz; ++y) for (int x = 0; x < sz; ++x) {
                    int k = (y * sz + x) * 4;
                    buf[k+0] = (uint8_t)((cols[s][0] * (4 - m)) / 4);
                    buf[k+1] = (uint8_t)((cols[s][1] * (4 - m)) / 4 + m * 35);
                    buf[k+2] = (uint8_t)((cols[s][2] * (4 - m)) / 4);
                    buf[k+3] = 255;
                }
                [ta replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m slice:s withBytes:buf bytesPerRow:sz*4 bytesPerImage:sz*sz*4];
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W47("1765_tex_2d_array_gradient2d_and_level_4_slices", "fs_tex2darr_grad_w47", {
            [_enc setFragmentTexture:ta atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1766: texturecube gradientcube on 4-mip cube ----
    if (!w_filter || strstr("1766_tex_cube_gradientcube_4_mips", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t mcols[4][3] = {{230,50,50}, {50,230,50}, {50,80,235}, {230,220,60}};
        for (int f = 0; f < 6; ++f) for (int m = 0; m < 4; ++m) {
            int sz = 16 >> m; uint8_t buf[16*16*4];
            for (int i = 0; i < sz*sz; ++i) {
                buf[i*4+0] = mcols[m][0]; buf[i*4+1] = mcols[m][1]; buf[i*4+2] = (uint8_t)((mcols[m][2] + f*25) & 255); buf[i*4+3] = 255;
            }
            [tc replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m slice:f withBytes:buf bytesPerRow:sz*4 bytesPerImage:sz*sz*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W47("1766_tex_cube_gradientcube_4_mips", "fs_texcube_grad_w47", {
            [_enc setFragmentTexture:tc atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1767: depth2d::gather_compare with offset ----
    if (!w_filter || strstr("1767_tex_depth2d_gather_compare_with_offset", w_filter)) {
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, 8, 8, MTLTextureUsageShaderRead, 1, 1);
        float dpx[64];
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) dpx[y*8 + x] = ((x + y) & 1) ? 0.25f : 0.75f;
        [dt replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:dpx bytesPerRow:8*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.compareFunction = MTLCompareFunctionLess;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W47("1767_tex_depth2d_gather_compare_with_offset", "fs_depth_gather_cmp_off_w47", {
            [_enc setFragmentTexture:dt atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1768: compute texture2d_array<int/uint, access::read_write> across 3 slices + fragment read ----
    if (!w_filter || strstr("1768_comp_tex2d_array_int_uint_read_write_3_slices", w_filter)) {
        MTLTextureDescriptor *tdu = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:8 height:8 mipmapped:NO];
        tdu.textureType = MTLTextureType2DArray; tdu.arrayLength = 3; tdu.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        MTLTextureDescriptor *tdi = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Sint width:8 height:8 mipmapped:NO];
        tdi.textureType = MTLTextureType2DArray; tdi.arrayLength = 3; tdi.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tu = [dev newTextureWithDescriptor:tdu], ti = [dev newTextureWithDescriptor:tdi];
        uint32_t iu[64]; int32_t is[64];
        for (int s = 0; s < 3; ++s) {
            for (int i = 0; i < 64; ++i) { iu[i] = (uint32_t)(20 + i + s * 10); is[i] = (int32_t)(80 - i - s * 10); }
            [tu replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:s withBytes:iu bytesPerRow:8*4 bytesPerImage:64*4];
            [ti replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:s withBytes:is bytesPerRow:8*4 bytesPerImage:64*4];
        }
        id<MTLComputePipelineState> cp = make_cpso_w47(dev, lib, @"cs_tex2darr_rw_iu_w47");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:tu atIndex:0]; [ce setTexture:ti atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,3) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W47("1768_comp_tex2d_array_int_uint_read_write_3_slices", "fs_tex2darr_iu_read_w47", {
            [_enc setFragmentTexture:tu atIndex:0]; [_enc setFragmentTexture:ti atIndex:1];
        });
    }

    // ---- 1769: texture1d::read & texture1d_array<uint>::read + get_width/get_array_size ----
    if (!w_filter || strstr("1769_tex_1d_and_1d_array_uint_read_and_queries", w_filter)) {
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor new];
        d1.textureType = MTLTextureType1D; d1.pixelFormat = MTLPixelFormatRGBA8Unorm; d1.width = 16; d1.height = 1; d1.depth = 1;
        d1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:d1];
        uint8_t p1[16*4];
        for (int i = 0; i < 16; ++i) { p1[i*4+0] = (uint8_t)(i * 16 + 8); p1[i*4+1] = 100; p1[i*4+2] = 50; p1[i*4+3] = 255; }
        [t1 replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 withBytes:p1 bytesPerRow:0];

        MTLTextureDescriptor *d1a = [MTLTextureDescriptor new];
        d1a.textureType = MTLTextureType1DArray; d1a.pixelFormat = MTLPixelFormatR32Uint; d1a.width = 16; d1a.height = 1; d1a.depth = 1;
        d1a.arrayLength = 4; d1a.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1a = [dev newTextureWithDescriptor:d1a];
        uint32_t p1a[16];
        for (int s = 0; s < 4; ++s) {
            for (int i = 0; i < 16; ++i) p1a[i] = (uint32_t)(s * 50 + i * 7);
            [t1a replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 slice:s withBytes:p1a bytesPerRow:0 bytesPerImage:0];
        }
        RUN_FSQ_W47("1769_tex_1d_and_1d_array_uint_read_and_queries", "fs_tex1d_and_arr_read_w47", {
            [_enc setFragmentTexture:t1 atIndex:0]; [_enc setFragmentTexture:t1a atIndex:1];
        });
    }

    // ---- 1770: MTLSamplerAddressModeMirrorClampToEdge ----
    if (!w_filter || strstr("1770_tex_sampler_mirror_clamp_to_edge", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int k = (y*16 + x)*4;
            px[k+0] = (uint8_t)(x * 16 + 8); px[k+1] = (uint8_t)(y * 16 + 8); px[k+2] = (uint8_t)((x ^ y) * 15); px[k+3] = 255;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.sAddressMode = MTLSamplerAddressModeMirrorClampToEdge; sd.tAddressMode = MTLSamplerAddressModeMirrorClampToEdge;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W47("1770_tex_sampler_mirror_clamp_to_edge", "fs_mirror_clamp_w47", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1771: float clip [[clip_distance]] [4] octagon clip ----
    if (!w_filter || strstr("1771_vert_clip_distance_4_octagon_clip", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_clip4_oct_w47", @"fs_clip4_oct_w47", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.08,0.08,0.12,1)];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1771_vert_clip_distance_4_octagon_clip", rt, W, H);
    }

    // ---- 1772: UChar3/Char3/Short3/UShort3 integer vertex attributes ----
    if (!w_filter || strstr("1772_vert_uchar3_char3_short3_ushort3_vertex_attrs", w_filter)) {
        typedef struct __attribute__((packed)) {
            float pos[2]; uint8_t u8[3]; uint8_t p1; int8_t s8[3]; uint8_t p2;
            int16_t s16[3]; int16_t p3; uint16_t u16[3]; uint16_t p4;
        } V72;
        V72 vs[6] = {
            {{-0.85f,-0.85f}, {40,0,60},0,   {0,-80,0},0,  {-700,0,0},0, {0,0,10000},0},
            {{ 0.85f,-0.85f}, {220,0,180},0, {0, 90,0},0,  { 600,0,0},0, {0,0,50000},0},
            {{-0.85f, 0.85f}, {100,0,220},0, {0, 40,0},0,  { 100,0,0},0, {0,0,30000},0},
            {{ 0.85f,-0.85f}, {220,0,180},0, {0, 90,0},0,  { 600,0,0},0, {0,0,50000},0},
            {{ 0.85f, 0.85f}, {250,0,240},0, {0,110,0},0,  { 900,0,0},0, {0,0,58000},0},
            {{-0.85f, 0.85f}, {100,0,220},0, {0, 40,0},0,  { 100,0,0},0, {0,0,30000},0},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2;  vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar3;  vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar3;   vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatShort3;  vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatUShort3; vd.attributes[4].offset = 24; vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(V72);
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_int3_vattr_w47", @"fs_int3_vattr_w47", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1772_vert_uchar3_char3_short3_ushort3_vertex_attrs", rt, W, H);
    }

    // ---- 1773: UChar3Normalized/Char3Normalized/UShort3Normalized/Short3Normalized vertex attributes ----
    if (!w_filter || strstr("1773_vert_uchar3n_char3n_ushort3n_short3n_vertex_attrs", w_filter)) {
        typedef struct __attribute__((packed)) {
            float pos[2]; uint8_t u8[3]; uint8_t p1; int8_t s8[3]; uint8_t p2;
            uint16_t u16[3]; uint16_t p3; int16_t s16[3]; int16_t p4;
        } V73;
        V73 vs[6] = {
            {{-0.85f,-0.85f}, {30,0,0},0,  {0,-100,0},0, {0,0,10000},0, {-24000,0,0},0},
            {{ 0.85f,-0.85f}, {240,0,0},0, {0, 100,0},0, {0,0,58000},0, { 26000,0,0},0},
            {{-0.85f, 0.85f}, {120,0,0},0, {0,  30,0},0, {0,0,32000},0, {  4000,0,0},0},
            {{ 0.85f,-0.85f}, {240,0,0},0, {0, 100,0},0, {0,0,58000},0, { 26000,0,0},0},
            {{ 0.85f, 0.85f}, {255,0,0},0, {0, 127,0},0, {0,0,65535},0, { 32767,0,0},0},
            {{-0.85f, 0.85f}, {120,0,0},0, {0,  30,0},0, {0,0,32000},0, {  4000,0,0},0},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2;            vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar3Normalized;  vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar3Normalized;   vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUShort3Normalized; vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatShort3Normalized;  vd.attributes[4].offset = 24; vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(V73);
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_norm3_vattr_w47", @"fs_int3_vattr_w47", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1773_vert_uchar3n_char3n_ushort3n_short3n_vertex_attrs", rt, W, H);
    }

    // ---- 1774: drawIndexedPrimitives indirect with offset=16, baseVertex=2, baseInstance=1, instanceCount=3 ----
    if (!w_filter || strstr("1774_vert_draw_indexed_indirect_offset_basevtx_baseinst", w_filter)) {
        typedef struct { float pos[2]; float col[2]; } IV74;
        IV74 vs[6] = {
            {{0,0},{0,0}}, {{0,0},{0,0}}, // skipped via baseVertex=2
            {{-0.2f,-0.5f},{0.9f,0.2f}}, {{0.2f,-0.5f},{0.2f,0.9f}},
            {{ 0.2f, 0.5f},{0.9f,0.9f}}, {{-0.2f,0.5f},{0.3f,0.4f}},
        };
        uint16_t idx[8] = {0,0, 0,1,2, 0,2,3}; // indexStart=2
        uint32_t ind[9] = {0,0,0,0, /* offset=16 bytes: */ 6, 3, 2, 2, 1}; // indexCount=6, instCount=3, indexStart=2, baseVtx=2, baseInst=1
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLBuffer> cmd = [dev newBufferWithBytes:ind length:sizeof(ind) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_ind_off_w47", @"fs_int3_vattr_w47", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0
                    indirectBuffer:cmd indirectBufferOffset:16];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1774_vert_draw_indexed_indirect_offset_basevtx_baseinst", rt, W, H);
    }

    // ---- 1775: setTriangleFillMode:MTLTriangleFillModeLines scissored wireframe ----
    if (!w_filter || strstr("1775_vert_triangle_fill_mode_lines_wireframe_scissored", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_wire_tri_w47", @"fs_wire_tri_w47", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.08,0.12,1)];
        [enc setRenderPipelineState:pso];
        [enc setTriangleFillMode:MTLTriangleFillModeLines];
        MTLScissorRect sc = {8, 8, (NSUInteger)(W - 16), (NSUInteger)(H - 16)};
        [enc setScissorRect:sc];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1775_vert_triangle_fill_mode_lines_wireframe_scissored", rt, W, H);
    }

    // ---- 1776: All 8 depth MTLCompareFunction values in 8 vertical strips ----
    if (!w_filter || strstr("1776_depth_all_8_compare_functions_8_strips", w_filter)) {
        MTLCompareFunction funcs[8] = {
            MTLCompareFunctionNever, MTLCompareFunctionLess, MTLCompareFunctionEqual, MTLCompareFunctionLessEqual,
            MTLCompareFunctionGreater, MTLCompareFunctionNotEqual, MTLCompareFunctionGreaterEqual, MTLCompareFunctionAlways
        };
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_strip_w47"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_strip_w47"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.1, 0.1, 0.15, 1.0);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 0.5; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        float zs[3] = {0.25f, 0.5f, 0.75f};
        float cols[3][3] = {{0.9f,0.2f,0.2f}, {0.2f,0.9f,0.2f}, {0.2f,0.4f,0.95f}};
        for (int i = 0; i < 8; ++i) {
            MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
            dsd.depthCompareFunction = funcs[i]; dsd.depthWriteEnabled = NO;
            [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:dsd]];
            float x0 = -1.0f + i * 0.25f, x1 = x0 + 0.25f;
            for (int k = 0; k < 3; ++k) {
                float u[7] = {x0, x1, zs[k], cols[k][0], cols[k][1], cols[k][2], 0.0f};
                [enc setVertexBytes:u length:sizeof(u) atIndex:0];
                [enc setFragmentBytes:u length:sizeof(u) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            }
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1776_depth_all_8_compare_functions_8_strips", rt, W, H);
    }

    // ---- 1777: All 8 stencil MTLCompareFunction values in 8 vertical strips ----
    if (!w_filter || strstr("1777_stencil_all_8_compare_functions_8_strips", w_filter)) {
        MTLCompareFunction funcs[8] = {
            MTLCompareFunctionNever, MTLCompareFunctionLess, MTLCompareFunctionEqual, MTLCompareFunctionLessEqual,
            MTLCompareFunctionGreater, MTLCompareFunctionNotEqual, MTLCompareFunctionGreaterEqual, MTLCompareFunctionAlways
        };
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> st = make_tex2d(dev, MTLPixelFormatStencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_strip_w47"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_strip_w47"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.1, 0.1, 0.15, 1.0);
        rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.clearStencil = 5; rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        uint32_t refs[3] = {3, 5, 7};
        float cols[3][3] = {{0.95f,0.3f,0.2f}, {0.2f,0.9f,0.3f}, {0.3f,0.5f,0.95f}};
        for (int i = 0; i < 8; ++i) {
            MTLStencilDescriptor *sd = [MTLStencilDescriptor new];
            sd.stencilCompareFunction = funcs[i];
            sd.stencilFailureOperation = MTLStencilOperationKeep;
            sd.depthFailureOperation = MTLStencilOperationKeep;
            sd.depthStencilPassOperation = MTLStencilOperationKeep;
            MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
            dsd.frontFaceStencil = sd; dsd.backFaceStencil = sd;
            [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:dsd]];
            float x0 = -1.0f + i * 0.25f, x1 = x0 + 0.25f;
            for (int k = 0; k < 3; ++k) {
                [enc setStencilReferenceValue:refs[k]];
                float u[7] = {x0, x1, 0.5f, cols[k][0], cols[k][1], cols[k][2], 0.0f};
                [enc setVertexBytes:u length:sizeof(u) atIndex:0];
                [enc setFragmentBytes:u length:sizeof(u) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            }
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1777_stencil_all_8_compare_functions_8_strips", rt, W, H);
    }

    // ---- 1778: Blit copyFromTexture between texturecube faces & mip levels ----
    if (!w_filter || strstr("1778_blit_copy_between_texturecube_faces_and_mips", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.mipmapLevelCount = 2; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td], dst = [dev newTextureWithDescriptor:td];
        uint8_t fcols[6][3] = {{230,40,40},{40,220,40},{40,80,230},{230,220,40},{220,40,220},{40,220,220}};
        for (int f = 0; f < 6; ++f) for (int m = 0; m < 2; ++m) {
            int sz = 16 >> m; uint8_t buf[16*16*4];
            for (int i = 0; i < sz*sz; ++i) {
                buf[i*4+0] = (uint8_t)(fcols[f][0] >> m); buf[i*4+1] = (uint8_t)(fcols[f][1] >> m); buf[i*4+2] = (uint8_t)(fcols[f][2] >> m); buf[i*4+3] = 255;
            }
            [src replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m slice:f withBytes:buf bytesPerRow:sz*4 bytesPerImage:sz*sz*4];
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        for (int f = 0; f < 6; ++f) {
            int sf = (f + 2) % 6;
            [bl copyFromTexture:src sourceSlice:sf sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1)
                      toTexture:dst destinationSlice:f destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
            [bl copyFromTexture:src sourceSlice:(5 - f) sourceLevel:1 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                      toTexture:dst destinationSlice:f destinationLevel:1 destinationOrigin:MTLOriginMake(0,0,0)];
        }
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W47("1778_blit_copy_between_texturecube_faces_and_mips", "fs_cube_mips_w47", {
            [_enc setFragmentTexture:dst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1779: Multi-step 2D texture-to-texture blit subregion copies across origins & mips ----
    if (!w_filter || strstr("1779_blit_multi_subregion_2d_copies_across_origins_and_mips", w_filter)) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 2, 1);
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 1, 1);
        uint8_t p0[32*32*4], p1[16*16*4], clr[32*32*4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            int k = (y*32 + x)*4;
            p0[k+0] = (uint8_t)(x * 8); p0[k+1] = (uint8_t)(y * 8); p0[k+2] = 60; p0[k+3] = 255;
            clr[k+0] = 20; clr[k+1] = 25; clr[k+2] = 40; clr[k+3] = 255;
        }
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int k = (y*16 + x)*4;
            p1[k+0] = 220; p1[k+1] = (uint8_t)(x * 16); p1[k+2] = (uint8_t)(y * 16); p1[k+3] = 255;
        }
        [src replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:p0 bytesPerRow:32*4];
        [src replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:1 withBytes:p1 bytesPerRow:16*4];
        [dst replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:clr bytesPerRow:32*4];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4,4,0) sourceSize:MTLSizeMake(12,12,1)
                  toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,2,0)];
        [bl copyFromTexture:src sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(2,2,0) sourceSize:MTLSizeMake(12,12,1)
                  toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(18,16,0)];
        [bl copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(16,8,0) sourceSize:MTLSizeMake(12,10,1)
                  toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(4,18,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W47("1779_blit_multi_subregion_2d_copies_across_origins_and_mips", "fs_sample_rgba16f_w47", {
            [_enc setFragmentTexture:dst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1780: threadgroup uchar[32] & char[32] arrays with threadgroup_barrier ----
    if (!w_filter || strstr("1780_comp_threadgroup_uchar32_and_char32_barrier", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w47(dev, lib, @"cs_tg_u8_s8_w47");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1780_comp_threadgroup_uchar32_and_char32_barrier", ob, 32);
    }

    // ---- 1781: multi-barrier atomic_store/atomic_load/atomic_exchange on atomic_uint & atomic_int ----
    if (!w_filter || strstr("1781_comp_atomic_store_load_exchange_uint_and_int", w_filter)) {
        id<MTLBuffer> bu = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bi = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w47(dev, lib, @"cs_atomic_lsx_w47");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bu offset:0 atIndex:0]; [ce setBuffer:bi offset:0 atIndex:1]; [ce setBuffer:ob offset:0 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1781_comp_atomic_store_load_exchange_uint_and_int", ob, 64);
    }

    // ---- 1782: simd_min/simd_max/simd_and/simd_or/simd_xor on int & uint ----
    if (!w_filter || strstr("1782_comp_simd_min_max_and_or_xor_int_uint", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:32*6*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w47(dev, lib, @"cs_simd_bit_minmax_w47");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1782_comp_simd_min_max_and_or_xor_int_uint", ob, 32*6);
    }

    // ---- 1783: quad_prefix_inclusive/exclusive_sum & product ----
    if (!w_filter || strstr("1783_comp_quad_prefix_inclusive_exclusive_sum_and_product", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w47(dev, lib, @"cs_quad_prefix_w47");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1783_comp_quad_prefix_inclusive_exclusive_sum_and_product", ob, 16*4);
    }

    // ---- 1784: 2D threadgroup float tileA[8][8], tileB[8][8] tiled 8x8 matmul ----
    if (!w_filter || strstr("1784_comp_2d_threadgroup_tile_8x8_matmul", w_filter)) {
        float A[64], B[64];
        for (int r = 0; r < 8; ++r) for (int c = 0; c < 8; ++c) {
            A[r*8 + c] = (float)(r + 1) * 0.25f - (float)c * 0.125f;
            B[r*8 + c] = (float)(c + 1) * 0.25f + (float)r * 0.0625f;
        }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w47(dev, lib, @"cs_tiled_matmul_w47");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bA offset:0 atIndex:0]; [ce setBuffer:bB offset:0 atIndex:1]; [ce setBuffer:bC offset:0 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1784_comp_2d_threadgroup_tile_8x8_matmul", bC, 64);
    }

    // ---- 1785: compute write() into RG11B10Float & RGB10A2Unorm + fragment sample ----
    if (!w_filter || strstr("1785_comp_write_rg11b10float_and_rgb10a2unorm_then_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRG11B10Float, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGB10A2Unorm, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLComputePipelineState> cp = make_cpso_w47(dev, lib, @"cs_write_packed_fmt_w47");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(2,2,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W47("1785_comp_write_rg11b10float_and_rgb10a2unorm_then_sample", "fs_read_packed_fmt_w47", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1786: compute read_write RGBA16Float in-place + fragment sample ----
    if (!w_filter || strstr("1786_comp_read_write_rgba16float_inplace_then_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA16Float, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        uint16_t px[16*16*4];
        uint16_t h0 = 0x3400, h1 = 0x3800, h2 = 0x3000, h3 = 0x3C00; // 0.25, 0.5, 0.125, 1.0
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int k = (y*16 + x)*4;
            px[k+0] = (x & 1) ? h1 : h0; px[k+1] = (y & 1) ? h1 : h2; px[k+2] = h0; px[k+3] = h3;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:16*8];
        id<MTLComputePipelineState> cp = make_cpso_w47(dev, lib, @"cs_rw_rgba16f_w47");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2,2,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W47("1786_comp_read_write_rgba16float_inplace_then_sample", "fs_sample_rgba16f_w47", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1787: 2 MTLCommandBuffers synchronized via MTLEvent ----
    if (!w_filter || strstr("1787_sync_two_command_buffers_with_mtlevent", w_filter)) {
        id<MTLEvent> ev = [dev newEvent];
        id<MTLBuffer> buf = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        memset([buf contents], 0, 32*4);
        id<MTLComputePipelineState> cp1 = make_cpso_w47(dev, lib, @"cs_ev_step1_w47");
        id<MTLComputePipelineState> cp2 = make_cpso_w47(dev, lib, @"cs_ev_step2_w47");
        id<MTLCommandBuffer> cb1 = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e1 = [cb1 computeCommandEncoder];
        [e1 setComputePipelineState:cp1]; [e1 setBuffer:buf offset:0 atIndex:0];
        [e1 dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [e1 endEncoding];
        [cb1 encodeSignalEvent:ev value:1];
        [cb1 commit];

        id<MTLCommandBuffer> cb2 = [queue commandBuffer];
        [cb2 encodeWaitForEvent:ev value:1];
        id<MTLComputeCommandEncoder> e2 = [cb2 computeCommandEncoder];
        [e2 setComputePipelineState:cp2]; [e2 setBuffer:buf offset:0 atIndex:0];
        [e2 dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [e2 endEncoding];
        [cb2 commit]; [cb2 waitUntilCompleted]; [cb1 waitUntilCompleted];
        dump_buf_u32(out_dir, "1787_sync_two_command_buffers_with_mtlevent", buf, 32);
    }

    // ---- 1788: E2E Depth16Unorm shadow map -> lit scene with sample_compare shadows + specular ----
    if (!w_filter || strstr("1788_e2e_depth16unorm_shadow_map_and_lit_specular_scene", w_filter)) {
        typedef struct { float pos[3]; float p0; float nrm[3]; float p1; } SV;
        // Ground quad at y=-0.3 + floating occluder quad at y=0.35
        SV vs[12] = {
            {{-0.9f,-0.3f,-0.9f},0, {0,1,0},0}, {{ 0.9f,-0.3f,-0.9f},0, {0,1,0},0}, {{ 0.9f,-0.3f, 0.9f},0, {0,1,0},0},
            {{-0.9f,-0.3f,-0.9f},0, {0,1,0},0}, {{ 0.9f,-0.3f, 0.9f},0, {0,1,0},0}, {{-0.9f,-0.3f, 0.9f},0, {0,1,0},0},
            {{-0.363f,0.35f,-0.363f},0, {0,1,0},0}, {{ 0.363f,0.35f,-0.363f},0, {0,1,0},0}, {{ 0.363f,0.35f, 0.363f},0, {0,1,0},0},
            {{-0.363f,0.35f,-0.363f},0, {0,1,0},0}, {{ 0.363f,0.35f, 0.363f},0, {0,1,0},0}, {{-0.363f,0.35f, 0.363f},0, {0,1,0},0},
        };
        // Simple orthographic-like view/proj matrices (column-major)
        typedef struct { float mvp[16]; float lvp[16]; float ldir[4]; } SU;
        SU u = {
            // mvp: tilt camera looking down at scene
            { 0.9f, 0.0f, 0.0f, 0.0f,
              0.0f, 0.6f, 0.35f, 0.0f,
              0.0f,-0.6f, 0.35f, 0.0f,
              0.0f, 0.0f, 0.5f, 1.0f },
            // lvp: light from upper-right
            { 0.8f, 0.0f, 0.0f, 0.0f,
              0.2f, 0.0f,-0.4f, 0.0f,
              0.0f, 0.8f, 0.0f, 0.0f,
              0.0f, 0.0f, 0.5f, 1.0f },
            { 0.4f, 0.85f, 0.35f, 0.0f }
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> smap = make_tex2d(dev, MTLPixelFormatDepth16Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt   = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt   = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);

        MTLRenderPipelineDescriptor *p1 = [MTLRenderPipelineDescriptor new];
        p1.vertexFunction = [lib newFunctionWithName:@"vs_shadow_depth_w47"];
        p1.depthAttachmentPixelFormat = MTLPixelFormatDepth16Unorm;
        NSError *err = nil; id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:p1 error:&err];

        MTLRenderPipelineDescriptor *p2 = [MTLRenderPipelineDescriptor new];
        p2.vertexFunction = [lib newFunctionWithName:@"vs_shadow_lit_w47"];
        p2.fragmentFunction = [lib newFunctionWithName:@"fs_shadow_lit_w47"];
        p2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        p2.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:p2 error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor new];
        rp1.depthAttachment.texture = smap; rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.clearDepth = 1.0; rp1.depthAttachment.storeAction = MTLStoreActionStore;

        MTLRenderPassDescriptor *rp2 = make_rpd_clear(rt, 0.06, 0.08, 0.12, 1.0);
        rp2.depthAttachment.texture = dt; rp2.depthAttachment.loadAction = MTLLoadActionClear;
        rp2.depthAttachment.clearDepth = 1.0; rp2.depthAttachment.storeAction = MTLStoreActionDontCare;

        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLessEqual;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> scmp = [dev newSamplerStateWithDescriptor:sd];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso1]; [e1 setDepthStencilState:dss];
        [e1 setVertexBuffer:vb offset:0 atIndex:0]; [e1 setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
        [e1 endEncoding];

        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2]; [e2 setDepthStencilState:dss];
        [e2 setVertexBuffer:vb offset:0 atIndex:0]; [e2 setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e2 setFragmentBytes:&u length:sizeof(u) atIndex:1];
        [e2 setFragmentTexture:smap atIndex:0]; [e2 setFragmentSamplerState:scmp atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1788_e2e_depth16unorm_shadow_map_and_lit_specular_scene", rt, W, H);
    }

#undef RUN_FSQ_W47
}
