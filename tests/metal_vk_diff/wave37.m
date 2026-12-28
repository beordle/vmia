// Wave 37 (1349..1388): 40 differential tests (1,400 TOTAL MILESTONE!)

static id<MTLComputePipelineState> make_cpso_w37(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}
static void dump_raw_u32_w37(id<MTLDevice> dev, const char *out_dir, const char *name, const uint32_t *data, uint32_t count) {
    id<MTLBuffer> tmp = [dev newBufferWithBytes:data length:count * 4u options:MTLResourceStorageModeShared];
    dump_buf_u32(out_dir, name, tmp, count);
}

static void run_wave37_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W37(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1349: Pure constant negative int4 fragment return ----
    if (!w_filter || strstr("1349_frag_const_sint_vec_return_negative", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA16Sint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_neg_sint_w37", MTLPixelFormatRGBA16Sint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,0)];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W37("1349_frag_const_sint_vec_return_negative", "fs_read_s16_w37", { [_enc setFragmentTexture:t atIndex:0]; });
    }

    // ---- 1350..1354: Matrices, swizzle write, i64 div/rem, select, fmod/fdim ----
    RUN_FSQ_W37("1350_frag_non_square_float_matrices_2x3_3x2_3x4_4x3", "fs_nonsq_mats_w37", {});
    RUN_FSQ_W37("1351_frag_vector_swizzle_write_and_compound_assign", "fs_swizzle_write_w37", {});
    RUN_FSQ_W37("1352_frag_int64_div_rem_signed_and_unsigned", "fs_i64_div_rem_w37", {});
    RUN_FSQ_W37("1353_frag_select_on_all_types_f32_i32_u32_h16_v4", "fs_select_all_w37", {});
    RUN_FSQ_W37("1354_frag_fmod_remquo_copysign_fma_nextafter", "fs_fmod_fdim_w37", {});

    // ---- 1355: Function constants (bool, int, float) ----
    if (!w_filter || strstr("1355_frag_function_constants_bool_int_float_branching", w_filter)) {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool en = true; int mode = 2; float sc = 0.85f;
        [fcv setConstantValue:&en   type:MTLDataTypeBool  atIndex:370];
        [fcv setConstantValue:&mode type:MTLDataTypeInt   atIndex:371];
        [fcv setConstantValue:&sc   type:MTLDataTypeFloat atIndex:372];
        NSError *err = nil;
        id<MTLFunction> fn = [lib newFunctionWithName:@"fs_fconst_w37" constantValues:fcv error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = fn;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1355_frag_function_constants_bool_int_float_branching", rt, W, H);
    }

    // ---- 1356..1358: 8-way if ladder, loop+switch+continue, 2D global LUT ----
    RUN_FSQ_W37("1356_frag_nested_if_else_ladder_8_branches_phi", "fs_if_ladder8_w37", {});
    RUN_FSQ_W37("1357_frag_loop_with_continue_and_switch_inside", "fs_loop_switch_cont_w37", {});
    RUN_FSQ_W37("1358_frag_read_const_global_2d_lut_array", "fs_global_2d_lut_w37", {});

    // ---- 1359: packed_float3 device buffer (12-byte unaligned stride) ----
    if (!w_filter || strstr("1359_frag_packed_float3_device_buf_stride_12", w_filter)) {
        float data[8 * 3];
        for (int i = 0; i < 8; ++i) {
            data[i*3+0] = 0.1f + 0.11f * (float)i;
            data[i*3+1] = 0.9f - 0.10f * (float)i;
            data[i*3+2] = 0.2f + 0.09f * (float)((i * 3) & 7);
        }
        id<MTLBuffer> buf = [dev newBufferWithBytes:data length:sizeof(data) options:MTLResourceStorageModeShared];
        RUN_FSQ_W37("1359_frag_packed_float3_device_buf_stride_12", "fs_packed_f3_buf_w37", {
            [_enc setFragmentBuffer:buf offset:0 atIndex:0];
        });
    }

    // ---- 1360: 3-attachment ALL-integer MRT (RGBA16Uint + RGBA16Sint + R32Uint) ----
    if (!w_filter || strstr("1360_frag_mrt_3_all_integer_uint_sint_uint", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA16Uint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA16Sint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatR32Uint,    W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_all_int_w37"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Uint;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Sint;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatR32Uint;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        id<MTLTexture> ts[3] = {t0, t1, t2};
        for (int i=0;i<3;++i) { rp.colorAttachments[i].texture = ts[i]; rp.colorAttachments[i].loadAction = MTLLoadActionClear; rp.colorAttachments[i].storeAction = MTLStoreActionStore; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W37("1360_frag_mrt_3_all_integer_uint_sint_uint", "fs_mrt3_int_comp_w37", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentTexture:t2 atIndex:2];
        });
    }

    // ---- 1361: depth2d.sample_compare with level(0) & int2(1,-1) offset ----
    if (!w_filter || strstr("1361_tex_2d_sample_compare_gradient_and_bias_shadow", w_filter)) {
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_depth_ramp_w25"];
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W37("1361_tex_2d_sample_compare_gradient_and_bias_shadow", "fs_depth_cmp_off_w37", {
            [_enc setFragmentTexture:dt atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1362: depth2d_array render 3 slices + sample_compare ----
    if (!w_filter || strstr("1362_tex_2d_array_depth_render_3_slices_and_sample_compare", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatDepth32Float;
        td.width = 32; td.height = 32; td.depth = 1; td.arrayLength = 3; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:td];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"];
        pd.fragmentFunction = nil;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        float zs[3] = {0.25f, 0.50f, 0.80f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (NSUInteger sl = 0; sl < 3; ++sl) {
            float z = zs[sl];
            float q[6][4] = {{-0.7f,-0.7f,z,1},{0.7f,-0.7f,z,1},{0.7f,0.7f,z,1},{-0.7f,-0.7f,z,1},{0.7f,0.7f,z,1},{-0.7f,0.7f,z,1}};
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.depthAttachment.texture = dt; rp.depthAttachment.slice = sl;
            rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
            [enc setVertexBytes:q length:sizeof(q) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W37("1362_tex_2d_array_depth_render_3_slices_and_sample_compare", "fs_depth_arr_cmp_w37", {
            [_enc setFragmentTexture:dt atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1363: depthcube render 6 faces + sample ----
    if (!w_filter || strstr("1363_tex_cube_depth_render_6_faces_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:16 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dc = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (NSUInteger f = 0; f < 6; ++f) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.depthAttachment.texture = dc; rp.depthAttachment.slice = f;
            rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore;
            rp.depthAttachment.clearDepth = 0.15 + 0.14 * (double)f;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W37("1363_tex_cube_depth_render_6_faces_and_sample", "fs_depth_cube_w37", {
            [_enc setFragmentTexture:dc atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1364: R32Float, RG32Float, RGBA32Float RT & sample ----
    if (!w_filter || strstr("1364_tex_2d_r32float_rg32float_rgba32float_rt_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Float,    32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG32Float,   32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_f16_neg_w35", MTLPixelFormatR32Float,    nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_f16_neg_w35", MTLPixelFormatRG32Float,   nil, nil);
        id<MTLRenderPipelineState> p2 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_f16_neg_w35", MTLPixelFormatRGBA32Float, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)]; [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)]; [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t2, 0,0,0,1)]; [e2 setRenderPipelineState:p2]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W37("1364_tex_2d_r32float_rg32float_rgba32float_rt_and_sample", "fs_sample_f32_3_w37", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentTexture:t2 atIndex:2];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1365: R8Uint & RG8Uint RT & read ----
    if (!w_filter || strstr("1365_tex_2d_r8uint_rg8uint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Uint,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_r8u_w37",  MTLPixelFormatR8Uint,  nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg8u_w37", MTLPixelFormatRG8Uint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)]; [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)]; [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W37("1365_tex_2d_r8uint_rg8uint_rt_and_read", "fs_read_r8u_rg8u_w37", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1366: R16Sint & RG16Uint RT & read ----
    if (!w_filter || strstr("1366_tex_2d_r16sint_rg16uint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR16Sint,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_r16s_w37",  MTLPixelFormatR16Sint,  nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg16u_w37", MTLPixelFormatRG16Uint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)]; [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)]; [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W37("1366_tex_2d_r16sint_rg16uint_rt_and_read", "fs_read_r16s_rg16u_w37", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1367: Texture view swizzle (RRRR splat vs BGRA) ----
    if (!w_filter || strstr("1367_tex_2d_view_swizzle_rgba_to_bgra_and_r_splat", w_filter)) {
        id<MTLTexture> base = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
        uint8_t b[16*16*4];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) { int o=(y*16+x)*4; b[o]=x*15+10; b[o+1]=y*15+10; b[o+2]=220-x*12; b[o+3]=255; }
        [base replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:b bytesPerRow:64];
        id<MTLTexture> v0 = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                         levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)
                                                        swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleOne)];
        id<MTLTexture> v1 = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                         levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)
                                                        swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W37("1367_tex_2d_view_swizzle_rgba_to_bgra_and_r_splat", "fs_swizzle_pair_w37", {
            [_enc setFragmentTexture:v0 atIndex:0]; [_enc setFragmentTexture:v1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1368: 3D texture explicit LOD (mip 0 vs mip 1) ----
    if (!w_filter || strstr("1368_tex_3d_sample_explicit_lod_2_mips", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 8; td.mipmapLevelCount = 2; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t m0[16*16*8*4], m1[8*8*4*4];
        for (int z=0;z<8;++z) for (int y=0;y<16;++y) for (int x=0;x<16;++x) { int o=((z*16+y)*16+x)*4; m0[o]=220; m0[o+1]=x*15; m0[o+2]=y*15; m0[o+3]=255; }
        for (int z=0;z<4;++z) for (int y=0;y<8;++y)  for (int x=0;x<8;++x)  { int o=((z*8+y)*8+x)*4;   m1[o]=40;  m1[o+1]=230;  m1[o+2]=x*30; m1[o+3]=255; }
        [t replaceRegion:MTLRegionMake3D(0,0,0,16,16,8) mipmapLevel:0 slice:0 withBytes:m0 bytesPerRow:16*4 bytesPerImage:16*16*4];
        [t replaceRegion:MTLRegionMake3D(0,0,0,8,8,4)   mipmapLevel:1 slice:0 withBytes:m1 bytesPerRow:8*4  bytesPerImage:8*8*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W37("1368_tex_3d_sample_explicit_lod_2_mips", "fs_tex3d_lod_w37", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1369: texture1d Repeat vs ClampToEdge ----
    if (!w_filter || strstr("1369_tex_1d_linear_repeat_and_clamp_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t row[16*4];
        for (int x=0;x<16;++x) { row[x*4]=x*16+8; row[x*4+1]=240-x*14; row[x*4+2]=90; row[x*4+3]=255; }
        [t replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 slice:0 withBytes:row bytesPerRow:0 bytesPerImage:0];
        MTLSamplerDescriptor *d0 = [MTLSamplerDescriptor new]; d0.minFilter = MTLSamplerMinMagFilterLinear; d0.magFilter = MTLSamplerMinMagFilterLinear; d0.sAddressMode = MTLSamplerAddressModeRepeat;
        MTLSamplerDescriptor *d1 = [MTLSamplerDescriptor new]; d1.minFilter = MTLSamplerMinMagFilterLinear; d1.magFilter = MTLSamplerMinMagFilterLinear; d1.sAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> s0 = [dev newSamplerStateWithDescriptor:d0], s1 = [dev newSamplerStateWithDescriptor:d1];
        RUN_FSQ_W37("1369_tex_1d_linear_repeat_and_clamp_sample", "fs_tex1d_addr_w37", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:s0 atIndex:0]; [_enc setFragmentSamplerState:s1 atIndex:1];
        });
    }

    // ---- 1370: 4x MSAA resolving TWO color attachments simultaneously ----
    if (!w_filter || strstr("1370_tex_2d_msaa_4x_resolve_two_color_attachments", w_filter)) {
        MTLTextureDescriptor *mtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        mtd.textureType = MTLTextureType2DMultisample; mtd.sampleCount = 4;
        mtd.usage = MTLTextureUsageRenderTarget; mtd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ms0 = [dev newTextureWithDescriptor:mtd], ms1 = [dev newTextureWithDescriptor:mtd];
        id<MTLTexture> r0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> r1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_msaa_w37"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.rasterSampleCount = 4;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        float q[6][4] = {{-0.5f,-0.5f,0,1},{0.5f,-0.5f,0,1},{0.5f,0.5f,0,1},{-0.5f,-0.5f,0,1},{0.5f,0.5f,0,1},{-0.5f,0.5f,0,1}};
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = ms0; rp.colorAttachments[0].resolveTexture = r0; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.2,0.1,1);
        rp.colorAttachments[1].texture = ms1; rp.colorAttachments[1].resolveTexture = r1; rp.colorAttachments[1].loadAction = MTLLoadActionClear; rp.colorAttachments[1].storeAction = MTLStoreActionMultisampleResolve; rp.colorAttachments[1].clearColor = MTLClearColorMake(0.2,0.1,0.2,1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:q length:sizeof(q) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W37("1370_tex_2d_msaa_4x_resolve_two_color_attachments", "fs_swizzle_pair_w37", {
            [_enc setFragmentTexture:r0 atIndex:0]; [_enc setFragmentTexture:r1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1371: Float4 + Half2 + UChar4Normalized + UShort4Normalized ----
    if (!w_filter || strstr("1371_vtx_format_float4_half2_uchar4norm_ushort4norm", w_filter)) {
        typedef struct { float p[4]; uint16_t h2[2]; uint8_t uc4[4]; uint16_t us4[4]; } VNorm4;
        VNorm4 vs[6] = {
            {{-0.85f,-0.85f,0,1}, {0x3A66,0x3266}, {220, 40, 60,255}, {10000,55000,20000,65535}},
            {{ 0.85f,-0.85f,0,1}, {0x3266,0x3A66}, { 40,220,180,255}, {55000,10000,50000,65535}},
            {{ 0.85f, 0.85f,0,1}, {0x3800,0x3800}, {180,180,240,255}, {40000,45000,60000,65535}},
            {{-0.85f,-0.85f,0,1}, {0x3A66,0x3266}, {220, 40, 60,255}, {10000,55000,20000,65535}},
            {{ 0.85f, 0.85f,0,1}, {0x3800,0x3800}, {180,180,240,255}, {40000,45000,60000,65535}},
            {{-0.85f, 0.85f,0,1}, {0x3266,0x3266}, { 60, 80,230,255}, {20000,50000,55000,65535}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat4;            vd.attributes[0].offset = offsetof(VNorm4, p);   vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatHalf2;             vd.attributes[1].offset = offsetof(VNorm4, h2);  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUChar4Normalized;  vd.attributes[2].offset = offsetof(VNorm4, uc4); vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUShort4Normalized; vd.attributes[3].offset = offsetof(VNorm4, us4); vd.attributes[3].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VNorm4);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_norm4_w37", @"fs_passthrough", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:vs length:sizeof(vs) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1371_vtx_format_float4_half2_uchar4norm_ushort4norm", rt, W, H);
    }

    // ---- 1372: Negative baseVertex=-2 indexed u16 ----
    if (!w_filter || strstr("1372_vtx_base_vertex_negative_indexed_u16", w_filter)) {
        float verts[4][4] = {{-0.65f,-0.65f,0,1},{0.65f,-0.65f,0,1},{0.65f,0.65f,0,1},{-0.65f,0.65f,0,1}};
        uint16_t idx[6] = {2,3,4, 2,4,5}; // with baseVertex=-2 -> 0,1,2, 0,2,3!
        float col[4] = {0.3f,0.85f,0.9f,1};
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:verts length:sizeof(verts) atIndex:0];
        [enc setFragmentBytes:col length:16 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
                       indexBuffer:ib indexBufferOffset:0 instanceCount:1 baseVertex:-2 baseInstance:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1372_vtx_base_vertex_negative_indexed_u16", rt, W, H);
    }

    // ---- 1373: setFragmentBufferOffset between two draws ----
    if (!w_filter || strstr("1373_vtx_setFragmentBufferOffset_between_draws", w_filter)) {
        float cols[2][4] = {{0.95f,0.25f,0.2f,1}, {0.2f,0.45f,0.95f,1}};
        id<MTLBuffer> cb_buf = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setFragmentBuffer:cb_buf offset:0 atIndex:0]; [enc setScissorRect:(MTLScissorRect){4,4,26,56}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setFragmentBufferOffset:16 atIndex:0]; [enc setScissorRect:(MTLScissorRect){34,4,26,56}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1373_vtx_setFragmentBufferOffset_between_draws", rt, W, H);
    }

    // ---- 1374: Clear RGBA16Sint with NEGATIVE clearColor + partial scissor draw ----
    if (!w_filter || strstr("1374_rp_clear_color_integer_rgba16sint_negative", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA16Sint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_neg_sint_w37", MTLPixelFormatRGBA16Sint, nil, nil);
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = t; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(-400.0, 300.0, -200.0, 1.0);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setScissorRect:(MTLScissorRect){16,16,32,32}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W37("1374_rp_clear_color_integer_rgba16sint_negative", "fs_read_s16_w37", { [_enc setFragmentTexture:t atIndex:0]; });
    }

    // ---- 1375: Reverse-Z (clearDepth=0.0, GreaterEqual) ----
    if (!w_filter || strstr("1375_rp_depth_reverse_z_greater_equal_clear_0", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float,W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionGreaterEqual; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        float qFar[6][4]  = {{-0.8f,-0.8f,0.3f,1},{0.8f,-0.8f,0.3f,1},{0.8f,0.8f,0.3f,1},{-0.8f,-0.8f,0.3f,1},{0.8f,0.8f,0.3f,1},{-0.8f,0.8f,0.3f,1}};
        float qNear[6][4] = {{-0.4f,-0.4f,0.7f,1},{0.4f,-0.4f,0.7f,1},{0.4f,0.4f,0.7f,1},{-0.4f,-0.4f,0.7f,1},{0.4f,0.4f,0.7f,1},{-0.4f,0.4f,0.7f,1}};
        float cF[4]={0.85f,0.2f,0.2f,1}, cN[4]={0.2f,0.9f,0.4f,1};
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 0.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setVertexBytes:qNear length:sizeof(qNear) atIndex:0]; [enc setFragmentBytes:cN length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setVertexBytes:qFar  length:sizeof(qFar)  atIndex:0]; [enc setFragmentBytes:cF length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1375_rp_depth_reverse_z_greater_equal_clear_0", rt, W, H);
    }

    // ---- 1376: Stencil Keep, Zero, DecrementClamp ----
    if (!w_filter || strstr("1376_rp_stencil_keep_zero_decrement_clamp", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> st = make_tex2d(dev, MTLPixelFormatStencil8,   W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLStencilOperation ops[3] = {MTLStencilOperationKeep, MTLStencilOperationZero, MTLStencilOperationDecrementClamp};
        MTLScissorRect sc[3] = {{0,0,21,64},{21,0,21,64},{42,0,22,64}};
        id<MTLDepthStencilState> dss_op[3];
        for (int i=0;i<3;++i) {
            MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
            d.frontFaceStencil = [MTLStencilDescriptor new]; d.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
            d.frontFaceStencil.depthStencilPassOperation = ops[i]; d.backFaceStencil = d.frontFaceStencil;
            dss_op[i] = [dev newDepthStencilStateWithDescriptor:d];
        }
        MTLDepthStencilDescriptor *d_eq = [MTLDepthStencilDescriptor new];
        d_eq.frontFaceStencil = [MTLStencilDescriptor new]; d_eq.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d_eq.backFaceStencil = d_eq.frontFaceStencil;
        id<MTLDepthStencilState> dss_eq = [dev newDepthStencilStateWithDescriptor:d_eq];
        // Clear stencil to 2: Keep->2, Zero->0, DecrementClamp->1!
        float cBg[4]={0.1f,0.1f,0.12f,1}, c0[4]={0.9f,0.2f,0.2f,1}, c1[4]={0.2f,0.9f,0.3f,1}, c2[4]={0.2f,0.4f,0.95f,1};
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 2;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setFragmentBytes:cBg length:16 atIndex:0];
        for (int i=0;i<3;++i) { [enc setScissorRect:sc[i]]; [enc setDepthStencilState:dss_op[i]]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; }
        [enc setScissorRect:(MTLScissorRect){0,0,64,64}]; [enc setDepthStencilState:dss_eq];
        [enc setStencilReferenceValue:0]; [enc setFragmentBytes:c0 length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setStencilReferenceValue:1]; [enc setFragmentBytes:c1 length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setStencilReferenceValue:2]; [enc setFragmentBytes:c2 length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1376_rp_stencil_keep_zero_decrement_clamp", rt, W, H);
    }

    // ---- 1377: Blit copyFromBuffer:toTexture: into mip 1 of slice 2 of 2D-array ----
    if (!w_filter || strstr("1377_blit_copy_buffer_to_tex_2d_mip1_and_slice", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 3; td.mipmapLevelCount = 2; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t zero[16*16*4]; memset(zero, 20, sizeof(zero));
        for (NSUInteger sl=0; sl<3; ++sl) {
            [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:zero bytesPerRow:64 bytesPerImage:0];
            [t replaceRegion:MTLRegionMake2D(0,0,8,8)   mipmapLevel:1 slice:sl withBytes:zero bytesPerRow:32 bytesPerImage:0];
        }
        uint8_t pix[8*8*4];
        for (int y=0;y<8;++y) for (int x=0;x<8;++x) { int o=(y*8+x)*4; pix[o]=x*30+20; pix[o+1]=y*30+20; pix[o+2]=220; pix[o+3]=255; }
        id<MTLBuffer> buf = [dev newBufferWithBytes:pix length:sizeof(pix) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:buf sourceOffset:0 sourceBytesPerRow:32 sourceBytesPerImage:256
                sourceSize:MTLSizeMake(8,8,1) toTexture:t destinationSlice:2 destinationLevel:1 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W37("1377_blit_copy_buffer_to_tex_2d_mip1_and_slice", "fs_t2da_lod_gather_w34", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1378: Blit copyFromTexture 3D subregion -> 3D offset ----
    if (!w_filter || strstr("1378_blit_copy_tex_3d_subregion_to_3d", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 4; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td], dst = [dev newTextureWithDescriptor:td];
        uint8_t sbuf[8*8*4*4], dbuf[8*8*4*4];
        memset(dbuf, 30, sizeof(dbuf));
        for (int z=0;z<4;++z) for (int y=0;y<8;++y) for (int x=0;x<8;++x) { int o=((z*8+y)*8+x)*4; sbuf[o]=x*30+20; sbuf[o+1]=y*30+20; sbuf[o+2]=z*60+40; sbuf[o+3]=255; }
        [src replaceRegion:MTLRegionMake3D(0,0,0,8,8,4) mipmapLevel:0 slice:0 withBytes:sbuf bytesPerRow:32 bytesPerImage:256];
        [dst replaceRegion:MTLRegionMake3D(0,0,0,8,8,4) mipmapLevel:0 slice:0 withBytes:dbuf bytesPerRow:32 bytesPerImage:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(1,1,1) sourceSize:MTLSizeMake(4,4,2)
                  toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,2,1)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W37("1378_blit_copy_tex_3d_subregion_to_3d", "fs_sample_3d_f16_w34", {
            [_enc setFragmentTexture:dst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1379..1382: Compute atomics, TG prefix sum, simd up/down, simd prefix product ----
    if (!w_filter || strstr("1379_comp_atomic_min_max_signed_device_int", w_filter)) {
        int32_t init[2] = {100000, -100000};
        id<MTLBuffer> buf = [dev newBufferWithBytes:init length:8 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w37(dev, lib, @"cs_dev_atomic_sminmax_w37");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1379_comp_atomic_min_max_signed_device_int", buf, 2);
    }
    if (!w_filter || strstr("1380_comp_tg_prefix_sum_blelloch_32_elements", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w37(dev, lib, @"cs_tg_prefix32_w37");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1380_comp_tg_prefix_sum_blelloch_32_elements", buf, 32);
    }
    if (!w_filter || strstr("1381_comp_simd_shuffle_up_down_4lane", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:8*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w37(dev, lib, @"cs_simd_updown_w37");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1381_comp_simd_shuffle_up_down_4lane", buf, 8);
    }
    if (!w_filter || strstr("1382_comp_simd_prefix_product_int_float", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w37(dev, lib, @"cs_simd_pprod_w37");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1382_comp_simd_prefix_product_int_float", buf, 16);
    }

    // ---- 1383: Compute function constant specialization (MODE=1 & MODE=2) ----
    if (!w_filter || strstr("1383_comp_function_constant_dispatch_mode", w_filter)) {
        uint32_t res[16] = {0};
        for (uint32_t m = 1u; m <= 2u; ++m) {
            MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
            [fcv setConstantValue:&m type:MTLDataTypeUInt atIndex:373];
            NSError *err = nil;
            id<MTLFunction> fn = [lib newFunctionWithName:@"cs_fconst_mode_w37" constantValues:fcv error:&err];
            id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
            id<MTLBuffer> buf = [dev newBufferWithLength:8*4 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            memcpy(res + (m - 1u) * 8u, [buf contents], 8*4);
        }
        dump_raw_u32_w37(dev, out_dir, "1383_comp_function_constant_dispatch_mode", res, 16);
    }

    // ---- 1384: Compute read_write RGBA16Float in-place ----
    if (!w_filter || strstr("1384_comp_read_write_tex2d_rgba16float_inplace", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA16Float, 32, 32, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        uint16_t buf[32*32*4];
        for (int y=0;y<32;++y) for (int x=0;x<32;++x) {
            int o=(y*32+x)*4;
            _Float16 r=(_Float16)(x/31.0f), g=(_Float16)(y/31.0f), b=(_Float16)(0.5f), a=(_Float16)1.0f;
            memcpy(&buf[o],&r,2); memcpy(&buf[o+1],&g,2); memcpy(&buf[o+2],&b,2); memcpy(&buf[o+3],&a,2);
        }
        [t replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:buf bytesPerRow:32*8];
        id<MTLComputePipelineState> cpso = make_cpso_w37(dev, lib, @"cs_rw_rgba16f_w37");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setTexture:t atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W37("1384_comp_read_write_tex2d_rgba16float_inplace", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1385: Compute write R32Sint & RG32Uint ----
    if (!w_filter || strstr("1385_comp_write_tex2d_r32sint_and_rg32uint", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Sint,  32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG32Uint, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLComputePipelineState> cpso = make_cpso_w37(dev, lib, @"cs_write_r32s_rg32u_w37");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W37("1385_comp_write_tex2d_r32sint_and_rg32uint", "fs_read_r32s_rg32u_w37", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1386: Indirect compute dispatch with non-zero byte offset=16 ----
    if (!w_filter || strstr("1386_comp_indirect_dispatch_nonzero_offset", w_filter)) {
        uint32_t args[8] = {99, 99, 99, 99, 3, 2, 1, 0}; // offset 16 -> (3, 2, 1)
        id<MTLBuffer> ind = [dev newBufferWithBytes:args length:sizeof(args) options:MTLResourceStorageModeShared];
        id<MTLBuffer> out = [dev newBufferWithLength:48*4 options:MTLResourceStorageModeShared];
        memset([out contents], 0, 48*4);
        id<MTLComputePipelineState> cpso = make_cpso_w37(dev, lib, @"cs_consume_indirect_w34");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:out offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ind indirectBufferOffset:16 threadsPerThreadgroup:MTLSizeMake(4,2,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1386_comp_indirect_dispatch_nonzero_offset", out, 48);
    }

    // ---- 1387: Compute 3x3 Gaussian blur ----
    if (!w_filter || strstr("1387_comp_2d_image_convolution_3x3_blur", w_filter)) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        uint8_t b[32*32*4];
        for (int y=0;y<32;++y) for (int x=0;x<32;++x) {
            int o=(y*32+x)*4; int chk=((x/4)+(y/4))&1;
            b[o]=chk?240:20; b[o+1]=chk?30:230; b[o+2]=x*7+20; b[o+3]=255;
        }
        [src replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:b bytesPerRow:32*4];
        id<MTLComputePipelineState> cpso = make_cpso_w37(dev, lib, @"cs_blur3x3_w37");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setTexture:src atIndex:0]; [ce setTexture:dst atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W37("1387_comp_2d_image_convolution_3x3_blur", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:dst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1388: E2E 3-pass Bloom (HDR scene -> compute bright+blur -> tone-mapped composite) ----
    if (!w_filter || strstr("1388_e2e_multi_pass_postprocess_bloom_threshold_blur_composite", w_filter)) {
        id<MTLTexture> scene = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> bloom = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pScene = make_pso(dev, lib, @"vs_fullscreen", @"fs_hdr_scene_w37", MTLPixelFormatRGBA16Float, nil, nil);
        id<MTLComputePipelineState> cBloom = make_cpso_w37(dev, lib, @"cs_bloom_extract_blur_w37");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(scene, 0,0,0,1)];
        [re setRenderPipelineState:pScene]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cBloom]; [ce setTexture:scene atIndex:0]; [ce setTexture:bloom atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(8,8,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W37("1388_e2e_multi_pass_postprocess_bloom_threshold_blur_composite", "fs_bloom_comp_w37", {
            [_enc setFragmentTexture:scene atIndex:0]; [_enc setFragmentTexture:bloom atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

#undef RUN_FSQ_W37
}
