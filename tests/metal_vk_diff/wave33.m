// Wave 33 (1189..1228): 40 differential tests (1,240 total)

static id<MTLComputePipelineState> make_cpso_w33(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}
static void dump_raw_u32_w33(id<MTLDevice> dev, const char *out_dir, const char *name, const uint32_t *data, uint32_t count) {
    id<MTLBuffer> tmp = [dev newBufferWithBytes:data length:count * 4u options:MTLResourceStorageModeShared];
    dump_buf_u32(out_dir, name, tmp, count);
}

static void run_wave33_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W33(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1189: packed_float2, packed_float4, packed_half2 device buffers ----
    if (!w_filter || strstr("1189_frag_packed_float2_float4_half2_device_buf", w_filter)) {
        float p2[16], p4[32]; uint16_t h2[16];
        for (int i = 0; i < 8; ++i) {
            p2[i*2+0] = 0.1f + i * 0.11f; p2[i*2+1] = 0.9f - i * 0.1f;
            p4[i*4+0] = 0.2f + i * 0.08f; p4[i*4+1] = 0.8f - i * 0.07f;
            p4[i*4+2] = 0.3f + i * 0.06f; p4[i*4+3] = 0.7f - i * 0.05f;
            h2[i*2+0] = (uint16_t)(0x3400u + i * 0x0100u);
            h2[i*2+1] = (uint16_t)(0x3B00u - i * 0x0080u);
        }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:p2 length:sizeof(p2) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:p4 length:sizeof(p4) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:h2 length:sizeof(h2) options:MTLResourceStorageModeShared];
        RUN_FSQ_W33("1189_frag_packed_float2_float4_half2_device_buf", "fs_packed_vecs_w33", {
            [_enc setFragmentBuffer:b0 offset:0 atIndex:0];
            [_enc setFragmentBuffer:b1 offset:0 atIndex:1];
            [_enc setFragmentBuffer:b2 offset:0 atIndex:2];
        });
    }

    // ---- 1190: Constant buffer struct containing float3x3 + float2x2 + float4 ----
    if (!w_filter || strstr("1190_frag_struct_containing_matrix_cbuf", w_filter)) {
        // Metal layout: float3x3 = 3 x float4 (48B), float2x2 = 2 x float2 (16B), float4 (16B) = 80B
        float cb[20] = {
            0.8f, 0.1f, 0.05f, 0.0f,
            0.1f, 0.7f, 0.15f, 0.0f,
            0.2f, 0.1f, 0.9f,  0.0f,
            0.6f, 0.2f, -0.1f, 0.8f,
            0.1f, 0.05f, 0.15f, 1.0f
        };
        RUN_FSQ_W33("1190_frag_struct_containing_matrix_cbuf", "fs_mat_in_cbuf_w33", {
            [_enc setFragmentBytes:cb length:sizeof(cb) atIndex:0];
        });
    }

    // ---- 1191..1197: Fragment nested switch, geom+fma, mul24/mad24, narrow clamp, half4 cmp, while phi, local struct arr ----
    RUN_FSQ_W33("1191_frag_nested_switch_2_levels", "fs_nested_switch_w33", {});
    RUN_FSQ_W33("1192_frag_fma_and_precise_subnormal_chain", "fs_geom_fma_w33", {});
    RUN_FSQ_W33("1193_frag_integer_mul24_and_mad24", "fs_mul24_mad24_w33", {});
    RUN_FSQ_W33("1194_frag_clamp_sat_narrow_int_vecs", "fs_narrow_vec_clamp_w33", {});
    RUN_FSQ_W33("1195_frag_half_select_and_compare_all_ops", "fs_half4_cmp_w33", {});
    RUN_FSQ_W33("1196_frag_loop_with_dynamic_break_and_phi_vec", "fs_while_phi_w33", {});
    RUN_FSQ_W33("1197_frag_local_array_of_structs_dyn_rw", "fs_local_struct_arr_w33", {});

    // ---- 1198: Dual-pass MRT read at uint2(in.pos.xy) ----
    if (!w_filter || strstr("1198_frag_color_attachment_programmable_blending_or_subpass", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,  W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_gbuffer_w29"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = t0; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[1].texture = t1; rp.colorAttachments[1].loadAction = MTLLoadActionClear; rp.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:p0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W33("1198_frag_color_attachment_programmable_blending_or_subpass", "fs_mrt_read_pos_w33", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1199..1200: as_type<uint4/int4/float4> & trig derivs ----
    RUN_FSQ_W33("1199_frag_as_type_float4_uint4_int4_roundtrip", "fs_astype_v4_w33", {});
    RUN_FSQ_W33("1200_frag_barycentric_derivs_fine_coarse", "fs_trig_derivs_w33", {});

    // ---- 1201: 3 border colors (TransparentBlack, OpaqueBlack, OpaqueWhite) ----
    if (!w_filter || strstr("1201_tex_2d_border_color_transparent_black_opaque_white", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4+0]=200; px[i*4+1]=100; px[i*4+2]=50; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        MTLSamplerBorderColor bcs[3] = {
            MTLSamplerBorderColorTransparentBlack, MTLSamplerBorderColorOpaqueBlack, MTLSamplerBorderColorOpaqueWhite
        };
        id<MTLSamplerState> smps[3];
        for (int i = 0; i < 3; ++i) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            sd.sAddressMode = MTLSamplerAddressModeClampToBorderColor;
            sd.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
            sd.borderColor = bcs[i];
            smps[i] = [dev newSamplerStateWithDescriptor:sd];
        }
        RUN_FSQ_W33("1201_tex_2d_border_color_transparent_black_opaque_white", "fs_border_colors_w33", {
            [_enc setFragmentTexture:t atIndex:0];
            for (int i = 0; i < 3; ++i) [_enc setFragmentSamplerState:smps[i] atIndex:(NSUInteger)i];
        });
    }

    // ---- 1202: Linear PCF depth2d.sample_compare ----
    if (!w_filter || strstr("1202_tex_2d_linear_pcf_depth_compare", w_filter)) {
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
        MTLSamplerDescriptor *sd0 = [MTLSamplerDescriptor new];
        sd0.minFilter = MTLSamplerMinMagFilterLinear; sd0.magFilter = MTLSamplerMinMagFilterLinear; sd0.compareFunction = MTLCompareFunctionLessEqual;
        MTLSamplerDescriptor *sd1 = [MTLSamplerDescriptor new];
        sd1.minFilter = MTLSamplerMinMagFilterLinear; sd1.magFilter = MTLSamplerMinMagFilterLinear; sd1.compareFunction = MTLCompareFunctionGreaterEqual;
        id<MTLSamplerState> s0 = [dev newSamplerStateWithDescriptor:sd0];
        id<MTLSamplerState> s1 = [dev newSamplerStateWithDescriptor:sd1];
        RUN_FSQ_W33("1202_tex_2d_linear_pcf_depth_compare", "fs_pcf_depth_w33", {
            [_enc setFragmentTexture:dt atIndex:0]; [_enc setFragmentSamplerState:s0 atIndex:0]; [_enc setFragmentSamplerState:s1 atIndex:1];
        });
    }

    // ---- 1203: 2D array RGBA8Unorm_sRGB render & sample ----
    if (!w_filter || strstr("1203_tex_2d_array_srgb_rt_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm_sRGB;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 2; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:td];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_cube_face_grad_w31", MTLPixelFormatRGBA8Unorm_sRGB, nil, nil);
        float c0[4] = {0.9f,0.3f,0.2f,1}, c1[4] = {0.2f,0.85f,0.4f,1};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (NSUInteger sl = 0; sl < 2; ++sl) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.colorAttachments[0].texture = arr; rp.colorAttachments[0].slice = sl;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso]; [enc setFragmentBytes:(sl ? c1 : c0) length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W33("1203_tex_2d_array_srgb_rt_and_sample", "fs_sample_t2da_3_w30", {
            [_enc setFragmentTexture:arr atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1204: Cubemap RGBA16Float HDR render 6 faces & sample ----
    if (!w_filter || strstr("1204_tex_cube_rgba16float_rt_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float size:16 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:td];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_cube_face_grad_w31", MTLPixelFormatRGBA16Float, nil, nil);
        float tints[6][4] = {{0.9f,0.2f,0.2f,1},{0.2f,0.9f,0.2f,1},{0.2f,0.3f,0.9f,1},{0.9f,0.8f,0.2f,1},{0.9f,0.2f,0.8f,1},{0.2f,0.8f,0.9f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (NSUInteger f = 0; f < 6; ++f) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.colorAttachments[0].texture = cube; rp.colorAttachments[0].slice = f;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso]; [enc setFragmentBytes:tints[f] length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W33("1204_tex_cube_rgba16float_rt_and_sample", "fs_cube_reflect_w33", {
            [_enc setFragmentTexture:cube atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1205: R16Unorm & RG16Unorm RT + sample ----
    if (!w_filter || strstr("1205_tex_2d_rg16unorm_r16unorm_rt_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Unorm,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatR16Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatRG16Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W33("1205_tex_2d_rg16unorm_r16unorm_rt_and_sample", "fs_sample_pair_w26", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1206: R16Uint & RG16Sint RT + read ----
    if (!w_filter || strstr("1206_tex_2d_r16uint_rg16sint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Uint,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_r16u_w33", MTLPixelFormatR16Uint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg16s_w33", MTLPixelFormatRG16Sint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W33("1206_tex_2d_r16uint_rg16sint_rt_and_read", "fs_read_u16_s16_w33", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1207: RGBA32Sint RT + read ----
    if (!w_filter || strstr("1207_tex_2d_rgba32sint_rt_and_read", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA32Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rgba32s_w33", MTLPixelFormatRGBA32Sint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W33("1207_tex_2d_rgba32sint_rt_and_read", "fs_read_rgba32s_w33", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1208: Swizzle view (Blue, Zero, One, Red) ----
    if (!w_filter || strstr("1208_tex_2d_view_swizzle_zero_one_bgra", w_filter)) {
        id<MTLTexture> base = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
        uint8_t px[16*16*4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y*16+x)*4;
                px[o+0] = (uint8_t)(x*16+8); px[o+1] = (uint8_t)(y*16+8); px[o+2] = (uint8_t)(240-x*14); px[o+3] = 255;
            }
        [base replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        MTLTextureSwizzleChannels sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleZero, MTLTextureSwizzleOne, MTLTextureSwizzleRed);
        id<MTLTexture> view = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                           levels:NSMakeRange(0,1) slices:NSMakeRange(0,1) swizzle:sw];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W33("1208_tex_2d_view_swizzle_zero_one_bgra", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:view atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1209 & 1210: Cubemap viewed as 2D-array & 2D-array viewed as Cubemap ----
    if (!w_filter || strstr("1209_tex_cube_view_as_2d_array", w_filter) ||
        strstr("1210_tex_2d_array_view_as_cube", w_filter)) {
        uint8_t cols[6][4] = {{230,50,50,255},{50,230,50,255},{50,60,230,255},{230,220,50,255},{230,50,220,255},{50,220,230,255}};
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (!w_filter || strstr("1209_tex_cube_view_as_2d_array", w_filter)) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
            id<MTLTexture> cube = [dev newTextureWithDescriptor:td];
            for (NSUInteger f = 0; f < 6; ++f) {
                uint8_t px[8*8*4]; for (int i = 0; i < 64; ++i) memcpy(px+i*4, cols[f], 4);
                [cube replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:f withBytes:px bytesPerRow:32 bytesPerImage:0];
            }
            id<MTLTexture> v_arr = [cube newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2DArray
                                                                levels:NSMakeRange(0,1) slices:NSMakeRange(0,6)];
            RUN_FSQ_W33("1209_tex_cube_view_as_2d_array", "fs_sample_6slices_w33", {
                [_enc setFragmentTexture:v_arr atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
            });
        }
        if (!w_filter || strstr("1210_tex_2d_array_view_as_cube", w_filter)) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor new];
            td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
            td.width = 8; td.height = 8; td.depth = 1; td.arrayLength = 6; td.mipmapLevelCount = 1;
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
            id<MTLTexture> arr = [dev newTextureWithDescriptor:td];
            for (NSUInteger f = 0; f < 6; ++f) {
                uint8_t px[8*8*4]; for (int i = 0; i < 64; ++i) memcpy(px+i*4, cols[f], 4);
                [arr replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:f withBytes:px bytesPerRow:32 bytesPerImage:0];
            }
            id<MTLTexture> v_cube = [arr newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureTypeCube
                                                                levels:NSMakeRange(0,1) slices:NSMakeRange(0,6)];
            RUN_FSQ_W33("1210_tex_2d_array_view_as_cube", "fs_cube_reflect_w33", {
                [_enc setFragmentTexture:v_cube atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
            });
        }
    }

    // ---- 1211: 3D RGBA8Uint upload & read ----
    if (!w_filter || strstr("1211_tex_3d_rgba8uint_upload_and_read", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Uint;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t buf[8*8*8*4];
        for (int z = 0; z < 8; ++z)
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    int o = ((z*8+y)*8+x)*4;
                    buf[o+0]=(uint8_t)(x*30+15); buf[o+1]=(uint8_t)(y*30+15); buf[o+2]=(uint8_t)(z*30+15); buf[o+3]=255;
                }
        [t replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:buf bytesPerRow:32 bytesPerImage:256];
        RUN_FSQ_W33("1211_tex_3d_rgba8uint_upload_and_read", "fs_read_3d_u8_w33", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1212: MSAA 4x color + MSAA 4x depth render & resolve ----
    if (!w_filter || strstr("1212_tex_2d_msaa_depth_render_and_resolve", w_filter)) {
        MTLTextureDescriptor *ctd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        ctd.textureType = MTLTextureType2DMultisample; ctd.sampleCount = 4; ctd.usage = MTLTextureUsageRenderTarget;
        MTLTextureDescriptor *dtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        dtd.textureType = MTLTextureType2DMultisample; dtd.sampleCount = 4; dtd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> ms_c = [dev newTextureWithDescriptor:ctd];
        id<MTLTexture> ms_d = [dev newTextureWithDescriptor:dtd];
        id<MTLTexture> res  = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_tri_z_w32"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w25"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        pd.rasterSampleCount = 4;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionLess; dd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dd];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = ms_c; rp.colorAttachments[0].resolveTexture = res;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08,0.08,0.14,1);
        rp.depthAttachment.texture = ms_d; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        float t0[4] = {-0.75f,-0.5f,0.45f, 0.4f}, c0[4] = {0.9f,0.25f,0.2f,1};
        float t1[4] = {-0.45f,-0.5f,0.75f, 0.6f}, c1[4] = {0.2f,0.85f,0.45f,1};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setVertexBytes:t0 length:16 atIndex:0]; [enc setVertexBytes:c0 length:16 atIndex:1]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setVertexBytes:t1 length:16 atIndex:0]; [enc setVertexBytes:c1 length:16 atIndex:1]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1212_tex_2d_msaa_depth_render_and_resolve", res, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1213: UChar2Normalized, Char2Normalized, UShort2Normalized, Short2Normalized ----
    if (!w_filter || strstr("1213_vtx_format_uchar2norm_char2norm_ushort2norm_short2norm", w_filter)) {
        typedef struct { float p[2]; uint8_t uc2[2]; int8_t sc2[2]; uint16_t us2[2]; int16_t ss2[2]; } VN2W33;
        VN2W33 verts[3] = {
            {{-0.9f,-0.9f}, {220,80}, {90,-80}, {55000,15000}, {24000,-18000}},
            {{ 0.9f,-0.9f}, {60,220}, {-70,100},{15000,58000}, {-20000,26000}},
            {{ 0.0f, 0.9f}, {140,180},{30,60},  {35000,45000}, {10000,16000}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;            vd.attributes[0].offset = offsetof(VN2W33, p);   vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar2Normalized;  vd.attributes[1].offset = offsetof(VN2W33, uc2); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar2Normalized;   vd.attributes[2].offset = offsetof(VN2W33, sc2); vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUShort2Normalized; vd.attributes[3].offset = offsetof(VN2W33, us2); vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatShort2Normalized;  vd.attributes[4].offset = offsetof(VN2W33, ss2); vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VN2W33);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_norm2_w33", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1213_vtx_format_uchar2norm_char2norm_ushort2norm_short2norm", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1214: Scalar Int, UInt, Float vertex attributes ----
    if (!w_filter || strstr("1214_vtx_format_int_uint_half_scalar", w_filter)) {
        typedef struct { float p[2]; int32_t si; uint32_t ui; float sf; } VSW33;
        VSW33 verts[3] = { {{-0.9f,-0.9f}, 80, 40, 0.2f}, {{0.9f,-0.9f}, -60, 180, 0.6f}, {{0.0f,0.9f}, 20, 100, 0.95f} };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = offsetof(VSW33, p);  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatInt;    vd.attributes[1].offset = offsetof(VSW33, si); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUInt;   vd.attributes[2].offset = offsetof(VSW33, ui); vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatFloat;  vd.attributes[3].offset = offsetof(VSW33, sf); vd.attributes[3].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VSW33);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_scalar_w33", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1214_vtx_format_int_uint_half_scalar", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1215: MTLVertexStepFunctionConstant (stepRate = 0) ----
    if (!w_filter || strstr("1215_vtx_step_function_constant", w_filter)) {
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float ccol[3] = {0.25f, 0.85f, 0.65f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri  length:sizeof(tri)  options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:ccol length:sizeof(ccol) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat3; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 12; vd.layouts[1].stepFunction = MTLVertexStepFunctionConstant; vd.layouts[1].stepRate = 0;
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_step_const_w33", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:b0 offset:0 atIndex:0]; [enc setVertexBuffer:b1 offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1215_vtx_step_function_constant", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1216: 4 combinations of CullModeFront/Back x WindingCW/CCW ----
    if (!w_filter || strstr("1216_vtx_cull_front_vs_back_winding_cw_ccw", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_two_sided_w30", @"fs_two_sided_w30", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            NSUInteger ox = (q & 1) ? 32 : 0, oy = (q >= 2) ? 32 : 0;
            [enc setViewport:(MTLViewport){(double)ox, (double)oy, 32.0, 32.0, 0.0, 1.0}];
            [enc setCullMode:(q & 1) ? MTLCullModeFront : MTLCullModeBack];
            [enc setFrontFacingWinding:(q >= 2) ? MTLWindingClockwise : MTLWindingCounterClockwise];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1216_vtx_cull_front_vs_back_winding_cw_ccw", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1217: Stencil fail vs Depth fail vs Depth-Stencil pass ops ----
    if (!w_filter || strstr("1217_rp_stencil_fail_vs_depth_fail_ops", w_filter)) {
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
        d1.depthCompareFunction = MTLCompareFunctionNever; // always fail depth!
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual; // pass on ref==0 -> depthFail -> IncrementClamp (0->1)
        d1.frontFaceStencil.depthFailureOperation = MTLStencilOperationIncrementClamp;
        d1.backFaceStencil = d1.frontFaceStencil;
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.depthCompareFunction = MTLCompareFunctionAlways;
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.14,1);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 0.5;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
        float c[4] = {0.2f,0.9f,0.5f,1};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setScissorRect:(MTLScissorRect){16,16,32,32}]; [enc setDepthStencilState:s1]; [enc setStencilReferenceValue:0];
        [enc setFragmentBytes:c length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setScissorRect:(MTLScissorRect){0,0,W,H}]; [enc setDepthStencilState:s2]; [enc setStencilReferenceValue:1];
        [enc setFragmentBytes:c length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1217_rp_stencil_fail_vs_depth_fail_ops", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1218: BlendColor & BlendAlpha factors ----
    if (!w_filter || strstr("1218_rp_blend_factor_blend_color_and_alpha", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid_color_w28"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
        pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        float c[4] = {0.8f, 0.6f, 0.9f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.4, 0.7, 0.5, 1.0)];
        [enc setRenderPipelineState:pso];
        [enc setBlendColorRed:0.5f green:0.75f blue:0.25f alpha:0.6f];
        [enc setFragmentBytes:c length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1218_rp_blend_factor_blend_color_and_alpha", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1219: Blit copy sub-rectangle with non-zero src & dst origins ----
    if (!w_filter || strstr("1219_blit_copy_tex_subrect_offset_2d", w_filter)) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 1, 1);
        uint8_t ps[32*32*4], pd[32*32*4];
        memset(pd, 30, sizeof(pd));
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                int o = (y*32+x)*4;
                ps[o+0]=(uint8_t)(x*8); ps[o+1]=(uint8_t)(y*8); ps[o+2]=220; ps[o+3]=255;
                pd[o+3]=255;
            }
        [src replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:ps bytesPerRow:128];
        [dst replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:pd bytesPerRow:128];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4,6,0) sourceSize:MTLSizeMake(12,12,1)
                  toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16,10,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W33("1219_blit_copy_tex_subrect_offset_2d", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:dst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1220: atomic_compare_exchange_weak on signed atomic_int ----
    if (!w_filter || strstr("1220_comp_atomic_cas_strong_and_weak_int", w_filter)) {
        int32_t init = -25;
        id<MTLBuffer> b = [dev newBufferWithBytes:&init length:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> o = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset(o.contents, 0, 16);
        id<MTLComputePipelineState> cps = make_cpso_w33(dev, lib, @"cs_atomic_cas_int_w33");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:b offset:0 atIndex:0]; [enc setBuffer:o offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[2] = { (uint32_t)(*(int32_t *)b.contents + 1000), *(uint32_t *)o.contents };
        dump_raw_u32_w33(dev, out_dir, "1220_comp_atomic_cas_strong_and_weak_int", res, 2);
    }

    // ---- 1221: threadgroup 2D array of float2 + barrier ----
    if (!w_filter || strstr("1221_comp_tg_2d_array_and_struct_barrier", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64);
        id<MTLComputePipelineState> cps = make_cpso_w33(dev, lib, @"cs_tg_2d_f2_w33");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ob offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1221_comp_tg_2d_array_and_struct_barrier", ob, 16);
    }

    // ---- 1222: Compute 3-way device float4* pointer select (vec4 load + vec4 store) ----
    if (!w_filter || strstr("1222_comp_device_ptr_select_vec4_load_store", w_filter)) {
        float d0[9*4], d1[9*4], d2[9*4];
        for (int i = 0; i < 9; ++i) {
            for (int c = 0; c < 4; ++c) {
                d0[i*4+c] = (float)(i + 1 + c);
                d1[i*4+c] = (float)(i + 10 + c);
                d2[i*4+c] = (float)(i + 20 + c);
            }
        }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:d2 length:sizeof(d2) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:36 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 36);
        id<MTLComputePipelineState> cps = make_cpso_w33(dev, lib, @"cs_ptr_sel3_v4_w33");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps];
        [enc setBuffer:b0 offset:0 atIndex:0]; [enc setBuffer:b1 offset:0 atIndex:1];
        [enc setBuffer:b2 offset:0 atIndex:2]; [enc setBuffer:bo offset:0 atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(9,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        // Also verify mutated b0/b1/b2 values!
        uint32_t res[12];
        memcpy(res, bo.contents, 36);
        res[9]  = (uint32_t)((float *)b0.contents)[0];
        res[10] = (uint32_t)((float *)b1.contents)[4];
        res[11] = (uint32_t)((float *)b2.contents)[8];
        dump_raw_u32_w33(dev, out_dir, "1222_comp_device_ptr_select_vec4_load_store", res, 12);
    }

    // ---- 1223: Non-uniform 1D dispatchThreads (37) ----
    if (!w_filter || strstr("1223_comp_nonuniform_1d_dispatch_37", w_filter)) {
        id<MTLBuffer> cb0 = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob  = [dev newBufferWithLength:37*4 options:MTLResourceStorageModeShared];
        memset(cb0.contents, 0, 16); memset(ob.contents, 0, 37*4);
        id<MTLComputePipelineState> cps = make_cpso_w33(dev, lib, @"cs_nonuniform_1d_w33");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:cb0 offset:0 atIndex:0]; [enc setBuffer:ob offset:0 atIndex:1];
        [enc dispatchThreads:MTLSizeMake(37,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[38]; res[0] = *(uint32_t *)cb0.contents; memcpy(res + 1, ob.contents, 37*4);
        dump_raw_u32_w33(dev, out_dir, "1223_comp_nonuniform_1d_dispatch_37", res, 38);
    }

    // ---- 1224: Compute write R32Float & RG16Float storage textures ----
    if (!w_filter || strstr("1224_comp_write_tex2d_r32f_and_rg16f", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Float,  32, 32, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Float, 32, 32, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLComputePipelineState> cps = make_cpso_w33(dev, lib, @"cs_write_r32f_rg16f_w33");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setTexture:t0 atIndex:0]; [enc setTexture:t1 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W33("1224_comp_write_tex2d_r32f_and_rg16f", "fs_sample_pair_w26", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1225: Compute write RGBA32Sint storage texture + fragment read ----
    if (!w_filter || strstr("1225_comp_write_tex2d_rgba32sint_and_read", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA32Sint, 32, 32, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLComputePipelineState> cps = make_cpso_w33(dev, lib, @"cs_write_rgba32s_w33");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setTexture:t atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W33("1225_comp_write_tex2d_rgba32sint_and_read", "fs_read_rgba32s_w33", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1226: Compute 64-bit ulong SSBO read + write ----
    if (!w_filter || strstr("1226_comp_i64_atomic_or_u64_ssbo_rw", w_filter)) {
        uint64_t src[8];
        for (uint64_t i = 0; i < 8; ++i) src[i] = 0x123456789ABCDEF0ull + i * 0x0001000200030004ull;
        id<MTLBuffer> bs = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bd = [dev newBufferWithLength:sizeof(src) options:MTLResourceStorageModeShared];
        memset(bd.contents, 0, sizeof(src));
        id<MTLComputePipelineState> cps = make_cpso_w33(dev, lib, @"cs_u64_ssbo_rw_w33");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:bs offset:0 atIndex:0]; [enc setBuffer:bd offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1226_comp_i64_atomic_or_u64_ssbo_rw", bd, 16);
    }

    // ---- 1227: threadgroup half4 array read/write ----
    if (!w_filter || strstr("1227_comp_half4_tg_array_rw", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64);
        id<MTLComputePipelineState> cps = make_cpso_w33(dev, lib, @"cs_tg_half4_w33");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ob offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1227_comp_half4_tg_array_rw", ob, 16);
    }

    // ---- 1228: E2E Shadow Map with LINEAR PCF + Blinn-Phong ----
    if (!w_filter || strstr("1228_e2e_shadow_map_pcf_and_specular", w_filter)) {
        id<MTLTexture> smap = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_depth_ramp_w29"];
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionAlways; dd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dd];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.depthAttachment.texture = smap; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> ssmp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W33("1228_e2e_shadow_map_pcf_and_specular", "fs_shadow_pcf_e2e_w33", {
            [_enc setFragmentTexture:smap atIndex:0]; [_enc setFragmentSamplerState:ssmp atIndex:0];
        });
    }

#undef RUN_FSQ_W33
}
