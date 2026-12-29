// Wave 45 (1669..1708): 40 differential tests (1,720 total)

static id<MTLComputePipelineState> make_cpso_w45(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}
static void dump_raw_u32_w45(id<MTLDevice> dev, const char *out_dir, const char *name, const uint32_t *data, uint32_t count) {
    id<MTLBuffer> tmp = [dev newBufferWithBytes:data length:count * 4u options:MTLResourceStorageModeShared];
    dump_buf_u32(out_dir, name, tmp, count);
}

static void run_wave45_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *w_filter) {

#define RUN_FSQ_W45(NAME, FN, SETUP_BLOCK) do { \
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

    // ---- 1669: Local int4[4] & uint4[4] memcpy + dynamic modify ----
    if (!w_filter || strstr("1669_frag_local_int4_and_uint4_array_memcpy_and_dyn_idx", w_filter)) {
        typedef struct __attribute__((aligned(16))) { int32_t ia[16]; uint32_t ua[16]; } IVH;
        IVH u;
        for (int i = 0; i < 16; ++i) { u.ia[i] = i * 17 - 80; u.ua[i] = (uint32_t)(i * 23 + 11); }
        RUN_FSQ_W45("1669_frag_local_int4_and_uint4_array_memcpy_and_dyn_idx", "fs_local_ivec4_arr_w45", {
            [_enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        });
    }

    // ---- 1670: Cbuf struct mixing packed_float3, float3x3, packed_half2, packed_short2, uint ----
    if (!w_filter || strstr("1670_frag_struct_containing_float3x3_and_packed_float3_cbuf", w_filter)) {
        typedef struct __attribute__((aligned(16))) {
            float p3[3]; uint32_t tag;
            float m3[12]; // 3 cols of float3 (16B stride)
            uint16_t ph2[2]; int16_t ps2[2]; uint32_t pad[2];
        } PMH;
        PMH u = {
            {0.6f, 0.4f, 0.8f}, 9u,
            {0.8f,0.2f,0.1f,0, 0.1f,0.7f,0.3f,0, 0.2f,0.1f,0.9f,0},
            {0x3800, 0x3A00}, {400, 300}, {0, 0}
        };
        RUN_FSQ_W45("1670_frag_struct_containing_float3x3_and_packed_float3_cbuf", "fs_packed_mix_cbuf_w45", {
            [_enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        });
    }

    // ---- 1671..1678: Short-circuit, classify, bitcasts, non-sq matmul, derivs, dyn loop, 3-level noinline ----
    RUN_FSQ_W45("1671_frag_nested_ternary_and_short_circuit_side_effects", "fs_short_circuit_w45", {});
    RUN_FSQ_W45("1672_frag_float_denorm_inf_nan_isnan_isinf_isfinite_signbit", "fs_float_classify_w45", {});
    RUN_FSQ_W45("1673_frag_half_isnan_isinf_isfinite_signbit_copysign", "fs_half_classify_w45", {});
    RUN_FSQ_W45("1674_frag_int_bitcast_as_type_all_widths", "fs_bitcast_all_w45", {});
    RUN_FSQ_W45("1675_frag_matrix_mul_mat2x3_mat3x2_mat3x4_mat4x3", "fs_nonsq_matmul_w45", {});
    RUN_FSQ_W45("1676_frag_dfdx_dfdy_fwidth_on_scalar_vec2_vec3_vec4", "fs_derivs_all_w45", {});
    RUN_FSQ_W45("1677_frag_loop_with_dynamic_bounds_and_multi_break_continue", "fs_dyn_loop_bc_w45", {});
    RUN_FSQ_W45("1678_frag_recursion_free_3level_noinline_call_chain", "fs_3level_noinline_w45", {});

    // ---- 1679: Point sprites with [[point_size]] & [[point_coord]] ----
    if (!w_filter || strstr("1679_frag_point_coord_and_point_size_render_sprites", w_filter)) {
        float pts[4*4] = {
            -0.5f, -0.5f, 12.0f, 0.9f,
             0.5f, -0.5f, 12.0f, 0.6f,
            -0.5f,  0.5f, 12.0f, 0.3f,
             0.5f,  0.5f, 12.0f, 0.1f,
        };
        id<MTLBuffer> pb = [dev newBufferWithBytes:pts length:sizeof(pts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_pt_sprite_w45", @"fs_pt_sprite_w45", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:pb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1679_frag_point_coord_and_point_size_render_sprites", rt, W, H);
    }

    // ---- 1680: 2-pass 4-MRT Clear / Load / DontCare combo ----
    if (!w_filter || strstr("1680_frag_mrt_4_with_clear_load_dontcare_two_pass_combo", w_filter)) {
        id<MTLTexture> ts[4];
        for (int i = 0; i < 4; ++i) ts[i] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_pass_w45"];
        for (int i = 0; i < 4; ++i) pd.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        float p1 = 0.25f, p2 = 0.85f;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        // Pass 1: Clear + write all 4
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor new];
        for (int i = 0; i < 4; ++i) { rp1.colorAttachments[i].texture = ts[i]; rp1.colorAttachments[i].loadAction = MTLLoadActionClear; rp1.colorAttachments[i].storeAction = MTLStoreActionStore; }
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso]; [e1 setFragmentBytes:&p1 length:4 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        // Pass 2: Load RT0/RT1, Clear RT2, DontCare RT3; scissor right half only for RT0/RT1/RT2, full for RT3 via scissor(16,0,16,32)
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor new];
        rp2.colorAttachments[0].texture = ts[0]; rp2.colorAttachments[0].loadAction = MTLLoadActionLoad; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp2.colorAttachments[1].texture = ts[1]; rp2.colorAttachments[1].loadAction = MTLLoadActionLoad; rp2.colorAttachments[1].storeAction = MTLStoreActionStore;
        rp2.colorAttachments[2].texture = ts[2]; rp2.colorAttachments[2].loadAction = MTLLoadActionClear; rp2.colorAttachments[2].clearColor = MTLClearColorMake(0.1,0.8,0.2,1); rp2.colorAttachments[2].storeAction = MTLStoreActionStore;
        rp2.colorAttachments[3].texture = ts[3]; rp2.colorAttachments[3].loadAction = MTLLoadActionDontCare; rp2.colorAttachments[3].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso]; [e2 setFragmentBytes:&p2 length:4 atIndex:0];
        [e2 setScissorRect:(MTLScissorRect){16, 0, 16, 32}];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        // Overwrite full RT3 via separate pass? No, just overwrite full scissor on RT3 using pass2 full? Wait: DontCare on left half of RT3 is undefined!
        // Keep DontCare overwritten across all pixels by drawing full-screen on pass 2? No, then Load on RT0/RT1 wouldn't show left half.
        // Instead: use LoadActionClear on RT3 too or draw a full pass? Better: draw full-screen with writeMask on RT3? Simpler: clear RT3 to known or draw full!
        [e2 endEncoding];
        // Overwrite RT3 fully so no DontCare undefined pixels remain
        MTLRenderPassDescriptor *rp3 = make_rpd_clear(ts[3], 0,0,0,1);
        rp3.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        id<MTLRenderPipelineState> pso3 = make_pso(dev, lib, @"vs_fullscreen", @"fs_face_color_w44", MTLPixelFormatRGBA8Unorm, nil, nil);
        float c3[4] = {0.8f, 0.4f, 0.9f, 1.0f};
        id<MTLRenderCommandEncoder> e3 = [cb renderCommandEncoderWithDescriptor:rp3];
        [e3 setRenderPipelineState:pso3]; [e3 setFragmentBytes:c3 length:16 atIndex:0];
        [e3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e3 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W45("1680_frag_mrt_4_with_clear_load_dontcare_two_pass_combo", "fs_mrt4_quad_comp_w41", {
            for (int i = 0; i < 4; ++i) [_enc setFragmentTexture:ts[i] atIndex:i];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1681: Texture format reinterpret views (RGBA8Unorm->RGBA8Uint, R32Float->R32Uint) ----
    if (!w_filter || strstr("1681_tex_2d_view_format_reinterpret_rgba8unorm_to_rgba8uint", w_filter)) {
        id<MTLTexture> t8 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
        id<MTLTexture> tf = make_tex2d(dev, MTLPixelFormatR32Float,   16, 16, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
        uint8_t p8[16*16*4]; fill_pattern_rgba8(p8, 16, 16, 81);
        float pf[16*16]; for (int i=0;i<256;++i) pf[i] = 0.25f + 0.03f * (float)i;
        [t8 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p8 bytesPerRow:16*4];
        [tf replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:pf bytesPerRow:16*4];
        id<MTLTexture> v8 = [t8 newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Uint];
        id<MTLTexture> vf = [tf newTextureViewWithPixelFormat:MTLPixelFormatR32Uint];
        RUN_FSQ_W45("1681_tex_2d_view_format_reinterpret_rgba8unorm_to_rgba8uint", "fs_reinterpret_view_w45", {
            [_enc setFragmentTexture:v8 atIndex:0]; [_enc setFragmentTexture:vf atIndex:1];
        });
    }

    // ---- 1682: Sub-mip range texture view (levels 2..4 of 5-mip texture) ----
    if (!w_filter || strstr("1682_tex_2d_view_submip_range_and_sample_lod", w_filter)) {
        id<MTLTexture> base = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 5, 1);
        const uint8_t mcol[5][4] = {{230,30,30,255},{30,230,30,255},{30,30,230,255},{230,230,30,255},{230,30,230,255}};
        for (uint32_t m = 0; m < 5; ++m) {
            uint32_t sz = 32u >> m;
            uint8_t px[32*32*4];
            for (uint32_t i=0;i<sz*sz;++i) memcpy(px+i*4, mcol[m], 4);
            [base replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m withBytes:px bytesPerRow:sz*4];
        }
        id<MTLTexture> vw = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                         levels:NSMakeRange(2, 3) slices:NSMakeRange(0, 1)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W45("1682_tex_2d_view_submip_range_and_sample_lod", "fs_submip_view_w45", {
            [_enc setFragmentTexture:vw atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1683: View single slice of texture2d_array as plain texture2d ----
    if (!w_filter || strstr("1683_tex_2d_array_view_single_slice_as_tex2d", w_filter)) {
        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        ad.textureType = MTLTextureType2DArray; ad.arrayLength = 4;
        ad.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView; ad.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:ad];
        uint8_t px[16*16*4];
        for (uint32_t s = 0; s < 4; ++s) {
            fill_pattern_rgba8(px, 16, 16, s * 29 + 7);
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:s withBytes:px bytesPerRow:16*4 bytesPerImage:16*16*4];
        }
        id<MTLTexture> v2 = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                       levels:NSMakeRange(0, 1) slices:NSMakeRange(2, 1)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W45("1683_tex_2d_array_view_single_slice_as_tex2d", "fs_sample_plain", {
            [_enc setFragmentTexture:v2 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1684: Mipmapped texturecube explicit LOD (4 mips x 6 faces) ----
    if (!w_filter || strstr("1684_tex_cube_mipmapped_explicit_lod_all_6_faces", w_filter)) {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:YES];
        cd.mipmapLevelCount = 4; cd.usage = MTLTextureUsageShaderRead; cd.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:cd];
        for (uint32_t m = 0; m < 4; ++m) {
            uint32_t sz = 8u >> m;
            uint8_t px[8*8*4];
            for (uint32_t f = 0; f < 6; ++f) {
                uint8_t c[4] = {(uint8_t)(40 + f*35), (uint8_t)(40 + m*60), (uint8_t)(220 - f*25), 255};
                for (uint32_t i=0;i<sz*sz;++i) memcpy(px+i*4, c, 4);
                [tc replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m slice:f withBytes:px bytesPerRow:sz*4 bytesPerImage:sz*sz*4];
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W45("1684_tex_cube_mipmapped_explicit_lod_all_6_faces", "fs_cube_mips_w45", {
            [_enc setFragmentTexture:tc atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1685: Mipmapped texture3d explicit LOD (3 mips) ----
    if (!w_filter || strstr("1685_tex_3d_mipmapped_explicit_lod_and_linear_filter", w_filter)) {
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3.width = 16; d3.height = 16; d3.depth = 8; d3.mipmapLevelCount = 3;
        d3.usage = MTLTextureUsageShaderRead; d3.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        const uint8_t mcol[3][4] = {{220,50,50,255},{50,220,60,255},{60,80,230,255}};
        for (uint32_t m = 0; m < 3; ++m) {
            uint32_t w = 16u>>m, h = 16u>>m, d = 8u>>m;
            uint8_t px[16*16*8*4];
            for (uint32_t i=0;i<w*h*d;++i) memcpy(px+i*4, mcol[m], 4);
            [t3 replaceRegion:MTLRegionMake3D(0,0,0,w,h,d) mipmapLevel:m slice:0 withBytes:px bytesPerRow:w*4 bytesPerImage:w*h*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W45("1685_tex_3d_mipmapped_explicit_lod_and_linear_filter", "fs_t3d_mips_w45", {
            [_enc setFragmentTexture:t3 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1686: Render to R32Float, RG32Float, RGBA32Float (negative + HDR) & sample ----
    if (!w_filter || strstr("1686_tex_2d_r32float_rg32float_rgba32float_render_and_sample", w_filter)) {
        MTLPixelFormat fmts[3] = {MTLPixelFormatR32Float, MTLPixelFormatRG32Float, MTLPixelFormatRGBA32Float};
        id<MTLTexture> ts[3];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int i = 0; i < 3; ++i) {
            ts[i] = make_tex2d(dev, fmts[i], 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_hdr_f32_w45", fmts[i], nil, nil);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ts[i], 0,0,0,1)];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W45("1686_tex_2d_r32float_rg32float_rgba32float_render_and_sample", "fs_sample_3f32_w45", {
            [_enc setFragmentTexture:ts[0] atIndex:0]; [_enc setFragmentTexture:ts[1] atIndex:1]; [_enc setFragmentTexture:ts[2] atIndex:2];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1687: Depth16Unorm render + sample_compare ----
    if (!w_filter || strstr("1687_tex_2d_depth16unorm_render_and_compare_sample", w_filter)) {
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth16Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"]; pd.fragmentFunction = nil;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth16Unorm;
        NSError *err = nil; id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        typedef struct { float p[4]; float c[4]; } VD;
        VD q[6] = {
            {{-1,-1,0.1f,1},{1,1,1,1}},{{1,-1,0.9f,1},{1,1,1,1}},{{1,1,0.9f,1},{1,1,1,1}},
            {{-1,-1,0.1f,1},{1,1,1,1}},{{1, 1,0.9f,1},{1,1,1,1}},{{-1,1,0.1f,1},{1,1,1,1}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setVertexBuffer:vb offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> cs = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W45("1687_tex_2d_depth16unorm_render_and_compare_sample", "fs_depth16_cmp_w45", {
            [_enc setFragmentTexture:dt atIndex:0]; [_enc setFragmentSamplerState:cs atIndex:0];
        });
    }

    // ---- 1688: gather with offset + all 4 components ----
    if (!w_filter || strstr("1688_tex_2d_gather_offset_and_swizzle_components", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4]; fill_pattern_rgba8(px, 16, 16, 88);
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W45("1688_tex_2d_gather_offset_and_swizzle_components", "fs_gather_off4_w45", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1689: read(coord, lod) + get_width/get_height/get_num_mip_levels ----
    if (!w_filter || strstr("1689_tex_2d_read_with_mip_level_and_get_width_height_mips", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 5, 1);
        for (uint32_t m = 0; m < 5; ++m) {
            uint32_t sz = 16u >> m;
            uint8_t px[16*16*4]; fill_pattern_rgba8(px, sz, sz, m * 17 + 5);
            [t replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m withBytes:px bytesPerRow:sz*4];
        }
        RUN_FSQ_W45("1689_tex_2d_read_with_mip_level_and_get_width_height_mips", "fs_read_mip_query_w45", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1690: texture1d & texture1d_array linear sample with Repeat & MirrorRepeat ----
    if (!w_filter || strstr("1690_tex_1d_and_1d_array_linear_sample_and_wrap_modes", w_filter)) {
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor new];
        d1.textureType = MTLTextureType1D; d1.pixelFormat = MTLPixelFormatRGBA8Unorm; d1.width = 16;
        d1.usage = MTLTextureUsageShaderRead; d1.storageMode = MTLStorageModeShared;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:d1];
        uint8_t p1[16*4];
        for (uint32_t x=0;x<16;++x) { p1[x*4]=(uint8_t)(x*16); p1[x*4+1]=(uint8_t)(240-x*15); p1[x*4+2]=120; p1[x*4+3]=255; }
        [t1 replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 withBytes:p1 bytesPerRow:16*4];
        MTLTextureDescriptor *d1a = [MTLTextureDescriptor new];
        d1a.textureType = MTLTextureType1DArray; d1a.pixelFormat = MTLPixelFormatRGBA8Unorm; d1a.width = 16; d1a.arrayLength = 2;
        d1a.usage = MTLTextureUsageShaderRead; d1a.storageMode = MTLStorageModeShared;
        id<MTLTexture> t1a = [dev newTextureWithDescriptor:d1a];
        [t1a replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 slice:0 withBytes:p1 bytesPerRow:16*4 bytesPerImage:16*4];
        for (uint32_t x=0;x<16;++x) { p1[x*4]=40; p1[x*4+1]=(uint8_t)(x*16); p1[x*4+2]=(uint8_t)(250-x*14); p1[x*4+3]=255; }
        [t1a replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 slice:1 withBytes:p1 bytesPerRow:16*4 bytesPerImage:16*4];
        MTLSamplerDescriptor *sr = [MTLSamplerDescriptor new];
        sr.minFilter = MTLSamplerMinMagFilterLinear; sr.magFilter = MTLSamplerMinMagFilterLinear; sr.sAddressMode = MTLSamplerAddressModeRepeat;
        MTLSamplerDescriptor *sm = [MTLSamplerDescriptor new];
        sm.minFilter = MTLSamplerMinMagFilterLinear; sm.magFilter = MTLSamplerMinMagFilterLinear; sm.sAddressMode = MTLSamplerAddressModeMirrorRepeat;
        id<MTLSamplerState> s_rep = [dev newSamplerStateWithDescriptor:sr];
        id<MTLSamplerState> s_mir = [dev newSamplerStateWithDescriptor:sm];
        RUN_FSQ_W45("1690_tex_1d_and_1d_array_linear_sample_and_wrap_modes", "fs_t1d_wrap_w45", {
            [_enc setFragmentTexture:t1 atIndex:0]; [_enc setFragmentTexture:t1a atIndex:1];
            [_enc setFragmentSamplerState:s_rep atIndex:0]; [_enc setFragmentSamplerState:s_mir atIndex:1];
        });
    }

    // ---- 1691: clip_distance[2] diagonal clipping ----
    if (!w_filter || strstr("1691_vtx_clip_distance_2_planes_diagonal_clip", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_clip2_w45", @"fs_clip2_w45", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1691_vtx_clip_distance_2_planes_diagonal_clip", rt, W, H);
    }

    // ---- 1692: Line list & line strip primitives (scissored so open endpoints lie outside scissor) ----
    if (!w_filter || strstr("1692_vtx_line_list_and_line_strip_primitives", w_filter)) {
        typedef struct { float p[4]; float c[4]; } VL;
        float c1 = -0.375f + 1.0f/64.0f, c2 = 0.0f + 1.0f/64.0f, c3 = 0.375f + 1.0f/64.0f;
        VL ll[4] = {
            {{-0.95f, c1, 0, 1},{0.95f,0.2f,0.2f,1}}, {{ 0.95f, c1, 0, 1},{0.95f,0.2f,0.2f,1}},
            {{ c1, -0.95f, 0, 1},{0.2f,0.95f,0.2f,1}}, {{ c1,  0.95f, 0, 1},{0.2f,0.95f,0.2f,1}},
        };
        VL ls[3] = {
            {{-0.95f, c2, 0, 1},{0.2f,0.5f,0.95f,1}}, {{ 0.95f, c2, 0, 1},{0.2f,0.5f,0.95f,1}},
            {{ 0.95f, c3, 0, 1},{0.95f,0.85f,0.2f,1}},
        };
        id<MTLBuffer> b1_buf = [dev newBufferWithBytes:ll length:sizeof(ll) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2_buf = [dev newBufferWithBytes:ls length:sizeof(ls) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setScissorRect:(MTLScissorRect){12, 12, 40, 40}];
        [enc setVertexBuffer:b1_buf offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4];
        [enc setVertexBuffer:b2_buf offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1692_vtx_line_list_and_line_strip_primitives", rt, W, H);
    }

    // ---- 1693: TriangleStrip winding parity + backface culling ----
    if (!w_filter || strstr("1693_vtx_triangle_strip_winding_and_backface_cull", w_filter)) {
        typedef struct { float p[4]; float c[4]; } VT;
        VT strip[6] = {
            {{-0.8f,-0.5f,0,1},{0.9f,0.2f,0.2f,1}}, {{-0.8f, 0.5f,0,1},{0.2f,0.9f,0.2f,1}},
            {{-0.2f,-0.5f,0,1},{0.2f,0.3f,0.9f,1}}, {{-0.2f, 0.5f,0,1},{0.9f,0.9f,0.2f,1}},
            {{ 0.6f,-0.5f,0,1},{0.9f,0.2f,0.9f,1}}, {{ 0.6f, 0.5f,0,1},{0.2f,0.9f,0.9f,1}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:strip length:sizeof(strip) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setFrontFacingWinding:MTLWindingClockwise]; [enc setCullMode:MTLCullModeBack];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1693_vtx_triangle_strip_winding_and_backface_cull", rt, W, H);
    }

    // ---- 1694: Non-indexed indirect draw with offset=16, instanceCount=4, vertexStart=3 ----
    if (!w_filter || strstr("1694_vtx_indirect_draw_non_indexed_with_instance_count", w_filter)) {
        float verts[9*4] = {
            0,0,0,0, 0,0,0,0, 0,0,0,0, // 3 dummy skipped by vertexStart=3
            -0.25f,-0.25f,0,0, 0.25f,-0.25f,0,0, 0.25f,0.25f,0,0,
            -0.25f,-0.25f,0,0, 0.25f, 0.25f,0,0, -0.25f,0.25f,0,0,
        };
        struct { float ox, oy, sx, sy, r, g, b, a; } insts[4] = {
            {-0.5f,-0.5f,1,1, 0.9f,0.2f,0.2f,1}, { 0.5f,-0.5f,1,1, 0.2f,0.9f,0.2f,1},
            {-0.5f, 0.5f,1,1, 0.2f,0.4f,0.95f,1}, { 0.5f, 0.5f,1,1, 0.95f,0.8f,0.1f,1},
        };
        uint32_t iargs[8] = {0,0,0,0, 6, 4, 3, 0}; // offset 16: vertexCount=6, instanceCount=4, vertexStart=3, baseInstance=0
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:insts length:sizeof(insts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ab = [dev newBufferWithBytes:iargs length:sizeof(iargs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_indexed_inst", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0]; [enc setVertexBuffer:ib offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ab indirectBufferOffset:16];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1694_vtx_indirect_draw_non_indexed_with_instance_count", rt, W, H);
    }

    // ---- 1695: Unnormalized integer vertex attributes (Int2, UInt2, Short4, UShort4) ----
    if (!w_filter || strstr("1695_vtx_format_int2_uint2_short4_ushort4_unnormalized", w_filter)) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;  vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatInt2;    vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUInt2;   vd.attributes[2].offset = 16; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatShort4;  vd.attributes[3].offset = 24; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatUShort4; vd.attributes[4].offset = 32; vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = 40;
        typedef struct __attribute__((packed)) { float x, y; int32_t i2[2]; uint32_t u2[2]; int16_t s4[4]; uint16_t us4[4]; } VI;
        VI vs[6] = {
            {-0.8f,-0.8f, {-40, 80}, {40, 80},  {50, 60, 0, 0},   {0, 0, 100, 120}},
            { 0.8f,-0.8f, { 70, 20}, {100, 90}, {-20, 80, 0, 0},  {0, 0, 150, 80}},
            { 0.8f, 0.8f, { 30, 60}, {150, 60}, {90, 40, 0, 0},   {0, 0, 80, 200}},
            {-0.8f,-0.8f, {-40, 80}, {40, 80},  {50, 60, 0, 0},   {0, 0, 100, 120}},
            { 0.8f, 0.8f, { 30, 60}, {150, 60}, {90, 40, 0, 0},   {0, 0, 80, 200}},
            {-0.8f, 0.8f, {-80, 40}, {20, 200}, {120, -30, 0, 0}, {0, 0, 200, 150}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_int_w45", @"fs_skin_w38", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1695_vtx_format_int2_uint2_short4_ushort4_unnormalized", rt, W, H);
    }

    // ---- 1696: Depth bias (setDepthBias:slopeScale:clamp:) ----
    if (!w_filter || strstr("1696_rp_depth_bias_slope_scale_and_clamp", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, nil);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        typedef struct { float p[4]; float c[4]; } VB;
        VB q1[6] = {
            {{-0.8f,-0.8f,0.5f,1},{0.9f,0.2f,0.2f,1}},{{0.8f,-0.8f,0.5f,1},{0.9f,0.2f,0.2f,1}},{{0.8f,0.8f,0.5f,1},{0.9f,0.2f,0.2f,1}},
            {{-0.8f,-0.8f,0.5f,1},{0.9f,0.2f,0.2f,1}},{{0.8f, 0.8f,0.5f,1},{0.9f,0.2f,0.2f,1}},{{-0.8f,0.8f,0.5f,1},{0.9f,0.2f,0.2f,1}},
        };
        VB q2[6] = {
            {{-0.5f,-0.5f,0.5f,1},{0.2f,0.9f,0.4f,1}},{{0.5f,-0.5f,0.5f,1},{0.2f,0.9f,0.4f,1}},{{0.5f,0.5f,0.5f,1},{0.2f,0.9f,0.4f,1}},
            {{-0.5f,-0.5f,0.5f,1},{0.2f,0.9f,0.4f,1}},{{0.5f, 0.5f,0.5f,1},{0.2f,0.9f,0.4f,1}},{{-0.5f,0.5f,0.5f,1},{0.2f,0.9f,0.4f,1}},
        };
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.1,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBuffer:b1 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthBias:-10.0f slopeScale:0.0f clamp:0.0f]; // Pull green quad closer -> beats coplanar red!
        [enc setVertexBuffer:b2 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1696_rp_depth_bias_slope_scale_and_clamp", rt, W, H);
    }

    // ---- 1697: DepthClipMode Clamp vs Clip ----
    if (!w_filter || strstr("1697_rp_depth_clip_mode_clamp_vs_clip", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, nil);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLessEqual; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        typedef struct { float p[4]; float c[4]; } VC;
        VC q1[6] = { // left half: z = -0.5 (clipped in Clip mode, clamped to 0 in Clamp mode!)
            {{-0.9f,-0.8f,-0.5f,1},{0.9f,0.3f,0.2f,1}},{{-0.1f,-0.8f,-0.5f,1},{0.9f,0.3f,0.2f,1}},{{-0.1f,0.8f,-0.5f,1},{0.9f,0.3f,0.2f,1}},
            {{-0.9f,-0.8f,-0.5f,1},{0.9f,0.3f,0.2f,1}},{{-0.1f, 0.8f,-0.5f,1},{0.9f,0.3f,0.2f,1}},{{-0.9f,0.8f,-0.5f,1},{0.9f,0.3f,0.2f,1}},
        };
        VC q2[6] = { // right half: z = 1.5 (clipped in Clip mode!)
            {{ 0.1f,-0.8f, 1.5f,1},{0.2f,0.9f,0.4f,1}},{{ 0.9f,-0.8f, 1.5f,1},{0.2f,0.9f,0.4f,1}},{{ 0.9f,0.8f, 1.5f,1},{0.2f,0.9f,0.4f,1}},
            {{ 0.1f,-0.8f, 1.5f,1},{0.2f,0.9f,0.4f,1}},{{ 0.9f, 0.8f, 1.5f,1},{0.2f,0.9f,0.4f,1}},{{ 0.1f,0.8f, 1.5f,1},{0.2f,0.9f,0.4f,1}},
        };
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05,0.05,0.12,1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setDepthClipMode:MTLDepthClipModeClamp];
        [enc setVertexBuffer:b1 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthClipMode:MTLDepthClipModeClip];
        [enc setVertexBuffer:b2 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1697_rp_depth_clip_mode_clamp_vs_clip", rt, W, H);
    }

    // ---- 1698: 4 sequential draws with Red/Green/Blue/Alpha write masks ----
    if (!w_filter || strstr("1698_rp_color_write_mask_per_channel_4_draws", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLColorWriteMask masks[4] = {MTLColorWriteMaskRed, MTLColorWriteMaskGreen, MTLColorWriteMaskBlue, MTLColorWriteMaskAlpha};
        float cols[4][4] = {{0.9f,0.1f,0.1f,0.2f},{0.1f,0.8f,0.1f,0.3f},{0.1f,0.1f,0.7f,0.4f},{0.1f,0.1f,0.1f,1.0f}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0,0,0,0)];
        for (int i = 0; i < 4; ++i) {
            MTLColorWriteMask wm = masks[i];
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_face_color_w44", MTLPixelFormatRGBA8Unorm, nil,
                ^(MTLRenderPipelineDescriptor *d) { d.colorAttachments[0].writeMask = wm; });
            [enc setRenderPipelineState:pso]; [enc setFragmentBytes:cols[i] length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1698_rp_color_write_mask_per_channel_4_draws", rt, W, H);
    }

    // ---- 1699: Blit copy tex2d_array -> tex2d_array across slices & mips ----
    if (!w_filter || strstr("1699_blit_copy_tex2d_array_to_tex2d_array_multi_slice_mip", w_filter)) {
        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        ad.textureType = MTLTextureType2DArray; ad.arrayLength = 4; ad.mipmapLevelCount = 3;
        ad.usage = MTLTextureUsageShaderRead; ad.storageMode = MTLStorageModeShared;
        id<MTLTexture> tsrc = [dev newTextureWithDescriptor:ad];
        id<MTLTexture> tdst = [dev newTextureWithDescriptor:ad];
        uint8_t px[16*16*4];
        for (uint32_t s = 0; s < 4; ++s) {
            fill_pattern_rgba8(px, 16, 16, s * 23 + 11);
            [tsrc replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:s withBytes:px bytesPerRow:16*4 bytesPerImage:16*16*4];
            memset(px, 40, sizeof(px));
            [tdst replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:s withBytes:px bytesPerRow:16*4 bytesPerImage:16*16*4];
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:tsrc];
        for (uint32_t s = 0; s < 4; ++s) {
            [bl copyFromTexture:tsrc sourceSlice:(3u - s) sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(16,16,1)
                      toTexture:tdst destinationSlice:s destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        }
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W45("1699_blit_copy_tex2d_array_to_tex2d_array_multi_slice_mip", "fs_sample_t2da4_w39", {
            [_enc setFragmentTexture:tdst atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1700..1704: TG ring64, hist8, simd vote/scan, simd shuf types, subword scalar RMW ----
    if (!w_filter || strstr("1700_comp_threadgroup_memory_barrier_ring_shift_64", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w45(dev, lib, @"cs_tg_ring64_w45");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1700_comp_threadgroup_memory_barrier_ring_shift_64", bo, 64);
    }
    if (!w_filter || strstr("1701_comp_atomic_64bit_like_carry_and_multi_slot_histogram", w_filter)) {
        id<MTLBuffer> bb = [dev newBufferWithLength:9*4 options:MTLResourceStorageModeShared];
        memset([bb contents], 0, 9*4);
        id<MTLComputePipelineState> cp = make_cpso_w45(dev, lib, @"cs_hist8_w45");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bb offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1701_comp_atomic_64bit_like_carry_and_multi_slot_histogram", bb, 9);
    }
    if (!w_filter || strstr("1702_comp_simd_all_any_ballot_and_prefix_sum_float_int", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w45(dev, lib, @"cs_simd_vote_scan_w45");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1702_comp_simd_all_any_ballot_and_prefix_sum_float_int", bo, 16);
    }
    if (!w_filter || strstr("1703_comp_simd_broadcast_and_shuffle_xor_float_uint_int", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:12*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w45(dev, lib, @"cs_simd_shuf_types_w45");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1703_comp_simd_broadcast_and_shuffle_xor_float_uint_int", bo, 12);
    }
    if (!w_filter || strstr("1704_comp_subword_uchar_char_short_ushort_ssbo_scalar_rw", w_filter)) {
        uint8_t vu[16]; int8_t vc[16]; int16_t vs[16]; uint16_t vus[16];
        for (int i=0;i<16;++i) { vu[i]=(uint8_t)(i*10); vc[i]=(int8_t)(i*5-30); vs[i]=(int16_t)(i*40-200); vus[i]=(uint16_t)(i*300+100); }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:vu length:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:vc length:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:vs length:32 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b3 = [dev newBufferWithBytes:vus length:32 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cp = make_cpso_w45(dev, lib, @"cs_subword_scalar_w45");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp];
        [ce setBuffer:b0 offset:0 atIndex:0]; [ce setBuffer:b1 offset:0 atIndex:1];
        [ce setBuffer:b2 offset:0 atIndex:2]; [ce setBuffer:b3 offset:0 atIndex:3];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[24];
        memcpy(res + 0,  [b0 contents], 16); memcpy(res + 4,  [b1 contents], 16);
        memcpy(res + 8,  [b2 contents], 32); memcpy(res + 16, [b3 contents], 32);
        dump_raw_u32_w45(dev, out_dir, "1704_comp_subword_uchar_char_short_ushort_ssbo_scalar_rw", res, 24);
    }

    // ---- 1705: Compute write R8Unorm, RG8Unorm, RGBA8Snorm + sample ----
    if (!w_filter || strstr("1705_comp_write_tex2d_r8unorm_rg8unorm_rgba8snorm_and_sample", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Unorm,    16, 16, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Unorm,   16, 16, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA8Snorm, 16, 16, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLComputePipelineState> cp = make_cpso_w45(dev, lib, @"cs_write_8bit_3tex_w45");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp];
        [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1]; [ce setTexture:t2 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(2,2,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W45("1705_comp_write_tex2d_r8unorm_rg8unorm_rgba8snorm_and_sample", "fs_sample_8bit_3tex_w45", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentTexture:t2 atIndex:2];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1706: Compute write & read R32Float & RGBA32Float ----
    if (!w_filter || strstr("1706_comp_write_tex2d_rgba32float_and_r32float_and_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Float,    4, 4, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA32Float, 4, 4, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLBuffer> bo = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpw = make_cpso_w45(dev, lib, @"cs_rw_f32_tex_w45");
        id<MTLComputePipelineState> cpr = make_cpso_w45(dev, lib, @"cs_read_f32_tex_w45");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpw]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
        [ce setComputePipelineState:cpr]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,4,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1706_comp_write_tex2d_rgba32float_and_r32float_and_read", bo, 16);
    }

    // ---- 1707: 8 SSBOs bound simultaneously (4 read + 4 write) ----
    if (!w_filter || strstr("1707_comp_multiple_buffers_8_ssbos_bound_simultaneously", w_filter)) {
        uint32_t d[4][8];
        for (int b=0;b<4;++b) for (int i=0;i<8;++i) d[b][i] = (uint32_t)((b+1)*100 + i*7);
        id<MTLBuffer> bi[4], bo[4];
        for (int b=0;b<4;++b) {
            bi[b] = [dev newBufferWithBytes:d[b] length:32 options:MTLResourceStorageModeShared];
            bo[b] = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        }
        id<MTLComputePipelineState> cp = make_cpso_w45(dev, lib, @"cs_8ssbo_w45");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cp];
        for (int b=0;b<4;++b) { [ce setBuffer:bi[b] offset:0 atIndex:b]; [ce setBuffer:bo[b] offset:0 atIndex:b+4]; }
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[32];
        for (int b=0;b<4;++b) memcpy(res + b*8, [bo[b] contents], 32);
        dump_raw_u32_w45(dev, out_dir, "1707_comp_multiple_buffers_8_ssbos_bound_simultaneously", res, 32);
    }

    // ---- 1708: E2E Deferred G-buffer MRT-3 -> Compute lighting -> Fragment tonemap ----
    if (!w_filter || strstr("1708_e2e_deferred_gbuffer_mrt3_to_compute_light_to_blit", w_filter)) {
        id<MTLTexture> alb = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> nrm = make_tex2d(dev, MTLPixelFormatRGBA8Unorm,  32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> pos = make_tex2d(dev, MTLPixelFormatRGBA16Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> hdr = make_tex2d(dev, MTLPixelFormatRGBA16Float, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs_gbuf_w45"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA16Float;
        NSError *err = nil; id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLComputePipelineState> cpso = make_cpso_w45(dev, lib, @"cs_deferred_lit_w45");
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
        id<MTLTexture> gts[3] = {alb, nrm, pos};
        for (int i=0;i<3;++i) { rp.colorAttachments[i].texture = gts[i]; rp.colorAttachments[i].loadAction = MTLLoadActionClear; rp.colorAttachments[i].storeAction = MTLStoreActionStore; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:rpso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso];
        [ce setTexture:alb atIndex:0]; [ce setTexture:nrm atIndex:1]; [ce setTexture:pos atIndex:2]; [ce setTexture:hdr atIndex:3];
        [ce dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        float inv = 0.55f;
        RUN_FSQ_W45("1708_e2e_deferred_gbuffer_mrt3_to_compute_light_to_blit", "fs_tonemap_sample_w44", {
            [_enc setFragmentTexture:hdr atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0]; [_enc setFragmentBytes:&inv length:4 atIndex:0];
        });
    }

#undef RUN_FSQ_W45
}
