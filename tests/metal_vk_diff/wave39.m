// Wave 39 (1429..1468): 40 differential tests (1,480 total)

static id<MTLComputePipelineState> make_cpso_w39(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}
static void dump_raw_u32_w39(id<MTLDevice> dev, const char *out_dir, const char *name, const uint32_t *data, uint32_t count) {
    id<MTLBuffer> tmp = [dev newBufferWithBytes:data length:count * 4u options:MTLResourceStorageModeShared];
    dump_buf_u32(out_dir, name, tmp, count);
}

static void run_wave39_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W39(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1429..1432: Narrow int vector/scalar minmax, divmod, shifts ----
    RUN_FSQ_W39("1429_frag_int_vec_abs_clamp_min_max_narrow", "fs_narrow_vec_minmax_w39", {});
    RUN_FSQ_W39("1430_frag_int_vec_div_mod_signed_and_unsigned_narrow", "fs_narrow_vec_divmod_w39", {});
    RUN_FSQ_W39("1431_frag_scalar_narrow_div_mod_and_shifts", "fs_narrow_scalar_divshift_w39", {});
    RUN_FSQ_W39("1432_frag_int_vec_shift_narrow_signed_unsigned", "fs_narrow_vec_shift_w39", {});

    // ---- 1433: Packed int/uint vectors in constant buffer ----
    if (!w_filter || strstr("1433_frag_packed_int_uint_vectors_cbuf", w_filter)) {
        typedef struct {
            int8_t pc3[3]; uint8_t pad0;
            uint8_t puc3[3]; uint8_t pad1;
            int16_t ps3[3]; uint16_t pad2;
            uint16_t pus3[3]; uint16_t pad3;
            int32_t pi3[3]; int32_t pad4;
            uint32_t pui3[3]; uint32_t pad5;
        } PackedIntH;
        PackedIntH u = {
            .pc3 = {-45, 70, 30}, .pad0 = 0,
            .puc3 = {180, 90, 220}, .pad1 = 0,
            .ps3 = {-3200, 4800, 2100}, .pad2 = 0,
            .pus3 = {12000, 41000, 25000}, .pad3 = 0,
            .pi3 = {-120, 280, 95}, .pad4 = 0,
            .pui3 = {1000, 2000, 415}, .pad5 = 0,
        };
        RUN_FSQ_W39("1433_frag_packed_int_uint_vectors_cbuf", "fs_packed_int_cbuf_w39", {
            [_enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        });
    }

    // ---- 1434..1439: Bitfield, bitops, mulhi/mad24, half/float extmath, nested switch, bitcast ----
    RUN_FSQ_W39("1434_frag_bitfield_insert_extract_signed_and_unsigned", "fs_bitfield_ie_w39", {});
    RUN_FSQ_W39("1435_frag_clz_ctz_popcount_reverse_bits_narrow_and_vec", "fs_bitops_narrow_vec_w39", {});
    RUN_FSQ_W39("1436_frag_mulhi_mad24_mul24_signed_unsigned", "fs_mulhi_mad24_w39", {});
    RUN_FSQ_W39("1437_frag_saturate_fma_copysign_fdim_fmod_half_and_float", "fs_half_float_extmath_w39", {});
    RUN_FSQ_W39("1438_frag_nested_switch_inside_for_loop_with_continue", "fs_nested_switch_loop_w39", {});
    RUN_FSQ_W39("1439_frag_struct_with_bool_and_bitcast_half_to_short", "fs_bitcast_half_short_w39", {});

    // ---- 1440: 4-attachment MRT with discard and selective write masks ----
    if (!w_filter || strstr("1440_frag_mrt_4_with_discard_and_selective_write_mask", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,  W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA16Uint,  W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t3 = make_tex2d(dev, MTLPixelFormatRGBA16Sint,  W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_discard_mask_w39"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;  pd.colorAttachments[0].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskGreen;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float; pd.colorAttachments[1].writeMask = MTLColorWriteMaskBlue | MTLColorWriteMaskAlpha;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA16Uint;  pd.colorAttachments[2].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskBlue;
        pd.colorAttachments[3].pixelFormat = MTLPixelFormatRGBA16Sint;  pd.colorAttachments[3].writeMask = MTLColorWriteMaskAll;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        id<MTLTexture> ts[4] = {t0, t1, t2, t3};
        for (int i=0;i<4;++i) {
            rp.colorAttachments[i].texture = ts[i];
            rp.colorAttachments[i].loadAction = MTLLoadActionClear;
            rp.colorAttachments[i].storeAction = MTLStoreActionStore;
        }
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.6, 1.0);
        rp.colorAttachments[1].clearColor = MTLClearColorMake(0.4, 0.5, 0.1, 0.2);
        rp.colorAttachments[2].clearColor = MTLClearColorMake(10, 120, 20, 255);
        rp.colorAttachments[3].clearColor = MTLClearColorMake(-20, 20, -10, 100);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W39("1440_frag_mrt_4_with_discard_and_selective_write_mask", "fs_mrt4_discard_comp_w39", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
            [_enc setFragmentTexture:t2 atIndex:2]; [_enc setFragmentTexture:t3 atIndex:3];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1441: Texture view with swizzle & sub-mip range ----
    if (!w_filter || strstr("1441_tex_2d_texture_view_swizzle_and_sub_mip_range", w_filter)) {
        id<MTLTexture> base = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 4, 1);
        uint8_t mcols[4][4] = {{230,40,40,255},{40,220,50,255},{50,70,235,255},{235,220,40,255}};
        for (NSUInteger m=0; m<4; ++m) {
            NSUInteger sz = 32 >> m; uint8_t b[32*32*4];
            for (NSUInteger i=0;i<sz*sz;++i) memcpy(b+i*4, mcols[m], 4);
            [base replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m withBytes:b bytesPerRow:sz*4];
        }
        MTLTextureSwizzleChannels swz = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleOne);
        id<MTLTexture> view = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                     textureType:MTLTextureType2D
                                                          levels:NSMakeRange(1, 2)
                                                          slices:NSMakeRange(0, 1)
                                                         swizzle:swz];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W39("1441_tex_2d_texture_view_swizzle_and_sub_mip_range", "fs_tex_view_submip_w39", {
            [_enc setFragmentTexture:view atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1442: texture2d_array viewed as 2D single slice ----
    if (!w_filter || strstr("1442_tex_2d_array_view_as_2d_single_slice", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 4; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl=0; sl<4; ++sl) {
            uint8_t b[16*16*4];
            for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
                int o=(y*16+x)*4; b[o]=(uint8_t)(sl*60+30); b[o+1]=(uint8_t)(x*15+10); b[o+2]=(uint8_t)(y*15+10); b[o+3]=255;
            }
            [arr replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:b bytesPerRow:64 bytesPerImage:0];
        }
        id<MTLTexture> view = [arr newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(2,1)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W39("1442_tex_2d_array_view_as_2d_single_slice", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:view atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1443: texturecube viewed as 2D array (6 slices) ----
    if (!w_filter || strstr("1443_tex_cube_view_as_2d_array_6_slices", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:td];
        uint8_t cols[6][4] = {{230,40,40,255},{40,220,40,255},{40,60,230,255},{220,220,40,255},{220,40,220,255},{40,220,220,255}};
        for (NSUInteger f=0; f<6; ++f) {
            uint8_t b[8*8*4]; for (int i=0;i<64;++i) memcpy(b+i*4, cols[f], 4);
            [cube replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:f withBytes:b bytesPerRow:32 bytesPerImage:0];
        }
        id<MTLTexture> view = [cube newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2DArray levels:NSMakeRange(0,1) slices:NSMakeRange(0,6)];
        RUN_FSQ_W39("1443_tex_cube_view_as_2d_array_6_slices", "fs_cube_as_2da_w39", {
            [_enc setFragmentTexture:view atIndex:0];
        });
    }

    // ---- 1444: RG11B10Float RT & sample ----
    if (!w_filter || strstr("1444_tex_2d_rg11b10float_rt_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRG11B10Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p = make_pso(dev, lib, @"vs_fullscreen", @"fs_rg11b10f_w39", MTLPixelFormatRG11B10Float, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0,0,0,1)];
        [e setRenderPipelineState:p]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W39("1444_tex_2d_rg11b10float_rt_and_sample", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1445: RGB9E5Float upload & sample ----
    if (!w_filter || strstr("1445_tex_2d_rgb9e5float_upload_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGB9E5Float, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint32_t px[16*16];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
            // exponent=15 (2^(15-15-9) = 1/512): value = mantissa / 512.0
            uint32_t r = (uint32_t)(x * 30 + 32);
            uint32_t g = (uint32_t)(y * 30 + 32);
            uint32_t b = (uint32_t)(((x + y) * 15 + 32) & 511);
            px[y*16+x] = (r & 511u) | ((g & 511u) << 9) | ((b & 511u) << 18) | (15u << 27);
        }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W39("1445_tex_2d_rgb9e5float_upload_and_sample", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1446: R32Uint & RG32Uint RT & read ----
    if (!w_filter || strstr("1446_tex_2d_r32uint_rg32uint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Uint,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG32Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_r32u_w39", MTLPixelFormatR32Uint,  nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_r32u_w39", MTLPixelFormatRG32Uint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W39("1446_tex_2d_r32uint_rg32uint_rt_and_read", "fs_read_u32_pair_w39", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1447: R32Sint & RG32Sint RT & read ----
    if (!w_filter || strstr("1447_tex_2d_r32sint_rg32sint_rt_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Sint,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG32Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_r32s_w39", MTLPixelFormatR32Sint,  nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_r32s_w39", MTLPixelFormatRG32Sint, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, -50,0,0,0)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, -50,-50,0,0)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W39("1447_tex_2d_r32sint_rg32sint_rt_and_read", "fs_read_s32_pair_w39", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 1448: texture3d sample with offset & lod ----
    if (!w_filter || strstr("1448_tex_3d_sample_with_offset_and_lod", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        for (NSUInteger m=0; m<3; ++m) {
            NSUInteger sz = 8 >> m; uint8_t b[8*8*8*4];
            for (NSUInteger z=0;z<sz;++z) for (NSUInteger y=0;y<sz;++y) for (NSUInteger x=0;x<sz;++x) {
                NSUInteger o = ((z*sz+y)*sz+x)*4;
                b[o] = (uint8_t)(x * (255 / (sz > 1 ? sz - 1 : 1)));
                b[o+1] = (uint8_t)(y * (255 / (sz > 1 ? sz - 1 : 1)));
                b[o+2] = (uint8_t)(m * 100 + 30);
                b[o+3] = 255;
            }
            [t3 replaceRegion:MTLRegionMake3D(0,0,0,sz,sz,sz) mipmapLevel:m slice:0 withBytes:b bytesPerRow:sz*4 bytesPerImage:sz*sz*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeRepeat; sd.tAddressMode = MTLSamplerAddressModeRepeat; sd.rAddressMode = MTLSamplerAddressModeRepeat;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W39("1448_tex_3d_sample_with_offset_and_lod", "fs_tex3d_off_lod_w39", {
            [_enc setFragmentTexture:t3 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1449: depth2d gather_compare ----
    if (!w_filter || strstr("1449_tex_2d_gather_compare_depth_4_texels", w_filter)) {
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, 16, 16, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"];
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil; id<MTLRenderPipelineState> dpso = [dev newRenderPipelineStateWithDescriptor:dpd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        float q[6][4] = {{-0.5f,-0.5f,0.25f,1},{0.5f,-0.5f,0.25f,1},{0.5f,0.5f,0.25f,1},{-0.5f,-0.5f,0.25f,1},{0.5f,0.5f,0.25f,1},{-0.5f,0.5f,0.25f,1}};
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 0.75;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:dpso]; [enc setDepthStencilState:dss];
        [enc setVertexBytes:q length:sizeof(q) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> cs = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W39("1449_tex_2d_gather_compare_depth_4_texels", "fs_depth_gather_cmp_w39", {
            [_enc setFragmentTexture:dt atIndex:0]; [_enc setFragmentSamplerState:cs atIndex:0];
        });
    }

    // ---- 1450: Sampler border colors (TransparentBlack, OpaqueBlack, OpaqueWhite) ----
    if (!w_filter || strstr("1450_tex_2d_sampler_border_color_transparent_opaque_white", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t b[16*16*4];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) { int o=(y*16+x)*4; b[o]=220; b[o+1]=x*14+20; b[o+2]=y*14+20; b[o+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:b bytesPerRow:64];
        MTLSamplerBorderColor bcs[3] = {MTLSamplerBorderColorTransparentBlack, MTLSamplerBorderColorOpaqueBlack, MTLSamplerBorderColorOpaqueWhite};
        id<MTLSamplerState> smps[3];
        for (int i=0;i<3;++i) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            sd.sAddressMode = MTLSamplerAddressModeClampToBorderColor; sd.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
            sd.borderColor = bcs[i];
            smps[i] = [dev newSamplerStateWithDescriptor:sd];
        }
        RUN_FSQ_W39("1450_tex_2d_sampler_border_color_transparent_opaque_white", "fs_border_colors_w39", {
            [_enc setFragmentTexture:t atIndex:0];
            [_enc setFragmentSamplerState:smps[0] atIndex:0];
            [_enc setFragmentSamplerState:smps[1] atIndex:1];
            [_enc setFragmentSamplerState:smps[2] atIndex:2];
        });
    }

    // ---- 1451: UShort4Normalized, UChar4Normalized, Half4 vertex formats ----
    if (!w_filter || strstr("1451_vtx_format_ushort4norm_uchar4norm_and_half4", w_filter)) {
        typedef struct { float x, y; uint16_t us4[4]; uint8_t uc4[4]; uint16_t h4[4]; } VF3;
        VF3 vs[6] = {
            {-0.85f,-0.85f, {60000,12000,15000,65535}, {230,40,60,255},  {0x3B33,0x3266,0x3400,0x3C00}},
            { 0.85f,-0.85f, {15000,60000,20000,65535}, {40,230,80,255},  {0x3266,0x3B33,0x3533,0x3C00}},
            { 0.85f, 0.85f, {20000,25000,62000,65535}, {60,80,240,255},  {0x3400,0x3533,0x3B99,0x3C00}},
            {-0.85f,-0.85f, {60000,12000,15000,65535}, {230,40,60,255},  {0x3B33,0x3266,0x3400,0x3C00}},
            { 0.85f, 0.85f, {20000,25000,62000,65535}, {60,80,240,255},  {0x3400,0x3533,0x3B99,0x3C00}},
            {-0.85f, 0.85f, {58000,55000,10000,65535}, {220,210,30,255}, {0x3ACC,0x3A66,0x3000,0x3C00}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2;            vd.attributes[0].offset = offsetof(VF3, x);   vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUShort4Normalized; vd.attributes[1].offset = offsetof(VF3, us4); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUChar4Normalized;  vd.attributes[2].offset = offsetof(VF3, uc4); vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatHalf4;             vd.attributes[3].offset = offsetof(VF3, h4);  vd.attributes[3].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VF3);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_unorm_half_w39", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:vs length:sizeof(vs) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1451_vtx_format_ushort4norm_uchar4norm_and_half4", rt, W, H);
    }

    // ---- 1452: Int1010102Normalized & UInt1010102Normalized vertex formats ----
    if (!w_filter || strstr("1452_vtx_format_int1010102norm_and_uint1010102norm", w_filter)) {
        typedef struct { float x, y; uint32_t s10; uint32_t u10; } V10;
        // s10: 10-bit two's complement per channel; u10: 10-bit unsigned per channel
        uint32_t sA = (uint32_t)((-400 & 0x3FF) | ((300 & 0x3FF) << 10) | ((-200 & 0x3FF) << 20) | (1u << 30));
        uint32_t sB = (uint32_t)(( 400 & 0x3FF) | ((-300 & 0x3FF) << 10) | ((350 & 0x3FF) << 20) | (1u << 30));
        uint32_t sC = (uint32_t)(( 200 & 0x3FF) | ((450 & 0x3FF) << 10) | ((450 & 0x3FF) << 20) | (1u << 30));
        uint32_t uA = (900u) | (150u << 10) | (300u << 20) | (3u << 30);
        uint32_t uB = (150u) | (900u << 10) | (400u << 20) | (3u << 30);
        uint32_t uC = (300u) | (400u << 10) | (950u << 20) | (3u << 30);
        V10 vs[6] = {
            {-0.85f,-0.85f, sA, uA}, { 0.85f,-0.85f, sB, uB}, { 0.85f, 0.85f, sC, uC},
            {-0.85f,-0.85f, sA, uA}, { 0.85f, 0.85f, sC, uC}, {-0.85f, 0.85f, sB, uC},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2;                vd.attributes[0].offset = offsetof(V10, x);   vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatInt1010102Normalized;  vd.attributes[1].offset = offsetof(V10, s10); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUInt1010102Normalized; vd.attributes[2].offset = offsetof(V10, u10); vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(V10);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_1010102_w39", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:vs length:sizeof(vs) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1452_vtx_format_int1010102norm_and_uint1010102norm", rt, W, H);
    }

    // ---- 1453: Base vertex & base instance indexed draw ----
    if (!w_filter || strstr("1453_vtx_base_vertex_and_base_instance_indexed", w_filter)) {
        float pos[8][2] = {
            {0,0},{0,0},{0,0},{0,0}, // skipped by baseVertex=4
            {-1,-1},{1,-1},{1,1},{-1,1}
        };
        typedef struct __attribute__((aligned(16))) { float ox, oy, pad0, pad1; float r, g, b, a; } InstB;
        InstB insts[5] = {
            {0,0,0,0, 0,0,0,1}, {0,0,0,0, 0,0,0,1}, // skipped by baseInstance=2
            {-0.5f,-0.375f,0,0, 0.9f,0.25f,0.2f,1},
            { 0.0f, 0.0f,  0,0, 0.2f,0.9f,0.3f,1},
            { 0.5f, 0.375f,0,0, 0.25f,0.45f,0.95f,1},
        };
        uint16_t idx[6] = {0,1,2, 0,2,3};
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_base_vi_w39", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:pos length:sizeof(pos) atIndex:0];
        [enc setVertexBytes:insts length:sizeof(insts) atIndex:1];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 instanceCount:3 baseVertex:4 baseInstance:2];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1453_vtx_base_vertex_and_base_instance_indexed", rt, W, H);
    }

    // ---- 1454: Point size & point_coord circular discs ----
    if (!w_filter || strstr("1454_vtx_point_size_and_point_coord_varying", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_point_w39", @"fs_point_w39", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1454_vtx_point_size_and_point_coord_varying", rt, W, H);
    }

    // ---- 1455: Depth bias (constant + slope scale) ----
    if (!w_filter || strstr("1455_rp_depth_bias_slope_scale_and_clamp", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float,W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        float q1[6][4] = {{-0.8f,-0.8f,0.5f,1},{0.8f,-0.8f,0.5f,1},{0.8f,0.8f,0.5f,1},{-0.8f,-0.8f,0.5f,1},{0.8f,0.8f,0.5f,1},{-0.8f,0.8f,0.5f,1}};
        float q2[6][4] = {{-0.5f,-0.5f,0.5f,1},{0.5f,-0.5f,0.5f,1},{0.5f,0.5f,0.5f,1},{-0.5f,-0.5f,0.5f,1},{0.5f,0.5f,0.5f,1},{-0.5f,0.5f,0.5f,1}};
        float c1[4] = {0.2f,0.4f,0.9f,1}, c2[4] = {0.95f,0.75f,0.15f,1};
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBytes:q1 length:sizeof(q1) atIndex:0]; [enc setFragmentBytes:c1 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Negative depth bias pulls coplanar q2 strictly in front of q1
        [enc setDepthBias:-100.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBytes:q2 length:sizeof(q2) atIndex:0]; [enc setFragmentBytes:c2 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1455_rp_depth_bias_slope_scale_and_clamp", rt, W, H);
    }

    // ---- 1456: Stencil read/write masks & Invert/Inc/Dec ops ----
    if (!w_filter || strstr("1456_rp_stencil_read_write_masks_and_invert_inc_dec", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> st = make_tex2d(dev, MTLPixelFormatStencil8,   W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLStencilOperation ops[4] = {MTLStencilOperationIncrementClamp, MTLStencilOperationDecrementClamp, MTLStencilOperationInvert, MTLStencilOperationIncrementWrap};
        uint32_t expected[4] = {0x04, 0x02, 0x0C, 0x04}; // clear=0x03, writeMask=0x0F -> inc=4, dec=2, invert(~3 & 0xF)=0xC, incWrap=4
        MTLScissorRect sc[4] = {{0,0,32,32},{32,0,32,32},{0,32,32,32},{32,32,32,32}};
        float cols[4][4] = {{0.9f,0.2f,0.2f,1},{0.2f,0.9f,0.25f,1},{0.25f,0.45f,0.95f,1},{0.95f,0.85f,0.2f,1}};
        float bg[4] = {0.15f,0.15f,0.2f,1};
        float q[6][4] = {{-1,-1,0,1},{1,-1,0,1},{1,1,0,1},{-1,-1,0,1},{1,1,0,1},{-1,1,0,1}};
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0x53;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:q length:sizeof(q) atIndex:0];
        for (int i=0;i<4;++i) {
            MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
            d1.frontFaceStencil = [MTLStencilDescriptor new];
            d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
            d1.frontFaceStencil.depthStencilPassOperation = ops[i];
            d1.frontFaceStencil.readMask = 0x0F; d1.frontFaceStencil.writeMask = 0x0F;
            d1.backFaceStencil = d1.frontFaceStencil;
            [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:d1]];
            [enc setScissorRect:sc[i]]; [enc setFragmentBytes:bg length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

            MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
            d2.frontFaceStencil = [MTLStencilDescriptor new];
            d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
            d2.frontFaceStencil.readMask = 0x0F; d2.frontFaceStencil.writeMask = 0x00;
            d2.backFaceStencil = d2.frontFaceStencil;
            [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:d2]];
            [enc setStencilReferenceValue:expected[i]]; [enc setFragmentBytes:cols[i] length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1456_rp_stencil_read_write_masks_and_invert_inc_dec", rt, W, H);
    }

    // ---- 1457: Blend ops Min, Max, Subtract, ReverseSubtract ----
    if (!w_filter || strstr("1457_rp_blend_min_max_subtract_reverse_subtract_rgb_alpha_sep", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLBlendOperation ops[4] = {MTLBlendOperationMin, MTLBlendOperationMax, MTLBlendOperationSubtract, MTLBlendOperationReverseSubtract};
        MTLScissorRect sc[4] = {{0,0,32,32},{32,0,32,32},{0,32,32,32},{32,32,32,32}};
        float src[4] = {0.75f, 0.3f, 0.65f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.4, 0.7, 0.35, 1.0)];
        for (int i=0;i<4;++i) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.colorAttachments[0].blendingEnabled = YES;
            pd.colorAttachments[0].rgbBlendOperation = ops[i]; pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMax;
            pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne; pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
            pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
            NSError *err = nil; [enc setRenderPipelineState:[dev newRenderPipelineStateWithDescriptor:pd error:&err]];
            [enc setScissorRect:sc[i]]; [enc setFragmentBytes:src length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1457_rp_blend_min_max_subtract_reverse_subtract_rgb_alpha_sep", rt, W, H);
    }

    // ---- 1458: Blit copyFromBuffer:toTexture: + generateMipmapsForTexture: ----
    if (!w_filter || strstr("1458_blit_copy_buffer_to_tex_2d_and_mip_gen", w_filter)) {
        // 16B offset + 16 rows * 128B stride (64B pixel data + 64B padding)
        id<MTLBuffer> src = [dev newBufferWithLength:16 + 16*128 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)[src contents]; memset(p, 0, 16 + 16*128);
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
            uint8_t *px = p + 16 + y*128 + x*4;
            px[0] = (uint8_t)(((x ^ y) & 1) ? 230 : 40);
            px[1] = (uint8_t)(x * 16);
            px[2] = (uint8_t)(y * 16);
            px[3] = 255;
        }
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, 4, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:src sourceOffset:16 sourceBytesPerRow:128 sourceBytesPerImage:0 sourceSize:MTLSizeMake(16,16,1)
                 toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl generateMipmapsForTexture:t];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W39("1458_blit_copy_buffer_to_tex_2d_and_mip_gen", "fs_4mips_quad_w39", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1459..1464: Compute atomics, reductions, bitonic sort, simd shuffles & vote ----
    if (!w_filter || strstr("1459_comp_atomic_min_max_and_or_xor_signed_unsigned", w_filter)) {
        int32_t  sinit[5] = { 1000, -1000, -1, 0, 0 };
        uint32_t uinit[5] = { 1000, 0, 0xFFFFFFFFu, 0, 0 };
        id<MTLBuffer> bs = [dev newBufferWithBytes:sinit length:20 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bu = [dev newBufferWithBytes:uinit length:20 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w39(dev, lib, @"cs_atomics_all_w39");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bs offset:0 atIndex:0]; [ce setBuffer:bu offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[10]; memcpy(res, [bs contents], 20); memcpy(res+5, [bu contents], 20);
        dump_raw_u32_w39(dev, out_dir, "1459_comp_atomic_min_max_and_or_xor_signed_unsigned", res, 10);
    }
    if (!w_filter || strstr("1460_comp_atomic_exchange_and_store_load_seq", w_filter)) {
        id<MTLBuffer> b0 = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w39(dev, lib, @"cs_atomic_xchg_w39");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:b0 offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1460_comp_atomic_exchange_and_store_load_seq", bo, 16);
    }
    if (!w_filter || strstr("1461_comp_tg_parallel_reduction_sum_min_max_64", w_filter)) {
        int32_t inp[64]; for (int i=0;i<64;++i) inp[i] = ((i * 37) % 113) - 56;
        id<MTLBuffer> bi = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:12 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w39(dev, lib, @"cs_tg_reduce64_w39");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1461_comp_tg_parallel_reduction_sum_min_max_64", bo, 3);
    }
    if (!w_filter || strstr("1462_comp_tg_bitonic_sort_16_ints", w_filter)) {
        int32_t inp[16] = {42,-17,99,-100,0,7,-3,55,12,-88,64,-1,23,9,-45,31};
        id<MTLBuffer> bi = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w39(dev, lib, @"cs_tg_bitonic16_w39");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1462_comp_tg_bitonic_sort_16_ints", bo, 16);
    }
    if (!w_filter || strstr("1463_comp_simd_shuffle_xor_up_down_float_and_int", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w39(dev, lib, @"cs_simd_shuffles_w39");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1463_comp_simd_shuffle_xor_up_down_float_and_int", bo, 16);
    }
    if (!w_filter || strstr("1464_comp_simd_ballot_and_any_all_vote_4lane", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:5*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = make_cpso_w39(dev, lib, @"cs_simd_vote_w39");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1464_comp_simd_ballot_and_any_all_vote_4lane", bo, 5);
    }

    // ---- 1465: Compute write texture2d_array (4 slices) & sample ----
    if (!w_filter || strstr("1465_comp_write_tex2d_array_4_slices_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 4; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cpso = make_cpso_w39(dev, lib, @"cs_write_t2da_w39");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setTexture:ta atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4,4,4) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W39("1465_comp_write_tex2d_array_4_slices_and_sample", "fs_sample_t2da4_w39", {
            [_enc setFragmentTexture:ta atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1466: Compute write texture3d (8x8x8) & sample ----
    if (!w_filter || strstr("1466_comp_write_tex3d_8x8x8_and_trilinear_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cpso = make_cpso_w39(dev, lib, @"cs_write_t3d_w39");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setTexture:t3 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2,2,2) threadsPerThreadgroup:MTLSizeMake(4,4,4)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W39("1466_comp_write_tex3d_8x8x8_and_trilinear_sample", "fs_sample_t3d_w39", {
            [_enc setFragmentTexture:t3 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1467: Compute indirect dispatch from compute-written buffer ----
    if (!w_filter || strstr("1467_comp_indirect_dispatch_buffer_from_compute", w_filter)) {
        id<MTLBuffer> iargs = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:16*8*4 options:MTLResourceStorageModeShared];
        memset([iargs contents], 0, 16); memset([bo contents], 0, 16*8*4);
        id<MTLComputePipelineState> cp1 = make_cpso_w39(dev, lib, @"cs_write_indirect_args_w39");
        id<MTLComputePipelineState> cp2 = make_cpso_w39(dev, lib, @"cs_indirect_body_w39");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce1 = [cb computeCommandEncoder];
        [ce1 setComputePipelineState:cp1]; [ce1 setBuffer:iargs offset:0 atIndex:0];
        [ce1 dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        [ce1 endEncoding];
        id<MTLComputeCommandEncoder> ce2 = [cb computeCommandEncoder];
        [ce2 setComputePipelineState:cp2]; [ce2 setBuffer:bo offset:0 atIndex:0];
        [ce2 dispatchThreadgroupsWithIndirectBuffer:iargs indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(4,4,1)];
        [ce2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1467_comp_indirect_dispatch_buffer_from_compute", bo, 16*8);
    }

    // ---- 1468: E2E Deferred G-buffer MRT + Compute lighting pass ----
    if (!w_filter || strstr("1468_e2e_deferred_gbuffer_mrt_plus_compute_lighting_pass", w_filter)) {
        id<MTLTexture> alb = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,  W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> nrm = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> dep = make_tex2d(dev, MTLPixelFormatDepth32Float,W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,  W, H, MTLTextureUsageShaderWrite  | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_gbuffer_w39"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil; id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.colorAttachments[0].texture = alb; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[1].texture = nrm; rp.colorAttachments[1].loadAction = MTLLoadActionClear; rp.colorAttachments[1].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dep; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 0.5;
        id<MTLComputePipelineState> cpso = make_cpso_w39(dev, lib, @"cs_deferred_light_w39");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:rpso]; [re setDepthStencilState:dss];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso];
        [ce setTexture:alb atIndex:0]; [ce setTexture:nrm atIndex:1]; [ce setTexture:dep atIndex:2]; [ce setTexture:out atIndex:3];
        [ce dispatchThreadgroups:MTLSizeMake(W/8, H/8, 1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1468_e2e_deferred_gbuffer_mrt_plus_compute_lighting_pass", out, W, H);
    }
}
