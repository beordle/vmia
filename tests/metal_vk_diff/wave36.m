// Wave 36 (1309..1348): 40 differential tests (1,360 total)

static id<MTLComputePipelineState> make_cpso_w36(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}

static void run_wave36_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W36(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1309..1318: Shader / Intrinsics / Memory Edge Cases ----
    RUN_FSQ_W36("1309_frag_int_vec_sdiv_udiv_srem_urem", "fs_ivec_div_rem_w36", {});
    RUN_FSQ_W36("1310_frag_addsat_subsat_char4_uchar4_short4_ushort4", "fs_addsat_subsat_w36", {});
    RUN_FSQ_W36("1311_frag_hadd_rhadd_absdiff_int_uint_vecs", "fs_hadd_absdiff_w36", {});
    RUN_FSQ_W36("1312_frag_mulhi_int_uint_and_madhi", "fs_mulhi_madhi_w36", {});
    RUN_FSQ_W36("1313_frag_pack_unpack_snorm_unorm_4x8_2x16", "fs_pack_unpack_f32_w36", {});
    RUN_FSQ_W36("1314_frag_half_pack_unpack_and_f16_conversions", "fs_pack_unpack_f16_w36", {});
    RUN_FSQ_W36("1315_frag_precise_trig_sincos_exp10_log10_rsqrt_powr", "fs_sincos_exp10_w36", {});
    if (!w_filter || strstr("1316_frag_dynamic_index_mat4x4_cols_and_rows", w_filter)) {
        float mat[16] = {
            0.9f,0.2f,0.3f,0.4f,  0.2f,0.85f,0.4f,0.5f,
            0.3f,0.4f,0.8f,0.6f,  0.5f,0.6f,0.7f,0.95f
        };
        RUN_FSQ_W36("1316_frag_dynamic_index_mat4x4_cols_and_rows", "fs_mat4_dyn_idx_w36", {
            [_enc setFragmentBytes:mat length:sizeof(mat) atIndex:0];
        });
    }
    RUN_FSQ_W36("1317_frag_local_struct_with_nested_array_mutation", "fs_local_struct_arr_w36", {});
    RUN_FSQ_W36("1318_frag_do_while_and_for_continue_early_exit", "fs_dowhile_early_ret_w36", {});

    // ---- 1319: [[front_facing]] on CW vs CCW triangles ----
    if (!w_filter || strstr("1319_frag_front_facing_and_sample_id_output", w_filter)) {
        // Left quad CCW (front), right quad CW (back)
        float q[12][4] = {
            {-0.85f,-0.6f,0,1},{-0.1f,-0.6f,0,1},{-0.1f,0.6f,0,1},
            {-0.85f,-0.6f,0,1},{-0.1f,0.6f,0,1},{-0.85f,0.6f,0,1},
            { 0.1f,-0.6f,0,1},{ 0.85f,0.6f,0,1},{ 0.85f,-0.6f,0,1},
            { 0.1f,-0.6f,0,1},{ 0.1f,0.6f,0,1},{ 0.85f,0.6f,0,1},
        };
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_front_facing_w36", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setCullMode:MTLCullModeNone];
        [enc setVertexBytes:q length:sizeof(q) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1319_frag_front_facing_and_sample_id_output", rt, W, H);
    }

    // ---- 1320: 2-attachment MRT + [[depth(any)]] ----
    if (!w_filter || strstr("1320_frag_mrt_2_plus_depth_out_frag_depth_any", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,  W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> td = make_tex2d(dev, MTLPixelFormatDepth32Float,W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_depth_w36"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = t0; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[1].texture = t1; rp.colorAttachments[1].loadAction = MTLLoadActionClear; rp.colorAttachments[1].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = td; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 0.65;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W36("1320_frag_mrt_2_plus_depth_out_frag_depth_any", "fs_mrt2_depth_comp_w36", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
            [_enc setFragmentTexture:td atIndex:2]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1321 & 1322: sample(offset) & gather(offset, x/y/z/w) ----
    if (!w_filter || strstr("1321_tex_2d_sample_offset_int2_all_quadrants", w_filter) || strstr("1322_tex_2d_gather_offset_and_all_4_components", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t b[16*16*4];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
            int o=(y*16+x)*4; b[o]=x*15+10; b[o+1]=y*15+10; b[o+2]=((x+y)&15)*16; b[o+3]=((x^y)&15)*16+15;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:b bytesPerRow:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W36("1321_tex_2d_sample_offset_int2_all_quadrants", "fs_sample_offset_w36", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
        RUN_FSQ_W36("1322_tex_2d_gather_offset_and_all_4_components", "fs_gather_all4_w36", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1323: texture2d_array sample with bias + int2 offset ----
    if (!w_filter || strstr("1323_tex_2d_array_sample_offset_and_bias", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 3; td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl=0; sl<3; ++sl) {
            for (NSUInteger m=0; m<3; ++m) {
                NSUInteger sz = 16 >> m; uint8_t b[16*16*4];
                for (NSUInteger y=0; y<sz; ++y) for (NSUInteger x=0; x<sz; ++x) {
                    NSUInteger o=(y*sz+x)*4;
                    b[o]=(uint8_t)(sl*75+40); b[o+1]=(uint8_t)(m*80+30); b[o+2]=(uint8_t)((x*255)/sz); b[o+3]=255;
                }
                [t replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m slice:sl withBytes:b bytesPerRow:sz*4 bytesPerImage:0];
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W36("1323_tex_2d_array_sample_offset_and_bias", "fs_t2da_bias_off_w36", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1324: texturecube get_width(mip) & get_num_mip_levels() + sample ----
    if (!w_filter || strstr("1324_tex_cube_get_width_num_mip_levels_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:32 mipmapped:YES];
        td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:td];
        for (NSUInteger m=0; m<3; ++m) {
            NSUInteger sz = 32 >> m; uint8_t b[32*32*4];
            for (NSUInteger f=0; f<6; ++f) {
                uint8_t c[4] = {(uint8_t)(40+m*80), (uint8_t)(50+f*30), (uint8_t)(210-m*60), 255};
                for (NSUInteger i=0; i<sz*sz; ++i) memcpy(b+i*4, c, 4);
                [cube replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m slice:f withBytes:b bytesPerRow:sz*4 bytesPerImage:0];
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W36("1324_tex_cube_get_width_num_mip_levels_and_sample", "fs_cube_query_w36", {
            [_enc setFragmentTexture:cube atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1325: R32Sint & RG32Sint RT write & read ----
    if (!w_filter || strstr("1325_tex_2d_r32sint_rg32sint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Sint,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG32Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_r32s_w36",  MTLPixelFormatR32Sint,  nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rg32s_w36", MTLPixelFormatRG32Sint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W36("1325_tex_2d_r32sint_rg32sint_rt_and_read", "fs_read_r32s_rg32s_w36", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1326: RGBA32Uint RT write & read ----
    if (!w_filter || strstr("1326_tex_2d_rgba32uint_rt_and_read", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA32Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_rgba32u_w36", MTLPixelFormatRGBA32Uint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,0)];
        [e setRenderPipelineState:p]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W36("1326_tex_2d_rgba32uint_rt_and_read", "fs_read_rgba32u_w36", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1327: R8Unorm & RG8Unorm RT & sample ----
    if (!w_filter || strstr("1327_tex_2d_r8unorm_rg8unorm_rt_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Unorm,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_passthrough", MTLPixelFormatR8Unorm,  nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_passthrough", MTLPixelFormatRG8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W36("1327_tex_2d_r8unorm_rg8unorm_rt_and_sample", "fs_sample_r8_rg8_w36", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1328: Texture view slice subrange (slices 2..4 of 6-slice 2D array) ----
    if (!w_filter || strstr("1328_tex_2d_view_slice_subrange_of_2d_array", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 6; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> base = [dev newTextureWithDescriptor:td];
        uint8_t cols[6][4] = {{255,0,0,255},{0,255,0,255},{40,220,90,255},{60,90,235,255},{235,210,40,255},{220,40,220,255}};
        for (NSUInteger sl=0; sl<6; ++sl) {
            uint8_t b[16*16*4]; for (int i=0;i<256;++i) memcpy(b+i*4, cols[sl], 4);
            [base replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:b bytesPerRow:64 bytesPerImage:0];
        }
        id<MTLTexture> view = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2DArray
                                                           levels:NSMakeRange(0,1) slices:NSMakeRange(2,3)];
        RUN_FSQ_W36("1328_tex_2d_view_slice_subrange_of_2d_array", "fs_t2da_query_read_w35", {
            [_enc setFragmentTexture:view atIndex:0];
        });
    }

    // ---- 1329: MirrorRepeat vs Repeat vs ClampToEdge across [-1, 2] ----
    if (!w_filter || strstr("1329_tex_2d_sampler_mirror_clamp_to_edge_and_repeat", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t b[16*16*4];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
            int o=(y*16+x)*4; b[o]=x*15+15; b[o+1]=y*15+15; b[o+2]=60; b[o+3]=255;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:b bytesPerRow:64];
        MTLSamplerAddressMode modes[3] = {MTLSamplerAddressModeMirrorRepeat, MTLSamplerAddressModeRepeat, MTLSamplerAddressModeClampToEdge};
        id<MTLSamplerState> smps[3];
        for (int i=0;i<3;++i) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
            sd.sAddressMode = modes[i]; sd.tAddressMode = modes[i];
            smps[i] = [dev newSamplerStateWithDescriptor:sd];
        }
        RUN_FSQ_W36("1329_tex_2d_sampler_mirror_clamp_to_edge_and_repeat", "fs_addr_modes_w36", {
            [_enc setFragmentTexture:t atIndex:0];
            [_enc setFragmentSamplerState:smps[0] atIndex:0];
            [_enc setFragmentSamplerState:smps[1] atIndex:1];
            [_enc setFragmentSamplerState:smps[2] atIndex:2];
        });
    }

    // ---- 1330: depth2d.read(uint2) + depth2d.gather_compare(offset) ----
    if (!w_filter || strstr("1330_tex_depth2d_read_and_gather_compare_offset", w_filter)) {
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_depth_ramp_w25"];
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W36("1330_tex_depth2d_read_and_gather_compare_offset", "fs_depth_read_gcmp_w36", {
            [_enc setFragmentTexture:dt atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1331: Interleaved Float3 + Half4 + Int2 + UInt2 vertex formats ----
    if (!w_filter || strstr("1331_vtx_format_float3_half4_int2_uint2_interleaved", w_filter)) {
        typedef struct { float p[3]; uint16_t hc[4]; int32_t si[2]; uint32_t ui[2]; } VMix;
        // 0.2h=0x3266, 0.8h=0x3A66, 0.5h=0x3800, 1.0h=0x3C00
        VMix vs[6] = {
            {{-0.85f,-0.85f,0}, {0x3A66,0x3266,0x3800,0x3C00}, {-80,  40}, { 30,100}},
            {{ 0.85f,-0.85f,0}, {0x3266,0x3A66,0x3266,0x3C00}, { 80, -40}, {180, 50}},
            {{ 0.85f, 0.85f,0}, {0x3800,0x3800,0x3A66,0x3C00}, { 60,  80}, {150,180}},
            {{-0.85f,-0.85f,0}, {0x3A66,0x3266,0x3800,0x3C00}, {-80,  40}, { 30,100}},
            {{ 0.85f, 0.85f,0}, {0x3800,0x3800,0x3A66,0x3C00}, { 60,  80}, {150,180}},
            {{-0.85f, 0.85f,0}, {0x3266,0x3266,0x3A66,0x3C00}, {-60,  70}, { 90,140}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = offsetof(VMix, p);  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatHalf4;  vd.attributes[1].offset = offsetof(VMix, hc); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatInt2;   vd.attributes[2].offset = offsetof(VMix, si); vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUInt2;  vd.attributes[3].offset = offsetof(VMix, ui); vd.attributes[3].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VMix);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_mix_w36", @"fs_passthrough", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:vs length:sizeof(vs) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1331_vtx_format_float3_half4_int2_uint2_interleaved", rt, W, H);
    }

    // ---- 1332: Indexed u32 with indexBufferOffset=16 + baseVertex=2 ----
    if (!w_filter || strstr("1332_vtx_index_buffer_u32_with_nonzero_offset", w_filter)) {
        float verts[6][4] = {{0,0,0,1},{0,0,0,1}, {-0.7f,-0.7f,0,1},{0.7f,-0.7f,0,1},{0.7f,0.7f,0,1},{-0.7f,0.7f,0,1}};
        uint32_t idx[10] = {99,99,99,99, 0,1,2, 0,2,3}; // skip first 4 u32 (16 bytes)
        float col[4] = {0.85f,0.75f,0.2f,1};
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:verts length:sizeof(verts) atIndex:0];
        [enc setFragmentBytes:col length:16 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32
                       indexBuffer:ib indexBufferOffset:16 instanceCount:1 baseVertex:2 baseInstance:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1332_vtx_index_buffer_u32_with_nonzero_offset", rt, W, H);
    }

    // ---- 1333: setVertexBufferOffset between two draws ----
    if (!w_filter || strstr("1333_vtx_setVertexBufferOffset_between_draws", w_filter)) {
        float verts[12][4] = {
            {-0.85f,-0.6f,0,1},{-0.1f,-0.6f,0,1},{-0.1f,0.6f,0,1},{-0.85f,-0.6f,0,1},{-0.1f,0.6f,0,1},{-0.85f,0.6f,0,1},
            { 0.1f,-0.6f,0,1},{ 0.85f,-0.6f,0,1},{ 0.85f,0.6f,0,1},{ 0.1f,-0.6f,0,1},{ 0.85f,0.6f,0,1},{ 0.1f,0.6f,0,1},
        };
        float c0[4] = {0.9f,0.25f,0.3f,1}, c1[4] = {0.25f,0.9f,0.45f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0]; [enc setFragmentBytes:c0 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setVertexBufferOffset:6*16 atIndex:0]; [enc setFragmentBytes:c1 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1333_vtx_setVertexBufferOffset_between_draws", rt, W, H);
    }

    // ---- 1334: MTLLoadActionLoad preserving color across two render passes ----
    if (!w_filter || strstr("1334_rp_load_action_load_preserve_across_two_passes", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        float c0[4] = {0.9f,0.2f,0.2f,1}, c1[4] = {0.2f,0.35f,0.95f,1};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [e0 setRenderPipelineState:pso]; [e0 setScissorRect:(MTLScissorRect){4,4,26,56}];
        [e0 setFragmentBytes:c0 length:16 atIndex:0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e0 endEncoding];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor new];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionLoad; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso]; [e1 setScissorRect:(MTLScissorRect){34,4,26,56}];
        [e1 setFragmentBytes:c1 length:16 atIndex:0]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1334_rp_load_action_load_preserve_across_two_passes", rt, W, H);
    }

    // ---- 1335: Depth Store in Pass 1 + Load in Pass 2 with Greater compare ----
    if (!w_filter || strstr("1335_rp_depth_store_and_load_across_two_passes", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float,W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new]; d1.depthCompareFunction = MTLCompareFunctionAlways; d1.depthWriteEnabled = YES;
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new]; d2.depthCompareFunction = MTLCompareFunctionGreater; d2.depthWriteEnabled = NO;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:d1], dss2 = [dev newDepthStencilStateWithDescriptor:d2];
        float q1[6][4] = {{-0.5f,-0.5f,0.7f,1},{0.5f,-0.5f,0.7f,1},{0.5f,0.5f,0.7f,1},{-0.5f,-0.5f,0.7f,1},{0.5f,0.5f,0.7f,1},{-0.5f,0.5f,0.7f,1}};
        float q2[6][4] = {{-0.8f,-0.8f,0.5f,1},{0.8f,-0.8f,0.5f,1},{0.8f,0.8f,0.5f,1},{-0.8f,-0.8f,0.5f,1},{0.8f,0.8f,0.5f,1},{-0.8f,0.8f,0.5f,1}};
        float c1[4] = {0.8f,0.2f,0.2f,1}, c2[4] = {0.2f,0.9f,0.3f,1};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp0.depthAttachment.texture = dt; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionStore; rp0.depthAttachment.clearDepth = 0.2;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso]; [e0 setDepthStencilState:dss1];
        [e0 setVertexBytes:q1 length:sizeof(q1) atIndex:0]; [e0 setFragmentBytes:c1 length:16 atIndex:0];
        [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e0 endEncoding];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor new];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionLoad; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionLoad; rp1.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso]; [e1 setDepthStencilState:dss2];
        [e1 setVertexBytes:q2 length:sizeof(q2) atIndex:0]; [e1 setFragmentBytes:c2 length:16 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1335_rp_depth_store_and_load_across_two_passes", rt, W, H);
    }

    // ---- 1336: Stencil Invert, IncrementWrap (255->0), DecrementWrap (0->255) ----
    if (!w_filter || strstr("1336_rp_stencil_invert_increment_wrap_decrement_wrap", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> st = make_tex2d(dev, MTLPixelFormatStencil8,   W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLStencilOperation ops[3] = {MTLStencilOperationInvert, MTLStencilOperationDecrementWrap, MTLStencilOperationIncrementWrap};
        MTLScissorRect sc[3] = {{0,0,21,64},{21,0,21,64},{42,0,22,64}};
        id<MTLDepthStencilState> dss_op[3];
        for (int i=0;i<3;++i) {
            MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
            d.frontFaceStencil = [MTLStencilDescriptor new];
            d.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
            d.frontFaceStencil.depthStencilPassOperation = ops[i];
            d.backFaceStencil = d.frontFaceStencil;
            dss_op[i] = [dev newDepthStencilStateWithDescriptor:d];
        }
        MTLDepthStencilDescriptor *d_eq = [MTLDepthStencilDescriptor new];
        d_eq.frontFaceStencil = [MTLStencilDescriptor new]; d_eq.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d_eq.backFaceStencil = d_eq.frontFaceStencil;
        id<MTLDepthStencilState> dss_eq = [dev newDepthStencilStateWithDescriptor:d_eq];
        // Clear stencil to 0: Invert->255, DecrementWrap->255, IncrementWrap(after 255 via Invert)->0!
        float cBg[4]={0.1f,0.1f,0.15f,1}, c255[4]={0.2f,0.9f,0.4f,1}, c0[4]={0.9f,0.8f,0.2f,1};
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setFragmentBytes:cBg length:16 atIndex:0];
        [enc setScissorRect:sc[0]]; [enc setDepthStencilState:dss_op[0]]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setScissorRect:sc[1]]; [enc setDepthStencilState:dss_op[1]]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setScissorRect:sc[2]]; [enc setDepthStencilState:dss_op[0]]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setDepthStencilState:dss_op[2]]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setScissorRect:(MTLScissorRect){0,0,64,64}]; [enc setDepthStencilState:dss_eq];
        [enc setStencilReferenceValue:255]; [enc setFragmentBytes:c255 length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setStencilReferenceValue:0];   [enc setFragmentBytes:c0   length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1336_rp_stencil_invert_increment_wrap_decrement_wrap", rt, W, H);
    }

    // ---- 1337: Blend SourceAlphaSaturated + OneMinusBlendAlpha ----
    if (!w_filter || strstr("1337_rp_blend_source1_dual_source_color_alpha", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlphaSaturated;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
        pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorBlendAlpha;
        pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        float src[4] = {0.9f, 0.35f, 0.8f, 0.7f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.2, 0.8, 0.3, 0.4)];
        [enc setRenderPipelineState:pso];
        [enc setBlendColorRed:0.5f green:0.5f blue:0.5f alpha:0.35f];
        [enc setFragmentBytes:src length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1337_rp_blend_source1_dual_source_color_alpha", rt, W, H);
    }

    // ---- 1338: Clear integer RGBA16Uint RT with non-zero clearColor + scissor draw ----
    if (!w_filter || strstr("1338_rp_color_attachment_clear_integer_rgba16uint", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA16Uint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_u16_w36", MTLPixelFormatRGBA16Uint, nil, nil);
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = t; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(200.0, 800.0, 400.0, 1.0);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setScissorRect:(MTLScissorRect){16,16,32,32}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W36("1338_rp_color_attachment_clear_integer_rgba16uint", "fs_read_u16_w36", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1339: Blit copyFromTexture 2D-array slice-to-slice ----
    if (!w_filter || strstr("1339_blit_copy_tex_2d_array_slice_to_slice", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 3; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td], dst = [dev newTextureWithDescriptor:td];
        uint8_t cols[3][4] = {{230,40,40,255},{40,220,50,255},{50,70,235,255}};
        for (NSUInteger sl=0; sl<3; ++sl) {
            uint8_t b[16*16*4]; for (int i=0;i<256;++i) memcpy(b+i*4, cols[sl], 4);
            [src replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:b bytesPerRow:64 bytesPerImage:0];
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:src sourceSlice:2 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1) toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1) toTexture:dst destinationSlice:1 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl copyFromTexture:src sourceSlice:1 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1) toTexture:dst destinationSlice:2 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W36("1339_blit_copy_tex_2d_array_slice_to_slice", "fs_t2da_query_read_w35", {
            [_enc setFragmentTexture:dst atIndex:0];
        });
    }

    // ---- 1340: Blit copyFromTexture mip 1 -> mip 0 ----
    if (!w_filter || strstr("1340_blit_copy_tex_mip_level_to_level", w_filter)) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 2, 1);
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t m1[16*16*4];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
            int o=(y*16+x)*4; m1[o]=x*15+10; m1[o+1]=240-y*14; m1[o+2]=180; m1[o+3]=255;
        }
        [src replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:1 withBytes:m1 bytesPerRow:64];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:src sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1)
                  toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W36("1340_blit_copy_tex_mip_level_to_level", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:dst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1341: threadgroup atomic_int add/min/max with negatives ----
    if (!w_filter || strstr("1341_comp_atomic_fetch_add_min_max_tg_signed_int", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset([buf contents], 0, 16);
        id<MTLComputePipelineState> cpso = make_cpso_w36(dev, lib, @"cs_tg_atomic_int_w36");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1341_comp_atomic_fetch_add_min_max_tg_signed_int", buf, 3);
    }

    // ---- 1342: simd_shuffle & simd_shuffle_xor ----
    if (!w_filter || strstr("1342_comp_simd_shuffle_and_shuffle_xor_4lane", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:12*4 options:MTLResourceStorageModeShared];
        memset([buf contents], 0, 12*4);
        id<MTLComputePipelineState> cpso = make_cpso_w36(dev, lib, @"cs_simd_shuf_w36");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1342_comp_simd_shuffle_and_shuffle_xor_4lane", buf, 12);
    }

    // ---- 1343: simd_all, simd_any, simd_ballot ----
    if (!w_filter || strstr("1343_comp_simd_all_any_ballot_4lane", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:4*4 options:MTLResourceStorageModeShared];
        memset([buf contents], 0, 4*4);
        id<MTLComputePipelineState> cpso = make_cpso_w36(dev, lib, @"cs_simd_vote_w36");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1343_comp_simd_all_any_ballot_4lane", buf, 4);
    }

    // ---- 1344: Compute device pointer arithmetic + negative indexing ----
    if (!w_filter || strstr("1344_comp_device_ptr_arithmetic_stride_and_neg_index", w_filter)) {
        uint32_t src[16]; for (int i=0;i<16;++i) src[i] = (uint32_t)((i + 1) * 100);
        id<MTLBuffer> bs = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bd = [dev newBufferWithLength:8*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w36(dev, lib, @"cs_ptr_arith_neg_w36");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bs offset:0 atIndex:0]; [ce setBuffer:bd offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1344_comp_device_ptr_arithmetic_stride_and_neg_index", bd, 8);
    }

    // ---- 1345: Compute write RGBA8Uint & R16Sint storage textures ----
    if (!w_filter || strstr("1345_comp_write_tex2d_rgba8uint_and_r16sint", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Uint, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatR16Sint,   32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLComputePipelineState> cpso = make_cpso_w36(dev, lib, @"cs_write_u8_s16_w36");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W36("1345_comp_write_tex2d_rgba8uint_and_r16sint", "fs_read_u8_s16_w36", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1346: Dynamic threadgroup memory via setThreadgroupMemoryLength ----
    if (!w_filter || strstr("1346_comp_threadgroup_memory_length_dynamic_arg", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        memset([buf contents], 0, 16*4);
        id<MTLComputePipelineState> cpso = make_cpso_w36(dev, lib, @"cs_dyn_tg_mem_w36");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce setThreadgroupMemoryLength:64 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1346_comp_threadgroup_memory_length_dynamic_arg", buf, 16);
    }

    // ---- 1347: 2D multi-threadgroup IDs (3x2 TGs x 4x4 threads = 96) ----
    if (!w_filter || strstr("1347_comp_2d_multi_threadgroup_global_and_tg_ids", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:96*4 options:MTLResourceStorageModeShared];
        memset([buf contents], 0, 96*4);
        id<MTLComputePipelineState> cpso = make_cpso_w36(dev, lib, @"cs_2d_tg_ids_w36");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:buf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(3,2,1) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1347_comp_2d_multi_threadgroup_global_and_tg_ids", buf, 96);
    }

    // ---- 1348: E2E Compute procedural mip0 + compute 2x2 downsample to mip1 + render ----
    if (!w_filter || strstr("1348_e2e_compute_mip_downsample_to_lit_quad", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLComputePipelineState> p0 = make_cpso_w36(dev, lib, @"cs_gen_mip0_w36");
        id<MTLComputePipelineState> p1 = make_cpso_w36(dev, lib, @"cs_downsample_mip1_w36");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e0 = [cb computeCommandEncoder];
        [e0 setComputePipelineState:p0]; [e0 setTexture:t0 atIndex:0];
        [e0 dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [e0 endEncoding];
        id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
        [e1 setComputePipelineState:p1]; [e1 setTexture:t0 atIndex:0]; [e1 setTexture:t1 atIndex:1];
        [e1 dispatchThreadgroups:MTLSizeMake(2,2,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W36("1348_e2e_compute_mip_downsample_to_lit_quad", "fs_show_2mips_w36", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

#undef RUN_FSQ_W36
}
