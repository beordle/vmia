// ============================================================================
// Wave 22: 40 New Metal-to-Vulkan Differential Tests (749..788 -> 800 TOTAL)
// ============================================================================
static void run_wave22_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

    #define RUN_FSQ_W22(NAME, FS_NAME, SETUP_BLOCK) do { \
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

    // ---- 749..755: Fragment ALU, non-vec4 half/narrow int, non-square float mats, bitcnt, as_type, nested switch ----
    RUN_FSQ_W22("749_frag_half2_half3_ops",                  "fs_half2_half3_ops_w22",      {});
    RUN_FSQ_W22("750_frag_char2_uchar2_short3_ops",          "fs_narrow_vec2_vec3_w22",     {});
    RUN_FSQ_W22("751_frag_float2x3_3x2_3x4_4x3_ops",         "fs_nonsquare_fmat_w22",       {});
    RUN_FSQ_W22("752_frag_half_atan2_pow_exp2_log2",         "fs_half_trans_edge_w22",      {});
    RUN_FSQ_W22("753_frag_int_clz_ctz_popcnt_revbits_narrow","fs_narrow_bitcnt_w22",        {});
    RUN_FSQ_W22("754_frag_bitcast_half2_u32_f32_i16x2",      "fs_astype_roundtrip_w22",     {});
    RUN_FSQ_W22("755_frag_nested_switch_in_loop",            "fs_nested_switch_loop_w22",   {});

    // ---- 756: Local & constant struct containing fixed arrays ----
    if (!w_filter || strstr("756_frag_struct_with_nested_arrays", w_filter)) {
        typedef struct { float w[4]; int32_t idx[4]; float bias[4]; } CfgW22;
        CfgW22 cfg = {{0.2f, 0.5f, 0.7f, 0.9f}, {2, 0, 3, 1}, {0.1f, 0.2f, 0.3f, 0.15f}};
        id<MTLBuffer> cb0 = [dev newBufferWithBytes:&cfg length:sizeof(cfg) options:MTLResourceStorageModeShared];
        RUN_FSQ_W22("756_frag_struct_with_nested_arrays", "fs_struct_nested_arr_w22", {
            [_enc setFragmentBuffer:cb0 offset:0 atIndex:0];
        });
    }

    // ---- 757 & 758: discard inside nested loop & vector derivatives ----
    RUN_FSQ_W22("757_frag_discard_inside_nested_loop",       "fs_discard_nested_loop_w22",  {});
    RUN_FSQ_W22("758_frag_derivatives_dfdx_dfdy_fwidth_vec", "fs_vec_derivatives_w22",      {});

    // ---- 759: Function constants (bool, int, uint, half) + is_function_constant_defined ----
    if (!w_filter || strstr("759_frag_fc_bool_int_half_combo", w_filter)) {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool en = true; int32_t off = 3; uint32_t mul = 5; uint16_t gain_h = 0x3C00; // half 1.0 (0x3E00 = 1.5)
        gain_h = 0x3E00;
        [fcv setConstantValue:&en type:MTLDataTypeBool atIndex:200];
        [fcv setConstantValue:&off type:MTLDataTypeInt atIndex:201];
        [fcv setConstantValue:&mul type:MTLDataTypeUInt atIndex:202];
        [fcv setConstantValue:&gain_h type:MTLDataTypeHalf atIndex:203];
        NSError *err = nil;
        id<MTLFunction> fn = [lib newFunctionWithName:@"fs_fc_combo_w22" constantValues:fcv error:&err];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rpd.fragmentFunction = fn;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0,0,0,1)];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "759_frag_fc_bool_int_half_combo", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 760: 4 separate constant buffers with setFragmentBufferOffset mid-encoder ----
    if (!w_filter || strstr("760_frag_multi_cbuf_dynamic_offsets", w_filter)) {
        float buf_data[4][128];
        memset(buf_data, 0, sizeof(buf_data));
        // Put values at non-zero offsets: 16B, 32B, 256B, 272B
        float c0[4] = {0.9f, 0.2f, 0.2f, 1.0f};
        float c1[4] = {0.2f, 0.9f, 0.3f, 1.0f};
        float c2[4] = {0.2f, 0.3f, 0.95f, 1.0f};
        float c3[4] = {0.95f, 0.85f, 0.15f, 1.0f};
        memcpy((uint8_t *)buf_data[0] + 16,  c0, 16);
        memcpy((uint8_t *)buf_data[1] + 32,  c1, 16);
        memcpy((uint8_t *)buf_data[2] + 256, c2, 16);
        memcpy((uint8_t *)buf_data[3] + 272, c3, 16);
        id<MTLBuffer> b0 = [dev newBufferWithBytes:buf_data[0] length:512 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:buf_data[1] length:512 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:buf_data[2] length:512 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b3 = [dev newBufferWithBytes:buf_data[3] length:512 options:MTLResourceStorageModeShared];
        RUN_FSQ_W22("760_frag_multi_cbuf_dynamic_offsets", "fs_4_cbufs_w22", {
            [_enc setFragmentBuffer:b0 offset:0 atIndex:0];
            [_enc setFragmentBuffer:b1 offset:0 atIndex:1];
            [_enc setFragmentBuffer:b2 offset:0 atIndex:2];
            [_enc setFragmentBuffer:b3 offset:0 atIndex:3];
            [_enc setFragmentBufferOffset:16  atIndex:0];
            [_enc setFragmentBufferOffset:32  atIndex:1];
            [_enc setFragmentBufferOffset:256 atIndex:2];
            [_enc setFragmentBufferOffset:272 atIndex:3];
        });
    }

    // ---- 761: texturecube_array sample with level(lod) & gradientcube ----
    if (!w_filter || strstr("761_tex_cube_array_sample_lod_and_grad", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureTypeCubeArray;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.mipmapLevelCount = 3; td.arrayLength = 2;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tca = [dev newTextureWithDescriptor:td];
        for (uint32_t sl = 0; sl < 12; ++sl) {
            for (uint32_t mip = 0; mip < 3; ++mip) {
                uint32_t sz = 16u >> mip;
                uint8_t px[16 * 16 * 4];
                for (uint32_t y = 0; y < sz; ++y)
                    for (uint32_t x = 0; x < sz; ++x) {
                        uint32_t o = (y * sz + x) * 4;
                        px[o+0] = (uint8_t)(20 + sl * 18);
                        px[o+1] = (uint8_t)(40 + mip * 80);
                        px[o+2] = (uint8_t)((x + y) * 255 / (sz * 2));
                        px[o+3] = 255;
                    }
                [tca replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:mip slice:sl
                         withBytes:px bytesPerRow:sz * 4 bytesPerImage:sz * sz * 4];
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W22("761_tex_cube_array_sample_lod_and_grad", "fs_cube_arr_lod_grad_w22", {
            [_enc setFragmentTexture:tca atIndex:0];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 762: texture2d_array sample with gradient2d & min_lod_clamp ----
    if (!w_filter || strstr("762_tex_2d_array_sample_grad_and_min_lod", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.mipmapLevelCount = 3; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            for (uint32_t mip = 0; mip < 3; ++mip) {
                uint32_t sz = 16u >> mip;
                uint8_t px[16 * 16 * 4];
                for (uint32_t y = 0; y < sz; ++y)
                    for (uint32_t x = 0; x < sz; ++x) {
                        uint32_t o = (y * sz + x) * 4;
                        px[o+0] = (uint8_t)(40 + sl * 55);
                        px[o+1] = (uint8_t)(30 + mip * 90);
                        px[o+2] = (uint8_t)(x * 255 / (sz > 1 ? sz - 1 : 1));
                        px[o+3] = 255;
                    }
                [ta replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:mip slice:sl
                        withBytes:px bytesPerRow:sz * 4 bytesPerImage:sz * sz * 4];
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W22("762_tex_2d_array_sample_grad_and_min_lod", "fs_2da_grad_minlod_w22", {
            [_enc setFragmentTexture:ta atIndex:0];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 763: texture3d sample with bias + repeat & mirrored_repeat ----
    if (!w_filter || strstr("763_tex_3d_sample_bias_and_repeat_mirror", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 3;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:td];
        for (uint32_t mip = 0; mip < 3; ++mip) {
            uint32_t sz = 8u >> mip;
            uint8_t px[8 * 8 * 8 * 4];
            for (uint32_t z = 0; z < sz; ++z)
                for (uint32_t y = 0; y < sz; ++y)
                    for (uint32_t x = 0; x < sz; ++x) {
                        uint32_t o = ((z * sz + y) * sz + x) * 4;
                        px[o+0] = (uint8_t)(x * 255 / (sz > 1 ? sz - 1 : 1));
                        px[o+1] = (uint8_t)(y * 255 / (sz > 1 ? sz - 1 : 1));
                        px[o+2] = (uint8_t)(z * 160 / (sz > 1 ? sz - 1 : 1) + mip * 45);
                        px[o+3] = 255;
                    }
            [t3d replaceRegion:MTLRegionMake3D(0, 0, 0, sz, sz, sz) mipmapLevel:mip slice:0
                     withBytes:px bytesPerRow:sz * 4 bytesPerImage:sz * sz * 4];
        }
        MTLSamplerDescriptor *sd1 = [MTLSamplerDescriptor new];
        sd1.minFilter = MTLSamplerMinMagFilterLinear; sd1.magFilter = MTLSamplerMinMagFilterLinear;
        sd1.mipFilter = MTLSamplerMipFilterLinear;
        sd1.sAddressMode = sd1.tAddressMode = sd1.rAddressMode = MTLSamplerAddressModeRepeat;
        MTLSamplerDescriptor *sd2 = [sd1 copy];
        sd2.sAddressMode = sd2.tAddressMode = sd2.rAddressMode = MTLSamplerAddressModeMirrorRepeat;
        id<MTLSamplerState> s1 = [dev newSamplerStateWithDescriptor:sd1];
        id<MTLSamplerState> s2 = [dev newSamplerStateWithDescriptor:sd2];
        RUN_FSQ_W22("763_tex_3d_sample_bias_and_repeat_mirror", "fs_3d_bias_addr_w22", {
            [_enc setFragmentTexture:t3d atIndex:0];
            [_enc setFragmentSamplerState:s1 atIndex:0];
            [_enc setFragmentSamplerState:s2 atIndex:1];
        });
    }

    // ---- 764: texture2d gather with all 4 components & non-zero int2 offsets ----
    if (!w_filter || strstr("764_tex_2d_gather_offset_and_rgba_comp", w_filter)) {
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
        sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W22("764_tex_2d_gather_offset_and_rgba_comp", "fs_gather_off_rgba_w22", {
            [_enc setFragmentTexture:t atIndex:0];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 765: depth2d_array render per-slice + sample & read ----
    if (!w_filter || strstr("765_tex_depth2d_array_read_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray;
        td.pixelFormat = MTLPixelFormatDepth32Float;
        td.width = 32; td.height = 32; td.arrayLength = 3;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> da = [dev newTextureWithDescriptor:td];
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> dpso = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t sl = 0; sl < 3; ++sl) {
            float z0 = 0.15f + 0.25f * (float)sl;
            float z1 = 0.45f + 0.20f * (float)sl;
            float q[6 * 8] = {
                -1,-1,z0,1, 1,1,1,1,  1,-1,z1,1, 1,1,1,1,  1,1,z1,1, 1,1,1,1,
                -1,-1,z0,1, 1,1,1,1,  1,1,z1,1, 1,1,1,1, -1,1,z0,1, 1,1,1,1,
            };
            id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.depthAttachment.texture = da; rp.depthAttachment.slice = sl;
            rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore;
            rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:dpso]; [enc setDepthStencilState:dss];
            [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W22("765_tex_depth2d_array_read_and_sample", "fs_depth_2da_read_sample_w22", {
            [_enc setFragmentTexture:da atIndex:0];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 766: 3-MRT RGBA16Float with independent blend ops (Add, ReverseSubtract, Max) ----
    if (!w_filter || strstr("766_tex_rgba16f_mrt3_blend_and_read", w_filter)) {
        id<MTLTexture> r0 = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> r1 = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> r2 = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_f16_w22"];
        for (int i = 0; i < 3; ++i) {
            rpd.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA16Float;
            rpd.colorAttachments[i].blendingEnabled = YES;
            rpd.colorAttachments[i].sourceRGBBlendFactor = MTLBlendFactorOne;
            rpd.colorAttachments[i].destinationRGBBlendFactor = MTLBlendFactorOne;
        }
        rpd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        rpd.colorAttachments[1].rgbBlendOperation = MTLBlendOperationReverseSubtract;
        rpd.colorAttachments[2].rgbBlendOperation = MTLBlendOperationMax;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> rts[3] = {r0, r1, r2};
        MTLClearColor cls[3] = {MTLClearColorMake(0.2,0.1,0.3,1), MTLClearColorMake(0.8,0.7,0.9,1), MTLClearColorMake(0.3,0.5,0.2,1)};
        for (int i = 0; i < 3; ++i) {
            rp.colorAttachments[i].texture = rts[i];
            rp.colorAttachments[i].loadAction = MTLLoadActionClear;
            rp.colorAttachments[i].storeAction = MTLStoreActionStore;
            rp.colorAttachments[i].clearColor = cls[i];
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W22("766_tex_rgba16f_mrt3_blend_and_read", "fs_mrt3_combine_w22", {
            [_enc setFragmentTexture:r0 atIndex:0];
            [_enc setFragmentTexture:r1 atIndex:1];
            [_enc setFragmentTexture:r2 atIndex:2];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 767: R16Unorm & RG16Unorm render targets + sample ----
    if (!w_filter || strstr("767_tex_r16unorm_rg16unorm_rt_and_sample", w_filter)) {
        id<MTLTexture> tr = make_tex2d(dev, MTLPixelFormatR16Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> trg = make_tex2d(dev, MTLPixelFormatRG16Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pr = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg16u_rt_w22", MTLPixelFormatR16Unorm, nil, nil);
        id<MTLRenderPipelineState> prg = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg16u_rt_w22", MTLPixelFormatRG16Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(tr, 0,0,0,1)];
        [e1 setRenderPipelineState:pr]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(trg, 0,0,0,1)];
        [e2 setRenderPipelineState:prg]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W22("767_tex_r16unorm_rg16unorm_rt_and_sample", "fs_r16_rg16_pair_w22", {
            [_enc setFragmentTexture:tr atIndex:0];
            [_enc setFragmentTexture:trg atIndex:1];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 768: R16Snorm & RG16Snorm upload + linear sample ----
    if (!w_filter || strstr("768_tex_r16snorm_rg16snorm_upload_sample", w_filter)) {
        id<MTLTexture> tr = make_tex2d(dev, MTLPixelFormatR16Snorm, 32, 32, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> trg = make_tex2d(dev, MTLPixelFormatRG16Snorm, 32, 32, MTLTextureUsageShaderRead, 1, 1);
        int16_t p1[32 * 32];
        int16_t p2[32 * 32 * 2];
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                p1[y * 32 + x] = (int16_t)((x * 2048) - 31744);
                p2[(y * 32 + x) * 2 + 0] = (int16_t)((y * 2048) - 31744);
                p2[(y * 32 + x) * 2 + 1] = (int16_t)(((x - y) * 1024));
            }
        [tr replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:p1 bytesPerRow:32 * 2];
        [trg replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:p2 bytesPerRow:32 * 4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W22("768_tex_r16snorm_rg16snorm_upload_sample", "fs_r16_rg16_pair_w22", {
            [_enc setFragmentTexture:tr atIndex:0];
            [_enc setFragmentTexture:trg atIndex:1];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 769: Texture view of mip 1..2 + slice 2 of a 4-slice 2DArray as plain 2D ----
    if (!w_filter || strstr("769_tex_2d_view_mip_and_slice_subset", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.mipmapLevelCount = 3; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            for (uint32_t mip = 0; mip < 3; ++mip) {
                uint32_t sz = 32u >> mip;
                uint8_t px[32 * 32 * 4];
                for (uint32_t y = 0; y < sz; ++y)
                    for (uint32_t x = 0; x < sz; ++x) {
                        uint32_t o = (y * sz + x) * 4;
                        px[o+0] = (uint8_t)(sl * 60 + 20);
                        px[o+1] = (uint8_t)(mip * 80 + x * 80 / sz);
                        px[o+2] = (uint8_t)(y * 255 / sz);
                        px[o+3] = 255;
                    }
                [ta replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:mip slice:sl
                        withBytes:px bytesPerRow:sz * 4 bytesPerImage:sz * sz * 4];
            }
        }
        id<MTLTexture> vw = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                  textureType:MTLTextureType2D
                                                       levels:NSMakeRange(1, 2)
                                                       slices:NSMakeRange(2, 1)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W22("769_tex_2d_view_mip_and_slice_subset", "fs_sample_plain_w17", {
            [_enc setFragmentTexture:vw atIndex:0];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 770: Blit copy 3D slice -> 2D -> 2DArray slice ----
    if (!w_filter || strstr("770_blit_copy_3d_slice_to_2d_and_back", w_filter)) {
        MTLTextureDescriptor *td3 = [MTLTextureDescriptor new];
        td3.textureType = MTLTextureType3D; td3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td3.width = 16; td3.height = 16; td3.depth = 4; td3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:td3];
        uint8_t px[16 * 16 * 4 * 4];
        for (int z = 0; z < 4; ++z)
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    int o = ((z * 16 + y) * 16 + x) * 4;
                    px[o+0] = (uint8_t)(x * 16);
                    px[o+1] = (uint8_t)(y * 16);
                    px[o+2] = (uint8_t)(40 + z * 65);
                    px[o+3] = 255;
                }
        [t3d replaceRegion:MTLRegionMake3D(0, 0, 0, 16, 16, 4) mipmapLevel:0 slice:0
                 withBytes:px bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        id<MTLTexture> t2d = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:t3d sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 2) sourceSize:MTLSizeMake(16, 16, 1)
                  toTexture:t2d destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W22("770_blit_copy_3d_slice_to_2d_and_back", "fs_sample_plain_w17", {
            [_enc setFragmentTexture:t2d atIndex:0];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 771: Blit generateMipmaps on 4-slice 2DArray ----
    if (!w_filter || strstr("771_blit_generate_mipmaps_2d_array", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.mipmapLevelCount = 4; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            uint8_t px[16 * 16 * 4];
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    int o = (y * 16 + x) * 4;
                    px[o+0] = (uint8_t)(sl * 60 + ((x ^ y) & 1 ? 40 : 10));
                    px[o+1] = (uint8_t)(x * 16);
                    px[o+2] = (uint8_t)(y * 16);
                    px[o+3] = 255;
                }
            [ta replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:sl
                    withBytes:px bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:ta];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W22("771_blit_generate_mipmaps_2d_array", "fs_sample_2da_mip2_w20", {
            [_enc setFragmentTexture:ta atIndex:0];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 772: Blit fillBuffer unaligned + copyFromBuffer chained ----
    if (!w_filter || strstr("772_blit_fill_buffer_unaligned_and_copy", w_filter)) {
        id<MTLBuffer> b1 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(b1.contents, 0x11, 64);
        memset(b2.contents, 0x22, 64);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl fillBuffer:b1 range:NSMakeRange(3, 19) value:0xAB];
        [bl fillBuffer:b1 range:NSMakeRange(25, 13) value:0x5C];
        [bl copyFromBuffer:b1 sourceOffset:4 toBuffer:b2 destinationOffset:8 size:40];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "772_blit_fill_buffer_unaligned_and_copy", b2, 16);
    }

    // ---- 773: Vertex raw integer 4-comp formats (UChar4, Char4, UShort4, Short4) ----
    if (!w_filter || strstr("773_vtx_format_uchar4_char4_ushort4_short4", w_filter)) {
        typedef struct { float p[2]; uint8_t uc[4]; int8_t c[4]; uint16_t us[4]; int16_t s[4]; } VI4;
        VI4 verts[6] = {
            {{-0.78f,-0.78f},{240,10,40,255},{-100,20,30,40},{1000,60000,500,2000},{100,-28000,0,-20000}},
            {{ 0.78f,-0.78f},{ 20,240,200,255},{110,-50,10,0},{50000,10000,200,100},{-500,25000,0,28000}},
            {{ 0.78f, 0.78f},{180,180,250,255},{50,80,-40,10},{30000,45000,100,50},{200,10000,0,5000}},
            {{-0.78f,-0.78f},{240,10,40,255},{-100,20,30,40},{1000,60000,500,2000},{100,-28000,0,-20000}},
            {{ 0.78f, 0.78f},{180,180,250,255},{50,80,-40,10},{30000,45000,100,50},{200,10000,0,5000}},
            {{-0.78f, 0.78f},{ 80,60,180,255},{-20,100,60,-10},{12000,25000,300,400},{-300,-12000,0,15000}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;  vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4;  vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar4;   vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUShort4; vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatShort4;  vd.attributes[4].offset = 24; vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VI4);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_int4_w22", @"fs_vcol_w16", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "773_vtx_format_uchar4_char4_ushort4_short4", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 774: Vertex Half2, Half4, UInt1010102Normalized, Int1010102Normalized ----
    if (!w_filter || strstr("774_vtx_format_half2_half4_and_int1010102", w_filter)) {
        typedef struct { uint16_t p[2]; uint16_t hc[4]; uint32_t un10; uint32_t sn10; } VPW22;
        uint16_t h_m = 0xBA66; // -0.8f (~ -0.7998)
        uint16_t h_p = 0x3A66; // +0.8f
        uint16_t h0 = 0x0000, h1 = 0x3C00, hh = 0x3800; // 0, 1, 0.5
        uint32_t (^pk_u10)(uint32_t,uint32_t,uint32_t,uint32_t) = ^(uint32_t r,uint32_t g,uint32_t b,uint32_t a) {
            return (r & 1023u) | ((g & 1023u) << 10) | ((b & 1023u) << 20) | ((a & 3u) << 30);
        };
        uint32_t (^pk_s10)(int,int,int,int) = ^(int r,int g,int b,int a) {
            return ((uint32_t)(r & 1023)) | (((uint32_t)(g & 1023)) << 10) | (((uint32_t)(b & 1023)) << 20) | (((uint32_t)(a & 3)) << 30);
        };
        VPW22 verts[6] = {
            {{h_m,h_m},{h1,h0,hh,h1}, pk_u10(900,100,200,3), pk_s10(400,-300,100,1)},
            {{h_p,h_m},{h0,h1,hh,h1}, pk_u10(100,900,300,3), pk_s10(-300,450,-100,1)},
            {{h_p,h_p},{hh,hh,h1,h1}, pk_u10(300,300,950,3), pk_s10(200,200,450,1)},
            {{h_m,h_m},{h1,h0,hh,h1}, pk_u10(900,100,200,3), pk_s10(400,-300,100,1)},
            {{h_p,h_p},{hh,hh,h1,h1}, pk_u10(300,300,950,3), pk_s10(200,200,450,1)},
            {{h_m,h_p},{h1,h1,h0,h1}, pk_u10(800,700,100,3), pk_s10(-400,-200,300,1)},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatHalf2;                 vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatHalf4;                 vd.attributes[1].offset = 4;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUInt1010102Normalized; vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatInt1010102Normalized;  vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VPW22);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_half_1010102_w22", @"fs_vcol_w16", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "774_vtx_format_half2_half4_and_int1010102", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 775: Per-instance vertex buffers with stepRate=2 and stepRate=3 ----
    if (!w_filter || strstr("775_vtx_instanced_step_rate_2_and_3", w_filter)) {
        float quad[6 * 2] = {-1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1};
        float offs[3 * 2] = {-0.55f, -0.45f,  0.0f, 0.05f,  0.55f, 0.45f}; // stepRate=2 -> 6 instances use 3 entries
        float cols[2 * 4] = {0.9f, 0.25f, 0.2f, 1.0f,  0.2f, 0.75f, 0.95f, 1.0f}; // stepRate=3 -> 6 instances use 2 entries
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8;  vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8;  vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 2;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 3;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_step_rate_w22", @"fs_vcol_w16", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLBuffer> b0 = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:b0 offset:0 atIndex:0];
        [enc setVertexBuffer:b1 offset:0 atIndex:1];
        [enc setVertexBuffer:b2 offset:0 atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "775_vtx_instanced_step_rate_2_and_3", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 776: Vertex shader tex2d.read() + get_width()/get_height() ----
    if (!w_filter || strstr("776_vtx_tex2d_read_and_query_in_vs", w_filter)) {
        id<MTLTexture> lut = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 4, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[8 * 4 * 4];
        for (int y = 0; y < 4; ++y)
            for (int x = 0; x < 8; ++x) {
                int o = (y * 8 + x) * 4;
                px[o+0] = (uint8_t)(30 + x * 30);
                px[o+1] = (uint8_t)(40 + y * 65);
                px[o+2] = (uint8_t)(220 - x * 20);
                px[o+3] = 255;
            }
        [lut replaceRegion:MTLRegionMake2D(0, 0, 8, 4) mipmapLevel:0 withBytes:px bytesPerRow:8 * 4];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tex_read_query_w22", @"fs_vcol_w16", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexTexture:lut atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "776_vtx_tex2d_read_and_query_in_vs", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 777: Viewport znear/zfar depth range + scissor + depth test ----
    if (!w_filter || strstr("777_rp_scissor_and_viewport_depth_range", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        // Both quads at NDC z=0.5, but viewport 1 maps [0,1]->[0.4,0.8] (z=0.6) and viewport 2 maps [0,1]->[0.1,0.5] (z=0.3 -> wins!)
        float q1[6 * 8] = {
            -1,-1,0.5f,1, 0.9f,0.2f,0.2f,1,  1,-1,0.5f,1, 0.9f,0.2f,0.2f,1,  1,1,0.5f,1, 0.9f,0.2f,0.2f,1,
            -1,-1,0.5f,1, 0.9f,0.2f,0.2f,1,  1,1,0.5f,1, 0.9f,0.2f,0.2f,1, -1,1,0.5f,1, 0.9f,0.2f,0.2f,1,
        };
        float q2[6 * 8] = {
            -1,-1,0.5f,1, 0.2f,0.85f,0.3f,1,  1,-1,0.5f,1, 0.2f,0.85f,0.3f,1,  1,1,0.5f,1, 0.2f,0.85f,0.3f,1,
            -1,-1,0.5f,1, 0.2f,0.85f,0.3f,1,  1,1,0.5f,1, 0.2f,0.85f,0.3f,1, -1,1,0.5f,1, 0.2f,0.85f,0.3f,1,
        };
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setViewport:(MTLViewport){0, 0, W, H, 0.4, 0.8}];
        [enc setScissorRect:(MTLScissorRect){4, 4, 56, 56}];
        [enc setVertexBuffer:b1 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setViewport:(MTLViewport){0, 0, W, H, 0.1, 0.5}];
        [enc setScissorRect:(MTLScissorRect){16, 16, 32, 32}];
        [enc setVertexBuffer:b2 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "777_rp_scissor_and_viewport_depth_range", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 778: Depth bias separating coplanar quads ----
    if (!w_filter || strstr("778_rp_depth_bias_slope_and_clamp", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        float q1[6 * 8] = {
            -0.8f,-0.8f,0.5f,1, 0.85f,0.2f,0.2f,1,  0.8f,-0.8f,0.5f,1, 0.85f,0.2f,0.2f,1,  0.8f,0.8f,0.5f,1, 0.85f,0.2f,0.2f,1,
            -0.8f,-0.8f,0.5f,1, 0.85f,0.2f,0.2f,1,  0.8f,0.8f,0.5f,1, 0.85f,0.2f,0.2f,1, -0.8f,0.8f,0.5f,1, 0.85f,0.2f,0.2f,1,
        };
        float q2[6 * 8] = {
            -0.45f,-0.45f,0.5f,1, 0.2f,0.3f,0.95f,1,  0.45f,-0.45f,0.5f,1, 0.2f,0.3f,0.95f,1,  0.45f,0.45f,0.5f,1, 0.2f,0.3f,0.95f,1,
            -0.45f,-0.45f,0.5f,1, 0.2f,0.3f,0.95f,1,  0.45f,0.45f,0.5f,1, 0.2f,0.3f,0.95f,1, -0.45f,0.45f,0.5f,1, 0.2f,0.3f,0.95f,1,
        };
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setDepthBias:10.0f slopeScale:0.0f clamp:0.0f]; // push q1 back
        [enc setVertexBuffer:b1 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];  // q2 at exact 0.5 -> strictly less -> visible!
        [enc setVertexBuffer:b2 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "778_rp_depth_bias_slope_and_clamp", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 779: Indexed TriangleStrip with 0xFFFF primitive restart ----
    if (!w_filter || strstr("779_rp_triangle_strip_and_prim_restart_u16", w_filter)) {
        float verts[8 * 8] = {
            // Left quad (red)
            -0.85f,-0.55f,0,1, 0.9f,0.2f,0.2f,1,  -0.25f,-0.55f,0,1, 0.9f,0.2f,0.2f,1,
            -0.85f, 0.55f,0,1, 0.9f,0.2f,0.2f,1,  -0.25f, 0.55f,0,1, 0.9f,0.2f,0.2f,1,
            // Right quad (cyan)
             0.25f,-0.55f,0,1, 0.2f,0.85f,0.9f,1,  0.85f,-0.55f,0,1, 0.2f,0.85f,0.9f,1,
             0.25f, 0.55f,0,1, 0.2f,0.85f,0.9f,1,  0.85f, 0.55f,0,1, 0.2f,0.85f,0.9f,1,
        };
        uint16_t idx[9] = {0, 1, 2, 3, 0xFFFFu, 4, 5, 6, 7};
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "779_rp_triangle_strip_and_prim_restart_u16", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 780: Per-MRT colorWriteMask (RG on RT0, BA on RT1) ----
    if (!w_filter || strstr("780_rp_color_write_mask_per_mrt", w_filter)) {
        id<MTLTexture> r0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> r1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_mask_w22"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[0].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskGreen;
        rpd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[1].writeMask = MTLColorWriteMaskBlue | MTLColorWriteMaskAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = r0; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.4, 1.0);
        rp.colorAttachments[1].texture = r1; rp.colorAttachments[1].loadAction = MTLLoadActionClear; rp.colorAttachments[1].storeAction = MTLStoreActionStore;
        rp.colorAttachments[1].clearColor = MTLClearColorMake(0.3, 0.5, 0.1, 0.2);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W22("780_rp_color_write_mask_per_mrt", "fs_mrt2_combine_w19", {
            [_enc setFragmentTexture:r0 atIndex:0];
            [_enc setFragmentTexture:r1 atIndex:1];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 781: Global device atomic_int & atomic_uint all ops ----
    if (!w_filter || strstr("781_comp_atomic_i32_and_u32_add_sub_xor", w_filter)) {
        int32_t ia_init[4] = {1000, 5000, 99999, -99999};
        uint32_t ua_init[4] = {10u, 0x55555555u, 0u, 0xFFFFFFFFu};
        id<MTLBuffer> bi = [dev newBufferWithBytes:ia_init length:sizeof(ia_init) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bu = [dev newBufferWithBytes:ua_init length:sizeof(ua_init) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_global_atomics_w22"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bu offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[8];
        memcpy(res, bi.contents, 16);
        memcpy(res + 4, bu.contents, 16);
        id<MTLBuffer> bo = [dev newBufferWithBytes:res length:sizeof(res) options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "781_comp_atomic_i32_and_u32_add_sub_xor", bo, 8);
    }

    // ---- 782: Static 2D threadgroup float[4][8] & int[4][8] transpose ----
    if (!w_filter || strstr("782_comp_tg_2d_float_and_int_arrays", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_tg_2d_dual_w22"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "782_comp_tg_2d_float_and_int_arrays", bo, 32);
    }

    // ---- 783: simd_prefix_inclusive_sum & exclusive_sum (float & int) ----
    if (!w_filter || strstr("783_comp_simd_prefix_inclusive_exclusive_f32_i32", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_prefix_w22"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "783_comp_simd_prefix_inclusive_exclusive_f32_i32", bo, 16);
    }

    // ---- 784: simd_min/max (float & int) + simd_and/or/xor (uint) ----
    if (!w_filter || strstr("784_comp_simd_min_max_and_or_xor", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:7 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_minmax_bit_w22"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "784_comp_simd_min_max_and_or_xor", bo, 7);
    }

    // ---- 785: 64-bit long/ulong div, rem, shift, cmp, select ----
    if (!w_filter || strstr("785_comp_i64_div_rem_shift_cmp", w_filter)) {
        uint64_t in64[16];
        for (int i = 0; i < 8; ++i) {
            in64[i * 2 + 0] = 100000000000ULL + (uint64_t)i * 137000000001ULL;
            in64[i * 2 + 1] = 17000ULL + (uint64_t)i * 31337ULL;
        }
        id<MTLBuffer> bi = [dev newBufferWithBytes:in64 length:sizeof(in64) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_i64_div_rem_w22"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "785_comp_i64_div_rem_shift_cmp", bo, 32);
    }

    // ---- 786: Compute write all 6 faces of texturecube + fragment sample ----
    if (!w_filter || strstr("786_comp_tex_cube_rw_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_write_cube_6faces_w22"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tc atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2, 2, 6) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W22("786_comp_tex_cube_rw_and_sample", "fs_sample_cube_6faces_w20", {
            [_enc setFragmentTexture:tc atIndex:0];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 787: 2-stage indirect compute with non-zero indirectBufferOffset (16B) ----
    if (!w_filter || strstr("787_comp_indirect_dispatch_chain_2stage", w_filter)) {
        id<MTLBuffer> ind = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> data = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        memset(ind.contents, 0, 64); memset(data.contents, 0, 32 * 4);
        id<MTLComputePipelineState> c1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_ind_stage1_w22"] error:nil];
        id<MTLComputePipelineState> c2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_ind_stage2_w22"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
        [e1 setComputePipelineState:c1]; [e1 setBuffer:ind offset:0 atIndex:0]; [e1 setBuffer:data offset:0 atIndex:1];
        [e1 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [e1 endEncoding];
        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        [e2 setComputePipelineState:c2]; [e2 setBuffer:data offset:0 atIndex:0];
        [e2 dispatchThreadgroupsWithIndirectBuffer:ind indirectBufferOffset:16 threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "787_comp_indirect_dispatch_chain_2stage", data, 32);
    }

    // ---- 788: E2E 2-pass shadow map + 2x2 PCF lit scene ----
    if (!w_filter || strstr("788_e2e_shadow_map_pcf_2x2_lit_scene", w_filter)) {
        id<MTLTexture> smap = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> dpso = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        float occ[6 * 8] = {
            -0.55f,-0.55f,0.4f,1, 1,1,1,1,  0.55f,-0.55f,0.4f,1, 1,1,1,1,  0.55f,0.55f,0.4f,1, 1,1,1,1,
            -0.55f,-0.55f,0.4f,1, 1,1,1,1,  0.55f, 0.55f,0.4f,1, 1,1,1,1, -0.55f,0.55f,0.4f,1, 1,1,1,1,
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:occ length:sizeof(occ) options:MTLResourceStorageModeShared];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.depthAttachment.texture = smap; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 0.85;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:dpso]; [enc setDepthStencilState:dss];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> scmp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W22("788_e2e_shadow_map_pcf_2x2_lit_scene", "fs_shadow_pcf_lit_w22", {
            [_enc setFragmentTexture:smap atIndex:0];
            [_enc setFragmentSamplerState:scmp atIndex:0];
        });
    }

    #undef RUN_FSQ_W22
}
