// Wave 21 differential tests: Tests 709..748 (+40 tests -> 760 total!)
// Included directly by runner.m

static void run_wave21_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir,
                             const char *w_filter) {
    id<MTLFunction> vs_fsq = [lib newFunctionWithName:@"vs_fullscreen"];

    #define RUN_FSQ_W21(NAME, FNAME, BIND_BLOCK) do { \
        if (!w_filter || strstr(NAME, w_filter)) { \
            id<MTLFunction> fn = [lib newFunctionWithName:@FNAME]; \
            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new]; \
            rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = fn; \
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; \
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil]; \
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO]; \
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; \
            id<MTLTexture> rt = [dev newTextureWithDescriptor:td]; \
            id<MTLCommandBuffer> cb = [queue commandBuffer]; \
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor]; \
            rp.colorAttachments[0].texture = rt; \
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; \
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.1, 1); \
            rp.colorAttachments[0].storeAction = MTLStoreActionStore; \
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp]; \
            [enc setRenderPipelineState:pso]; \
            BIND_BLOCK \
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; \
            [enc endEncoding]; \
            [cb commit]; [cb waitUntilCompleted]; \
            dump_tex2d_rgba8(out_dir, NAME, rt, (uint32_t)W, (uint32_t)H); \
        } \
    } while (0)

    // ---- 709..712: u8 bitops, u16/s16 div/clamp, half4 round/step, int2/int3 vecs ----
    RUN_FSQ_W21("709_frag_uchar4_char4_bitops_rot",     "fs_u8_bitops_w21",          {});
    RUN_FSQ_W21("710_frag_ushort4_short4_mul_div_rem",  "fs_u16_s16_div_clamp_w21",  {});
    RUN_FSQ_W21("711_frag_half_modf_fmod_fract_step",   "fs_half4_round_step_w21",   {});
    RUN_FSQ_W21("712_frag_int2_uint2_int3_uint3_ops",   "fs_int2_int3_vec_w21",      {});

    // ---- 713: NaN / Inf detection ----
    if (!w_filter || strstr("713_frag_float_nan_inf_isfinite_sel", w_filter)) {
        float zv = 0.0f;
        RUN_FSQ_W21("713_frag_float_nan_inf_isfinite_sel", "fs_nan_inf_sel_w21", {
            [enc setFragmentBytes:&zv length:sizeof(zv) atIndex:0];
        });
    }

    // ---- 714..716: Deep noinline chain, local int sort, const mat2x2 & half4 LUT ----
    RUN_FSQ_W21("714_frag_deep_noinline_4_levels",      "fs_deep_noinline_w21",      {});
    RUN_FSQ_W21("715_frag_local_int_sort_dyn_rw",       "fs_local_int_sort_w21",     {});
    RUN_FSQ_W21("716_frag_const_mat2_and_half4_lut",    "fs_const_mat_half_lut_w21", {});

    // ---- 717: 4x MSAA [[sample_id]] & [[sample_mask]] output resolved to 1x RT ----
    if (!w_filter || strstr("717_frag_sample_id_and_sample_mask_out", w_filter)) {
        id<MTLTexture> ms = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 4);
        id<MTLTexture> res = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_sample_id_mask_w21"];
        rpd.rasterSampleCount = 4; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = ms;
        rp.colorAttachments[0].resolveTexture = res;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.4, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "717_frag_sample_id_and_sample_mask_out", res, (uint32_t)W, (uint32_t)H);
    }

    // ---- 718: 4 distinct constexpr inline samplers ----
    if (!w_filter || strstr("718_frag_4_constexpr_inline_samplers", w_filter)) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16 * 16 * 4]; fill_pattern_rgba8(px, 16, 16, 13);
        [src replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16 * 4];
        RUN_FSQ_W21("718_frag_4_constexpr_inline_samplers", "fs_4_constexpr_samplers_w21", {
            [enc setFragmentTexture:src atIndex:0];
        });
    }

    // ---- 719: texture1d sample with 3 address modes ----
    if (!w_filter || strstr("719_tex_1d_sample_repeat_mirror_cz", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td];
        uint8_t row[16 * 4];
        for (uint32_t x = 0; x < 16; ++x) {
            row[x*4+0] = (uint8_t)(x * 16 + 8); row[x*4+1] = (uint8_t)(248 - x * 16); row[x*4+2] = 180; row[x*4+3] = 255;
        }
        [t1 replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 withBytes:row bytesPerRow:0];
        MTLSamplerDescriptor *sd0 = [MTLSamplerDescriptor new]; sd0.minFilter = MTLSamplerMinMagFilterLinear; sd0.magFilter = MTLSamplerMinMagFilterLinear; sd0.sAddressMode = MTLSamplerAddressModeRepeat;
        MTLSamplerDescriptor *sd1 = [MTLSamplerDescriptor new]; sd1.minFilter = MTLSamplerMinMagFilterLinear; sd1.magFilter = MTLSamplerMinMagFilterLinear; sd1.sAddressMode = MTLSamplerAddressModeMirrorRepeat;
        MTLSamplerDescriptor *sd2 = [MTLSamplerDescriptor new]; sd2.minFilter = MTLSamplerMinMagFilterNearest; sd2.magFilter = MTLSamplerMinMagFilterNearest; sd2.sAddressMode = MTLSamplerAddressModeClampToZero;
        id<MTLSamplerState> s0 = [dev newSamplerStateWithDescriptor:sd0];
        id<MTLSamplerState> s1 = [dev newSamplerStateWithDescriptor:sd1];
        id<MTLSamplerState> s2 = [dev newSamplerStateWithDescriptor:sd2];
        RUN_FSQ_W21("719_tex_1d_sample_repeat_mirror_cz", "fs_sample_1d_3modes_w21", {
            [enc setFragmentTexture:t1 atIndex:0];
            [enc setFragmentSamplerState:s0 atIndex:0];
            [enc setFragmentSamplerState:s1 atIndex:1];
            [enc setFragmentSamplerState:s2 atIndex:2];
        });
    }

    // ---- 720: texture2d sample with min_lod_clamp ----
    if (!w_filter || strstr("720_tex_2d_sample_min_lod_clamp", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 4, 1);
        uint8_t m0[16*16*4], m1[8*8*4], m2[4*4*4], m3[2*2*4];
        fill_pattern_rgba8(m0, 16, 16, 5);
        for (uint32_t i = 0; i < 64; ++i) { m1[i*4]=200; m1[i*4+1]=50; m1[i*4+2]=50; m1[i*4+3]=255; }
        for (uint32_t i = 0; i < 16; ++i) { m2[i*4]=50; m2[i*4+1]=200; m2[i*4+2]=80; m2[i*4+3]=255; }
        for (uint32_t i = 0; i < 4; ++i)  { m3[i*4]=50; m3[i*4+1]=80; m3[i*4+2]=220; m3[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:m0 bytesPerRow:16*4];
        [t replaceRegion:MTLRegionMake2D(0,0,8,8)   mipmapLevel:1 withBytes:m1 bytesPerRow:8*4];
        [t replaceRegion:MTLRegionMake2D(0,0,4,4)   mipmapLevel:2 withBytes:m2 bytesPerRow:4*4];
        [t replaceRegion:MTLRegionMake2D(0,0,2,2)   mipmapLevel:3 withBytes:m3 bytesPerRow:2*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W21("720_tex_2d_sample_min_lod_clamp", "fs_sample_min_lod_w21", {
            [enc setFragmentTexture:t atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 721: texture2d_array<int, access::read_write> in-place compute RMW ----
    if (!w_filter || strstr("721_tex_2d_array_rw_sint_compute", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Sint width:16 height:16 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        int32_t px[16 * 16];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            for (uint32_t y = 0; y < 16; ++y)
                for (uint32_t x = 0; x < 16; ++x)
                    px[y * 16 + x] = (int32_t)(y * 10) - 80 + (int32_t)(sl * 25);
            [t replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:16*4 bytesPerImage:16*16*4];
        }
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_rw_2da_sint_w21"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setTexture:t atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2, 2, 4) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W21("721_tex_2d_array_rw_sint_compute", "fs_read_2da_sint_w21", {
            [enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 722: texture3d<uint, access::read_write> in-place compute RMW ----
    if (!w_filter || strstr("722_tex_3d_rw_uint_compute", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatR32Uint;
        td.width = 8; td.height = 8; td.depth = 8;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        uint32_t px[8 * 8 * 8];
        for (uint32_t i = 0; i < 512; ++i) px[i] = (i & 7u) * 6u + ((i >> 3) & 7u) * 8u;
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:32 bytesPerImage:256];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_rw_3d_uint_w21"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setTexture:t3 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2, 2, 2) threadsPerThreadgroup:MTLSizeMake(4, 4, 4)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W21("722_tex_3d_rw_uint_compute", "fs_read_3d_uint_w21", {
            [enc setFragmentTexture:t3 atIndex:0];
        });
    }

    // ---- 723: texturecube<float>::read(coord, face) ----
    if (!w_filter || strstr("723_tex_cube_read_6faces", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16 * 16 * 4];
        for (uint32_t f = 0; f < 6; ++f) {
            for (uint32_t y = 0; y < 16; ++y)
                for (uint32_t x = 0; x < 16; ++x) {
                    uint32_t i = (y * 16 + x) * 4;
                    px[i+0] = (uint8_t)(x * 16); px[i+1] = (uint8_t)(y * 16); px[i+2] = (uint8_t)(f * 45 + 15); px[i+3] = 255;
                }
            [tc replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:16*4 bytesPerImage:16*16*4];
        }
        RUN_FSQ_W21("723_tex_cube_read_6faces", "fs_read_cube_w21", {
            [enc setFragmentTexture:tc atIndex:0];
        });
    }

    // ---- 724: Texture swizzle views (BGRA1 & Zero/Red/Alpha/Green) ----
    if (!w_filter || strstr("724_tex_2d_swizzle_view_all_channels", w_filter)) {
        id<MTLTexture> base = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16 * 16 * 4];
        for (uint32_t y = 0; y < 16; ++y)
            for (uint32_t x = 0; x < 16; ++x) {
                uint32_t i = (y * 16 + x) * 4;
                px[i+0] = (uint8_t)(x * 16 + 8); px[i+1] = (uint8_t)(y * 16 + 8); px[i+2] = 200; px[i+3] = 128;
            }
        [base replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];
        id<MTLTexture> v0 = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(0,1) swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleOne)];
        id<MTLTexture> v1 = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(0,1) swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleZero, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha, MTLTextureSwizzleOne)];
        id<MTLTexture> v2 = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(0,1) swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleOne, MTLTextureSwizzleBlue, MTLTextureSwizzleZero, MTLTextureSwizzleOne)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W21("724_tex_2d_swizzle_view_all_channels", "fs_sample_3views_w16", {
            [enc setFragmentTexture:v0 atIndex:0]; [enc setFragmentTexture:v1 atIndex:1]; [enc setFragmentTexture:v2 atIndex:2];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 725: RGBA32Float & RG32Float render targets + sample ----
    if (!w_filter || strstr("725_tex_rgba32f_rg32f_rt_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *r0 = [MTLRenderPipelineDescriptor new]; r0.vertexFunction = vs_fsq; r0.fragmentFunction = [lib newFunctionWithName:@"fs_write_16u_rt_w19"]; r0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
        MTLRenderPipelineDescriptor *r1 = [MTLRenderPipelineDescriptor new]; r1.vertexFunction = vs_fsq; r1.fragmentFunction = [lib newFunctionWithName:@"fs_write_16u_rt_w19"]; r1.colorAttachments[0].pixelFormat = MTLPixelFormatRG32Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:r0 error:nil];
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:r1 error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)]; [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)]; [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W21("725_tex_rgba32f_rg32f_rt_sample", "fs_sample_two_norm16_w19", {
            [enc setFragmentTexture:t0 atIndex:0]; [enc setFragmentTexture:t1 atIndex:1]; [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 726: R32Uint & RG16Uint unsigned integer render targets + read ----
    if (!w_filter || strstr("726_tex_r32uint_rg16uint_rt_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *r0 = [MTLRenderPipelineDescriptor new]; r0.vertexFunction = vs_fsq; r0.fragmentFunction = [lib newFunctionWithName:@"fs_write_r32u_w21"]; r0.colorAttachments[0].pixelFormat = MTLPixelFormatR32Uint;
        MTLRenderPipelineDescriptor *r1 = [MTLRenderPipelineDescriptor new]; r1.vertexFunction = vs_fsq; r1.fragmentFunction = [lib newFunctionWithName:@"fs_write_rg16u_w21"]; r1.colorAttachments[0].pixelFormat = MTLPixelFormatRG16Uint;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:r0 error:nil];
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:r1 error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,0)]; [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,0)]; [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W21("726_tex_r32uint_rg16uint_rt_read", "fs_read_uint_rts_w21", {
            [enc setFragmentTexture:t0 atIndex:0]; [enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 727: RGBA8Uint & RGBA8Sint render targets + read ----
    if (!w_filter || strstr("727_tex_rgba8uint_rgba8sint_rt_read", w_filter)) {
        id<MTLTexture> tu = make_tex2d(dev, MTLPixelFormatRGBA8Uint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> ts = make_tex2d(dev, MTLPixelFormatRGBA8Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *r0 = [MTLRenderPipelineDescriptor new]; r0.vertexFunction = vs_fsq; r0.fragmentFunction = [lib newFunctionWithName:@"fs_write_rgba8u_w21"]; r0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Uint;
        MTLRenderPipelineDescriptor *r1 = [MTLRenderPipelineDescriptor new]; r1.vertexFunction = vs_fsq; r1.fragmentFunction = [lib newFunctionWithName:@"fs_write_rgba8s_w21"]; r1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Sint;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:r0 error:nil];
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:r1 error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(tu, 0,0,0,0)]; [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ts, 0,0,0,0)]; [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W21("727_tex_rgba8uint_rgba8sint_rt_read", "fs_read_rgba8_int_rts_w21", {
            [enc setFragmentTexture:tu atIndex:0]; [enc setFragmentTexture:ts atIndex:1];
        });
    }

    // ---- 728: Depth16Unorm render + sample + sample_compare ----
    if (!w_filter || strstr("728_tex_depth16unorm_render_and_sample", w_filter)) {
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth16Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_depth_slope_w16"];
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth16Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd0 = [MTLSamplerDescriptor new]; sd0.minFilter = MTLSamplerMinMagFilterNearest; sd0.magFilter = MTLSamplerMinMagFilterNearest;
        MTLSamplerDescriptor *sd1 = [MTLSamplerDescriptor new]; sd1.minFilter = MTLSamplerMinMagFilterNearest; sd1.magFilter = MTLSamplerMinMagFilterNearest; sd1.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> s0 = [dev newSamplerStateWithDescriptor:sd0];
        id<MTLSamplerState> s1 = [dev newSamplerStateWithDescriptor:sd1];
        RUN_FSQ_W21("728_tex_depth16unorm_render_and_sample", "fs_depth16_sample_cmp_w21", {
            [enc setFragmentTexture:dt atIndex:0]; [enc setFragmentSamplerState:s0 atIndex:0]; [enc setFragmentSamplerState:s1 atIndex:1];
        });
    }

    // ---- 729: Blit copyFromTexture subregion -> buffer with padded stride & offset ----
    if (!w_filter || strstr("729_blit_copy_tex2d_to_buf_subregion", w_filter)) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint32_t px[16 * 16];
        for (uint32_t y = 0; y < 16; ++y)
            for (uint32_t x = 0; x < 16; ++x)
                px[y * 16 + x] = 0xFF000000u | (y << 16) | (x << 8) | ((x + y) & 0xFFu);
        [src replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16 * 4];
        id<MTLBuffer> dst = [dev newBufferWithLength:32 + 8 * 64 options:MTLResourceStorageModeShared];
        memset(dst.contents, 0x33, 32 + 8 * 64);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4, 4, 0) sourceSize:MTLSizeMake(8, 8, 1)
                   toBuffer:dst destinationOffset:32 destinationBytesPerRow:64 destinationBytesPerImage:8 * 64];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "729_blit_copy_tex2d_to_buf_subregion", dst, (32 + 8 * 64) / 4);
    }

    // ---- 730: Blit copyFromBuffer with padded stride -> 2D texture ----
    if (!w_filter || strstr("730_blit_copy_buf_to_tex2d_padded_stride", w_filter)) {
        uint8_t raw[16 + 16 * 128];
        memset(raw, 0xCC, sizeof(raw));
        for (uint32_t y = 0; y < 16; ++y)
            for (uint32_t x = 0; x < 16; ++x) {
                uint8_t *p = raw + 16 + y * 128 + x * 4;
                p[0] = (uint8_t)(x * 16 + 8); p[1] = (uint8_t)(y * 16 + 8); p[2] = 190; p[3] = 255;
            }
        id<MTLBuffer> b = [dev newBufferWithBytes:raw length:sizeof(raw) options:MTLResourceStorageModeShared];
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:b sourceOffset:16 sourceBytesPerRow:128 sourceBytesPerImage:16 * 128
                sourceSize:MTLSizeMake(16, 16, 1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W21("730_blit_copy_buf_to_tex2d_padded_stride", "fs_sample_plain_w17", {
            [enc setFragmentTexture:t atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 731: Blit copyFromTexture cube face 0 -> cube face 5 ----
    if (!w_filter || strstr("731_blit_copy_texcube_face_to_face", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16 * 16 * 4];
        for (uint32_t f = 0; f < 6; ++f) {
            for (uint32_t y = 0; y < 16; ++y)
                for (uint32_t x = 0; x < 16; ++x) {
                    uint32_t i = (y * 16 + x) * 4;
                    px[i+0] = (f == 0) ? (uint8_t)(x * 16) : (uint8_t)(f * 40);
                    px[i+1] = (f == 0) ? (uint8_t)(y * 16) : (uint8_t)(240 - f * 40);
                    px[i+2] = (uint8_t)(30 + f * 35); px[i+3] = 255;
                }
            [tc replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:16*4 bytesPerImage:16*16*4];
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:tc sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(2, 2, 0) sourceSize:MTLSizeMake(12, 12, 1)
                  toTexture:tc destinationSlice:5 destinationLevel:0 destinationOrigin:MTLOriginMake(2, 2, 0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W21("731_blit_copy_texcube_face_to_face", "fs_sample_cube_6faces_w20", {
            [enc setFragmentTexture:tc atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 732: Texture queries on texture2d_ms, texture3d, texturecube_array ----
    if (!w_filter || strstr("732_tex_query_2d_ms_and_3d_mips", w_filter)) {
        MTLTextureDescriptor *dm = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:48 height:32 mipmapped:NO];
        dm.textureType = MTLTextureType2DMultisample; dm.sampleCount = 4; dm.usage = MTLTextureUsageShaderRead; dm.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:dm];
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm; d3.width = 16; d3.height = 16; d3.depth = 8; d3.mipmapLevelCount = 4; d3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        MTLTextureDescriptor *dc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        dc.textureType = MTLTextureTypeCubeArray; dc.arrayLength = 2; dc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tca = [dev newTextureWithDescriptor:dc];
        RUN_FSQ_W21("732_tex_query_2d_ms_and_3d_mips", "fs_query_ms_3d_ca_w21", {
            [enc setFragmentTexture:ms atIndex:0]; [enc setFragmentTexture:t3 atIndex:1]; [enc setFragmentTexture:tca atIndex:2];
        });
    }

    // ---- 733: Vertex raw integer attributes (UShort2, Short2, UChar2, Char2) ----
    if (!w_filter || strstr("733_vtx_format_ushort2_short2_raw_int", w_filter)) {
        typedef struct { float p[2]; uint16_t us2[2]; int16_t s2[2]; uint8_t uc2[2]; int8_t c2[2]; } VRI;
        VRI vs[6] = {
            {{-0.9f,-0.9f},{60000,10000},{-20000, 10000},{220, 40},{-90, 50}},
            {{ 0.9f,-0.9f},{10000,60000},{ 20000,-10000},{ 40,220},{ 90,-50}},
            {{ 0.9f, 0.9f},{40000,40000},{ 15000, 15000},{180,180},{ 60, 60}},
            {{-0.9f,-0.9f},{60000,10000},{-20000, 10000},{220, 40},{-90, 50}},
            {{ 0.9f, 0.9f},{40000,40000},{ 15000, 15000},{180,180},{ 60, 60}},
            {{-0.9f, 0.9f},{25000,50000},{  5000, 25000},{100,200},{ 20,100}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;  vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUShort2; vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatShort2;  vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUChar2;  vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatChar2;   vd.attributes[4].offset = 18; vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VRI);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_vfmt_int16_8_w21"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:vs length:sizeof(vs) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "733_vtx_format_ushort2_short2_raw_int", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 734: MTLVertexFormatUChar4Normalized_BGRA ----
    if (!w_filter || strstr("734_vtx_format_uchar4n_bgra", w_filter)) {
        typedef struct { float p[3]; uint8_t bgra[4]; } VBG;
        VBG vs[6] = {
            {{-0.9f,-0.9f,0},{ 20, 40,240,255}}, {{ 0.9f,-0.9f,0},{ 40,240, 20,255}}, {{ 0.9f, 0.9f,0},{240, 40, 20,255}},
            {{-0.9f,-0.9f,0},{ 20, 40,240,255}}, {{ 0.9f, 0.9f,0},{240, 40, 20,255}}, {{-0.9f, 0.9f,0},{200,200, 40,255}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized_BGRA; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VBG);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_f3_u4_w20"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBytes:vs length:sizeof(vs) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "734_vtx_format_uchar4n_bgra", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 735: Indirect indexed UInt32 draw with baseVertex & baseInstance ----
    if (!w_filter || strstr("735_vtx_indirect_draw_indexed_u32", w_filter)) {
        typedef struct { float p[2]; float c[4]; } VI;
        VI verts[6] = {
            {{-9,-9},{0,0,0,1}}, {{-9,-9},{0,0,0,1}},
            {{-0.42f,-0.42f},{0.9f,0.2f,0.2f,1}}, {{ 0.42f,-0.42f},{0.2f,0.9f,0.2f,1}},
            {{ 0.42f, 0.42f},{0.2f,0.2f,0.9f,1}}, {{-0.42f, 0.42f},{0.9f,0.8f,0.1f,1}},
        };
        uint32_t idx32[8] = {0, 0, 0, 1, 2, 0, 2, 3}; // indices start at offset 2 (indexStart=2)
        // MTLDrawIndexedPrimitivesIndirectArguments: {indexCount, instanceCount, indexStart, baseVertex, baseInstance}
        uint32_t iargs[5] = {6u, 3u, 2u, 2u, 1u};
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VI);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_idx_base_w16"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx32 length:sizeof(idx32) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ind = [dev newBufferWithBytes:iargs length:sizeof(iargs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:0 indirectBuffer:ind indirectBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "735_vtx_indirect_draw_indexed_u32", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 736: Vertex-stage texture fetch ----
    if (!w_filter || strstr("736_vtx_vertex_tex_fetch_heightmap", w_filter)) {
        id<MTLTexture> hm = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16 * 16 * 4]; fill_pattern_rgba8(px, 16, 16, 21);
        [hm replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_tex_fetch_w21"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexTexture:hm atIndex:0]; [enc setVertexSamplerState:smp atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "736_vtx_vertex_tex_fetch_heightmap", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 737: BlendFactor DestinationAlpha / OneMinusDestinationAlpha / DestinationColor ----
    if (!w_filter || strstr("737_rp_blend_dst_alpha_and_dst_color", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VP3;
        VP3 q1[6] = {
            {{-0.9f,-0.9f,0},{0.8f,0.6f,0.4f,0.5f}}, {{ 0.0f,-0.9f,0},{0.8f,0.6f,0.4f,0.5f}}, {{ 0.0f, 0.9f,0},{0.8f,0.6f,0.4f,0.5f}},
            {{-0.9f,-0.9f,0},{0.8f,0.6f,0.4f,0.5f}}, {{ 0.0f, 0.9f,0},{0.8f,0.6f,0.4f,0.5f}}, {{-0.9f, 0.9f,0},{0.8f,0.6f,0.4f,0.5f}},
        };
        VP3 q2[6] = {
            {{ 0.0f,-0.9f,0},{0.9f,0.5f,0.7f,0.8f}}, {{ 0.9f,-0.9f,0},{0.9f,0.5f,0.7f,0.8f}}, {{ 0.9f, 0.9f,0},{0.9f,0.5f,0.7f,0.8f}},
            {{ 0.0f,-0.9f,0},{0.9f,0.5f,0.7f,0.8f}}, {{ 0.9f, 0.9f,0},{0.9f,0.5f,0.7f,0.8f}}, {{ 0.0f, 0.9f,0},{0.9f,0.5f,0.7f,0.8f}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VP3);
        MTLRenderPipelineDescriptor *r1 = [MTLRenderPipelineDescriptor new];
        r1.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w19"]; r1.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        r1.vertexDescriptor = vd; r1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        r1.colorAttachments[0].blendingEnabled = YES;
        r1.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorDestinationAlpha;
        r1.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusDestinationAlpha;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:r1 error:nil];
        MTLRenderPipelineDescriptor *r2 = [MTLRenderPipelineDescriptor new];
        r2.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w19"]; r2.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        r2.vertexDescriptor = vd; r2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        r2.colorAttachments[0].blendingEnabled = YES;
        r2.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorDestinationColor;
        r2.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusDestinationColor;
        id<MTLRenderPipelineState> p2 = [dev newRenderPipelineStateWithDescriptor:r2 error:nil];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.4, 0.6, 0.8, 0.35)];
        [enc setRenderPipelineState:p1]; [enc setVertexBytes:q1 length:sizeof(q1) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setRenderPipelineState:p2]; [enc setVertexBytes:q2 length:sizeof(q2) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "737_rp_blend_dst_alpha_and_dst_color", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 738: Stencil non-0xFF readMask (0x0F) & writeMask (0x05) ----
    if (!w_filter || strstr("738_rp_stencil_read_write_masks", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VP3;
        VP3 q1[6] = { {{-0.7f,-0.7f,0},{0.7f,0.2f,0.2f,1}}, {{ 0.7f,-0.7f,0},{0.7f,0.2f,0.2f,1}}, {{ 0.7f, 0.7f,0},{0.7f,0.2f,0.2f,1}},
                      {{-0.7f,-0.7f,0},{0.7f,0.2f,0.2f,1}}, {{ 0.7f, 0.7f,0},{0.7f,0.2f,0.2f,1}}, {{-0.7f, 0.7f,0},{0.7f,0.2f,0.2f,1}} };
        VP3 q2[6] = { {{-1,-1,0},{0.2f,0.9f,0.4f,1}}, {{ 1,-1,0},{0.2f,0.9f,0.4f,1}}, {{ 1, 1,0},{0.2f,0.9f,0.4f,1}},
                      {{-1,-1,0},{0.2f,0.9f,0.4f,1}}, {{ 1, 1,0},{0.2f,0.9f,0.4f,1}}, {{-1, 1,0},{0.2f,0.9f,0.4f,1}} };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VP3);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w19"]; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        rpd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.frontFaceStencil.writeMask = 0x05u; // ref=0xFF & 0x05 -> writes 0x05!
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.frontFaceStencil.readMask = 0x0Fu; // ref=0xA5 & 0x0F == 0x05!
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> dss2 = [dev newDepthStencilStateWithDescriptor:d2];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 0; rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss1]; [enc setStencilReferenceValue:0xFFu];
        [enc setVertexBytes:q1 length:sizeof(q1) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthStencilState:dss2]; [enc setStencilReferenceValue:0xA5u];
        [enc setVertexBytes:q2 length:sizeof(q2) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "738_rp_stencil_read_write_masks", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 739: 3-pass Clear+Store -> Load+Store (blend) -> Load+Store (scissor) ----
    if (!w_filter || strstr("739_rp_3pass_load_store_chain", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VP3;
        VP3 q1[6] = { {{-0.8f,-0.8f,0},{0.9f,0.2f,0.2f,1}}, {{ 0.8f,-0.8f,0},{0.9f,0.2f,0.2f,1}}, {{ 0.8f, 0.8f,0},{0.9f,0.2f,0.2f,1}},
                      {{-0.8f,-0.8f,0},{0.9f,0.2f,0.2f,1}}, {{ 0.8f, 0.8f,0},{0.9f,0.2f,0.2f,1}}, {{-0.8f, 0.8f,0},{0.9f,0.2f,0.2f,1}} };
        VP3 q2[6] = { {{-0.6f,-0.6f,0},{0.2f,0.9f,0.2f,0.5f}}, {{ 0.6f,-0.6f,0},{0.2f,0.9f,0.2f,0.5f}}, {{ 0.6f, 0.6f,0},{0.2f,0.9f,0.2f,0.5f}},
                      {{-0.6f,-0.6f,0},{0.2f,0.9f,0.2f,0.5f}}, {{ 0.6f, 0.6f,0},{0.2f,0.9f,0.2f,0.5f}}, {{-0.6f, 0.6f,0},{0.2f,0.9f,0.2f,0.5f}} };
        VP3 q3[6] = { {{-1,-1,0},{0.2f,0.3f,0.95f,1}}, {{ 1,-1,0},{0.2f,0.3f,0.95f,1}}, {{ 1, 1,0},{0.2f,0.3f,0.95f,1}},
                      {{-1,-1,0},{0.2f,0.3f,0.95f,1}}, {{ 1, 1,0},{0.2f,0.3f,0.95f,1}}, {{-1, 1,0},{0.2f,0.3f,0.95f,1}} };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VP3);
        MTLRenderPipelineDescriptor *r0 = [MTLRenderPipelineDescriptor new]; r0.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w19"]; r0.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"]; r0.vertexDescriptor = vd; r0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:r0 error:nil];
        r0.colorAttachments[0].blendingEnabled = YES; r0.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha; r0.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> pb = [dev newRenderPipelineStateWithDescriptor:r0 error:nil];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [e1 setRenderPipelineState:p0]; [e1 setVertexBytes:q1 length:sizeof(q1) atIndex:0]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e1 endEncoding];
        MTLRenderPassDescriptor *rpL = [MTLRenderPassDescriptor renderPassDescriptor];
        rpL.colorAttachments[0].texture = rt; rpL.colorAttachments[0].loadAction = MTLLoadActionLoad; rpL.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rpL];
        [e2 setRenderPipelineState:pb]; [e2 setVertexBytes:q2 length:sizeof(q2) atIndex:0]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e2 endEncoding];
        id<MTLRenderCommandEncoder> e3 = [cb renderCommandEncoderWithDescriptor:rpL];
        [e3 setRenderPipelineState:p0]; [e3 setScissorRect:(MTLScissorRect){20, 20, 24, 24}];
        [e3 setVertexBytes:q3 length:sizeof(q3) atIndex:0]; [e3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e3 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "739_rp_3pass_load_store_chain", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 740: Switching viewport & scissor 4 times in one render encoder ----
    if (!w_filter || strstr("740_rp_4_viewports_single_encoder", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VP3;
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VP3);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w19"]; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        float cols[4][4] = {{0.9f,0.2f,0.2f,1},{0.2f,0.9f,0.2f,1},{0.2f,0.3f,0.9f,1},{0.9f,0.8f,0.2f,1}};
        for (int k = 0; k < 4; ++k) {
            double vx = (k & 1) ? 32.0 : 0.0;
            double vy = (k >= 2) ? 32.0 : 0.0;
            [enc setViewport:(MTLViewport){vx, vy, 32.0, 32.0, 0.0, 1.0}];
            [enc setScissorRect:(MTLScissorRect){(NSUInteger)vx + 4, (NSUInteger)vy + 4, 24, 24}];
            VP3 q[6] = { {{-1,-1,0},{cols[k][0],cols[k][1],cols[k][2],1}}, {{1,-1,0},{cols[k][0],cols[k][1],cols[k][2],1}}, {{1,1,0},{cols[k][0],cols[k][1],cols[k][2],1}},
                         {{-1,-1,0},{cols[k][0],cols[k][1],cols[k][2],1}}, {{1,1,0},{cols[k][0],cols[k][1],cols[k][2],1}}, {{-1,1,0},{cols[k][0],cols[k][1],cols[k][2],1}} };
            [enc setVertexBytes:q length:sizeof(q) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "740_rp_4_viewports_single_encoder", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 741: threadgroup atomic_int min/max/exchange/cmpxchg ----
    if (!w_filter || strstr("741_comp_atomic_tg_i32_min_max_xchg", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:24 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 24);
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_tg_atomic_i32_w21"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "741_comp_atomic_tg_i32_min_max_xchg", bo, 6);
    }

    // ---- 742: Dynamic threadgroup memory parameter [[threadgroup(0)]] ----
    if (!w_filter || strstr("742_comp_tg_dynamic_mem_param", w_filter)) {
        float in_f[32]; for (uint32_t i = 0; i < 32; ++i) in_f[i] = (float)i * 0.5f + 0.25f;
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_f length:sizeof(in_f) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_dyn_tg_param_w21"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
        [ce setThreadgroupMemoryLength:128 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "742_comp_tg_dynamic_mem_param", bo, 32);
    }

    // ---- 743 & 744: simd_shuffle arbitrary lane, simd_sum & simd_product ----
    if (!w_filter || strstr("743_comp_simd_shuffle_arb_lane", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:48 options:MTLResourceStorageModeShared]; memset(bo.contents, 0, 48);
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_shuffle_arb_w21"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "743_comp_simd_shuffle_arb_lane", bo, 12);
    }
    if (!w_filter || strstr("744_comp_simd_sum_and_prod_f32_i32", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared]; memset(bo.contents, 0, 16);
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_sum_prod_w21"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "744_comp_simd_sum_and_prod_f32_i32", bo, 4);
    }

    // ---- 745: SSBO struct with int64_t + uint64_t + float2 + uint ----
    if (!w_filter || strstr("745_comp_struct_i64_ssbo_rw", w_filter)) {
        typedef struct { int64_t s64; uint64_t u64; float f2[2]; uint32_t tag; uint32_t pad; } Item64H;
        Item64H items[8];
        for (uint32_t i = 0; i < 8; ++i) {
            items[i].s64 = ((int64_t)i - 4LL) * 0x100000005LL + 13LL;
            items[i].u64 = ((uint64_t)i << 33) | (0x12345678ULL + i * 77ULL);
            items[i].f2[0] = (float)i * 0.5f + 0.1f; items[i].f2[1] = (float)i * 0.25f - 0.3f;
            items[i].tag = 0x1000u + i * 17u; items[i].pad = 0;
        }
        id<MTLBuffer> bi = [dev newBufferWithBytes:items length:sizeof(items) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:48 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_struct_i64_ssbo_w21"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "745_comp_struct_i64_ssbo_rw", bo, 48);
    }

    // ---- 746: 3D compute grid builtins with non-uniform workgroup size ----
    if (!w_filter || strstr("746_comp_grid_3d_non_uniform_threads", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared]; memset(bo.contents, 0, 256);
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_grid_3d_nonunif_w21"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2, 2, 2) threadsPerThreadgroup:MTLSizeMake(2, 2, 2)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "746_comp_grid_3d_non_uniform_threads", bo, 64);
    }

    // ---- 747: Compute kernel sampling texture2d with sampler + writing output ----
    if (!w_filter || strstr("747_comp_tex_sample_and_write", w_filter)) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16 * 16 * 4]; fill_pattern_rgba8(px, 16, 16, 29);
        [src replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_sample_and_write_w21"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setTexture:src atIndex:0]; [ce setTexture:dst atIndex:1]; [ce setSamplerState:smp atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "747_comp_tex_sample_and_write", dst, (uint32_t)W, (uint32_t)H);
    }

    // ---- 748: E2E procedural normal map + tangent-space Phong lighting ----
    if (!w_filter || strstr("748_e2e_normal_map_tangent_lit_scene", w_filter)) {
        id<MTLTexture> nmap = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> alb = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *r0 = [MTLRenderPipelineDescriptor new]; r0.vertexFunction = vs_fsq; r0.fragmentFunction = [lib newFunctionWithName:@"fs_gen_normal_map_w21"]; r0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        MTLRenderPipelineDescriptor *r1 = [MTLRenderPipelineDescriptor new]; r1.vertexFunction = vs_fsq; r1.fragmentFunction = [lib newFunctionWithName:@"fs_proc_scene_w19"]; r1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:r0 error:nil];
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:r1 error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(nmap, 0.5,0.5,1,1)]; [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(alb, 0,0,0,1)]; [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W21("748_e2e_normal_map_tangent_lit_scene", "fs_normal_lit_w21", {
            [enc setFragmentTexture:nmap atIndex:0]; [enc setFragmentTexture:alb atIndex:1]; [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    #undef RUN_FSQ_W21
}
