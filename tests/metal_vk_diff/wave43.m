// Wave 43 (1589..1628): 40 differential tests (1,640 total)

static id<MTLComputePipelineState> make_cpso_w43(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}
static void dump_raw_u32_w43(id<MTLDevice> dev, const char *out_dir, const char *name, const uint32_t *data, uint32_t count) {
    id<MTLBuffer> tmp = [dev newBufferWithBytes:data length:count * 4u options:MTLResourceStorageModeShared];
    dump_buf_u32(out_dir, name, tmp, count);
}

static void run_wave43_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W43(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1589..1598: Vector sat/hadd, rot/absdiff, bitops4, mulhi4, bitfield4, half frexp, vec2 trig, dyn idx, mat dyn, nested3 ----
    RUN_FSQ_W43("1589_frag_int_vec_addsat_subsat_hadd_rhadd_vec4", "fs_vec_sat_hadd_w43", {});
    RUN_FSQ_W43("1590_frag_int_vec_rotate_and_absdiff_vec4", "fs_vec_rot_absdiff_w43", {});
    RUN_FSQ_W43("1591_frag_int_vec_clz_ctz_popcount_reverse_bits_vec4", "fs_vec_bitops4_w43", {});
    RUN_FSQ_W43("1592_frag_int_vec_mulhi_mul24_mad24_vec4", "fs_vec_mulhi_mad24_w43", {});
    RUN_FSQ_W43("1593_frag_int_vec_extract_insert_bits_vec4", "fs_vec_bitfield4_w43", {});
    RUN_FSQ_W43("1594_frag_half_frexp_ldexp_modf_fmod_fract", "fs_half_frexp_modf_w43", {});
    RUN_FSQ_W43("1595_frag_atan2_asin_acos_atan_half_and_float2", "fs_vec2_trig_hyp_w43", {});
    RUN_FSQ_W43("1596_frag_vec_dynamic_index_read_and_write_all_types", "fs_vec_dyn_idx_w43", {});

    if (!w_filter || strstr("1597_frag_matrix_inverse_like_and_column_dynamic_idx", w_filter)) {
        typedef struct __attribute__((aligned(16))) { float m4[16]; float m3[12]; } MatH;
        MatH u;
        for (int i=0;i<16;++i) u.m4[i] = 0.1f + 0.05f * (float)i;
        for (int c=0;c<3;++c) for (int r=0;r<3;++r) u.m3[c*4+r] = 0.15f + 0.1f * (float)(c*3+r);
        RUN_FSQ_W43("1597_frag_matrix_inverse_like_and_column_dynamic_idx", "fs_mat_dyn_col_w43", {
            [_enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        });
    }
    RUN_FSQ_W43("1598_frag_nested_for_loops_with_labeled_early_return", "fs_nested3_early_ret_w43", {});

    // ---- 1599: Tricky mixed-alignment cbuf struct ----
    if (!w_filter || strstr("1599_frag_cbuf_alignment_mixed_bool_char_short_half_int_float", w_filter)) {
        typedef struct __attribute__((aligned(16))) {
            uint8_t flag; int8_t cval; int16_t sval; uint16_t hval; uint16_t pad0;
            int32_t ival; float fval;
            float v3[4]; // float3 is 16B aligned in MSL
            int32_t i2[2]; int32_t pad1[2];
        } MixH;
        MixH u = {1, 45, 180, 0x3A66, 0, 120, 0.75f, {0.8f, 0.4f, 0.6f, 0.0f}, {60, 40}, {0, 0}};
        RUN_FSQ_W43("1599_frag_cbuf_alignment_mixed_bool_char_short_half_int_float", "fs_mixed_align_cbuf_w43", {
            [_enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        });
    }

    // ---- 1600: 4-attachment MRT independent blend + writeMask combo (TEST #1600!) ----
    if (!w_filter || strstr("1600_frag_mrt_4_with_blend_and_write_mask_combo", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA16Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRG16Float,   32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t3 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_blend_mask_w43"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;  pd.colorAttachments[0].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskBlue;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float; pd.colorAttachments[1].blendingEnabled = YES;
        pd.colorAttachments[1].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha; pd.colorAttachments[1].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRG16Float;   pd.colorAttachments[2].writeMask = MTLColorWriteMaskRed;
        pd.colorAttachments[3].pixelFormat = MTLPixelFormatRGBA8Unorm;  pd.colorAttachments[3].blendingEnabled = YES;
        pd.colorAttachments[3].rgbBlendOperation = MTLBlendOperationMax; pd.colorAttachments[3].sourceRGBBlendFactor = MTLBlendFactorOne; pd.colorAttachments[3].destinationRGBBlendFactor = MTLBlendFactorOne;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        id<MTLTexture> ts[4] = {t0,t1,t2,t3};
        for (int i=0;i<4;++i) {
            rp.colorAttachments[i].texture = ts[i]; rp.colorAttachments[i].loadAction = MTLLoadActionClear; rp.colorAttachments[i].storeAction = MTLStoreActionStore;
            rp.colorAttachments[i].clearColor = MTLClearColorMake(0.2, 0.7, 0.3, 1.0);
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W43("1600_frag_mrt_4_with_blend_and_write_mask_combo", "fs_mrt4_quad_comp_w41", {
            for (int i=0;i<4;++i) [_enc setFragmentTexture:ts[i] atIndex:i];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1601: texture2d_array.gather() with offset ----
    if (!w_filter || strstr("1601_tex_2d_array_gather_rgba_and_offset", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 1; td.arrayLength = 3; td.mipmapLevelCount = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl=0; sl<3; ++sl) {
            uint8_t b[16*16*4];
            for (int y=0;y<16;++y) for (int x=0;x<16;++x) { int o=(y*16+x)*4; b[o]=(uint8_t)(sl*80+30); b[o+1]=(uint8_t)(x*16); b[o+2]=(uint8_t)(y*16); b[o+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:b bytesPerRow:64 bytesPerImage:0];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeRepeat; sd.tAddressMode = MTLSamplerAddressModeRepeat;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W43("1601_tex_2d_array_gather_rgba_and_offset", "fs_t2da_gather_w43", {
            [_enc setFragmentTexture:ta atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1602: texturecube.gather() across 6 faces ----
    if (!w_filter || strstr("1602_tex_cube_gather_rgba_6_faces", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:td];
        uint8_t cols[6][4] = {{230,40,40,255},{40,220,40,255},{40,60,230,255},{220,220,40,255},{220,40,220,255},{40,220,220,255}};
        for (NSUInteger f=0; f<6; ++f) {
            uint8_t b[8*8*4]; for (int i=0;i<64;++i) memcpy(b+i*4, cols[f], 4);
            [cube replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:f withBytes:b bytesPerRow:32 bytesPerImage:0];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W43("1602_tex_cube_gather_rgba_6_faces", "fs_cube_gather_w43", {
            [_enc setFragmentTexture:cube atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1603: texture2d_array sample with gradient2d & bias ----
    if (!w_filter || strstr("1603_tex_2d_array_sample_grad_and_bias", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.depth = 1; td.arrayLength = 3; td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t mcols[4][4] = {{230,40,40,255},{40,220,50,255},{50,70,235,255},{235,220,40,255}};
        for (NSUInteger sl=0; sl<3; ++sl) for (NSUInteger m=0; m<4; ++m) {
            NSUInteger sz = 32 >> m; uint8_t b[32*32*4];
            for (NSUInteger i=0;i<sz*sz;++i) { b[i*4]=mcols[m][0]; b[i*4+1]=(uint8_t)(mcols[m][1]/2 + sl*40); b[i*4+2]=mcols[m][2]; b[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m slice:sl withBytes:b bytesPerRow:sz*4 bytesPerImage:0];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W43("1603_tex_2d_array_sample_grad_and_bias", "fs_t2da_grad_bias_w43", {
            [_enc setFragmentTexture:ta atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1604: texture3d sample with gradient3d ----
    if (!w_filter || strstr("1604_tex_3d_sample_grad_3d_mips", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        uint8_t mcols[3][4] = {{230,40,40,255},{40,220,50,255},{50,70,235,255}};
        for (NSUInteger m=0; m<3; ++m) {
            NSUInteger sz = 8 >> m; uint8_t b[8*8*8*4];
            for (NSUInteger i=0;i<sz*sz*sz;++i) memcpy(b+i*4, mcols[m], 4);
            [t3 replaceRegion:MTLRegionMake3D(0,0,0,sz,sz,sz) mipmapLevel:m slice:0 withBytes:b bytesPerRow:sz*4 bytesPerImage:sz*sz*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W43("1604_tex_3d_sample_grad_3d_mips", "fs_t3d_grad_w43", {
            [_enc setFragmentTexture:t3 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1605: texture2d.read() on R8Snorm, RG8Snorm, RGBA8Snorm ----
    if (!w_filter || strstr("1605_tex_2d_r8snorm_rg8snorm_rgba8snorm_read_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Snorm,    16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Snorm,   16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA8Snorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        int8_t b0[256], b1[512], b2[1024];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
            int i=y*16+x; b0[i]=(int8_t)(x*16-120);
            b1[i*2]=(int8_t)(y*16-120); b1[i*2+1]=(int8_t)((x-y)*8);
            b2[i*4]=(int8_t)(x*16-120); b2[i*4+1]=0; b2[i*4+2]=(int8_t)(y*16-120); b2[i*4+3]=127;
        }
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:b0 bytesPerRow:16];
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:b1 bytesPerRow:32];
        [t2 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:b2 bytesPerRow:64];
        RUN_FSQ_W43("1605_tex_2d_r8snorm_rg8snorm_rgba8snorm_read_and_sample", "fs_read_snorm8_triple_w43", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentTexture:t2 atIndex:2];
        });
    }

    // ---- 1606: RGB10A2Uint upload & read ----
    if (!w_filter || strstr("1606_tex_2d_rgb10a2uint_upload_and_read", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGB10A2Uint, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint32_t px[256];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
            uint32_t r=(uint32_t)(x*64), g=(uint32_t)(y*64), b=(uint32_t)(((x+y)*32)&1023);
            px[y*16+x] = (r & 1023u) | ((g & 1023u) << 10) | ((b & 1023u) << 20) | (3u << 30);
        }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        RUN_FSQ_W43("1606_tex_2d_rgb10a2uint_upload_and_read", "fs_read_rgb10a2u_w43", { [_enc setFragmentTexture:t atIndex:0]; });
    }

    // ---- 1607: RG11B10Float CPU upload & linear sample ----
    if (!w_filter || strstr("1607_tex_2d_rg11b10float_upload_and_linear_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRG11B10Float, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint32_t px[256];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
            // 11-bit float: 5-bit exp (bias 15) + 6-bit mantissa; exp=14 -> [0.5, 1.0)
            uint32_t r11 = (14u << 6) | (uint32_t)(x * 4);
            uint32_t g11 = (14u << 6) | (uint32_t)(y * 4);
            uint32_t b10 = (13u << 5) | (uint32_t)(((x + y) * 1) & 31);
            px[y*16+x] = (r11 & 0x7FFu) | ((g11 & 0x7FFu) << 11) | ((b10 & 0x3FFu) << 22);
        }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W43("1607_tex_2d_rg11b10float_upload_and_linear_sample", "fs_sample_tex2d_w35", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1608: texture2d_array<int> & texture2d_array<uint> read ----
    if (!w_filter || strstr("1608_tex_2d_array_int_and_uint_read_3_slices", w_filter)) {
        MTLTextureDescriptor *di = [MTLTextureDescriptor new];
        di.textureType = MTLTextureType2DArray; di.pixelFormat = MTLPixelFormatRGBA16Sint;
        di.width = 16; di.height = 16; di.depth = 1; di.arrayLength = 3; di.mipmapLevelCount = 1; di.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ti = [dev newTextureWithDescriptor:di];
        MTLTextureDescriptor *du = [di copy]; du.pixelFormat = MTLPixelFormatRGBA16Uint;
        id<MTLTexture> tu = [dev newTextureWithDescriptor:du];
        for (NSUInteger sl=0; sl<3; ++sl) {
            int16_t bi[16*16*4]; uint16_t bu[16*16*4];
            for (int y=0;y<16;++y) for (int x=0;x<16;++x) {
                int o=(y*16+x)*4;
                bi[o]=(int16_t)(x*12-90); bi[o+1]=(int16_t)(y*12-90); bi[o+2]=(int16_t)(sl*60-60); bi[o+3]=100;
                bu[o]=(uint16_t)(sl*80+30); bu[o+1]=(uint16_t)(x*16); bu[o+2]=(uint16_t)(y*16); bu[o+3]=255;
            }
            [ti replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:bi bytesPerRow:16*8 bytesPerImage:0];
            [tu replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:bu bytesPerRow:16*8 bytesPerImage:0];
        }
        RUN_FSQ_W43("1608_tex_2d_array_int_and_uint_read_3_slices", "fs_read_t2da_iu_w43", {
            [_enc setFragmentTexture:ti atIndex:0]; [_enc setFragmentTexture:tu atIndex:1];
        });
    }

    // ---- 1609: texture3d<int> & texture3d<uint> read ----
    if (!w_filter || strstr("1609_tex_3d_int_and_uint_read_slices", w_filter)) {
        MTLTextureDescriptor *di = [MTLTextureDescriptor new];
        di.textureType = MTLTextureType3D; di.pixelFormat = MTLPixelFormatRGBA16Sint;
        di.width = 8; di.height = 8; di.depth = 8; di.mipmapLevelCount = 1; di.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ti = [dev newTextureWithDescriptor:di];
        MTLTextureDescriptor *du = [di copy]; du.pixelFormat = MTLPixelFormatRGBA16Uint;
        id<MTLTexture> tu = [dev newTextureWithDescriptor:du];
        int16_t bi[512*4]; uint16_t bu[512*4];
        for (int z=0;z<8;++z) for (int y=0;y<8;++y) for (int x=0;x<8;++x) {
            int o=((z*8+y)*8+x)*4;
            bi[o]=(int16_t)(x*24-84); bi[o+1]=(int16_t)(y*24-84); bi[o+2]=(int16_t)(z*20-70); bi[o+3]=100;
            bu[o]=(uint16_t)(x*32); bu[o+1]=(uint16_t)(y*32); bu[o+2]=(uint16_t)(z*32); bu[o+3]=255;
        }
        [ti replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:bi bytesPerRow:64 bytesPerImage:512];
        [tu replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:bu bytesPerRow:64 bytesPerImage:512];
        RUN_FSQ_W43("1609_tex_3d_int_and_uint_read_slices", "fs_read_t3d_iu_w43", {
            [_enc setFragmentTexture:ti atIndex:0]; [_enc setFragmentTexture:tu atIndex:1];
        });
    }

    // ---- 1610: depth2d.sample_compare with 4 compare functions ----
    if (!w_filter || strstr("1610_tex_2d_sampler_compare_all_functions_le_ge_gt_eq", w_filter)) {
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, 16, 16, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"]; dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil; id<MTLRenderPipelineState> dpso = [dev newRenderPipelineStateWithDescriptor:dpd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        float qL[6][4] = {{-1,-1,0.25f,1},{0,-1,0.25f,1},{0,1,0.25f,1},{-1,-1,0.25f,1},{0,1,0.25f,1},{-1,1,0.25f,1}};
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 0.5;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:dpso]; [enc setDepthStencilState:dss]; [enc setVertexBytes:qL length:sizeof(qL) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLCompareFunction cfs[4] = {MTLCompareFunctionLess, MTLCompareFunctionLessEqual, MTLCompareFunctionGreater, MTLCompareFunctionGreaterEqual};
        id<MTLSamplerState> smps[4];
        for (int i=0;i<4;++i) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.compareFunction = cfs[i];
            smps[i] = [dev newSamplerStateWithDescriptor:sd];
        }
        RUN_FSQ_W43("1610_tex_2d_sampler_compare_all_functions_le_ge_gt_eq", "fs_depth_cmp4_w43", {
            [_enc setFragmentTexture:dt atIndex:0];
            for (int i=0;i<4;++i) [_enc setFragmentSamplerState:smps[i] atIndex:i];
        });
    }

    // ---- 1611: Vertex texture fetch ----
    if (!w_filter || strstr("1611_vtx_texture_sample_in_vertex_shader_displacement", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t b[16*16*4];
        for (int y=0;y<16;++y) for (int x=0;x<16;++x) { int o=(y*16+x)*4; b[o]=x*16; b[o+1]=y*16; b[o+2]=220; b[o+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:b bytesPerRow:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vtex_fetch_w43", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexTexture:t atIndex:0]; [enc setVertexSamplerState:smp atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1611_vtx_texture_sample_in_vertex_shader_displacement", rt, W, H);
    }

    // ---- 1612: Vertex shader atomic_fetch_add ----
    if (!w_filter || strstr("1612_vtx_ssbo_write_from_vertex_shader_atomic", w_filter)) {
        float q[6][4] = {{-0.5f,-0.5f,0,1},{0.5f,-0.5f,0,1},{0.5f,0.5f,0,1},{-0.5f,-0.5f,0,1},{0.5f,0.5f,0,1},{-0.5f,0.5f,0,1}};
        id<MTLBuffer> cnt = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        memset([cnt contents], 0, 4);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vtx_atomic_w43", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:q length:sizeof(q) atIndex:0]; [enc setVertexBuffer:cnt offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1612_vtx_ssbo_write_from_vertex_shader_atomic", cnt, 1);
    }

    // ---- 1613: 2-component normalized vertex formats ----
    if (!w_filter || strstr("1613_vtx_format_uchar2norm_char2norm_ushort2norm_short2norm", w_filter)) {
        typedef struct { float x, y; uint8_t uc2[2]; int8_t c2[2]; uint16_t us2[2]; int16_t s2[2]; } VN2;
        VN2 vs[6] = {
            {-0.85f,-0.85f, {220,40}, {-100,60}, {60000,10000}, {-25000,15000}},
            { 0.85f,-0.85f, {40,220}, { 100,-60},{10000,60000}, { 25000,-15000}},
            { 0.85f, 0.85f, {200,200},{ 80,100}, {55000,55000}, { 20000,28000}},
            {-0.85f,-0.85f, {220,40}, {-100,60}, {60000,10000}, {-25000,15000}},
            { 0.85f, 0.85f, {200,200},{ 80,100}, {55000,55000}, { 20000,28000}},
            {-0.85f, 0.85f, {80,180}, {-40,90},  {25000,50000}, {-12000,24000}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2;            vd.attributes[0].offset = offsetof(VN2, x);   vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar2Normalized;  vd.attributes[1].offset = offsetof(VN2, uc2); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar2Normalized;   vd.attributes[2].offset = offsetof(VN2, c2);  vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUShort2Normalized; vd.attributes[3].offset = offsetof(VN2, us2); vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatShort2Normalized;  vd.attributes[4].offset = offsetof(VN2, s2);  vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VN2);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_norm2_w43", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:vs length:sizeof(vs) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1613_vtx_format_uchar2norm_char2norm_ushort2norm_short2norm", rt, W, H);
    }

    // ---- 1614: 4 separate vertex buffers (2 per-vertex + 2 per-instance stepRate=1 & stepRate=2) ----
    if (!w_filter || strstr("1614_vtx_multiple_vertex_buffers_4_streams_interleaved", w_filter)) {
        float pos[6][2] = {{-1,-1},{1,-1},{1,1},{-1,-1},{1,1},{-1,1}};
        float uvs[6][2] = {{0,0},{1,0},{1,1},{0,0},{1,1},{0,1}};
        float offs[4][2] = {{-0.5f,-0.5f},{0.5f,-0.5f},{-0.5f,0.5f},{0.5f,0.5f}};
        float cols[2][4] = {{0.95f,0.3f,0.2f,1.0f},{0.2f,0.85f,0.95f,1.0f}};
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat2; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.attributes[3].format = MTLVertexFormatFloat4; vd.attributes[3].offset = 0; vd.attributes[3].bufferIndex = 3;
        vd.layouts[0].stride = 8;  vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8;  vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[2].stride = 8;  vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 1;
        vd.layouts[3].stride = 16; vd.layouts[3].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[3].stepRate = 2;
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_4vbufs_w43", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:pos length:sizeof(pos) atIndex:0]; [enc setVertexBytes:uvs length:sizeof(uvs) atIndex:1];
        [enc setVertexBytes:offs length:sizeof(offs) atIndex:2]; [enc setVertexBytes:cols length:sizeof(cols) atIndex:3];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1614_vtx_multiple_vertex_buffers_4_streams_interleaved", rt, W, H);
    }

    // ---- 1615: Color + Depth + Stencil all MTLLoadActionLoad across 2 passes ----
    if (!w_filter || strstr("1615_rp_stencil_and_depth_both_load_across_two_passes", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_quad_z_w34"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w34"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8; pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.depthCompareFunction = MTLCompareFunctionLess; d1.depthWriteEnabled = YES;
        d1.frontFaceStencil = [MTLStencilDescriptor new]; d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways; d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil = d1.frontFaceStencil;
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.depthCompareFunction = MTLCompareFunctionLess; d2.depthWriteEnabled = NO;
        d2.frontFaceStencil = [MTLStencilDescriptor new]; d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:d1], dss2 = [dev newDepthStencilStateWithDescriptor:d2];
        float q1[6][4] = {{-0.5f,-0.5f,0.5f,1},{0.5f,-0.5f,0.5f,1},{0.5f,0.5f,0.5f,1},{-0.5f,-0.5f,0.5f,1},{0.5f,0.5f,0.5f,1},{-0.5f,0.5f,0.5f,1}};
        float q2[6][4] = {{-0.875f,-0.875f,0.3f,1},{0.875f,-0.875f,0.3f,1},{0.875f,0.875f,0.3f,1},{-0.875f,-0.875f,0.3f,1},{0.875f,0.875f,0.3f,1},{-0.875f,0.875f,0.3f,1}};
        float c1[4]={0.9f,0.25f,0.2f,1}, c2[4]={0.2f,0.9f,0.4f,1};
        MTLRenderPassDescriptor *rp1 = make_rpd_clear(rt, 0.08,0.08,0.12,1);
        rp1.depthAttachment.texture = ds; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionStore; rp1.depthAttachment.clearDepth = 1.0;
        rp1.stencilAttachment.texture = ds; rp1.stencilAttachment.loadAction = MTLLoadActionClear; rp1.stencilAttachment.storeAction = MTLStoreActionStore; rp1.stencilAttachment.clearStencil = 0;
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor new];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionLoad; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp2.depthAttachment.texture = ds; rp2.depthAttachment.loadAction = MTLLoadActionLoad; rp2.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp2.stencilAttachment.texture = ds; rp2.stencilAttachment.loadAction = MTLLoadActionLoad; rp2.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso]; [e1 setDepthStencilState:dss1]; [e1 setStencilReferenceValue:4];
        [e1 setVertexBytes:q1 length:sizeof(q1) atIndex:0]; [e1 setFragmentBytes:c1 length:16 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e1 endEncoding];
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso]; [e2 setDepthStencilState:dss2]; [e2 setStencilReferenceValue:4];
        [e2 setVertexBytes:q2 length:sizeof(q2) atIndex:0]; [e2 setFragmentBytes:c2 length:16 atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1615_rp_stencil_and_depth_both_load_across_two_passes", rt, W, H);
    }

    // ---- 1616: Independent MRT load actions (att0 Clear, att1 Load) ----
    if (!w_filter || strstr("1616_rp_color_attachment_dont_care_and_clear_mrt", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        float cBlue[4] = {0.2f, 0.4f, 0.95f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)];
        [e0 setRenderPipelineState:p1]; [e0 setFragmentBytes:cBlue length:16 atIndex:0];
        [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        // Pass 2: att0 Clear (red), att1 Load (keeps blue!) with no draw -> verify both attachments
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor new];
        rp2.colorAttachments[0].texture = t0; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore; rp2.colorAttachments[0].clearColor = MTLClearColorMake(0.9, 0.25, 0.2, 1.0);
        rp2.colorAttachments[1].texture = t1; rp2.colorAttachments[1].loadAction = MTLLoadActionLoad;  rp2.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp2]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W43("1616_rp_color_attachment_dont_care_and_clear_mrt", "fs_srgb_view_pair_w42", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1617: Blit copyFromTexture:toBuffer: on R32Float + RGBA16Uint ----
    if (!w_filter || strstr("1617_blit_copy_tex_2d_to_tex_2d_different_formats_bgra_rgba", w_filter)) {
        id<MTLTexture> tf = make_tex2d(dev, MTLPixelFormatR32Float,   8, 4, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> tu = make_tex2d(dev, MTLPixelFormatRGBA16Uint, 4, 4, MTLTextureUsageShaderRead, 1, 1);
        float bf[32]; for (int i=0;i<32;++i) bf[i] = (float)(i + 1) * 0.5f;
        uint16_t bu[64]; for (int i=0;i<64;++i) bu[i] = (uint16_t)(i * 100 + 7);
        [tf replaceRegion:MTLRegionMake2D(0,0,8,4) mipmapLevel:0 withBytes:bf bytesPerRow:32];
        [tu replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 withBytes:bu bytesPerRow:32];
        id<MTLBuffer> out = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        memset([out contents], 0, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:tf sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,4,1)
                   toBuffer:out destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:0];
        [bl copyFromTexture:tu sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,4,1)
                   toBuffer:out destinationOffset:128 destinationBytesPerRow:32 destinationBytesPerImage:0];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1617_blit_copy_tex_2d_to_tex_2d_different_formats_bgra_rgba", out, 64);
    }

    // ---- 1618: Blit fillBuffer + copyFromBuffer to mip 0 and mip 1 ----
    if (!w_filter || strstr("1618_blit_fill_buffer_unaligned_and_copy_to_tex_mips", w_filter)) {
        id<MTLBuffer> buf = [dev newBufferWithLength:16*16*4 + 8*8*4 options:MTLResourceStorageModeShared];
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 2, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl fillBuffer:buf range:NSMakeRange(0, 16*16*4) value:0xCC];
        [bl fillBuffer:buf range:NSMakeRange(16*16*4, 8*8*4) value:0x55];
        [bl copyFromBuffer:buf sourceOffset:0 sourceBytesPerRow:64 sourceBytesPerImage:0 sourceSize:MTLSizeMake(16,16,1)
                 toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl copyFromBuffer:buf sourceOffset:16*16*4 sourceBytesPerRow:32 sourceBytesPerImage:0 sourceSize:MTLSizeMake(8,8,1)
                 toTexture:t destinationSlice:0 destinationLevel:1 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W43("1618_blit_fill_buffer_unaligned_and_copy_to_tex_mips", "fs_tex_view_submip_w39", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1619..1622: Threadgroup atomics, char4/uchar4 SSBO, simd rot, quad sum/prod ----
    if (!w_filter || strstr("1619_comp_threadgroup_atomics_all_ops_uint_and_int", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:9*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w43(dev, lib, @"cs_tg_atomics_w43");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1619_comp_threadgroup_atomics_all_ops_uint_and_int", bo, 9);
    }
    if (!w_filter || strstr("1620_comp_device_char4_uchar4_ssbo_packed_rw", w_filter)) {
        int8_t  ci[4][4] = {{10,-20,30,-40},{50,-10,20,-30},{-25,15,-35,45},{5,6,7,8}};
        uint8_t ui[4][4] = {{10,20,30,40},{100,110,120,130},{200,180,160,140},{1,2,3,4}};
        id<MTLBuffer> bci = [dev newBufferWithBytes:ci length:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bui = [dev newBufferWithBytes:ui length:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bco = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> buo = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w43(dev, lib, @"cs_char4_uchar4_ssbo_w43");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp];
        [ce setBuffer:bci offset:0 atIndex:0]; [ce setBuffer:bui offset:0 atIndex:1];
        [ce setBuffer:bco offset:0 atIndex:2]; [ce setBuffer:buo offset:0 atIndex:3];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[8]; memcpy(res, [bco contents], 16); memcpy(res + 4, [buo contents], 16);
        dump_raw_u32_w43(dev, out_dir, "1620_comp_device_char4_uchar4_ssbo_packed_rw", res, 8);
    }
    if (!w_filter || strstr("1621_comp_simd_shuffle_rotate_up_down_float_and_uint", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:8*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w43(dev, lib, @"cs_simd_rot_w43");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1621_comp_simd_shuffle_rotate_up_down_float_and_uint", bo, 8);
    }
    if (!w_filter || strstr("1622_comp_quad_sum_and_quad_product_float_and_int", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:4*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w43(dev, lib, @"cs_quad_sum_prod_w43");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1622_comp_quad_sum_and_quad_product_float_and_int", bo, 4);
    }

    // ---- 1623: Compute write texture1d & texture1d_array ----
    if (!w_filter || strstr("1623_comp_write_tex1d_and_tex1d_array_and_sample", w_filter)) {
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor new];
        d1.textureType = MTLTextureType1D; d1.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d1.width = 16; d1.height = 1; d1.depth = 1; d1.mipmapLevelCount = 1; d1.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:d1];
        MTLTextureDescriptor *d1a = [d1 copy]; d1a.textureType = MTLTextureType1DArray; d1a.arrayLength = 3;
        id<MTLTexture> t1a = [dev newTextureWithDescriptor:d1a];
        id<MTLComputePipelineState> cp = make_cpso_w43(dev, lib, @"cs_write_t1d_w43");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:t1 atIndex:0]; [ce setTexture:t1a atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W43("1623_comp_write_tex1d_and_tex1d_array_and_sample", "fs_tex1d_and_arr_w40", {
            [_enc setFragmentTexture:t1 atIndex:0]; [_enc setFragmentTexture:t1a atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1624: Compute write texturecube (6 faces) ----
    if (!w_filter || strstr("1624_comp_write_tex_cube_6_faces_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cp = make_cpso_w43(dev, lib, @"cs_write_cube_w43");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:cube atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2,2,6) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W43("1624_comp_write_tex_cube_6_faces_and_sample", "fs_sample_cube6_w41", {
            [_enc setFragmentTexture:cube atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1625: Compute write texture3d<int> & texture3d<uint> ----
    if (!w_filter || strstr("1625_comp_write_tex3d_rgba16sint_and_rgba16uint_read", w_filter)) {
        MTLTextureDescriptor *di = [MTLTextureDescriptor new];
        di.textureType = MTLTextureType3D; di.pixelFormat = MTLPixelFormatRGBA16Sint;
        di.width = 8; di.height = 8; di.depth = 8; di.mipmapLevelCount = 1; di.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        id<MTLTexture> ti = [dev newTextureWithDescriptor:di];
        MTLTextureDescriptor *du = [di copy]; du.pixelFormat = MTLPixelFormatRGBA16Uint;
        id<MTLTexture> tu = [dev newTextureWithDescriptor:du];
        id<MTLComputePipelineState> cp = make_cpso_w43(dev, lib, @"cs_write_t3d_iu_w43");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:ti atIndex:0]; [ce setTexture:tu atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(2,2,2) threadsPerThreadgroup:MTLSizeMake(4,4,4)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W43("1625_comp_write_tex3d_rgba16sint_and_rgba16uint_read", "fs_read_t3d_iu_w43", {
            [_enc setFragmentTexture:ti atIndex:0]; [_enc setFragmentTexture:tu atIndex:1];
        });
    }

    // ---- 1626 & 1627: 3D non-multiple dispatchThreads & 2 static TG arrays ----
    if (!w_filter || strstr("1626_comp_non_uniform_3d_dispatch_threads", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset([bo contents], 0, 64*4);
        id<MTLComputePipelineState> cp = make_cpso_w43(dev, lib, @"cs_non_mult_3d_w43");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(5, 3, 3) threadsPerThreadgroup:MTLSizeMake(4, 2, 2)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1626_comp_non_uniform_3d_dispatch_threads", bo, 64);
    }
    if (!w_filter || strstr("1627_comp_2_threadgroup_arrays_float4_and_int2", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w43(dev, lib, @"cs_2tg_arrs_w43");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1627_comp_2_threadgroup_arrays_float4_and_int2", bo, 16);
    }

    // ---- 1628: E2E GPU frustum culling -> indirect drawIndexed ----
    if (!w_filter || strstr("1628_e2e_compute_frustum_cull_to_indirect_draw_indexed", w_filter)) {
        float verts[16][4] = {
            {-0.875f,-0.875f,0,1},{-0.125f,-0.875f,0,1},{-0.125f,-0.125f,0,1},{-0.875f,-0.125f,0,1}, // quad 0 (kept)
            { 0.125f,-0.875f,0,1},{ 0.875f,-0.875f,0,1},{ 0.875f,-0.125f,0,1},{ 0.125f,-0.125f,0,1}, // quad 1 (culled)
            {-0.875f, 0.125f,0,1},{-0.125f, 0.125f,0,1},{-0.125f, 0.875f,0,1},{-0.875f, 0.875f,0,1}, // quad 2 (kept)
            { 0.125f, 0.125f,0,1},{ 0.875f, 0.125f,0,1},{ 0.875f, 0.875f,0,1},{ 0.125f, 0.875f,0,1}, // quad 3 (culled)
        };
        MTLDrawIndexedPrimitivesIndirectArguments init_args = {0, 1, 0, 0, 0};
        id<MTLBuffer> iargs = [dev newBufferWithBytes:&init_args length:sizeof(init_args) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ibuf  = [dev newBufferWithLength:24*4 options:MTLResourceStorageModeShared];
        memset([ibuf contents], 0, 24*4);
        float col[4] = {0.25f, 0.9f, 0.55f, 1.0f};
        id<MTLComputePipelineState> cp = make_cpso_w43(dev, lib, @"cs_cull_indirect_w43");
        id<MTLRenderPipelineState> rp = make_pso(dev, lib, @"vs_quad_z_w34", @"fs_const_col_w34", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:iargs offset:0 atIndex:0]; [ce setBuffer:ibuf offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [re setRenderPipelineState:rp]; [re setVertexBytes:verts length:sizeof(verts) atIndex:0]; [re setFragmentBytes:col length:16 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt32 indexBuffer:ibuf indexBufferOffset:0 indirectBuffer:iargs indirectBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1628_e2e_compute_frustum_cull_to_indirect_draw_indexed", rt, W, H);
    }
}
