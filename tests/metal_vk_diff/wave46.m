// Wave 46 (1709..1748): 40 differential tests (1,760 total)

static id<MTLComputePipelineState> make_cpso_w46(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}
static void dump_raw_u32_w46(id<MTLDevice> dev, const char *out_dir, const char *name, const uint32_t *data, uint32_t count) {
    id<MTLBuffer> tmp = [dev newBufferWithBytes:data length:count * 4u options:MTLResourceStorageModeShared];
    dump_buf_u32(out_dir, name, tmp, count);
}

static void run_wave46_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W46(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1709: Local half4[4] & short4[4] memcpy + dynamic modify ----
    if (!w_filter || strstr("1709_frag_local_half4_and_short4_array_memcpy_and_dyn_idx", w_filter)) {
        typedef struct __attribute__((aligned(8))) { uint16_t ha[16]; int16_t sa[16]; } HSH;
        HSH u;
        uint16_t hvals[4] = {0x3400, 0x3800, 0x3A00, 0x3C00}; // 0.25, 0.5, 0.75, 1.0
        for (int i = 0; i < 16; ++i) { u.ha[i] = hvals[i & 3]; u.sa[i] = (int16_t)(i * 15 - 100); }
        RUN_FSQ_W46("1709_frag_local_half4_and_short4_array_memcpy_and_dyn_idx", "fs_local_hs4_arr_w46", {
            [_enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        });
    }

    // ---- 1710..1717: Const LUTs, select, geom, fast math, hyp vec3, pack/unpack 8, vec4 interp, nested dowhile ----
    RUN_FSQ_W46("1710_frag_const_addrspace_static_lookup_tables_all_types", "fs_const_lut_all_w46", {});
    RUN_FSQ_W46("1711_frag_select_on_float2_float3_float4_int2_int3_int4_half4", "fs_select_all_w46", {});
    RUN_FSQ_W46("1712_frag_geometric_distance_length_normalize_reflect_refract_cross", "fs_geom_all_w46", {});
    RUN_FSQ_W46("1713_frag_fast_math_sin_cos_exp2_log2_powr_rsqrt_sqrt", "fs_fast_math_w46", {});
    RUN_FSQ_W46("1714_frag_precise_trig_sinh_cosh_tanh_asinh_acosh_atanh_vec3", "fs_hyp_vec3_w46", {});
    RUN_FSQ_W46("1715_frag_pack_unpack_snorm4x8_unorm4x8_snorm2x16_unorm2x16", "fs_pack_unpack_8_w46", {});
    RUN_FSQ_W46("1716_frag_fma_mad_clamp_saturate_step_smoothstep_float4", "fs_vec4_interp_w46", {});
    RUN_FSQ_W46("1717_frag_loop_do_while_nested_with_early_continue_and_break", "fs_nested_dowhile_w46", {});

    // ---- 1718: Nested struct cbuf ----
    if (!w_filter || strstr("1718_frag_struct_with_nested_structs_and_array_cbuf", w_filter)) {
        typedef struct __attribute__((aligned(16))) {
            struct { float v[2]; int32_t k; int32_t pad; } arr[3];
            float tint[4];
        } OH;
        OH u = {{{{0.9f,0.3f}, 80, 0}, {{0.4f,0.9f}, 45, 0}, {{0.7f,0.6f}, 95, 0}}, {0.95f, 0.85f, 0.9f, 1.0f}};
        RUN_FSQ_W46("1718_frag_struct_with_nested_structs_and_array_cbuf", "fs_nested_struct_cbuf_w46", {
            [_enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        });
    }

    // ---- 1719: Non-atomic fragment SSBO write (8x8 target -> 64 uints) ----
    if (!w_filter || strstr("1719_frag_fragment_ssbo_write_and_read_in_same_pass", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLBuffer> ob = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset([ob contents], 0, 64*4);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_frag_ssbo_write_w46", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0,0,0,1)];
        [enc setRenderPipelineState:pso]; [enc setFragmentBuffer:ob offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1719_frag_fragment_ssbo_write_and_read_in_same_pass", ob, 64);
    }

    // ---- 1720: 4-MRT RGBA16Unorm + RGBA16Float + RG16Float + RGBA8Unorm ----
    if (!w_filter || strstr("1720_frag_mrt_4_with_rgba16unorm_rgba16snorm_rg16float_rgba8unorm", w_filter)) {
        MTLPixelFormat fmts[4] = {MTLPixelFormatRGBA16Unorm, MTLPixelFormatRGBA16Float, MTLPixelFormatRG16Float, MTLPixelFormatRGBA8Unorm};
        id<MTLTexture> ts[4];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_fmts_w46"];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        for (int i = 0; i < 4; ++i) {
            ts[i] = make_tex2d(dev, fmts[i], 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
            pd.colorAttachments[i].pixelFormat = fmts[i];
            rp.colorAttachments[i].texture = ts[i]; rp.colorAttachments[i].loadAction = MTLLoadActionClear; rp.colorAttachments[i].storeAction = MTLStoreActionStore;
        }
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W46("1720_frag_mrt_4_with_rgba16unorm_rgba16snorm_rg16float_rgba8unorm", "fs_mrt4_fmts_comp_w46", {
            for (int i = 0; i < 4; ++i) [_enc setFragmentTexture:ts[i] atIndex:i];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1721..1726: Integer render targets (8/16/32 Sint & Uint) ----
    {
        struct { const char *name; MTLPixelFormat f0, f1, f2; int is_signed; int32_t scale; } icases[6] = {
            {"1721_tex_2d_r8sint_rg8sint_rgba8sint_render_and_read",    MTLPixelFormatR8Sint,  MTLPixelFormatRG8Sint,  MTLPixelFormatRGBA8Sint,  1, 100},
            {"1722_tex_2d_r8uint_rg8uint_rgba8uint_render_and_read",    MTLPixelFormatR8Uint,  MTLPixelFormatRG8Uint,  MTLPixelFormatRGBA8Uint,  0, 220},
            {"1723_tex_2d_r16sint_rg16sint_rgba16sint_render_and_read", MTLPixelFormatR16Sint, MTLPixelFormatRG16Sint, MTLPixelFormatRGBA16Sint, 1, 20000},
            {"1724_tex_2d_r16uint_rg16uint_rgba16uint_render_and_read", MTLPixelFormatR16Uint, MTLPixelFormatRG16Uint, MTLPixelFormatRGBA16Uint, 0, 50000},
            {"1725_tex_2d_r32sint_rg32sint_rgba32sint_render_and_read", MTLPixelFormatR32Sint, MTLPixelFormatRG32Sint, MTLPixelFormatRGBA32Sint, 1, 100000},
            {"1726_tex_2d_r32uint_rg32uint_rgba32uint_render_and_read", MTLPixelFormatR32Uint, MTLPixelFormatRG32Uint, MTLPixelFormatRGBA32Uint, 0, 200000},
        };
        for (int ci = 0; ci < 6; ++ci) {
            if (w_filter && !strstr(icases[ci].name, w_filter)) continue;
            MTLPixelFormat fs[3] = {icases[ci].f0, icases[ci].f1, icases[ci].f2};
            id<MTLTexture> ts[3];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            int32_t sc = icases[ci].scale; uint32_t usc = (uint32_t)sc;
            for (int i = 0; i < 3; ++i) {
                ts[i] = make_tex2d(dev, fs[i], 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
                id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen",
                    icases[ci].is_signed ? @"fs_rt_sint_w46" : @"fs_rt_uint_w46", fs[i], nil, nil);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ts[i], 0,0,0,0)];
                [enc setRenderPipelineState:pso];
                [enc setFragmentBytes:(icases[ci].is_signed ? (const void *)&sc : (const void *)&usc) length:4 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
            }
            [cb commit]; [cb waitUntilCompleted];
            float inv = 1.0f / (float)sc;
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> cpso = make_pso(dev, lib, @"vs_fullscreen",
                icases[ci].is_signed ? @"fs_read_3sint_w46" : @"fs_read_3uint_w46", MTLPixelFormatRGBA8Unorm, nil, nil);
            id<MTLCommandBuffer> cb2 = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc2 = [cb2 renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
            [enc2 setRenderPipelineState:cpso];
            [enc2 setFragmentTexture:ts[0] atIndex:0]; [enc2 setFragmentTexture:ts[1] atIndex:1]; [enc2 setFragmentTexture:ts[2] atIndex:2];
            [enc2 setFragmentBytes:&inv length:4 atIndex:0];
            [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc2 endEncoding]; [cb2 commit]; [cb2 waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, icases[ci].name, rt, W, H);
        }
    }

    // ---- 1727: depth2d_array sample_compare across 4 slices ----
    if (!w_filter || strstr("1727_tex_2d_array_sample_compare_depth32f_4_slices", w_filter)) {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:16 height:16 mipmapped:NO];
        dd.textureType = MTLTextureType2DArray; dd.arrayLength = 4;
        dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dta = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"]; pd.fragmentFunction = nil;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        float zs[4] = {0.2f, 0.45f, 0.55f, 0.8f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 4; ++s) {
            typedef struct { float p[4]; float c[4]; } VD;
            VD q[6] = {
                {{-1,-1,zs[s],1},{1,1,1,1}},{{1,-1,zs[s],1},{1,1,1,1}},{{1,1,zs[s],1},{1,1,1,1}},
                {{-1,-1,zs[s],1},{1,1,1,1}},{{1, 1,zs[s],1},{1,1,1,1}},{{-1,1,zs[s],1},{1,1,1,1}},
            };
            id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.depthAttachment.texture = dta; rp.depthAttachment.slice = s;
            rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
            [enc setVertexBuffer:vb offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> cs = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W46("1727_tex_2d_array_sample_compare_depth32f_4_slices", "fs_depth2da_cmp_w46", {
            [_enc setFragmentTexture:dta atIndex:0]; [_enc setFragmentSamplerState:cs atIndex:0];
        });
    }

    // ---- 1728: texturecube_array (2 cubes x 6 faces) ----
    if (!w_filter || strstr("1728_tex_cube_array_sample_2_cubes_12_faces", w_filter)) {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        cd.textureType = MTLTextureTypeCubeArray; cd.arrayLength = 2;
        cd.usage = MTLTextureUsageShaderRead; cd.storageMode = MTLStorageModeShared;
        id<MTLTexture> tca = [dev newTextureWithDescriptor:cd];
        uint8_t px[8*8*4];
        for (uint32_t sl = 0; sl < 12; ++sl) {
            uint8_t c[4] = {(uint8_t)(30 + sl * 18), (uint8_t)(230 - sl * 15), (uint8_t)((sl & 1) ? 220 : 60), 255};
            for (int i=0;i<64;++i) memcpy(px+i*4, c, 4);
            [tca replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:8*4 bytesPerImage:8*8*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W46("1728_tex_cube_array_sample_2_cubes_12_faces", "fs_cube_arr2_w46", {
            [_enc setFragmentTexture:tca atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1729: Sampler lodMinClamp=1, lodMaxClamp=3 + bias ----
    if (!w_filter || strstr("1729_tex_2d_sampler_lod_min_max_clamp_and_bias", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 5, 1);
        const uint8_t mcol[5][4] = {{230,30,30,255},{30,230,30,255},{30,30,230,255},{230,230,30,255},{230,30,230,255}};
        for (uint32_t m = 0; m < 5; ++m) {
            uint32_t sz = 16u >> m; uint8_t px[16*16*4];
            for (uint32_t i=0;i<sz*sz;++i) memcpy(px+i*4, mcol[m], 4);
            [t replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m withBytes:px bytesPerRow:sz*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.lodMinClamp = 1.0f; sd.lodMaxClamp = 3.0f;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W46("1729_tex_2d_sampler_lod_min_max_clamp_and_bias", "fs_lod_clamp_bias_w46", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1730: sRGB render target with linear-space alpha blending ----
    if (!w_filter || strstr("1730_tex_2d_srgb_render_target_with_alpha_blending", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatBGRA8Unorm_sRGB, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm_sRGB, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLPixelFormat fmts[2] = {MTLPixelFormatBGRA8Unorm_sRGB, MTLPixelFormatRGBA8Unorm_sRGB};
        id<MTLTexture> ts[2] = {t0, t1};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int i = 0; i < 2; ++i) {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_blend_sat_w44", fmts[i], nil,
                ^(MTLRenderPipelineDescriptor *d) {
                    d.colorAttachments[0].blendingEnabled = YES;
                    d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
                    d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                });
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ts[i], 0.2, 0.5, 0.8, 1.0)];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W46("1730_tex_2d_srgb_render_target_with_alpha_blending", "fs_swizzle_pair_w44", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1731: UChar4Norm, Char4Norm, UShort4Norm, Short4Norm vertex formats ----
    if (!w_filter || strstr("1731_vtx_format_uchar4norm_char4norm_ushort4norm_short4norm", w_filter)) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;           vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar4Normalized;  vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUShort4Normalized;vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatShort4Normalized; vd.attributes[4].offset = 24; vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = 32;
        typedef struct __attribute__((packed)) { float x, y; uint8_t uc[4]; int8_t c[4]; uint16_t us[4]; int16_t s[4]; } VN4;
        VN4 vs[6] = {
            {-0.8f,-0.8f, {255,60,30,255},  {100,-80,40,127},  {60000,10000,20000,65535}, {25000,-20000,10000,32767}},
            { 0.8f,-0.8f, {30,240,80,255},  {-90,110,-30,127}, {15000,55000,30000,65535}, {-22000,28000,-12000,32767}},
            { 0.8f, 0.8f, {50,100,250,255}, {50,60,120,127},   {20000,30000,62000,65535}, {12000,15000,30000,32767}},
            {-0.8f,-0.8f, {255,60,30,255},  {100,-80,40,127},  {60000,10000,20000,65535}, {25000,-20000,10000,32767}},
            { 0.8f, 0.8f, {50,100,250,255}, {50,60,120,127},   {20000,30000,62000,65535}, {12000,15000,30000,32767}},
            {-0.8f, 0.8f, {220,220,40,255}, {90,90,-90,127},   {50000,50000,10000,65535}, {20000,20000,-20000,32767}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_norm4_w46", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1731_vtx_format_uchar4norm_char4norm_ushort4norm_short4norm", rt, W, H);
    }

    // ---- 1732: 3 vertex streams with mixed strides + setVertexBufferOffset mid-pass ----
    if (!w_filter || strstr("1732_vtx_format_float3_float4_half2_uchar4_mixed_strides", w_filter)) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 12;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 16;
        vd.attributes[2].format = MTLVertexFormatHalf2;  vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.attributes[3].format = MTLVertexFormatUChar4; vd.attributes[3].offset = 4; vd.attributes[3].bufferIndex = 2;
        vd.layouts[2].stride = 8;
        float s0[6*3] = {-0.9f,-0.8f,0, -0.1f,-0.8f,0, -0.5f,0.8f,0,  0.1f,-0.8f,0, 0.9f,-0.8f,0, 0.5f,0.8f,0};
        float s1[6*4] = {0.9f,0.2f,0.2f,1, 0.2f,0.9f,0.2f,1, 0.2f,0.3f,0.9f,1,  0.9f,0.8f,0.1f,1, 0.9f,0.1f,0.9f,1, 0.1f,0.9f,0.9f,1};
        typedef struct __attribute__((packed)) { uint16_t h[2]; uint8_t u[4]; } S2;
        S2 s2[6] = {
            {{0x3400,0x3400},{200,40,40,255}},{{0x3800,0x3400},{40,200,40,255}},{{0x3C00,0x3C00},{40,40,200,255}},
            {{0x3400,0x3800},{220,180,40,255}},{{0x3800,0x3C00},{220,40,200,255}},{{0x3C00,0x3400},{40,220,200,255}},
        };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:s0 length:sizeof(s0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:s1 length:sizeof(s1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:s2 length:sizeof(s2) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_3streams_w46", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:b0 offset:0 atIndex:0]; [enc setVertexBuffer:b1 offset:0 atIndex:1]; [enc setVertexBuffer:b2 offset:0 atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setVertexBufferOffset:3*12 atIndex:0]; [enc setVertexBufferOffset:3*16 atIndex:1]; [enc setVertexBufferOffset:3*8 atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1732_vtx_format_float3_float4_half2_uchar4_mixed_strides", rt, W, H);
    }

    // ---- 1733: 512-byte inline vertex & fragment bytes ----
    if (!w_filter || strstr("1733_vtx_set_vertex_bytes_offset_and_large_inline_struct", w_filter)) {
        float vb[32*4], fb[32*4];
        memset(vb, 0, sizeof(vb));
        float tri[3*4] = {-0.85f,-0.85f,0,1, 0.85f,-0.85f,0,1, 0.0f,0.85f,0,1};
        memcpy(vb, tri, sizeof(tri));
        for (int i = 0; i < 32; ++i) {
            vb[i*4+0] = (i < 3) ? tri[i*4+0] : (0.1f + 0.025f * (float)i);
            vb[i*4+1] = (i < 3) ? tri[i*4+1] : (0.9f - 0.025f * (float)i);
            vb[i*4+2] = (i < 3) ? 0.0f : 0.5f;
            vb[i*4+3] = 1.0f;
            fb[i*4+0] = (float)(i & 7) / 7.0f;
            fb[i*4+1] = (float)((i >> 3) & 3) / 3.0f;
            fb[i*4+2] = 1.0f - (float)i / 31.0f;
            fb[i*4+3] = 1.0f;
        }
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_big_inline_w46", @"fs_big_inline_w46", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:vb length:sizeof(vb) atIndex:0];
        [enc setFragmentBytes:fb length:sizeof(fb) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1733_vtx_set_vertex_bytes_offset_and_large_inline_struct", rt, W, H);
    }

    // ---- 1734: Primitive restart 0xFFFFFFFF (uint32) triangle strip ----
    if (!w_filter || strstr("1734_vtx_draw_indexed_uint32_with_primitive_restart_0xffffffff", w_filter)) {
        typedef struct { float p[4]; float c[4]; } VPr;
        VPr vs[8] = {
            {{-0.9f,-0.8f,0,1},{0.9f,0.3f,0.2f,1}}, {{-0.1f,-0.8f,0,1},{0.9f,0.3f,0.2f,1}},
            {{-0.9f,-0.1f,0,1},{0.9f,0.3f,0.2f,1}}, {{-0.1f,-0.1f,0,1},{0.9f,0.3f,0.2f,1}},
            {{ 0.1f, 0.1f,0,1},{0.2f,0.5f,0.95f,1}}, {{ 0.9f, 0.1f,0,1},{0.2f,0.5f,0.95f,1}},
            {{ 0.1f, 0.8f,0,1},{0.2f,0.5f,0.95f,1}}, {{ 0.9f, 0.8f,0,1},{0.2f,0.5f,0.95f,1}},
        };
        uint32_t i32[9] = {0,1,2,3, 0xFFFFFFFFu, 4,5,6,7};
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1734_vtx_draw_indexed_uint32_with_primitive_restart_0xffffffff", rt, W, H);
    }

    // ---- 1735: Per-instance stepRate=3 with baseInstance=1 ----
    if (!w_filter || strstr("1735_vtx_instance_step_rate_3_with_base_instance", w_filter)) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 8; vd.attributes[2].bufferIndex = 1;
        vd.layouts[1].stride = 24; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 3;
        float quad[6*2] = {-1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1};
        struct { float ox, oy, r, g, b, a; } inst[4] = {
            {0,0, 0.95f,0.25f,0.2f,1}, {0,0, 0.2f,0.9f,0.35f,1},
            {0,0, 0.25f,0.4f,0.95f,1}, {0,0, 0.95f,0.85f,0.15f,1},
        };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:inst length:sizeof(inst) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_step3_w46", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:b0 offset:0 atIndex:0]; [enc setVertexBuffer:b1 offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:6 baseInstance:1];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1735_vtx_instance_step_rate_3_with_base_instance", rt, W, H);
    }

    // ---- 1736: Stencil IncrementWrap (255->0) & DecrementWrap (0->255) ----
    if (!w_filter || strstr("1736_rp_stencil_increment_wrap_and_decrement_wrap_ops", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float_Stencil8, 1, nil);
        MTLDepthStencilDescriptor *di = [MTLDepthStencilDescriptor new];
        di.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        di.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap; di.backFaceStencil = di.frontFaceStencil;
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        dd.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dd.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationDecrementWrap; dd.backFaceStencil = dd.frontFaceStencil;
        MTLDepthStencilDescriptor *de = [MTLDepthStencilDescriptor new];
        de.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual; de.backFaceStencil = de.frontFaceStencil;
        id<MTLDepthStencilState> si = [dev newDepthStencilStateWithDescriptor:di];
        id<MTLDepthStencilState> sd_s = [dev newDepthStencilStateWithDescriptor:dd];
        id<MTLDepthStencilState> se = [dev newDepthStencilStateWithDescriptor:de];
        typedef struct { float p[4]; float c[4]; } V;
        V ql[6] = {{{-0.9f,-0.8f,0,1},{0.8f,0.2f,0.2f,1}},{{0.1f,-0.8f,0,1},{0.8f,0.2f,0.2f,1}},{{0.1f,0.8f,0,1},{0.8f,0.2f,0.2f,1}},
                   {{-0.9f,-0.8f,0,1},{0.8f,0.2f,0.2f,1}},{{0.1f,0.8f,0,1},{0.8f,0.2f,0.2f,1}},{{-0.9f,0.8f,0,1},{0.8f,0.2f,0.2f,1}}};
        V qr[6] = {{{-0.1f,-0.8f,0,1},{0.2f,0.8f,0.3f,1}},{{0.9f,-0.8f,0,1},{0.2f,0.8f,0.3f,1}},{{0.9f,0.8f,0,1},{0.2f,0.8f,0.3f,1}},
                   {{-0.1f,-0.8f,0,1},{0.2f,0.8f,0.3f,1}},{{0.9f,0.8f,0,1},{0.2f,0.8f,0.3f,1}},{{-0.1f,0.8f,0,1},{0.2f,0.8f,0.3f,1}}};
        V qf[6] = {{{-1,-1,0,1},{0.95f,0.85f,0.1f,1}},{{1,-1,0,1},{0.95f,0.85f,0.1f,1}},{{1,1,0,1},{0.95f,0.85f,0.1f,1}},
                   {{-1,-1,0,1},{0.95f,0.85f,0.1f,1}},{{1, 1,0,1},{0.95f,0.85f,0.1f,1}},{{-1,1,0,1},{0.95f,0.85f,0.1f,1}}};
        id<MTLBuffer> bl = [dev newBufferWithBytes:ql length:sizeof(ql) options:MTLResourceStorageModeShared];
        id<MTLBuffer> br = [dev newBufferWithBytes:qr length:sizeof(qr) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bf = [dev newBufferWithBytes:qf length:sizeof(qf) options:MTLResourceStorageModeShared];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
        rp.stencilAttachment.clearStencil = 255;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:si]; [enc setVertexBuffer:bl offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; // 255->0 on left
        [enc setDepthStencilState:sd_s]; [enc setVertexBuffer:br offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; // 0->255 overlap, 255->254 right
        [enc setDepthStencilState:se]; [enc setStencilReferenceValue:0]; [enc setVertexBuffer:bf offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1736_rp_stencil_increment_wrap_and_decrement_wrap_ops", rt, W, H);
    }

    // ---- 1737: Stencil Invert on depth-fail & Zero on stencil-fail ----
    if (!w_filter || strstr("1737_rp_stencil_invert_and_zero_ops_with_depth_fail", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float_Stencil8, 1, nil);
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.depthCompareFunction = MTLCompareFunctionLess; d1.depthWriteEnabled = YES;
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace; d1.backFaceStencil = d1.frontFaceStencil;
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.depthCompareFunction = MTLCompareFunctionLess; d2.depthWriteEnabled = NO;
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d2.frontFaceStencil.depthFailureOperation = MTLStencilOperationInvert; d2.backFaceStencil = d2.frontFaceStencil;
        MTLDepthStencilDescriptor *d3 = [MTLDepthStencilDescriptor new];
        d3.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual; d3.backFaceStencil = d3.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        id<MTLDepthStencilState> s3 = [dev newDepthStencilStateWithDescriptor:d3];
        typedef struct { float p[4]; float c[4]; } V;
        V q1[6] = {{{-0.7f,-0.7f,0.3f,1},{0.8f,0.2f,0.2f,1}},{{0.7f,-0.7f,0.3f,1},{0.8f,0.2f,0.2f,1}},{{0.7f,0.7f,0.3f,1},{0.8f,0.2f,0.2f,1}},
                   {{-0.7f,-0.7f,0.3f,1},{0.8f,0.2f,0.2f,1}},{{0.7f,0.7f,0.3f,1},{0.8f,0.2f,0.2f,1}},{{-0.7f,0.7f,0.3f,1},{0.8f,0.2f,0.2f,1}}};
        V q2[6] = {{{-0.4f,-0.4f,0.8f,1},{0.1f,0.1f,0.1f,1}},{{0.4f,-0.4f,0.8f,1},{0.1f,0.1f,0.1f,1}},{{0.4f,0.4f,0.8f,1},{0.1f,0.1f,0.1f,1}},
                   {{-0.4f,-0.4f,0.8f,1},{0.1f,0.1f,0.1f,1}},{{0.4f,0.4f,0.8f,1},{0.1f,0.1f,0.1f,1}},{{-0.4f,0.4f,0.8f,1},{0.1f,0.1f,0.1f,1}}};
        V q3[6] = {{{-1,-1,0.1f,1},{0.2f,0.95f,0.5f,1}},{{1,-1,0.1f,1},{0.2f,0.95f,0.5f,1}},{{1,1,0.1f,1},{0.2f,0.95f,0.5f,1}},
                   {{-1,-1,0.1f,1},{0.2f,0.95f,0.5f,1}},{{1, 1,0.1f,1},{0.2f,0.95f,0.5f,1}},{{-1,1,0.1f,1},{0.2f,0.95f,0.5f,1}}};
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b3 = [dev newBufferWithBytes:q3 length:sizeof(q3) options:MTLResourceStorageModeShared];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:s1]; [enc setStencilReferenceValue:0x55]; [enc setVertexBuffer:b1 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthStencilState:s2]; [enc setVertexBuffer:b2 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; // depth fails -> invert 0x55 to 0xAA!
        [enc setDepthStencilState:s3]; [enc setStencilReferenceValue:0xAA]; [enc setVertexBuffer:b3 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1737_rp_stencil_invert_and_zero_ops_with_depth_fail", rt, W, H);
    }

    // ---- 1738: generateMipmaps on 2DArray & Cube ----
    if (!w_filter || strstr("1738_blit_generate_mipmaps_on_tex2d_array_and_texcube", w_filter)) {
        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        ad.textureType = MTLTextureType2DArray; ad.arrayLength = 4; ad.mipmapLevelCount = 4; ad.usage = MTLTextureUsageShaderRead; ad.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:ad];
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        cd.mipmapLevelCount = 4; cd.usage = MTLTextureUsageShaderRead; cd.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:cd];
        uint8_t px[16*16*4];
        for (uint32_t s = 0; s < 4; ++s) {
            fill_pattern_rgba8(px, 16, 16, s * 19 + 3);
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:s withBytes:px bytesPerRow:16*4 bytesPerImage:16*16*4];
        }
        for (uint32_t f = 0; f < 6; ++f) {
            uint8_t c[4] = {(uint8_t)(40 + f*35), (uint8_t)(220 - f*30), 140, 255};
            for (int i=0;i<256;++i) memcpy(px+i*4, c, 4);
            [tc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:16*4 bytesPerImage:16*16*4];
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:ta]; [bl generateMipmapsForTexture:tc];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W46("1738_blit_generate_mipmaps_on_tex2d_array_and_texcube", "fs_mip2_arr_cube_w46", {
            [_enc setFragmentTexture:ta atIndex:0]; [_enc setFragmentTexture:tc atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1739: Blit copy tex3d -> padded buffer -> tex3d ----
    if (!w_filter || strstr("1739_blit_copy_tex3d_to_buffer_and_buffer_to_tex3d_padded", w_filter)) {
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3.width = 8; d3.height = 8; d3.depth = 4; d3.usage = MTLTextureUsageShaderRead; d3.storageMode = MTLStorageModeShared;
        id<MTLTexture> tsrc = [dev newTextureWithDescriptor:d3];
        id<MTLTexture> tdst = [dev newTextureWithDescriptor:d3];
        uint8_t px[8*8*4*4];
        for (uint32_t z=0;z<4;++z) for (uint32_t y=0;y<8;++y) for (uint32_t x=0;x<8;++x) {
            uint8_t *q = px + (z*64+y*8+x)*4; q[0]=(uint8_t)(x*32); q[1]=(uint8_t)(y*32); q[2]=(uint8_t)(z*70+30); q[3]=255;
        }
        [tsrc replaceRegion:MTLRegionMake3D(0,0,0,8,8,4) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:8*4 bytesPerImage:8*8*4];
        memset(px, 30, sizeof(px));
        [tdst replaceRegion:MTLRegionMake3D(0,0,0,8,8,4) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:8*4 bytesPerImage:8*8*4];
        id<MTLBuffer> mid = [dev newBufferWithLength:2048 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:tsrc sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(2,2,1) sourceSize:MTLSizeMake(4,4,2)
                   toBuffer:mid destinationOffset:64 destinationBytesPerRow:32 destinationBytesPerImage:192];
        [bl copyFromBuffer:mid sourceOffset:64 sourceBytesPerRow:32 sourceBytesPerImage:192 sourceSize:MTLSizeMake(4,4,2)
                 toTexture:tdst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(1,3,1)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W46("1739_blit_copy_tex3d_to_buffer_and_buffer_to_tex3d_padded", "fs_sample_t3d_w39", {
            [_enc setFragmentTexture:tdst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1740..1744: Concurrent half SSBO RMW, i64 div/mul, tg short/half, simd prefix u/f, quad bcast/xor ----
    if (!w_filter || strstr("1740_comp_subword_half_scalar_ssbo_concurrent_rw", w_filter)) {
        uint16_t init[16]; for (int i=0;i<16;++i) init[i] = 0x3C00; // 1.0h
        id<MTLBuffer> bh = [dev newBufferWithBytes:init length:32 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w46(dev, lib, @"cs_subword_half_w46");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bh offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1740_comp_subword_half_scalar_ssbo_concurrent_rw", bh, 8);
    }
    if (!w_filter || strstr("1741_comp_int64_and_uint64_shifts_div_rem_mul_comp", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w46(dev, lib, @"cs_i64_divmul_w46");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1741_comp_int64_and_uint64_shifts_div_rem_mul_comp", bo, 32);
    }
    if (!w_filter || strstr("1742_comp_threadgroup_int16_and_half_arrays_barrier", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w46(dev, lib, @"cs_tg_short_half_w46");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1742_comp_threadgroup_int16_and_half_arrays_barrier", bo, 32);
    }
    if (!w_filter || strstr("1743_comp_simd_prefix_inclusive_and_exclusive_sum_uint_float", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w46(dev, lib, @"cs_simd_prefix_uf_w46");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1743_comp_simd_prefix_inclusive_and_exclusive_sum_uint_float", bo, 16);
    }
    if (!w_filter || strstr("1744_comp_quad_broadcast_all_4_lanes_and_xor_2_3", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w46(dev, lib, @"cs_quad_bcast_xor_w46");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1744_comp_quad_broadcast_all_4_lanes_and_xor_2_3", bo, 16);
    }

    // ---- 1745: Compute write texture2d_array RGBA16Float + sample ----
    if (!w_filter || strstr("1745_comp_write_tex2d_array_rgba16float_and_sample_4_slices", w_filter)) {
        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:16 height:16 mipmapped:NO];
        ad.textureType = MTLTextureType2DArray; ad.arrayLength = 4;
        ad.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead; ad.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:ad];
        id<MTLComputePipelineState> cp = make_cpso_w46(dev, lib, @"cs_write_t2da_f16_w46");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setTexture:ta atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2,2,4) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W46("1745_comp_write_tex2d_array_rgba16float_and_sample_4_slices", "fs_sample_t2da4_w39", {
            [_enc setFragmentTexture:ta atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1746: Compute read_write R32Uint & R32Sint in-place ----
    if (!w_filter || strstr("1746_comp_read_write_tex2d_r32uint_and_r32sint_inplace", w_filter)) {
        id<MTLTexture> tu = make_tex2d(dev, MTLPixelFormatR32Uint, 4, 4, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> ti = make_tex2d(dev, MTLPixelFormatR32Sint, 4, 4, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        uint32_t pu[16]; int32_t pi[16];
        for (int i=0;i<16;++i) { pu[i]=(uint32_t)(i*10+5); pi[i]=i*7-40; }
        [tu replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 withBytes:pu bytesPerRow:16];
        [ti replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 withBytes:pi bytesPerRow:16];
        id<MTLBuffer> bo = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cprw = make_cpso_w46(dev, lib, @"cs_rw_r32iu_w46");
        id<MTLComputePipelineState> cpd  = make_cpso_w46(dev, lib, @"cs_dump_r32iu_w46");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cprw]; [ce setTexture:tu atIndex:0]; [ce setTexture:ti atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
        [ce setComputePipelineState:cpd]; [ce setTexture:tu atIndex:0]; [ce setTexture:ti atIndex:1]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1746_comp_read_write_tex2d_r32uint_and_r32sint_inplace", bo, 32);
    }

    // ---- 1747: setBufferOffset mid-encoder across 4 dispatches (incl. non-256B aligned) ----
    if (!w_filter || strstr("1747_comp_set_buffer_offset_mid_encoder_4_dispatches", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared];
        memset([bo contents], 0, 512);
        id<MTLComputePipelineState> cp = make_cpso_w46(dev, lib, @"cs_buf_off_w46");
        uint32_t offs[4] = {0, 16, 48, 272};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp];
        [ce setBuffer:bo offset:0 atIndex:0];
        for (uint32_t i = 0; i < 4; ++i) {
            uint32_t tag = i + 1u;
            [ce setBufferOffset:offs[i] atIndex:0];
            [ce setBytes:&tag length:4 atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        }
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t *raw = (uint32_t *)[bo contents];
        uint32_t res[16];
        for (int i = 0; i < 4; ++i) memcpy(res + i*4, raw + (offs[i] >> 2), 16);
        dump_raw_u32_w46(dev, out_dir, "1747_comp_set_buffer_offset_mid_encoder_4_dispatches", res, 16);
    }

    // ---- 1748: E2E compute 3-stage mipmap box-filter downsample chain -> 4-quadrant composite ----
    if (!w_filter || strstr("1748_e2e_compute_mip_downsample_chain_to_render_composite", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32,
            MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView, 4, 1);
        uint8_t px[32*32*4]; fill_pattern_rgba8(px, 32, 32, 1748);
        [t replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:px bytesPerRow:32*4];
        id<MTLTexture> views[4];
        for (int m = 0; m < 4; ++m) {
            views[m] = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                 levels:NSMakeRange((NSUInteger)m, 1) slices:NSMakeRange(0, 1)];
        }
        id<MTLComputePipelineState> cp = make_cpso_w46(dev, lib, @"cs_mip_down_w46");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp];
        uint32_t sizes[3] = {16, 8, 4};
        for (int m = 0; m < 3; ++m) {
            [ce setTexture:views[m] atIndex:0]; [ce setTexture:views[m+1] atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(sizes[m]/4, sizes[m]/4, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
        }
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W46("1748_e2e_compute_mip_downsample_chain_to_render_composite", "fs_mrt4_quad_comp_w41", {
            for (int m = 0; m < 4; ++m) [_enc setFragmentTexture:views[m] atIndex:m];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

#undef RUN_FSQ_W46
}
