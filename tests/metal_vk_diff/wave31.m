// Wave 31 (1109..1148): 40 differential tests (1,160 total)

static id<MTLComputePipelineState> make_cpso_w31(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}

static void run_wave31_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W31(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1109..1119: Fragment deep language, math, dynamic vector/mat, LUT ----
    RUN_FSQ_W31("1109_frag_struct_of_arrays_and_nested_structs", "fs_nested_struct_arr_w31", {});
    RUN_FSQ_W31("1110_frag_vector_dynamic_index_read_write", "fs_vec_dyn_rw_w31", {});
    RUN_FSQ_W31("1111_frag_short_and_char_arithmetic_overflow", "fs_narrow_int_arith_w31", {});
    RUN_FSQ_W31("1112_frag_int64_bitwise_shift_and_cmp", "fs_i64_shift_cmp_w31", {});
    RUN_FSQ_W31("1113_frag_fast_math_and_precise_trig", "fs_math_suite_w31", {});
    RUN_FSQ_W31("1114_frag_dfdx_dfdy_fwidth_on_vec4", "fs_vec4_derivs_w31", {});
    RUN_FSQ_W31("1115_frag_select_on_vectors_and_half", "fs_vec_select_w31", {});
    RUN_FSQ_W31("1116_frag_do_while_and_early_return_in_loop", "fs_dowhile_ret_w31", {});
    RUN_FSQ_W31("1117_frag_constant_addrspace_lut_array", "fs_const_lut_w31", {});
    RUN_FSQ_W31("1118_frag_matrix_column_and_element_mutation", "fs_mat4_mutate_w31", {});
    RUN_FSQ_W31("1119_frag_step_smoothstep_mix_on_vec4", "fs_vec_interp_ops_w31", {});

    // ---- 1120: [[depth(greater)]] & [[depth(less)]] ----
    if (!w_filter || strstr("1120_frag_frag_depth_greater_and_less_qualifiers", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_depth_gt_w31"];
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_depth_lt_w31"];
        id<MTLRenderPipelineState> p2 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionLess; dd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dd];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setDepthStencilState:dss];
        [enc setRenderPipelineState:p1]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setRenderPipelineState:p2]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1120_frag_frag_depth_greater_and_less_qualifiers", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1121..1123: Pixel-coord sampler & in-shader constexpr samplers ----
    if (!w_filter || strstr("1121_tex_2d_sample_pixel_coords", w_filter) ||
        strstr("1122_tex_2d_const_constexpr_sampler_in_shader", w_filter) ||
        strstr("1123_tex_2d_constexpr_sampler_pixel_clamp", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y*16+x)*4;
                px[o+0] = (uint8_t)(x*16+8); px[o+1] = (uint8_t)(y*16+8); px[o+2] = (uint8_t)(240 - x*12); px[o+3] = 255;
            }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.normalizedCoordinates = NO;
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> psmp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W31("1121_tex_2d_sample_pixel_coords", "fs_sample_pixel_coord_w31", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:psmp atIndex:0];
        });
        RUN_FSQ_W31("1122_tex_2d_const_constexpr_sampler_in_shader", "fs_constexpr_smp_norm_w31", {
            [_enc setFragmentTexture:t atIndex:0];
        });
        RUN_FSQ_W31("1123_tex_2d_constexpr_sampler_pixel_clamp", "fs_constexpr_smp_pix_w31", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1124..1126: Format-reinterpreting texture views (sRGB<->Unorm, RGBA8->R32Uint) ----
    if (!w_filter || strstr("1124_tex_2d_srgb_view_on_unorm_tex", w_filter) ||
        strstr("1125_tex_2d_unorm_view_on_srgb_tex", w_filter) ||
        strstr("1126_tex_2d_r32uint_view_on_rgba8unorm", w_filter)) {
        uint8_t px[16*16*4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y*16+x)*4;
                px[o+0] = (uint8_t)(x*15+15); px[o+1] = (uint8_t)(y*15+15); px[o+2] = 160; px[o+3] = 255;
            }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLTexture> t_lin = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
        [t_lin replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLTexture> v_srgb = [t_lin newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];
        RUN_FSQ_W31("1124_tex_2d_srgb_view_on_unorm_tex", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:v_srgb atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
        id<MTLTexture> t_srgb = make_tex2d(dev, MTLPixelFormatRGBA8Unorm_sRGB, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
        [t_srgb replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLTexture> v_lin = [t_srgb newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
        RUN_FSQ_W31("1125_tex_2d_unorm_view_on_srgb_tex", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:v_lin atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
        id<MTLTexture> v_u32 = [t_lin newTextureViewWithPixelFormat:MTLPixelFormatR32Uint];
        RUN_FSQ_W31("1126_tex_2d_r32uint_view_on_rgba8unorm", "fs_read_r32u_view_w31", {
            [_enc setFragmentTexture:v_u32 atIndex:0];
        });
    }

    // ---- 1127: Alpha blending on RG16Float & RGBA16Float RTs ----
    if (!w_filter || strstr("1127_tex_2d_rg16float_rt_blending", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRG16Float,   32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA16Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid_color_w28"];
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        NSError *err = nil;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRG16Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        float c[4] = {0.9f, 0.2f, 0.8f, 0.5f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0.2, 0.8, 0, 1)];
        [e0 setRenderPipelineState:p0]; [e0 setFragmentBytes:c length:16 atIndex:0];
        [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0.2, 0.8, 0.4, 1)];
        [e1 setRenderPipelineState:p1]; [e1 setFragmentBytes:c length:16 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W31("1127_tex_2d_rg16float_rt_blending", "fs_sample_pair_w26", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1128: R8Sint & RG8Uint RT + read ----
    if (!w_filter || strstr("1128_tex_2d_r8sint_rg8uint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Sint,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_r8s_w31", MTLPixelFormatR8Sint, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg8u_w31", MTLPixelFormatRG8Uint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W31("1128_tex_2d_r8sint_rg8uint_rt_and_read", "fs_read_int8_rts_w31", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1129: Render to all 6 faces of cubemap mip 0 & mip 1, sample both ----
    if (!w_filter || strstr("1129_tex_cube_render_to_all_faces_and_sample_lod", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.mipmapLevelCount = 2; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:td];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_cube_face_grad_w31", MTLPixelFormatRGBA8Unorm, nil, nil);
        float tints[6][4] = {{1,0.2f,0.2f,1},{0.2f,1,0.2f,1},{0.2f,0.3f,1,1},{1,0.9f,0.2f,1},{1,0.2f,0.9f,1},{0.2f,0.9f,1,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (NSUInteger lv = 0; lv < 2; ++lv) {
            for (NSUInteger f = 0; f < 6; ++f) {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
                rp.colorAttachments[0].texture = cube; rp.colorAttachments[0].level = lv; rp.colorAttachments[0].slice = f;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                float t[4] = {tints[f][0]*(lv?0.5f:1.0f), tints[f][1]*(lv?0.5f:1.0f), tints[f][2]*(lv?0.5f:1.0f), 1.0f};
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso]; [enc setFragmentBytes:t length:16 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
            }
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W31("1129_tex_cube_render_to_all_faces_and_sample_lod", "fs_sample_cube_lod01_w31", {
            [_enc setFragmentTexture:cube atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1130: 2D array render to slice 0 -> blit copy to slice 1 ----
    if (!w_filter || strstr("1130_tex_2d_array_render_and_blit_between_slices", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 2; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:td];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = arr; rp.colorAttachments[0].slice = 0;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:arr sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1)
                  toTexture:arr destinationSlice:1 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W31("1130_tex_2d_array_render_and_blit_between_slices", "fs_sample_t2da_3_w30", {
            [_enc setFragmentTexture:arr atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1131: 3D texture blit copy slice 0 -> slice 3 ----
    if (!w_filter || strstr("1131_tex_3d_blit_copy_slices", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 4; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t buf[8*8*4*4];
        memset(buf, 30, sizeof(buf));
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) {
                int o = (y*8+x)*4;
                buf[o+0] = (uint8_t)(x*32+16); buf[o+1] = (uint8_t)(y*32+16); buf[o+2] = 220; buf[o+3] = 255;
            }
        [t replaceRegion:MTLRegionMake3D(0,0,0,8,8,4) mipmapLevel:0 slice:0 withBytes:buf bytesPerRow:32 bytesPerImage:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,3)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W31("1131_tex_3d_blit_copy_slices", "fs_tex3d_read_w30", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1132: get_width(lod), get_height(lod), get_num_mip_levels ----
    if (!w_filter || strstr("1132_tex_2d_get_num_mip_levels_and_dims", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 4, 1);
        RUN_FSQ_W31("1132_tex_2d_get_num_mip_levels_and_dims", "fs_tex_mip_dims_w31", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1133: UChar4Normalized, Char4Normalized, UShort4Normalized, Short4Normalized ----
    if (!w_filter || strstr("1133_vtx_format_uchar4norm_char4norm_ushort4norm_short4norm", w_filter)) {
        typedef struct { float p[2]; uint8_t uc4[4]; int8_t sc4[4]; uint16_t us4[4]; int16_t ss4[4]; } VN4W31;
        VN4W31 verts[3] = {
            {{-0.9f,-0.9f}, {220,50,180,255}, {90,-80,40,127}, {55000,12000,40000,60000}, {24000,-18000,10000,32000}},
            {{ 0.9f,-0.9f}, {60,230,120,255}, {-70,100,-40,127}, {15000,58000,25000,30000}, {-20000,26000,-10000,32000}},
            {{ 0.0f, 0.9f}, {140,150,240,255}, {30,40,110,127}, {35000,35000,62000,50000}, {10000,12000,28000,32000}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;           vd.attributes[0].offset = offsetof(VN4W31, p);   vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = offsetof(VN4W31, uc4); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar4Normalized;  vd.attributes[2].offset = offsetof(VN4W31, sc4); vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUShort4Normalized;vd.attributes[3].offset = offsetof(VN4W31, us4); vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatShort4Normalized; vd.attributes[4].offset = offsetof(VN4W31, ss4); vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VN4W31);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_norm4_w31", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1133_vtx_format_uchar4norm_char4norm_ushort4norm_short4norm", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1134: Int1010102Normalized & UInt1010102Normalized ----
    if (!w_filter || strstr("1134_vtx_format_int1010102_uint1010102_norm", w_filter)) {
        typedef struct { float p[2]; uint32_t u10; uint32_t s10; } V10W31;
        auto uint32_t pack_u10 = (900u) | (200u << 10u) | (600u << 20u) | (3u << 30u);
        auto uint32_t pack_u10b = (200u) | (900u << 10u) | (400u << 20u) | (3u << 30u);
        auto uint32_t pack_u10c = (500u) | (500u << 10u) | (950u << 20u) | (3u << 30u);
        auto uint32_t pack_s10 = (400u & 0x3FFu) | (((uint32_t)-300 & 0x3FFu) << 10u) | ((200u & 0x3FFu) << 20u) | (1u << 30u);
        auto uint32_t pack_s10b = (((uint32_t)-300 & 0x3FFu)) | ((400u & 0x3FFu) << 10u) | (((uint32_t)-200 & 0x3FFu) << 20u) | (1u << 30u);
        auto uint32_t pack_s10c = (150u & 0x3FFu) | ((150u & 0x3FFu) << 10u) | ((450u & 0x3FFu) << 20u) | (1u << 30u);
        V10W31 verts[3] = {
            {{-0.9f,-0.9f}, pack_u10,  pack_s10},
            {{ 0.9f,-0.9f}, pack_u10b, pack_s10b},
            {{ 0.0f, 0.9f}, pack_u10c, pack_s10c},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;                  vd.attributes[0].offset = offsetof(V10W31, p);   vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUInt1010102Normalized;   vd.attributes[1].offset = offsetof(V10W31, u10); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatInt1010102Normalized;    vd.attributes[2].offset = offsetof(V10W31, s10); vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(V10W31);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_1010102_w31", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1134_vtx_format_int1010102_uint1010102_norm", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1135: MTLPrimitiveTypeLine & MTLPrimitiveTypeLineStrip (axis-aligned) ----
    if (!w_filter || strstr("1135_vtx_line_list_and_line_strip", w_filter)) {
        typedef struct { float p[2]; float c[3]; } VLW31;
        VLW31 lines[4] = {
            {{-0.75f, -0.5f}, {1,0.2f,0.2f}}, {{0.75f, -0.5f}, {1,0.8f,0.2f}},
            {{-0.75f,  0.5f}, {0.2f,1,0.3f}}, {{0.75f,  0.5f}, {0.2f,0.4f,1}},
        };
        VLW31 strip[4] = {
            {{-0.5f, -0.75f}, {1,0.3f,0.9f}}, {{-0.5f, 0.75f}, {0.3f,0.9f,1}},
            {{ 0.5f,  0.75f}, {0.9f,0.9f,0.3f}}, {{0.5f, -0.75f}, {1,0.5f,0.2f}},
        };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:lines length:sizeof(lines) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:strip length:sizeof(strip) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = offsetof(VLW31, p); vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat3; vd.attributes[1].offset = offsetof(VLW31, c); vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VLW31);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_poscol_w30", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:b0 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4];
        [enc setVertexBuffer:b1 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1135_vtx_line_list_and_line_strip", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1136: MTLTriangleFillModeLines wireframe (axis-aligned quad) ----
    if (!w_filter || strstr("1136_vtx_triangle_fill_mode_lines", w_filter)) {
        typedef struct { float p[2]; float c[3]; } VLW31;
        VLW31 quad[6] = {
            {{-0.625f,-0.625f},{1,0.3f,0.2f}}, {{0.625f,-0.625f},{0.2f,1,0.3f}}, {{0.625f,0.625f},{0.2f,0.4f,1}},
            {{-0.625f,-0.625f},{1,0.3f,0.2f}}, {{0.625f,0.625f},{0.2f,0.4f,1}}, {{-0.625f,0.625f},{1,0.9f,0.2f}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = offsetof(VLW31, p); vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat3; vd.attributes[1].offset = offsetof(VLW31, c); vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VLW31);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_poscol_w30", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setTriangleFillMode:MTLTriangleFillModeLines];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1136_vtx_triangle_fill_mode_lines", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1137: MTLDepthClipModeClamp (z = 1.5 clamped to 1.0 instead of clipped) ----
    if (!w_filter || strstr("1137_rp_depth_clip_mode_clamp", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_z_overflow_w31"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w25"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionLessEqual; dd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dd];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.14,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        float zval = 1.5f;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setDepthClipMode:MTLDepthClipModeClamp];
        [enc setVertexBytes:&zval length:4 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1137_rp_depth_clip_mode_clamp", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1138: MTLLoadActionLoad preserving pass 1 across two encoders in 1 CB ----
    if (!w_filter || strstr("1138_rp_clear_color_preserve_with_load_action", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_solid_color_w28", MTLPixelFormatRGBA8Unorm, nil, nil);
        float c1[4] = {0.9f,0.25f,0.2f,1}, c2[4] = {0.2f,0.85f,0.95f,1};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.08,0.08,0.14,1)];
        [e1 setRenderPipelineState:pso]; [e1 setScissorRect:(MTLScissorRect){4, 8, 24, 48}];
        [e1 setFragmentBytes:c1 length:16 atIndex:0]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor new];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionLoad; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso]; [e2 setScissorRect:(MTLScissorRect){36, 8, 24, 48}];
        [e2 setFragmentBytes:c2 length:16 atIndex:0]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1138_rp_clear_color_preserve_with_load_action", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1139: Render1 -> Blit -> Render2 in a single MTLCommandBuffer ----
    if (!w_filter || strstr("1139_rp_multiple_encoders_and_blit_in_one_cb", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample2d_simple_w26", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:t0 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1)
                  toTexture:t1 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 setFragmentTexture:t1 atIndex:0]; [e1 setFragmentSamplerState:smp atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1139_rp_multiple_encoders_and_blit_in_one_cb", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1140: atomic_store / atomic_load / atomic_exchange ----
    if (!w_filter || strstr("1140_comp_atomic_store_load_exchange_seq", w_filter)) {
        id<MTLBuffer> b = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> o = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(b.contents, 0, 64); memset(o.contents, 0, 64);
        id<MTLComputePipelineState> cps = make_cpso_w31(dev, lib, @"cs_atomic_sle_w31");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:b offset:0 atIndex:0]; [enc setBuffer:o offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1140_comp_atomic_store_load_exchange_seq", o, 16);
    }

    // ---- 1141: threadgroup float4 reduction ----
    if (!w_filter || strstr("1141_comp_tg_float4_reduction", w_filter)) {
        float inp[64];
        for (int i = 0; i < 16; ++i) {
            inp[i*4+0] = (float)(i + 1) * 0.5f; inp[i*4+1] = (float)(16 - i) * 0.25f;
            inp[i*4+2] = (float)(i % 4) + 1.0f; inp[i*4+3] = 1.5f;
        }
        id<MTLBuffer> ib = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 16);
        id<MTLComputePipelineState> cps = make_cpso_w31(dev, lib, @"cs_tg_f4_reduce_w31");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ib offset:0 atIndex:0]; [enc setBuffer:ob offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1141_comp_tg_float4_reduction", ob, 4);
    }

    // ---- 1142: 2D threadgroup builtins ----
    if (!w_filter || strstr("1142_comp_2d_threadgroup_and_linear_index", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:96*4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 96*4);
        id<MTLComputePipelineState> cps = make_cpso_w31(dev, lib, @"cs_2d_builtins_w31");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ob offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(3,2,1) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1142_comp_2d_threadgroup_and_linear_index", ob, 96);
    }

    // ---- 1143: Compute function constants specialization ----
    if (!w_filter || strstr("1143_comp_function_constants_specialization", w_filter)) {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool use_bias = true; uint32_t iters = 3u; float scale = 1.5f;
        [fcv setConstantValue:&use_bias type:MTLDataTypeBool  atIndex:310];
        [fcv setConstantValue:&iters    type:MTLDataTypeUInt  atIndex:311];
        [fcv setConstantValue:&scale    type:MTLDataTypeFloat atIndex:312];
        NSError *err = nil;
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_func_const_w31" constantValues:fcv error:&err];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ob offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1143_comp_function_constants_specialization", ob, 16);
    }

    // ---- 1144: 3 sequential compute dispatches in one encoder ----
    if (!w_filter || strstr("1144_comp_multiple_dispatches_shared_ssbo", w_filter)) {
        id<MTLBuffer> b = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(b.contents, 0, 64);
        id<MTLComputePipelineState> pa = make_cpso_w31(dev, lib, @"cs_seq_a_w31");
        id<MTLComputePipelineState> pb = make_cpso_w31(dev, lib, @"cs_seq_b_w31");
        id<MTLComputePipelineState> pc = make_cpso_w31(dev, lib, @"cs_seq_c_w31");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setBuffer:b offset:0 atIndex:0];
        [enc setComputePipelineState:pa]; [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [enc setComputePipelineState:pb]; [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [enc setComputePipelineState:pc]; [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1144_comp_multiple_dispatches_shared_ssbo", b, 16);
    }

    // ---- 1145: Compute write texture3d<float, access::write> + fragment read ----
    if (!w_filter || strstr("1145_comp_write_tex3d_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cps = make_cpso_w31(dev, lib, @"cs_write_tex3d_w31");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setTexture:t atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(2,2,2) threadsPerThreadgroup:MTLSizeMake(4,4,4)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W31("1145_comp_write_tex3d_and_sample", "fs_tex3d_read_w30", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1146: Compute 64-bit ulong multiply & XOR-fold ----
    if (!w_filter || strstr("1146_comp_u64_mul_and_bit_ops", w_filter)) {
        id<MTLBuffer> ob = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64);
        id<MTLComputePipelineState> cps = make_cpso_w31(dev, lib, @"cs_u64_mul_hash_w31");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ob offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1146_comp_u64_mul_and_bit_ops", ob, 16);
    }

    // ---- 1147: Compute half4x4 * half4 SSBO ----
    if (!w_filter || strstr("1147_comp_half_matrix_and_vec_ssbo", w_filter)) {
        uint16_t inp[32];
        for (int i = 0; i < 8; ++i) {
            inp[i*4+0] = 0x3C00u; inp[i*4+1] = 0x4000u;
            inp[i*4+2] = 0x3800u; inp[i*4+3] = (uint16_t)(0x3C00u + (uint16_t)(i * 0x0100u));
        }
        id<MTLBuffer> ib = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:sizeof(inp) options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, sizeof(inp));
        id<MTLComputePipelineState> cps = make_cpso_w31(dev, lib, @"cs_half_mat_ssbo_w31");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps]; [enc setBuffer:ib offset:0 atIndex:0]; [enc setBuffer:ob offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1147_comp_half_matrix_and_vec_ssbo", ob, 16);
    }

    // ---- 1148: E2E Compute mipmap downsample chain -> Fragment sample all 3 mips ----
    if (!w_filter || strstr("1148_e2e_compute_mip_gen_and_render", w_filter)) {
        id<MTLTexture> tex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32,
                                        MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView, 3, 1);
        uint8_t m0[32*32*4];
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                int o = (y*32+x)*4;
                m0[o+0] = (uint8_t)(((x ^ y) & 4) ? 240 : 40);
                m0[o+1] = (uint8_t)(y * 8);
                m0[o+2] = (uint8_t)(x * 8);
                m0[o+3] = 255;
            }
        [tex replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:m0 bytesPerRow:128];
        id<MTLTexture> v0 = [tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)];
        id<MTLTexture> v1 = [tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(1,1) slices:NSMakeRange(0,1)];
        id<MTLTexture> v2 = [tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(2,1) slices:NSMakeRange(0,1)];
        id<MTLComputePipelineState> cps = make_cpso_w31(dev, lib, @"cs_downsample_2x_w31");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
        [e1 setComputePipelineState:cps]; [e1 setTexture:v0 atIndex:0]; [e1 setTexture:v1 atIndex:1];
        [e1 dispatchThreadgroups:MTLSizeMake(2,2,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [e1 endEncoding];
        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        [e2 setComputePipelineState:cps]; [e2 setTexture:v1 atIndex:0]; [e2 setTexture:v2 atIndex:1];
        [e2 dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W31("1148_e2e_compute_mip_gen_and_render", "fs_sample_3mips_w31", {
            [_enc setFragmentTexture:tex atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

#undef RUN_FSQ_W31
}
