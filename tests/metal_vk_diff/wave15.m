// Wave 15 Metal-to-Vulkan differential tests (469..508, +40 tests -> 520 total)
static void run_wave15_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *filter) {
    NSError *err = nil;
    typedef struct { float p[4]; float c[4]; } TriVert;
#define WANT15(name) (!filter || strstr(name, filter) != NULL)

    // ---- 469..475: Pure fullscreen fragment shader tests ----
    struct { const char *name; NSString *fn; } fs_only[7] = {
        { "469_frag_atan2_fmod_copysign_vec", @"fs_vec_atan2_fmod_w15" },
        { "470_frag_frexp_ldexp_modf_vec",    @"fs_vec_frexp_modf_w15" },
        { "471_frag_clamp_mix_step_smooth_half", @"fs_half_interp_w15" },
        { "472_frag_pack_unorm_snorm_half_all",  @"fs_pack_norm_all_w15" },
        { "473_frag_int_vec_clamp_abs_minmax",   @"fs_int_vec_minmax_w15" },
        { "474_frag_switch_in_loop_continue",    @"fs_switch_in_loop_w15" },
        { "475_frag_local_struct_array_dyn",     @"fs_local_struct_arr_w15" },
    };
    for (int i = 0; i < 7; ++i) {
        if (!WANT15(fs_only[i].name)) continue;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", fs_only[i].fn, MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, fs_only[i].name, rt, W, H);
        }
    }

    // ---- 476: packed half4 & uchar4/char4 SSBO read ----
    if (WANT15("476_frag_packed_half4_uchar4_ssbo")) {
        struct PackH4C4Host { uint16_t h[4]; uint8_t u[4]; int8_t s[4]; };
        struct PackH4C4Host arr[8];
        for (int i = 0; i < 8; ++i) {
            arr[i].h[0] = f32_to_f16((float)i / 7.0f);
            arr[i].h[1] = f32_to_f16(1.0f - (float)i / 7.0f);
            arr[i].h[2] = f32_to_f16(0.25f + (float)(i & 3) * 0.2f);
            arr[i].h[3] = f32_to_f16(1.0f);
            arr[i].u[0] = (uint8_t)(i * 32 + 15); arr[i].u[1] = (uint8_t)(240 - i * 28);
            arr[i].u[2] = (uint8_t)((i * 51) & 255); arr[i].u[3] = 255;
            arr[i].s[0] = (int8_t)((i - 4) * 28); arr[i].s[1] = (int8_t)((3 - i) * 30);
            arr[i].s[2] = (int8_t)((i & 1) ? 90 : -90); arr[i].s[3] = 127;
        }
        id<MTLBuffer> sb = [dev newBufferWithBytes:arr length:sizeof(arr) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_ssbo_h4_c4_w15", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (sb && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentBuffer:sb offset:0 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "476_frag_packed_half4_uchar4_ssbo", rt, W, H);
        }
    }

    // ---- 477: Mixed [[flat]] int4, uint2, float3 + smooth float2 ----
    if (WANT15("477_frag_vertex_flat_int_and_float")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_flat_mix_w15", @"fs_flat_mix_w15", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "477_frag_vertex_flat_int_and_float", rt, W, H);
        }
    }

    // ---- 478: Fragment [[depth(any)]] write with LessEqual depth test ----
    if (WANT15("478_frag_depth_write_less_equal")) {
        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        pd1.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:&err];
        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd2.fragmentFunction = [lib newFunctionWithName:@"fs_write_depth_w15"];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd2.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLessEqual; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        TriVert q[6] = {
            {{-1,-1,0.5f,1},{0.9f,0.2f,0.15f,1}}, {{1,-1,0.5f,1},{0.9f,0.2f,0.15f,1}}, {{1,1,0.5f,1},{0.9f,0.2f,0.15f,1}},
            {{-1,-1,0.5f,1},{0.9f,0.2f,0.15f,1}}, {{1, 1,0.5f,1},{0.9f,0.2f,0.15f,1}}, {{-1,1,0.5f,1},{0.9f,0.2f,0.15f,1}},
        };
        if (p1 && p2 && dss && rt && dt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setDepthStencilState:dss];
            [e setRenderPipelineState:p1]; [e setVertexBytes:q length:sizeof(q) atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e setRenderPipelineState:p2]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "478_frag_depth_write_less_equal", rt, W, H);
        }
    }

    // ---- 479: texture2d_array<int> compute write + fragment read ----
    if (WANT15("479_tex_2d_array_read_write_sint")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Sint;
        td.width = 16; td.height = 16; td.arrayLength = 3;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_write_2da_sint_w15"] error:&err];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_2da_sint_w15", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (ta && cpso && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setTexture:ta atIndex:0];
            [ce dispatchThreads:MTLSizeMake(16, 16, 3) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "479_tex_2d_array_read_write_sint", rt, W, H);
        }
    }

    // ---- 480: texture3d<uint> compute write + fragment read ----
    if (WANT15("480_tex_3d_read_write_compute_uint")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Uint;
        td.width = 8; td.height = 8; td.depth = 8;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_write_3d_uint_w15"] error:&err];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_3d_uint_w15", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (t3 && cpso && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setTexture:t3 atIndex:0];
            [ce dispatchThreads:MTLSizeMake(8, 8, 8) threadsPerThreadgroup:MTLSizeMake(4, 4, 4)]; [ce endEncoding];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:t3 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "480_tex_3d_read_write_compute_uint", rt, W, H);
        }
    }

    // ---- 481: texture1d_array<float> sample + get_array_size ----
    if (WANT15("481_tex_1d_array_sample_linear")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1a = [dev newTextureWithDescriptor:td];
        for (int sl = 0; sl < 4; ++sl) {
            uint8_t px[16 * 4];
            for (int x = 0; x < 16; ++x) {
                px[x*4+0] = (uint8_t)(x * 16); px[x*4+1] = (uint8_t)(sl * 70 + 20);
                px[x*4+2] = (uint8_t)(200 - x * 10); px[x*4+3] = 255;
            }
            [t1a replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:0 bytesPerImage:0];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_1da_w15", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (t1a && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:t1a atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "481_tex_1d_array_sample_linear", rt, W, H);
        }
    }

    // ---- 482: depth2d.gather_compare with ConstOffset & varying ref ----
    if (WANT15("482_tex_2d_gather_compare_offset")) {
        id<MTLTexture> dp = make_tex2d(dev, MTLPixelFormatDepth32Float, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        float dpx[16 * 16];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) dpx[y*16+x] = (float)(x + y) / 30.0f;
        [dp replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:dpx bytesPerRow:16*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLess;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> cs = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_gather_cmp_off_w15", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (dp && cs && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:dp atIndex:0]; [e setFragmentSamplerState:cs atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "482_tex_2d_gather_compare_offset", rt, W, H);
        }
    }

    // ---- 483: texturecube<float> sample with bias + explicit level ----
    if (WANT15("483_tex_cube_read_or_sample_lod_bias")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t mcol[4][4] = { {220, 60, 60, 255}, {60, 220, 60, 255}, {60, 100, 220, 255}, {220, 200, 60, 255} };
        for (int lv = 0; lv < 4; ++lv) {
            int s = 16 >> lv;
            uint8_t px[16*16*4];
            for (int f = 0; f < 6; ++f) {
                for (int i = 0; i < s*s; ++i) {
                    px[i*4+0] = mcol[lv][0]; px[i*4+1] = mcol[lv][1]; px[i*4+2] = (uint8_t)((mcol[lv][2] + f * 20) & 255); px[i*4+3] = 255;
                }
                [tc replaceRegion:MTLRegionMake2D(0, 0, s, s) mipmapLevel:lv slice:f withBytes:px bytesPerRow:s*4 bytesPerImage:s*s*4];
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_cube_bias_lvl_w15", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (tc && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:tc atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "483_tex_cube_read_or_sample_lod_bias", rt, W, H);
        }
    }

    // ---- 484: RG16Float & R32Float RT write + sample ----
    if (WANT15("484_tex_rg16float_r32float_rt_sample")) {
        id<MTLRenderPipelineState> p1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_rg16f_w15", MTLPixelFormatRG16Float, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_r32f_w15", MTLPixelFormatR32Float, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> p3 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_rg16f_r32f_w15", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> trg = make_tex2d(dev, MTLPixelFormatRG16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> tr  = make_tex2d(dev, MTLPixelFormatR32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt  = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (p1 && p2 && p3 && trg && tr && rt && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(trg, 0, 0, 0, 0)];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(tr, 0, 0, 0, 0)];
            [e2 setRenderPipelineState:p2]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            id<MTLRenderCommandEncoder> e3 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e3 setRenderPipelineState:p3]; [e3 setFragmentTexture:trg atIndex:0]; [e3 setFragmentTexture:tr atIndex:1]; [e3 setFragmentSamplerState:smp atIndex:0];
            [e3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e3 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "484_tex_rg16float_r32float_rt_sample", rt, W, H);
        }
    }

    // ---- 485: RGBA8Snorm sample + read ----
    if (WANT15("485_tex_rgba8snorm_read_and_sample")) {
        id<MTLTexture> tex = make_tex2d(dev, MTLPixelFormatRGBA8Snorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        int8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = (y * 16 + x) * 4;
            px[i+0] = (int8_t)((x - 8) * 15); px[i+1] = (int8_t)((y - 8) * 15);
            px[i+2] = (int8_t)(((x - y) * 8)); px[i+3] = 127;
        }
        [tex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_snorm_sample_read_w15", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (tex && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:tex atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "485_tex_rgba8snorm_read_and_sample", rt, W, H);
        }
    }

    // ---- 486: RGBA16Unorm RT write + sample ----
    if (WANT15("486_tex_rgba16unorm_rt_and_sample")) {
        id<MTLRenderPipelineState> pw = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_packed_hdr_w14", MTLPixelFormatRGBA16Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> ps = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_tex2d_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> t16 = make_tex2d(dev, MTLPixelFormatRGBA16Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt  = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pw && ps && t16 && rt && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t16, 0, 0, 0, 1)];
            [e1 setRenderPipelineState:pw]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:ps]; [e2 setFragmentTexture:t16 atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "486_tex_rgba16unorm_rt_and_sample", rt, W, H);
        }
    }

    // ---- 487: 2D texture view of slice 2, mip 1 of a 2D array ----
    if (WANT15("487_tex_view_2d_slice_of_2d_array")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 32; td.arrayLength = 3; td.mipmapLevelCount = 2;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        for (int sl = 0; sl < 3; ++sl) {
            uint8_t px[16 * 16 * 4];
            for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                int i = (y * 16 + x) * 4;
                px[i+0] = (uint8_t)(sl == 2 ? x * 16 : 20);
                px[i+1] = (uint8_t)(sl == 2 ? y * 16 : 20);
                px[i+2] = (uint8_t)(sl * 90 + 30); px[i+3] = 255;
            }
            [ta replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:1 slice:sl withBytes:px bytesPerRow:16*4 bytesPerImage:16*16*4];
        }
        id<MTLTexture> vw = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(1, 1) slices:NSMakeRange(2, 1)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_tex2d_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (vw && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:vw atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "487_tex_view_2d_slice_of_2d_array", rt, W, H);
        }
    }

    // ---- 488: Address modes MirrorRepeat, Repeat, ClampToEdge, ClampToZero ----
    if (WANT15("488_tex_sampler_mirror_repeat_clamp")) {
        id<MTLTexture> tex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = (y * 16 + x) * 4;
            px[i+0] = (uint8_t)(x * 16 + 8); px[i+1] = (uint8_t)(y * 16 + 8); px[i+2] = 160; px[i+3] = 255;
        }
        [tex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];
        MTLSamplerAddressMode modes[4] = {
            MTLSamplerAddressModeMirrorRepeat, MTLSamplerAddressModeRepeat,
            MTLSamplerAddressModeClampToEdge,  MTLSamplerAddressModeClampToZero,
        };
        id<MTLSamplerState> smps[4];
        for (int i = 0; i < 4; ++i) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            sd.sAddressMode = modes[i]; sd.tAddressMode = modes[i];
            smps[i] = [dev newSamplerStateWithDescriptor:sd];
        }
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_addr_quad_w15", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (tex && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:tex atIndex:0];
            for (int i = 0; i < 4; ++i) [e setFragmentSamplerState:smps[i] atIndex:i];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "488_tex_sampler_mirror_repeat_clamp", rt, W, H);
        }
    }

    // ---- 489: Blit copyFromBuffer -> tex2d with non-zero offset & padded bytesPerRow ----
    if (WANT15("489_blit_copy_buf_to_tex2d_row_stride")) {
        const uint32_t stride = 320; // > 64*4=256
        uint8_t raw[64 + stride * 64];
        memset(raw, 0xAA, sizeof(raw));
        for (uint32_t y = 0; y < 64; ++y) for (uint32_t x = 0; x < 64; ++x) {
            uint8_t *p = raw + 64 + y * stride + x * 4;
            p[0] = (uint8_t)(x * 4); p[1] = (uint8_t)(y * 4); p[2] = (uint8_t)((x ^ y) * 4); p[3] = 255;
        }
        id<MTLBuffer> sb = [dev newBufferWithBytes:raw length:sizeof(raw) options:MTLResourceStorageModeShared];
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, 1, 1);
        if (sb && dst) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromBuffer:sb sourceOffset:64 sourceBytesPerRow:stride sourceBytesPerImage:stride*64
                    sourceSize:MTLSizeMake(64, 64, 1) toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "489_blit_copy_buf_to_tex2d_row_stride", dst, W, H);
        }
    }

    // ---- 490: Blit copyFromTexture -> buf with padded bytesPerRow & non-zero offset ----
    if (WANT15("490_blit_copy_tex2d_to_buf_row_stride")) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = (y * 16 + x) * 4;
            px[i+0] = (uint8_t)(x * 15 + 5); px[i+1] = (uint8_t)(y * 15 + 3); px[i+2] = (uint8_t)((x + y) * 7); px[i+3] = 255;
        }
        [src replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];
        const uint32_t dstride = 96; // > 16*4=64
        id<MTLBuffer> db = [dev newBufferWithLength:32 + dstride * 16 options:MTLResourceStorageModeShared];
        memset(db.contents, 0, 32 + dstride * 16);
        if (src && db) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(16, 16, 1)
                       toBuffer:db destinationOffset:32 destinationBytesPerRow:dstride destinationBytesPerImage:dstride*16];
            [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "490_blit_copy_tex2d_to_buf_row_stride", db.contents, 32 + dstride * 16, "u8");
        }
    }

    // ---- 491: Vertex formats Short4, UShort4, Short4Normalized, UShort4Normalized ----
    if (WANT15("491_vtx_format_short4_ushort4_int")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;            vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatShort4;            vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUShort4;           vd.attributes[2].offset = 16; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatShort4Normalized;  vd.attributes[3].offset = 24; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatUShort4Normalized; vd.attributes[4].offset = 32; vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = 40;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fmt_short4_w15", @"fs_vcol_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        struct V491 { float x, y; int16_t s[4]; uint16_t u[4]; int16_t sn[4]; uint16_t un[4]; };
        struct V491 vs[6] = {
            { -0.75f, -0.75f, {80,-50,40,0}, {180,40,60,0}, {24000,-16000,8000,32767}, {60000,10000,20000,65535} },
            {  0.75f, -0.75f, {-60,90,20,0}, {30,190,80,0}, {-20000,28000,4000,32767}, {15000,58000,25000,65535} },
            {  0.75f,  0.75f, {20,30,100,0}, {50,60,200,0}, {10000,12000,30000,32767}, {20000,25000,62000,65535} },
            { -0.75f, -0.75f, {80,-50,40,0}, {180,40,60,0}, {24000,-16000,8000,32767}, {60000,10000,20000,65535} },
            {  0.75f,  0.75f, {20,30,100,0}, {50,60,200,0}, {10000,12000,30000,32767}, {20000,25000,62000,65535} },
            { -0.75f,  0.75f, {70,70,-40,0}, {150,150,20,0},{22000,22000,-12000,32767},{50000,50000,10000,65535} },
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && vb && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1)];
            [e setRenderPipelineState:pso]; [e setVertexBuffer:vb offset:0 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "491_vtx_format_short4_ushort4_int", rt, W, H);
        }
    }

    // ---- 492: Vertex formats Float, Float2, Float3 tightly packed ----
    if (WANT15("492_vtx_format_float_float2_float3")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat;  vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatFloat3; vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fmt_f123_w15", @"fs_vcol_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        struct V492 { float x, y, r, g, b, z; };
        struct V492 vs[6] = {
            { -0.75f, -0.75f, 0.9f, 0.2f, 0.1f, 0.5f }, {  0.75f, -0.75f, 0.1f, 0.9f, 0.2f, 0.8f },
            {  0.75f,  0.75f, 0.2f, 0.3f, 0.8f, 1.0f }, { -0.75f, -0.75f, 0.9f, 0.2f, 0.1f, 0.5f },
            {  0.75f,  0.75f, 0.2f, 0.3f, 0.8f, 1.0f }, { -0.75f,  0.75f, 0.8f, 0.8f, 0.2f, 0.3f },
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && vb && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1)];
            [e setRenderPipelineState:pso]; [e setVertexBuffer:vb offset:0 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "492_vtx_format_float_float2_float3", rt, W, H);
        }
    }

    // ---- 493: MTLPrimitiveTypeLine & MTLPrimitiveTypeLineStrip ----
    if (WANT15("493_vtx_primitive_line_strip_and_list")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        TriVert lines[4] = {
            {{-0.75f,-0.5f,0,1},{1,0.2f,0.2f,1}}, {{ 0.75f,-0.5f,0,1},{1,0.2f,0.2f,1}},
            {{-0.75f, 0.5f,0,1},{0.2f,1,0.2f,1}}, {{ 0.75f, 0.5f,0,1},{0.2f,1,0.2f,1}},
        };
        TriVert strip[4] = {
            {{-0.5f,-0.75f,0,1},{0.2f,0.5f,1,1}}, {{-0.5f, 0.75f,0,1},{0.2f,0.5f,1,1}},
            {{ 0.5f, 0.75f,0,1},{1,0.9f,0.1f,1}}, {{ 0.5f,-0.75f,0,1},{1,0.9f,0.1f,1}},
        };
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1)];
            [e setRenderPipelineState:pso];
            [e setVertexBytes:lines length:sizeof(lines) atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4];
            [e setVertexBytes:strip length:sizeof(strip) atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:4];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "493_vtx_primitive_line_strip_and_list", rt, W, H);
        }
    }

    // ---- 494: MTLPrimitiveTypeTriangleStrip ----
    if (WANT15("494_vtx_primitive_triangle_strip")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        TriVert strip[6] = {
            {{-0.75f,-0.75f,0,1},{1,0.1f,0.1f,1}}, {{-0.75f, 0.75f,0,1},{0.1f,1,0.1f,1}},
            {{ 0.00f,-0.75f,0,1},{0.1f,0.2f,1,1}}, {{ 0.00f, 0.75f,0,1},{1,0.9f,0.1f,1}},
            {{ 0.75f,-0.75f,0,1},{1,0.1f,0.9f,1}}, {{ 0.75f, 0.75f,0,1},{0.1f,0.9f,1,1}},
        };
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1)];
            [e setRenderPipelineState:pso]; [e setVertexBytes:strip length:sizeof(strip) atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:6]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "494_vtx_primitive_triangle_strip", rt, W, H);
        }
    }

    // ---- 495: Per-channel color write masks (R, G, B separately) ----
    if (WANT15("495_rp_color_write_mask_per_channel")) {
        MTLColorWriteMask masks[3] = { MTLColorWriteMaskRed, MTLColorWriteMaskGreen, MTLColorWriteMaskBlue };
        id<MTLRenderPipelineState> psos[3];
        for (int i = 0; i < 3; ++i) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
            pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pd.colorAttachments[0].writeMask = masks[i];
            psos[i] = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        }
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        float boxes[3][4] = { {-0.75f,-0.75f, 0.25f, 0.25f}, {-0.25f,-0.25f, 0.75f, 0.75f}, {-0.5f, -0.5f, 0.5f, 0.5f} };
        if (psos[0] && psos[1] && psos[2] && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.1, 0.1, 0.1, 1)];
            for (int i = 0; i < 3; ++i) {
                float x0=boxes[i][0], y0=boxes[i][1], x1=boxes[i][2], y1=boxes[i][3];
                TriVert q[6] = {
                    {{x0,y0,0,1},{0.9f,0.8f,0.7f,1}}, {{x1,y0,0,1},{0.9f,0.8f,0.7f,1}}, {{x1,y1,0,1},{0.9f,0.8f,0.7f,1}},
                    {{x0,y0,0,1},{0.9f,0.8f,0.7f,1}}, {{x1,y1,0,1},{0.9f,0.8f,0.7f,1}}, {{x0,y1,0,1},{0.9f,0.8f,0.7f,1}},
                };
                [e setRenderPipelineState:psos[i]]; [e setVertexBytes:q length:sizeof(q) atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            }
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "495_rp_color_write_mask_per_channel", rt, W, H);
        }
    }

    // ---- 496: Blend ReverseSubtract RGB + Min Alpha ----
    if (WANT15("496_rp_blend_reverse_subtract_alpha")) {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationReverseSubtract;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMin;
        pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        TriVert q[6] = {
            {{-0.75f,-0.75f,0,1},{0.2f,0.5f,0.1f,0.6f}}, {{ 0.75f,-0.75f,0,1},{0.2f,0.5f,0.1f,0.6f}}, {{ 0.75f, 0.75f,0,1},{0.2f,0.5f,0.1f,0.6f}},
            {{-0.75f,-0.75f,0,1},{0.2f,0.5f,0.1f,0.6f}}, {{ 0.75f, 0.75f,0,1},{0.2f,0.5f,0.1f,0.6f}}, {{-0.75f, 0.75f,0,1},{0.2f,0.5f,0.1f,0.6f}},
        };
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.8, 0.9, 0.7, 0.9)];
            [e setRenderPipelineState:pso]; [e setVertexBytes:q length:sizeof(q) atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "496_rp_blend_reverse_subtract_alpha", rt, W, H);
        }
    }

    // ---- 497: Front/back cull with CW vs CCW winding ----
    if (WANT15("497_rp_cull_front_vs_back_winding")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        // CCW quad on left, CW quad on right
        TriVert ccw[6] = {
            {{-0.8f,-0.8f,0,1},{0.9f,0.2f,0.2f,1}}, {{-0.1f,-0.8f,0,1},{0.9f,0.2f,0.2f,1}}, {{-0.1f, 0.8f,0,1},{0.9f,0.2f,0.2f,1}},
            {{-0.8f,-0.8f,0,1},{0.9f,0.2f,0.2f,1}}, {{-0.1f, 0.8f,0,1},{0.9f,0.2f,0.2f,1}}, {{-0.8f, 0.8f,0,1},{0.9f,0.2f,0.2f,1}},
        };
        TriVert cw[6] = {
            {{ 0.1f,-0.8f,0,1},{0.2f,0.9f,0.3f,1}}, {{ 0.8f, 0.8f,0,1},{0.2f,0.9f,0.3f,1}}, {{ 0.8f,-0.8f,0,1},{0.2f,0.9f,0.3f,1}},
            {{ 0.1f,-0.8f,0,1},{0.2f,0.9f,0.3f,1}}, {{ 0.1f, 0.8f,0,1},{0.2f,0.9f,0.3f,1}}, {{ 0.8f, 0.8f,0,1},{0.2f,0.9f,0.3f,1}},
        };
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1)];
            [e setRenderPipelineState:pso];
            [e setFrontFacingWinding:MTLWindingCounterClockwise]; [e setCullMode:MTLCullModeBack];
            [e setVertexBytes:ccw length:sizeof(ccw) atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e setVertexBytes:cw  length:sizeof(cw)  atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e setFrontFacingWinding:MTLWindingClockwise]; [e setCullMode:MTLCullModeFront];
            // Now CCW is back -> survives; shift right slightly via scissor
            MTLScissorRect sc = { 32, 0, 32, 64 }; [e setScissorRect:sc];
            [e setFrontFacingWinding:MTLWindingClockwise]; [e setCullMode:MTLCullModeBack];
            [e setVertexBytes:cw length:sizeof(cw) atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "497_rp_cull_front_vs_back_winding", rt, W, H);
        }
    }

    // ---- 498: 3 render passes Load/Store/Clear chain in 1 CB ----
    if (WANT15("498_rp_load_store_clear_multi_pass")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        float boxes[3][7] = {
            {-0.9f,-0.9f,-0.05f, 0.9f, 0.9f,0.2f,0.2f},
            { 0.05f, 0.05f, 0.9f, 0.9f, 0.2f,0.9f,0.2f},
            { 0.05f,-0.9f, 0.9f,-0.05f, 0.2f,0.4f,0.95f},
        };
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (int p = 0; p < 3; ++p) {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt;
                rp.colorAttachments[0].loadAction = (p == 0) ? MTLLoadActionClear : MTLLoadActionLoad;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.1, 1);
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                float x0=boxes[p][0], y0=boxes[p][1], x1=boxes[p][2], y1=boxes[p][3];
                float r=boxes[p][4], g=boxes[p][5], b=boxes[p][6];
                TriVert q[6] = {
                    {{x0,y0,0,1},{r,g,b,1}}, {{x1,y0,0,1},{r,g,b,1}}, {{x1,y1,0,1},{r,g,b,1}},
                    {{x0,y0,0,1},{r,g,b,1}}, {{x1,y1,0,1},{r,g,b,1}}, {{x0,y1,0,1},{r,g,b,1}},
                };
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                [e setRenderPipelineState:pso]; [e setVertexBytes:q length:sizeof(q) atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e endEncoding];
            }
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "498_rp_load_store_clear_multi_pass", rt, W, H);
        }
    }

    // ---- 499: simd_all, simd_any, simd_ballot mixed ----
    if (WANT15("499_comp_simd_all_any_ballot_mixed")) {
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_vote_mix_w15"] error:&err];
        id<MTLBuffer> ob = [dev newBufferWithLength:4 * 4 * 4 options:MTLResourceStorageModeShared];
        if (cpso && ob) {
            memset(ob.contents, 0, 4 * 4 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setBuffer:ob offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)]; [ce endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "499_comp_simd_all_any_ballot_mixed", ob.contents, 4 * 4 * 4, "u32");
        }
    }

    // ---- 500: simd_min, simd_max, simd_sum on float, int, uint ----
    if (WANT15("500_comp_simd_min_max_f32_i32_u32")) {
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_reduce_all_w15"] error:&err];
        id<MTLBuffer> ob = [dev newBufferWithLength:4 * 9 * 4 options:MTLResourceStorageModeShared];
        if (cpso && ob) {
            memset(ob.contents, 0, 4 * 9 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setBuffer:ob offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)]; [ce endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "500_comp_simd_min_max_f32_i32_u32", ob.contents, 4 * 9 * 4, "u32");
        }
    }

    // ---- 501: Device atomic sub, and, or, xor, exchange ----
    if (WANT15("501_comp_atomic_u32_sub_and_or_xor")) {
        uint32_t init[5] = { 1000u, 0xFFFFFFFFu, 0u, 0x12345678u, 0u };
        id<MTLBuffer> b = [dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_dev_atomic_ops_w15"] error:&err];
        if (b && cpso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setBuffer:b offset:0 atIndex:0];
            [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [ce endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "501_comp_atomic_u32_sub_and_or_xor", b.contents, 5 * 4, "u32");
        }
    }

    // ---- 502: 64-bit bitwise & shifts ----
    if (WANT15("502_comp_int64_bitwise_and_shifts")) {
        uint64_t inp[16];
        for (int i = 0; i < 8; ++i) {
            inp[i*2+0] = ((i & 1) ? 0x8000000000000000ULL : 0ULL) | (0x0123456789ABCDEFULL + (uint64_t)i * 0x111111111111ULL);
            inp[i*2+1] = 0x55AA33CC77EE1199ULL ^ ((uint64_t)i * 0x102030405060ULL);
        }
        id<MTLBuffer> ib = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:8 * 8 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_int64_bit_shift_w15"] error:&err];
        if (ib && ob && cpso) {
            memset(ob.contents, 0, 8 * 8 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)]; [ce endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "502_comp_int64_bitwise_and_shifts", ob.contents, 8 * 8 * 4, "u32");
        }
    }

    // ---- 503: 64-bit add, sub, mul, cmp, select ----
    if (WANT15("503_comp_int64_add_sub_mul_cmp_sel")) {
        int64_t inp[16] = {
            0x00000000FFFFFFFFLL, 1LL,
            0x0000000100000000LL, 1LL,
            -0x0000000100000005LL, 0x0000000200000003LL,
            1000000000LL, 3000000000LL,
            -5000000000LL, -5000000000LL,
            0x7FFFFFFF00000000LL, -100LL,
            -1LL, 1LL,
            0x123456789ABCLL, -0x987654321LL,
        };
        id<MTLBuffer> ib = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:8 * 6 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_int64_arith_cmp_w15"] error:&err];
        if (ib && ob && cpso) {
            memset(ob.contents, 0, 8 * 6 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)]; [ce endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "503_comp_int64_add_sub_mul_cmp_sel", ob.contents, 8 * 6 * 4, "u32");
        }
    }

    // ---- 504: int2/int3/uint2/uint3 div, rem, shifts ----
    if (WANT15("504_comp_vec_int2_int3_div_rem_shift")) {
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_vec23_div_shift_w15"] error:&err];
        id<MTLBuffer> ob = [dev newBufferWithLength:16 * 6 * 4 options:MTLResourceStorageModeShared];
        if (cpso && ob) {
            memset(ob.contents, 0, 16 * 6 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setBuffer:ob offset:0 atIndex:0];
            [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [ce endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "504_comp_vec_int2_int3_div_rem_shift", ob.contents, 16 * 6 * 4, "u32");
        }
    }

    // ---- 505: Vector short4/ushort4/char4/uchar4 sat & hadd ----
    if (WANT15("505_comp_subword_short4_char4_sat")) {
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_subword_vec_sat_w15"] error:&err];
        id<MTLBuffer> ob = [dev newBufferWithLength:8 * 8 * 4 options:MTLResourceStorageModeShared];
        if (cpso && ob) {
            memset(ob.contents, 0, 8 * 8 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setBuffer:ob offset:0 atIndex:0];
            [ce dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)]; [ce endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "505_comp_subword_short4_char4_sat", ob.contents, 8 * 8 * 4, "u32");
        }
    }

    // ---- 506: 2D threadgroup shared tile[10][10] blur ----
    if (WANT15("506_comp_tg_2d_shared_tile_blur")) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        uint8_t px[64 * 64 * 4];
        for (int y = 0; y < 64; ++y) for (int x = 0; x < 64; ++x) {
            int i = (y * 64 + x) * 4;
            int chk = ((x >> 3) + (y >> 3)) & 1;
            px[i+0] = chk ? 240 : 20; px[i+1] = (uint8_t)(y * 4); px[i+2] = chk ? 30 : 230; px[i+3] = 255;
        }
        [src replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px bytesPerRow:W*4];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_tg_2d_blur_w15"] error:&err];
        if (src && dst && cpso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setTexture:src atIndex:0]; [ce setTexture:dst atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "506_comp_tg_2d_shared_tile_blur", dst, W, H);
        }
    }

    // ---- 507: Compute indirect dispatch args generated by compute ----
    if (WANT15("507_comp_indirect_dispatch_from_comp")) {
        id<MTLComputePipelineState> c1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_gen_ind_args_w15"] error:&err];
        id<MTLComputePipelineState> c2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_ind_worker_w15"] error:&err];
        id<MTLBuffer> ab = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        if (c1 && c2 && ab && ob) {
            memset(ab.contents, 0, 16); memset(ob.contents, 0, 64 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
            [e1 setComputePipelineState:c1]; [e1 setBuffer:ab offset:0 atIndex:0];
            [e1 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)]; [e1 endEncoding];
            id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
            [e2 setComputePipelineState:c2]; [e2 setBuffer:ob offset:0 atIndex:0];
            [e2 dispatchThreadgroupsWithIndirectBuffer:ab indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "507_comp_indirect_dispatch_from_comp", ob.contents, 64 * 4, "u32");
        }
    }

    // ---- 508: E2E compute-generated quads -> alpha-blended render -> compute gamma ----
    if (WANT15("508_e2e_compute_particle_render_mrt")) {
        id<MTLComputePipelineState> c1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_gen_quads_w15"] error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> p2 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLComputePipelineState> c3 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_gamma_post_w15"] error:&err];
        id<MTLBuffer> vb = [dev newBufferWithLength:16 * 6 * 32 options:MTLResourceStorageModeShared];
        id<MTLTexture> mid = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        if (c1 && p2 && c3 && vb && mid && out) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
            [e1 setComputePipelineState:c1]; [e1 setBuffer:vb offset:0 atIndex:0];
            [e1 dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(mid, 0.08, 0.08, 0.14, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setVertexBuffer:vb offset:0 atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:16 * 6]; [e2 endEncoding];
            id<MTLComputeCommandEncoder> e3 = [cb computeCommandEncoder];
            [e3 setComputePipelineState:c3]; [e3 setTexture:mid atIndex:0]; [e3 setTexture:out atIndex:1];
            [e3 dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [e3 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "508_e2e_compute_particle_render_mrt", out, W, H);
        }
    }

#undef WANT15
}
