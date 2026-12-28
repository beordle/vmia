// ============================================================================
// Wave 24: 40 New Metal-to-Vulkan Differential Tests (829..868 -> 880 TOTAL)
// ============================================================================
static void run_wave24_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

    #define RUN_FSQ_W24(NAME, FS_NAME, SETUP_BLOCK) do { \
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

    // ---- 829..835: Fragment ALU, half mats, inv trig, absdiff, bool vec, mul24/mad24, half frexp/ldexp ----
    RUN_FSQ_W24("829_frag_half2x2_3x3_4x4_ops",                    "fs_half_sq_mats_w24",     {});
    RUN_FSQ_W24("830_frag_float_acos_asin_atan_sqrt_rsqrt_half",   "fs_inv_trig_vec_w24",     {});
    RUN_FSQ_W24("831_frag_int_abs_diff_vec2_vec3_vec4",            "fs_absdiff_all_vecs_w24", {});
    RUN_FSQ_W24("832_frag_bool_vec_any_all_select_not",            "fs_bool_vec_ops_w24",     {});
    RUN_FSQ_W24("833_frag_uint_int_mad24_mul24",                   "fs_mul24_mad24_w24",      {});
    RUN_FSQ_W24("834_frag_float_step_smoothstep_mix_clamp_vec2_vec3","fs_step_smooth_vec23_w24",{});
    RUN_FSQ_W24("835_frag_half_frexp_ldexp",                       "fs_half_frexp_ldexp_w24", {});

    // ---- 836: packed_* struct in constant buffer ----
    if (!w_filter || strstr("836_frag_packed_vec_struct_cbuf", w_filter)) {
        struct __attribute__((packed)) PackedHostW24 {
            float p3[3];
            int32_t tag;
            uint16_t h3[3];
            int16_t s2[2];
            uint8_t uc4[4];
            int32_t i3[3];
        };
        struct PackedHostW24 cfg = {
            {0.8f, 0.6f, 0.4f}, 5,
            {0x3800, 0x3A00, 0x3C00}, // half 0.5, 0.75, 1.0
            {120, -40},
            {50, 180, 210, 255},
            {30, 40, 50}
        };
        id<MTLBuffer> cb0 = [dev newBufferWithBytes:&cfg length:sizeof(cfg) options:MTLResourceStorageModeShared];
        RUN_FSQ_W24("836_frag_packed_vec_struct_cbuf", "fs_packed_cbuf_w24", {
            [_enc setFragmentBuffer:cb0 offset:0 atIndex:0];
        });
    }

    // ---- 837: gl_FragCoord + front_facing with CullModeNone ----
    if (!w_filter || strstr("837_frag_frag_coord_and_front_facing_cull_none", w_filter)) {
        float verts[6 * 8] = {
            // Left tri CCW (front)
            -0.85f,-0.75f,0,1, 1,1,1,1, -0.05f,-0.75f,0,1, 1,1,1,1, -0.05f,0.75f,0,1, 1,1,1,1,
            // Right tri CW (back)
             0.05f,-0.75f,0,1, 1,1,1,1,  0.05f, 0.75f,0,1, 1,1,1,1,  0.85f,-0.75f,0,1, 1,1,1,1,
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tri_list", @"fs_fragcoord_ff_w24", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setCullMode:MTLCullModeNone];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "837_frag_frag_coord_and_front_facing_cull_none", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 838: Fragment depth output [[depth(greater)]] & [[depth(less)]] ----
    if (!w_filter || strstr("838_frag_depth_output_greater_and_less", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *d1 = [MTLRenderPipelineDescriptor new];
        d1.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; d1.fragmentFunction = [lib newFunctionWithName:@"fs_depth_out_gt_w24"];
        d1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; d1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        MTLRenderPipelineDescriptor *d2 = [MTLRenderPipelineDescriptor new];
        d2.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; d2.fragmentFunction = [lib newFunctionWithName:@"fs_depth_out_lt_w24"];
        d2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; d2.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:d1 error:nil];
        id<MTLRenderPipelineState> p2 = [dev newRenderPipelineStateWithDescriptor:d2 error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setDepthStencilState:dss];
        [enc setRenderPipelineState:p1]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setRenderPipelineState:p2]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "838_frag_depth_output_greater_and_less", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 839: Multiple early returns inside nested loop & switch ----
    RUN_FSQ_W24("839_frag_early_return_in_loop_and_switch", "fs_early_ret_nested_w24", {});

    // ---- 840: 8 simultaneous constant buffers (buffer 0..7) ----
    if (!w_filter || strstr("840_frag_8_cbufs_all_slots", w_filter)) {
        float cols[8][4] = {
            {0.9f,0.1f,0.1f,1}, {0.1f,0.9f,0.1f,1}, {0.1f,0.2f,0.9f,1}, {0.9f,0.9f,0.1f,1},
            {0.9f,0.2f,0.8f,1}, {0.1f,0.8f,0.9f,1}, {0.9f,0.5f,0.1f,1}, {0.6f,0.6f,0.7f,1},
        };
        id<MTLBuffer> bs[8];
        for (int i = 0; i < 8; ++i) bs[i] = [dev newBufferWithBytes:cols[i] length:16 options:MTLResourceStorageModeShared];
        RUN_FSQ_W24("840_frag_8_cbufs_all_slots", "fs_8_cbufs_w24", {
            for (int i = 0; i < 8; ++i) [_enc setFragmentBuffer:bs[i] offset:0 atIndex:(NSUInteger)i];
        });
    }

    // ---- 841: depthcube_array sample_compare ----
    if (!w_filter || strstr("841_tex_cube_array_sample_compare_depth", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureTypeCubeArray; td.pixelFormat = MTLPixelFormatDepth32Float;
        td.width = 16; td.height = 16; td.arrayLength = 2;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> dca = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t sl = 0; sl < 12; ++sl) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.depthAttachment.texture = dca; rp.depthAttachment.slice = sl;
            rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore;
            rp.depthAttachment.clearDepth = ((sl & 1u) == 0u) ? 0.3 : 0.8;
            [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> scmp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W24("841_tex_cube_array_sample_compare_depth", "fs_depth_cube_arr_cmp_w24", {
            [_enc setFragmentTexture:dca atIndex:0]; [_enc setFragmentSamplerState:scmp atIndex:0];
        });
    }

    // ---- 842: texture2d_array sample with int2 offset & explicit level ----
    if (!w_filter || strstr("842_tex_2d_array_sample_offset_and_lod", w_filter)) {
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
                    px[o+1] = (uint8_t)(x * 16 + 8);
                    px[o+2] = (uint8_t)(y * 16 + 8);
                    px[o+3] = 255;
                }
            [ta replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W24("842_tex_2d_array_sample_offset_and_lod", "fs_2da_off_lod_w24", {
            [_enc setFragmentTexture:ta atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 843: texture3d sample with int3 offset & explicit level ----
    if (!w_filter || strstr("843_tex_3d_sample_offset_and_lod", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:td];
        uint8_t px[8 * 8 * 8 * 4];
        for (int z = 0; z < 8; ++z)
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    int o = ((z * 8 + y) * 8 + x) * 4;
                    px[o+0] = (uint8_t)(x * 32 + 16);
                    px[o+1] = (uint8_t)(y * 32 + 16);
                    px[o+2] = (uint8_t)(z * 32 + 16);
                    px[o+3] = 255;
                }
        [t3d replaceRegion:MTLRegionMake3D(0, 0, 0, 8, 8, 8) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:8 * 4 bytesPerImage:8 * 8 * 4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W24("843_tex_3d_sample_offset_and_lod", "fs_3d_off_lod_w24", {
            [_enc setFragmentTexture:t3d atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 844: texture2d read from explicit mip levels 0, 1, 2 ----
    if (!w_filter || strstr("844_tex_2d_read_mip_levels", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 3, 1);
        for (uint32_t mip = 0; mip < 3; ++mip) {
            uint32_t sz = 16u >> mip;
            uint8_t px[16 * 16 * 4];
            for (uint32_t y = 0; y < sz; ++y)
                for (uint32_t x = 0; x < sz; ++x) {
                    uint32_t o = (y * sz + x) * 4;
                    px[o+0] = (uint8_t)(mip == 0 ? (x * 16) : 30);
                    px[o+1] = (uint8_t)(mip == 1 ? (y * 32) : 40);
                    px[o+2] = (uint8_t)(mip == 2 ? ((x + y) * 35) : 50);
                    px[o+3] = 255;
                }
            [t replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:mip withBytes:px bytesPerRow:sz * 4];
        }
        RUN_FSQ_W24("844_tex_2d_read_mip_levels", "fs_2d_read_mips_w24", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 845: texture2d_array read from explicit mip levels 0 & 1 ----
    if (!w_filter || strstr("845_tex_2d_array_read_mip_levels", w_filter)) {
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
                        px[o+1] = (uint8_t)(mip * 120 + x * 120 / sz);
                        px[o+2] = (uint8_t)(y * 255 / sz);
                        px[o+3] = 255;
                    }
                [ta replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:mip slice:sl withBytes:px bytesPerRow:sz * 4 bytesPerImage:sz * sz * 4];
            }
        }
        RUN_FSQ_W24("845_tex_2d_array_read_mip_levels", "fs_2da_read_mips_w24", {
            [_enc setFragmentTexture:ta atIndex:0];
        });
    }

    // ---- 846: texture3d read from explicit mip levels 0 & 1 ----
    if (!w_filter || strstr("846_tex_3d_read_mip_levels", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 2;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:td];
        for (uint32_t mip = 0; mip < 2; ++mip) {
            uint32_t sz = 8u >> mip;
            uint8_t px[8 * 8 * 8 * 4];
            for (uint32_t z = 0; z < sz; ++z)
                for (uint32_t y = 0; y < sz; ++y)
                    for (uint32_t x = 0; x < sz; ++x) {
                        uint32_t o = ((z * sz + y) * sz + x) * 4;
                        px[o+0] = (uint8_t)(x * 255 / sz + mip * 50);
                        px[o+1] = (uint8_t)(y * 255 / sz);
                        px[o+2] = (uint8_t)(z * 255 / sz);
                        px[o+3] = 255;
                    }
            [t3d replaceRegion:MTLRegionMake3D(0, 0, 0, sz, sz, sz) mipmapLevel:mip slice:0 withBytes:px bytesPerRow:sz * 4 bytesPerImage:sz * sz * 4];
        }
        RUN_FSQ_W24("846_tex_3d_read_mip_levels", "fs_3d_read_mips_w24", {
            [_enc setFragmentTexture:t3d atIndex:0];
        });
    }

    // ---- 847: R16Float & RG16Float RT + sample ----
    if (!w_filter || strstr("847_tex_r16float_rg16float_rt_and_sample", w_filter)) {
        id<MTLTexture> tr = make_tex2d(dev, MTLPixelFormatR16Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> trg = make_tex2d(dev, MTLPixelFormatRG16Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pr = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg16u_rt_w22", MTLPixelFormatR16Float, nil, nil);
        id<MTLRenderPipelineState> prg = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg16u_rt_w22", MTLPixelFormatRG16Float, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(tr, 0,0,0,1)];
        [e1 setRenderPipelineState:pr]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(trg, 0,0,0,1)];
        [e2 setRenderPipelineState:prg]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W24("847_tex_r16float_rg16float_rt_and_sample", "fs_r16_rg16_pair_w22", {
            [_enc setFragmentTexture:tr atIndex:0]; [_enc setFragmentTexture:trg atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 848: R32Sint & RG16Sint RT + read ----
    if (!w_filter || strstr("848_tex_r32sint_rg16sint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_r32s_w20", MTLPixelFormatR32Sint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg16s_w20", MTLPixelFormatRG16Sint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W24("848_tex_r32sint_rg16sint_rt_and_read", "fs_read_int_rts_w20", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 849: R8Uint & RG8Uint RT + read ----
    if (!w_filter || strstr("849_tex_r8uint_rg8uint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_r8u_rg8u_w24", MTLPixelFormatR8Uint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_r8u_rg8u_w24", MTLPixelFormatRG8Uint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W24("849_tex_r8uint_rg8uint_rt_and_read", "fs_read_r8u_rg8u_w24", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 850: R8Sint & RG8Sint RT + read ----
    if (!w_filter || strstr("850_tex_r8sint_rg8sint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_r8s_rg8s_w24", MTLPixelFormatR8Sint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_r8s_rg8s_w24", MTLPixelFormatRG8Sint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W24("850_tex_r8sint_rg8sint_rt_and_read", "fs_read_r8s_rg8s_w24", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 851: Blit copyFromTexture 3D subregion -> buffer ----
    if (!w_filter || strstr("851_blit_copy_tex3d_to_buf_and_verify", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:td];
        uint8_t px[8 * 8 * 4 * 4];
        for (int z = 0; z < 4; ++z)
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    int o = ((z * 8 + y) * 8 + x) * 4;
                    px[o+0] = (uint8_t)(x * 30 + 1); px[o+1] = (uint8_t)(y * 30 + 2);
                    px[o+2] = (uint8_t)(z * 60 + 3); px[o+3] = 255;
                }
        [t3d replaceRegion:MTLRegionMake3D(0, 0, 0, 8, 8, 4) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:8 * 4 bytesPerImage:8 * 8 * 4];
        id<MTLBuffer> dst = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        memset(dst.contents, 0, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:t3d sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(2, 2, 1) sourceSize:MTLSizeMake(4, 4, 2)
                   toBuffer:dst destinationOffset:16 destinationBytesPerRow:24 destinationBytesPerImage:96];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "851_blit_copy_tex3d_to_buf_and_verify", dst, 64);
    }

    // ---- 852: Blit copyFromTexture cube face 3 -> buffer ----
    if (!w_filter || strstr("852_blit_copy_texcube_to_buf_and_verify", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        for (uint32_t f = 0; f < 6; ++f) {
            uint8_t px[8 * 8 * 4];
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    int o = (y * 8 + x) * 4;
                    px[o+0] = (uint8_t)(f * 40 + x); px[o+1] = (uint8_t)(y * 30);
                    px[o+2] = (uint8_t)(f * 35 + 10); px[o+3] = 255;
                }
            [tc replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:f withBytes:px bytesPerRow:8 * 4 bytesPerImage:8 * 8 * 4];
        }
        id<MTLBuffer> dst = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        memset(dst.contents, 0, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:tc sourceSlice:3 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1)
                   toBuffer:dst destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:256];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "852_blit_copy_texcube_to_buf_and_verify", dst, 64);
    }

    // ---- 853: Vertex 2-comp normalized integer formats ----
    if (!w_filter || strstr("853_vtx_format_uchar2n_char2n_ushort2n_short2n", w_filter)) {
        typedef struct { float p[2]; uint8_t uc[2]; int8_t c[2]; uint16_t us[2]; int16_t s[2]; } VN2;
        VN2 verts[6] = {
            {{-0.78f,-0.78f},{240, 20},{-100, 40},{60000,10000},{-28000,10000}},
            {{ 0.78f,-0.78f},{ 20,240},{ 110,-60},{ 5000,60000},{ 28000,-20000}},
            {{ 0.78f, 0.78f},{180,200},{  60, 90},{45000,55000},{ 15000,22000}},
            {{-0.78f,-0.78f},{240, 20},{-100, 40},{60000,10000},{-28000,10000}},
            {{ 0.78f, 0.78f},{180,200},{  60, 90},{45000,55000},{ 15000,22000}},
            {{-0.78f, 0.78f},{ 90,150},{ -30,110},{20000,35000},{-10000,26000}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;            vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar2Normalized;  vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar2Normalized;   vd.attributes[2].offset = 10; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUShort2Normalized; vd.attributes[3].offset = 12; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatShort2Normalized;  vd.attributes[4].offset = 16; vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VN2);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_norm2_w24", @"fs_vcol_w16", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "853_vtx_format_uchar2n_char2n_ushort2n_short2n", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 854: Vertex 1-comp scalar attributes (Float, Int, UInt, Half) ----
    if (!w_filter || strstr("854_vtx_format_float_int_uint_half_scalar", w_filter)) {
        typedef struct { float p[2]; float sf; int32_t si; uint32_t su; uint16_t sh; uint16_t pad; } VS1;
        VS1 verts[6] = {
            {{-0.78f,-0.78f}, 0.9f, -80,  40, 0x3800, 0},
            {{ 0.78f,-0.78f}, 0.1f,  80, 220, 0x3C00, 0},
            {{ 0.78f, 0.78f}, 0.7f,  40, 180, 0x3400, 0},
            {{-0.78f,-0.78f}, 0.9f, -80,  40, 0x3800, 0},
            {{ 0.78f, 0.78f}, 0.7f,  40, 180, 0x3400, 0},
            {{-0.78f, 0.78f}, 0.4f, -20, 250, 0x3A00, 0},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat;  vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatInt;    vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUInt;   vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatHalf;   vd.attributes[4].offset = 20; vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VS1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_scalar_w24", @"fs_vcol_w16", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "854_vtx_format_float_int_uint_half_scalar", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 855: 4 vertex buffers with mixed step functions/rates ----
    if (!w_filter || strstr("855_vtx_4_vertex_buffers_mixed_rates", w_filter)) {
        float pos[6 * 2] = {-1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1};
        float uvs[6 * 2] = {0,0, 1,0, 1,1, 0,0, 1,1, 0,1};
        float offs[4 * 2] = {-0.48f,-0.48f, 0.48f,-0.48f, -0.48f,0.48f, 0.48f,0.48f};
        float cols[2 * 4] = {0.95f,0.3f,0.2f,1.0f, 0.2f,0.85f,0.95f,1.0f};
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat2; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.attributes[3].format = MTLVertexFormatFloat4; vd.attributes[3].offset = 0; vd.attributes[3].bufferIndex = 3;
        vd.layouts[0].stride = 8;  vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8;  vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[2].stride = 8;  vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 1;
        vd.layouts[3].stride = 16; vd.layouts[3].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[3].stepRate = 2;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_4vbuf_mixed_w24", @"fs_vcol_w16", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLBuffer> b0 = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:uvs length:sizeof(uvs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b3 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:b0 offset:0 atIndex:0]; [enc setVertexBuffer:b1 offset:0 atIndex:1];
        [enc setVertexBuffer:b2 offset:0 atIndex:2]; [enc setVertexBuffer:b3 offset:0 atIndex:3];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "855_vtx_4_vertex_buffers_mixed_rates", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 856: Indexed UInt16 with baseVertex=2 & baseInstance=1 ----
    if (!w_filter || strstr("856_vtx_indexed_u16_with_base_vertex_and_base_inst", w_filter)) {
        typedef struct { float p[2]; float c[4]; } VI;
        VI verts[6] = {
            {{-9,-9},{0,0,0,1}}, {{-9,-9},{0,0,0,1}},
            {{-0.42f,-0.42f},{0.9f,0.2f,0.2f,1}}, {{ 0.42f,-0.42f},{0.2f,0.9f,0.2f,1}},
            {{ 0.42f, 0.42f},{0.2f,0.2f,0.9f,1}}, {{-0.42f, 0.42f},{0.9f,0.8f,0.1f,1}},
        };
        uint16_t idx16[8] = {0, 0, 0, 1, 2, 0, 2, 3};
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VI);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_idx_base_w16", @"fs_vcol_w16", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx16 length:sizeof(idx16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
                       indexBuffer:ib indexBufferOffset:4 instanceCount:3 baseVertex:2 baseInstance:1];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "856_vtx_indexed_u16_with_base_vertex_and_base_inst", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 857: 4x MSAA render + MultisampleResolve -> pass 2 sample ----
    if (!w_filter || strstr("857_rp_load_action_dontcare_and_store_resolve", w_filter)) {
        MTLTextureDescriptor *md = [MTLTextureDescriptor new];
        md.textureType = MTLTextureType2DMultisample; md.pixelFormat = MTLPixelFormatRGBA8Unorm;
        md.width = W; md.height = H; md.sampleCount = 4; md.usage = MTLTextureUsageRenderTarget;
        md.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:md];
        id<MTLTexture> res = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_grad_color_w17"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.rasterSampleCount = 4;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].resolveTexture = res;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.1, 1.0);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "857_rp_load_action_dontcare_and_store_resolve", res, (uint32_t)W, (uint32_t)H);
    }

    // ---- 858: Two-sided stencil (frontFaceStencil vs backFaceStencil) ----
    if (!w_filter || strstr("858_rp_stencil_two_sided_front_back", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> st = make_tex2d(dev, MTLPixelFormatStencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        // Pass 1: front (CCW) replaces with ref=5, back (CW) increments (0->1)
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.backFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
        // Pass 2: draw green where stencil==5 (front), blue where stencil==1 (back)
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        float q2[12 * 8] = {
            // Left CCW (front)
            -0.85f,-0.75f,0,1, 0.2,0.2,0.2,1, -0.05f,-0.75f,0,1, 0.2,0.2,0.2,1, -0.05f,0.75f,0,1, 0.2,0.2,0.2,1,
            -0.85f,-0.75f,0,1, 0.2,0.2,0.2,1, -0.05f, 0.75f,0,1, 0.2,0.2,0.2,1, -0.85f,0.75f,0,1, 0.2,0.2,0.2,1,
            // Right CW (back)
             0.05f,-0.75f,0,1, 0.2,0.2,0.2,1,  0.05f, 0.75f,0,1, 0.2,0.2,0.2,1,  0.85f,0.75f,0,1, 0.2,0.2,0.2,1,
             0.05f,-0.75f,0,1, 0.2,0.2,0.2,1,  0.85f, 0.75f,0,1, 0.2,0.2,0.2,1,  0.85f,-0.75f,0,1, 0.2,0.2,0.2,1,
        };
        float qg[6 * 8] = {-1,-1,0,1,0.2,0.9,0.3,1, 1,-1,0,1,0.2,0.9,0.3,1, 1,1,0,1,0.2,0.9,0.3,1, -1,-1,0,1,0.2,0.9,0.3,1, 1,1,0,1,0.2,0.9,0.3,1, -1,1,0,1,0.2,0.9,0.3,1};
        float qb[6 * 8] = {-1,-1,0,1,0.2,0.3,0.95,1, 1,-1,0,1,0.2,0.3,0.95,1, 1,1,0,1,0.2,0.3,0.95,1, -1,-1,0,1,0.2,0.3,0.95,1, 1,1,0,1,0.2,0.3,0.95,1, -1,1,0,1,0.2,0.3,0.95,1};
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bg = [dev newBufferWithBytes:qg length:sizeof(qg) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithBytes:qb length:sizeof(qb) options:MTLResourceStorageModeShared];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setFrontFacingWinding:MTLWindingCounterClockwise]; [enc setCullMode:MTLCullModeNone];
        [enc setDepthStencilState:s1]; [enc setStencilReferenceValue:5];
        [enc setVertexBuffer:b1 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
        [enc setDepthStencilState:s2]; [enc setStencilReferenceValue:5];
        [enc setVertexBuffer:bg offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setStencilReferenceValue:1];
        [enc setVertexBuffer:bb offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "858_rp_stencil_two_sided_front_back", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 859: Separate RGB vs Alpha blend factors & ops ----
    if (!w_filter || strstr("859_rp_blend_alpha_channel_separate", w_filter)) {
        id<MTLTexture> rt1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_grad_color_w17", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.colorAttachments[0].blendingEnabled = YES;
                d.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
                d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
                d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                d.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMin;
                d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
                d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
            });
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt1, 0.2, 0.4, 0.6, 0.35)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W24("859_rp_blend_alpha_channel_separate", "fs_vis_rgba_alpha_w24", {
            [_enc setFragmentTexture:rt1 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 860: 4 quadrants via 4 setViewport calls ----
    if (!w_filter || strstr("860_rp_viewport_subrect_quadrants", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_grad_color_w17", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        MTLViewport vps[4] = {
            {2, 2, 28, 28, 0, 1}, {34, 2, 28, 28, 0, 1},
            {2, 34, 28, 28, 0, 1}, {34, 34, 28, 28, 0, 1},
        };
        for (int i = 0; i < 4; ++i) {
            [enc setViewport:vps[i]];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "860_rp_viewport_subrect_quadrants", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 861: threadgroup atomic_uint all ops ----
    if (!w_filter || strstr("861_comp_atomic_tg_u32_add_sub_and_or_xor", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:7 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_tg_atomic_u32_w24"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "861_comp_atomic_tg_u32_add_sub_and_or_xor", bo, 7);
    }

    // ---- 862: threadgroup struct array ----
    if (!w_filter || strstr("862_comp_tg_struct_array", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_tg_struct_arr_w24"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "862_comp_tg_struct_array", bo, 32);
    }

    // ---- 863: simd_prefix_inclusive_product & exclusive_product ----
    if (!w_filter || strstr("863_comp_simd_prefix_product_f32_i32", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_prefix_prod_w24"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "863_comp_simd_prefix_product_f32_i32", bo, 16);
    }

    // ---- 864: quad_shuffle_up, quad_shuffle_down, quad_product ----
    if (!w_filter || strstr("864_comp_quad_prefix_and_product", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_quad_ext_w24"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "864_comp_quad_prefix_and_product", bo, 16);
    }

    // ---- 865: 64-bit ulong bitwise + popcount, clz, ctz ----
    if (!w_filter || strstr("865_comp_i64_bitwise_and_popcnt_clz_ctz", w_filter)) {
        uint64_t in64[16];
        for (int i = 0; i < 8; ++i) {
            in64[i * 2 + 0] = (0x000123456789ABCDULL >> (i * 4)) | (1ULL << (i + 3));
            in64[i * 2 + 1] = (0x00F0F0F00F0F0F00ULL << i) | (1ULL << (i * 5 + 2));
        }
        id<MTLBuffer> bi = [dev newBufferWithBytes:in64 length:sizeof(in64) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_i64_bitcnt_w24"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "865_comp_i64_bitwise_and_popcnt_clz_ctz", bo, 32);
    }

    // ---- 866: Compute sample texture2d_array -> write texture2d_array ----
    if (!w_filter || strstr("866_comp_tex2d_array_sample_and_write", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td];
        id<MTLTexture> dst = [dev newTextureWithDescriptor:td];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            uint8_t px[16 * 16 * 4];
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    int o = (y * 16 + x) * 4;
                    px[o+0] = (uint8_t)(sl * 60 + 20); px[o+1] = (uint8_t)(x * 16); px[o+2] = (uint8_t)(y * 16); px[o+3] = 255;
                }
            [src replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_sample_write_2da_w24"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:src atIndex:0]; [ce setTexture:dst atIndex:1]; [ce setSamplerState:smp atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2, 2, 4) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W24("866_comp_tex2d_array_sample_and_write", "fs_sample_2da_4slices_w19", {
            [_enc setFragmentTexture:dst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 867: Compute sample texture3d -> write texture3d ----
    if (!w_filter || strstr("867_comp_tex3d_sample_and_write", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td];
        id<MTLTexture> dst = [dev newTextureWithDescriptor:td];
        uint8_t px[8 * 8 * 4 * 4];
        for (int z = 0; z < 4; ++z)
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    int o = ((z * 8 + y) * 8 + x) * 4;
                    px[o+0] = (uint8_t)(x * 32 + 16); px[o+1] = (uint8_t)(y * 32 + 16); px[o+2] = (uint8_t)(40 + z * 65); px[o+3] = 255;
                }
        [src replaceRegion:MTLRegionMake3D(0, 0, 0, 8, 8, 4) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:8 * 4 bytesPerImage:8 * 8 * 4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_sample_write_3d_w24"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:src atIndex:0]; [ce setTexture:dst atIndex:1]; [ce setSamplerState:smp atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 4) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W24("867_comp_tex3d_sample_and_write", "fs_sample_3d_plain_w23", {
            [_enc setFragmentTexture:dst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 868: E2E Deferred G-Buffer (Albedo + Normal + Depth) -> Lighting Pass ----
    if (!w_filter || strstr("868_e2e_deferred_gbuf_2pass_lighting", w_filter)) {
        id<MTLTexture> g_alb = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> g_nrm = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> g_dep = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_gbuf_mrt_w24"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = g_alb; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[1].texture = g_nrm; rp.colorAttachments[1].loadAction = MTLLoadActionClear; rp.colorAttachments[1].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = g_dep; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 0.5;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:p1]; [enc setDepthStencilState:dss];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W24("868_e2e_deferred_gbuf_2pass_lighting", "fs_deferred_shade_w24", {
            [_enc setFragmentTexture:g_alb atIndex:0];
            [_enc setFragmentTexture:g_nrm atIndex:1];
            [_enc setFragmentTexture:g_dep atIndex:2];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    #undef RUN_FSQ_W24
}
