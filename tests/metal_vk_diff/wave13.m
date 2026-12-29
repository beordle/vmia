// ============================================================================
// Wave 13 Differential Tests (Tests 389..428, +40 tests -> 440 TOTAL)
// ============================================================================

static void run_wave13_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir,
                             const char *filter) {
    #define WANT13(name) (!filter || strcmp(filter, name) == 0)
    NSError *err = nil;

    // ---- 389: packed_short3 (6B) & packed_char3 (3B) SSBO reads ----
    if (WANT13("389_frag_packed_short3_char3_ssbo")) {
        int16_t s3[8 * 3];
        int8_t  c3[8 * 3];
        for (int i = 0; i < 8; ++i) {
            s3[i*3+0] = (int16_t)((i - 4) * 200);
            s3[i*3+1] = (int16_t)((4 - i) * 180);
            s3[i*3+2] = (int16_t)(((i & 3) - 2) * 300);
            c3[i*3+0] = (int8_t)((i - 4) * 20);
            c3[i*3+1] = (int8_t)((3 - i) * 22);
            c3[i*3+2] = (int8_t)(((i & 1) ? 70 : -70));
        }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:s3 length:sizeof(s3) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:c3 length:sizeof(c3) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_packed_i16_i8_ssbo_w13", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (b0 && b1 && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentBuffer:b0 offset:0 atIndex:0]; [enc setFragmentBuffer:b1 offset:0 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "389_frag_packed_short3_char3_ssbo", rt, W, H);
        }
    }

    // ---- 390: Fragment SSBO store + subsequent read ----
    if (WANT13("390_frag_struct_write_read_ssbo")) {
        id<MTLBuffer> sb = [dev newBufferWithLength:64 * 16 options:MTLResourceStorageModeShared];
        memset([sb contents], 0, 64 * 16);
        id<MTLRenderPipelineState> p1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_store_ssbo_w13", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_ssbo_grid_w13", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (sb && p1 && p2 && t0 && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0, 0, 0, 1)];
            [e1 setRenderPipelineState:p1]; [e1 setFragmentBuffer:sb offset:0 atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentBuffer:sb offset:0 atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "390_frag_struct_write_read_ssbo", rt, W, H);
        }
    }

    // ---- 391: Fragment atomic_fetch_add counter ----
    if (WANT13("391_frag_atomic_add_from_frag")) {
        uint32_t zero = 0;
        id<MTLBuffer> cnt = [dev newBufferWithBytes:&zero length:4 options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_frag_atomic_w13", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (cnt && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentBuffer:cnt offset:0 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "391_frag_atomic_add_from_frag", cnt, 1);
        }
    }

    // ---- 392..396: Fullscreen fragment shader tests ----
    struct { const char *name; NSString *fs; } simple_fs13[] = {
        {"392_frag_derivative_dfdx_dfdy_vec4",  @"fs_deriv_vec_w13"},
        {"393_frag_powr_rsqrt_exp2_log2_vec",   @"fs_vec_math_all_w13"},
        {"394_frag_select_vec_all_types",       @"fs_select_vec_all_w13"},
        {"395_frag_as_type_bitcast_all",        @"fs_as_type_all_w13"},
        {"396_frag_const_addrspace_lut_2d_i32", @"fs_const_lut_i32_w13"},
    };
    for (size_t i = 0; i < sizeof(simple_fs13)/sizeof(simple_fs13[0]); ++i) {
        if (!WANT13(simple_fs13[i].name)) continue;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", simple_fs13[i].fs, MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, simple_fs13[i].name, rt, W, H);
        }
    }

    // ---- 397: Passing texture2d & sampler to noinline helper ----
    if (WANT13("397_frag_helper_pass_tex_sampler")) {
        id<MTLTexture> tex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                px[o+0] = (uint8_t)(x * 16); px[o+1] = (uint8_t)(y * 16); px[o+2] = 180; px[o+3] = 255;
            }
        [tex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_helper_tex_w13", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (tex && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:tex atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "397_frag_helper_pass_tex_sampler", rt, W, H);
        }
    }

    // ---- 398: Passing device pointer to noinline helper ----
    if (WANT13("398_frag_helper_pass_device_ptr")) {
        float buf[8 * 4];
        for (int i = 0; i < 8; ++i) {
            buf[i*4+0] = (float)i / 7.0f; buf[i*4+1] = 1.0f - (float)i / 7.0f;
            buf[i*4+2] = 0.2f + (float)(i & 3) * 0.25f; buf[i*4+3] = 1.0f;
        }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:buf length:sizeof(buf) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_helper_ptr_w13", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (b0 && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentBuffer:b0 offset:0 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "398_frag_helper_pass_device_ptr", rt, W, H);
        }
    }

    // ---- 399: depth2d.sample_compare level(0) + offset ----
    if (WANT13("399_tex_2d_sample_compare_grad_lod")) {
        id<MTLTexture> dp = make_tex2d(dev, MTLPixelFormatDepth32Float, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        float dpx[16 * 16];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x)
                dpx[y * 16 + x] = ((x + y) < 15) ? 0.25f : 0.75f;
        [dp replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:dpx bytesPerRow:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> cs = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_depth_scmp_off_w13", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (dp && cs && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:dp atIndex:0]; [e setFragmentSamplerState:cs atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "399_tex_2d_sample_compare_grad_lod", rt, W, H);
        }
    }

    // ---- 400: texturecube.sample with gradientcube ----
    if (WANT13("400_tex_cube_sample_grad_all_faces")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:td];
        for (int f = 0; f < 6; ++f) {
            for (int m = 0; m < 3; ++m) {
                int sz = 16 >> m;
                uint8_t *b = (uint8_t *)malloc((size_t)(sz * sz * 4));
                for (int y = 0; y < sz; ++y)
                    for (int x = 0; x < sz; ++x) {
                        int o = (y * sz + x) * 4;
                        b[o+0] = (uint8_t)(m * 100 + 30); b[o+1] = (uint8_t)(f * 40 + 30); b[o+2] = (uint8_t)(240 - m * 80); b[o+3] = 255;
                    }
                [cube replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)sz, (NSUInteger)sz) mipmapLevel:(NSUInteger)m slice:(NSUInteger)f withBytes:b bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
                free(b);
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_cube_grad_w13", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (cube && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:cube atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "400_tex_cube_sample_grad_all_faces", rt, W, H);
        }
    }

    // ---- 401: depth2d_array.sample_compare ----
    if (WANT13("401_tex_2d_array_sample_compare")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:16 height:16 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> dpa = [dev newTextureWithDescriptor:td];
        for (int sl = 0; sl < 3; ++sl) {
            float dpx[16 * 16];
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x)
                    dpx[y * 16 + x] = (x < (4 + sl * 4)) ? 0.25f : 0.75f;
            [dpa replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:(NSUInteger)sl withBytes:dpx bytesPerRow:64 bytesPerImage:16*64];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> cs = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_depth_2da_scmp_w13", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (dpa && cs && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:dpa atIndex:0]; [e setFragmentSamplerState:cs atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "401_tex_2d_array_sample_compare", rt, W, H);
        }
    }

    // ---- 402: depthcube.sample_compare ----
    if (WANT13("402_tex_cube_sample_compare")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> dpc = [dev newTextureWithDescriptor:td];
        for (int f = 0; f < 6; ++f) {
            float dpx[16 * 16];
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x)
                    dpx[y * 16 + x] = ((x + y) < (10 + f * 2)) ? 0.25f : 0.75f;
            [dpc replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:(NSUInteger)f withBytes:dpx bytesPerRow:64 bytesPerImage:16*64];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> cs = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_depth_cube_scmp_w13", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (dpc && cs && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:dpc atIndex:0]; [e setFragmentSamplerState:cs atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "402_tex_cube_sample_compare", rt, W, H);
        }
    }

    // ---- 403: R32Sint & RG32Sint RT write & read ----
    if (WANT13("403_tex_r32sint_rg32sint_rt_read")) {
        id<MTLTexture> tr  = make_tex2d(dev, MTLPixelFormatR32Sint,  W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> trg = make_tex2d(dev, MTLPixelFormatRG32Sint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt  = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pr  = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_sint_rt_w13", MTLPixelFormatR32Sint,  MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> prg = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_sint_rt_w13", MTLPixelFormatRG32Sint, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> pv  = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_rg32s_w13", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (tr && trg && rt && pr && prg && pv) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(tr, 0, 0, 0, 0)];
            [e1 setRenderPipelineState:pr]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(trg, 0, 0, 0, 0)];
            [e2 setRenderPipelineState:prg]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            id<MTLRenderCommandEncoder> e3 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e3 setRenderPipelineState:pv]; [e3 setFragmentTexture:tr atIndex:0]; [e3 setFragmentTexture:trg atIndex:1];
            [e3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e3 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "403_tex_r32sint_rg32sint_rt_read", rt, W, H);
        }
    }

    // ---- 404: RGBA16Uint & RGBA16Sint RT write & read ----
    if (WANT13("404_tex_rgba16uint_sint_rt_read")) {
        id<MTLTexture> tu = make_tex2d(dev, MTLPixelFormatRGBA16Uint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> ts = make_tex2d(dev, MTLPixelFormatRGBA16Sint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pu = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_uint_rt_w13", MTLPixelFormatRGBA16Uint, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> ps = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_sint_rt_w13", MTLPixelFormatRGBA16Sint, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> pv = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_u_s_pair_w13", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (tu && ts && rt && pu && ps && pv) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(tu, 0, 0, 0, 0)];
            [e1 setRenderPipelineState:pu]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ts, 0, 0, 0, 0)];
            [e2 setRenderPipelineState:ps]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            id<MTLRenderCommandEncoder> e3 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e3 setRenderPipelineState:pv]; [e3 setFragmentTexture:tu atIndex:0]; [e3 setFragmentTexture:ts atIndex:1];
            [e3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e3 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "404_tex_rgba16uint_sint_rt_read", rt, W, H);
        }
    }

    // ---- 405: RGBA8Uint & RGBA8Sint RT write & read ----
    if (WANT13("405_tex_rgba8uint_sint_rt_read")) {
        id<MTLTexture> tu = make_tex2d(dev, MTLPixelFormatRGBA8Uint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> ts = make_tex2d(dev, MTLPixelFormatRGBA8Sint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pu = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_uint_rt_w13", MTLPixelFormatRGBA8Uint, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> ps = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_sint_rt_w13", MTLPixelFormatRGBA8Sint, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> pv = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_u_s_pair_w13", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (tu && ts && rt && pu && ps && pv) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(tu, 0, 0, 0, 0)];
            [e1 setRenderPipelineState:pu]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ts, 0, 0, 0, 0)];
            [e2 setRenderPipelineState:ps]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            id<MTLRenderCommandEncoder> e3 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e3 setRenderPipelineState:pv]; [e3 setFragmentTexture:tu atIndex:0]; [e3 setFragmentTexture:ts atIndex:1];
            [e3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e3 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "405_tex_rgba8uint_sint_rt_read", rt, W, H);
        }
    }

    // ---- 406: Texture view format reinterpret (R32Float -> R32Uint) ----
    if (WANT13("406_tex_view_format_reinterpret")) {
        id<MTLTexture> tf = make_tex2d(dev, MTLPixelFormatR32Float, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
        float px[16 * 16];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x)
                px[y * 16 + x] = (float)(x + y) / 30.0f;
        [tf replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLTexture> vu = [tf newTextureViewWithPixelFormat:MTLPixelFormatR32Uint];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_r32u_view_w13", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (tf && vu && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:vu atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "406_tex_view_format_reinterpret", rt, W, H);
        }
    }

    // ---- 407: Blit copyFromTexture:toBuffer: 3D with padded row/image stride ----
    if (WANT13("407_blit_copy_tex_to_buf_3d_stride")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 4; td.height = 4; td.depth = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:td];
        uint8_t src[4 * 4 * 4 * 4];
        for (int z = 0; z < 4; ++z)
            for (int y = 0; y < 4; ++y)
                for (int x = 0; x < 4; ++x) {
                    int o = ((z * 4 + y) * 4 + x) * 4;
                    src[o+0] = (uint8_t)(x * 60 + 10); src[o+1] = (uint8_t)(y * 60 + 20); src[o+2] = (uint8_t)(z * 60 + 30); src[o+3] = 255;
                }
        [t3d replaceRegion:MTLRegionMake3D(0, 0, 0, 4, 4, 4) mipmapLevel:0 slice:0 withBytes:src bytesPerRow:16 bytesPerImage:64];
        const NSUInteger dstRow = 32;      // padded from 16 -> 32
        const NSUInteger dstImg = 32 * 6;  // padded from 4 rows -> 6 rows
        id<MTLBuffer> db = [dev newBufferWithLength:dstImg * 4 options:MTLResourceStorageModeShared];
        memset([db contents], 0, dstImg * 4);
        if (t3d && db) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromTexture:t3d sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(4, 4, 4)
                       toBuffer:db destinationOffset:0 destinationBytesPerRow:dstRow destinationBytesPerImage:dstImg];
            [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "407_blit_copy_tex_to_buf_3d_stride", db, (uint32_t)((dstImg * 4) / 4));
        }
    }

    // ---- 408: Blit fillBuffer subranges (non-4B aligned + overlapping) ----
    if (WANT13("408_blit_fill_buffer_subranges")) {
        id<MTLBuffer> b = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset([b contents], 0x11, 64);
        if (b) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be fillBuffer:b range:NSMakeRange(3, 15) value:0x5A];
            [be fillBuffer:b range:NSMakeRange(12, 20) value:0xA3];
            [be fillBuffer:b range:NSMakeRange(45, 7) value:0x77];
            [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "408_blit_fill_buffer_subranges", b, 16);
        }
    }

    // ---- 409: Vertex format Int4 & UInt4 ----
    if (WANT13("409_vtx_format_int_uint_2_4_flat")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatInt4;   vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUInt4;  vd.attributes[2].offset = 24; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = 40; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_int_vtx_w13", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        typedef struct { float x, y; int32_t s[4]; uint32_t u[4]; } VI;
        VI vs[6] = {
            {-0.8f,-0.8f, {-40, 40, 0, 0}, {160, 20, 0, 0}},
            { 0.8f,-0.8f, { 40,-40, 0, 0}, { 20,160, 0, 0}},
            { 0.8f, 0.8f, { 40, 40, 0, 0}, { 80, 80, 0, 0}},
            {-0.8f,-0.8f, {-40, 40, 0, 0}, {160, 20, 0, 0}},
            { 0.8f, 0.8f, { 40, 40, 0, 0}, { 80, 80, 0, 0}},
            {-0.8f, 0.8f, {-40,-40, 0, 0}, { 10, 10, 0, 0}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        if (pso && rt && vb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [e setRenderPipelineState:pso]; [e setVertexBuffer:vb offset:0 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "409_vtx_format_int_uint_2_4_flat", rt, W, H);
        }
    }

    // ---- 410: Vertex format Short4 & UChar4 unnormalized ----
    if (WANT13("410_vtx_format_short2_ushort2_char4")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatShort4; vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUChar4; vd.attributes[2].offset = 16; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = 20; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_int_vtx_w13", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        typedef struct { float x, y; int16_t s[4]; uint8_t u[4]; } VS;
        VS vs[6] = {
            {-0.8f,-0.8f, {-40, 40, 0, 0}, {160, 20, 0, 0}},
            { 0.8f,-0.8f, { 40,-40, 0, 0}, { 20,160, 0, 0}},
            { 0.8f, 0.8f, { 40, 40, 0, 0}, { 80, 80, 0, 0}},
            {-0.8f,-0.8f, {-40, 40, 0, 0}, {160, 20, 0, 0}},
            { 0.8f, 0.8f, { 40, 40, 0, 0}, { 80, 80, 0, 0}},
            {-0.8f, 0.8f, {-40,-40, 0, 0}, { 10, 10, 0, 0}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        if (pso && rt && vb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [e setRenderPipelineState:pso]; [e setVertexBuffer:vb offset:0 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "410_vtx_format_short2_ushort2_char4", rt, W, H);
        }
    }

    // ---- 411: MTLVertexStepFunctionConstant (stepRate=0) + PerVertex + PerInstance ----
    if (WANT13("411_vtx_constant_step_function")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8;  vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8;  vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionConstant;    vd.layouts[2].stepRate = 0;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_multi_stream_w11", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        float q[12] = {-0.15f,-0.15f, 0.15f,-0.15f, 0.15f,0.15f, -0.15f,-0.15f, 0.15f,0.15f, -0.15f,0.15f};
        float offs[8] = {-0.5f,-0.5f, 0.5f,-0.5f, -0.5f,0.5f, 0.5f,0.5f};
        float col[4] = {0.9f, 0.65f, 0.2f, 1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        if (pso && rt && b0 && b1 && b2) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [e setRenderPipelineState:pso];
            [e setVertexBuffer:b0 offset:0 atIndex:0]; [e setVertexBuffer:b1 offset:0 atIndex:1]; [e setVertexBuffer:b2 offset:0 atIndex:2];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "411_vtx_constant_step_function", rt, W, H);
        }
    }

    // ---- 412: setVertexBytes + setVertexBufferOffset between draws ----
    if (WANT13("412_vtx_set_vertex_bytes_offset")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        typedef struct { float p[4]; float c[4]; } MV;
        MV two[12] = {
            {{-0.8f,-0.8f,0,1},{0.9f,0.2f,0.2f,1}}, {{-0.1f,-0.8f,0,1},{0.9f,0.2f,0.2f,1}}, {{-0.1f,-0.1f,0,1},{0.9f,0.2f,0.2f,1}},
            {{-0.8f,-0.8f,0,1},{0.9f,0.2f,0.2f,1}}, {{-0.1f,-0.1f,0,1},{0.9f,0.2f,0.2f,1}}, {{-0.8f,-0.1f,0,1},{0.9f,0.2f,0.2f,1}},
            {{ 0.1f, 0.1f,0,1},{0.2f,0.85f,0.3f,1}}, {{ 0.8f, 0.1f,0,1},{0.2f,0.85f,0.3f,1}}, {{ 0.8f, 0.8f,0,1},{0.2f,0.85f,0.3f,1}},
            {{ 0.1f, 0.1f,0,1},{0.2f,0.85f,0.3f,1}}, {{ 0.8f, 0.8f,0,1},{0.2f,0.85f,0.3f,1}}, {{ 0.1f, 0.8f,0,1},{0.2f,0.85f,0.3f,1}},
        };
        MV third[6] = {
            {{-0.8f, 0.1f,0,1},{0.2f,0.4f,0.95f,1}}, {{-0.1f, 0.1f,0,1},{0.2f,0.4f,0.95f,1}}, {{-0.1f, 0.8f,0,1},{0.2f,0.4f,0.95f,1}},
            {{-0.8f, 0.1f,0,1},{0.2f,0.4f,0.95f,1}}, {{-0.1f, 0.8f,0,1},{0.2f,0.4f,0.95f,1}}, {{-0.8f, 0.8f,0,1},{0.2f,0.4f,0.95f,1}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:two length:sizeof(two) options:MTLResourceStorageModeShared];
        if (pso && rt && vb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [e setRenderPipelineState:pso];
            [e setVertexBuffer:vb offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e setVertexBufferOffset:6 * sizeof(MV) atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e setVertexBytes:third length:sizeof(third) atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "412_vtx_set_vertex_bytes_offset", rt, W, H);
        }
    }

    // ---- 413: Indirect indexed draw filled by compute ----
    if (WANT13("413_vtx_indirect_draw_indexed")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_fill_draw_idx_ind_w13"] error:&err];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_idx_base_w8", @"fs_passthrough", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        typedef struct { float x, y; float c[4]; } IV;
        IV vs[4] = {
            {-0.35f,-0.35f,{0.9f,0.2f,0.2f,1}}, {0.35f,-0.35f,{0.2f,0.9f,0.2f,1}},
            { 0.35f, 0.35f,{0.2f,0.3f,0.95f,1}}, {-0.35f,0.35f,{0.95f,0.85f,0.2f,1}},
        };
        uint16_t idx[6] = {0, 1, 2, 0, 2, 3};
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ind = [dev newBufferWithLength:24 options:MTLResourceStorageModeShared];
        if (cps && pso && rt && vb && ib && ind) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:ind offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [ce endEncoding];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0
                       indirectBuffer:ind indirectBufferOffset:0];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "413_vtx_indirect_draw_indexed", rt, W, H);
        }
    }

    // ---- 414: 2-MRT blend Min on RT0, Max on RT1 ----
    if (WANT13("414_rp_blend_min_max_per_mrt")) {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_minmax_w13"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationMin;
        pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMin;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].blendingEnabled = YES;
        pd.colorAttachments[1].rgbBlendOperation = MTLBlendOperationMax;
        pd.colorAttachments[1].alphaBlendOperation = MTLBlendOperationMax;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_combine_2tex", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (p1 && p2 && t0 && t1 && rt && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = t0; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore; rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.5, 0.5, 0.5, 1);
            rp1.colorAttachments[1].texture = t1; rp1.colorAttachments[1].loadAction = MTLLoadActionClear; rp1.colorAttachments[1].storeAction = MTLStoreActionStore; rp1.colorAttachments[1].clearColor = MTLClearColorMake(0.5, 0.5, 0.5, 1);
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:t0 atIndex:0]; [e2 setFragmentTexture:t1 atIndex:1]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "414_rp_blend_min_max_per_mrt", rt, W, H);
        }
    }

    // ---- 415: Stencil readMask (0x0F) & writeMask (0x33) + Invert ----
    if (WANT13("415_rp_stencil_read_write_masks")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float_Stencil8, 1, vd);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.frontFaceStencil.writeMask = 0x33;
        d1.backFaceStencil = d1.frontFaceStencil;
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.frontFaceStencil.readMask = 0x0F;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:d1];
        id<MTLDepthStencilState> dss2 = [dev newDepthStencilStateWithDescriptor:d2];
        typedef struct { float p[4]; float c[4]; } MV;
        MV q1[6] = { {{-0.6f,-0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{ 0.6f,-0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{ 0.6f, 0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{-0.6f,-0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{ 0.6f, 0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{-0.6f, 0.6f,0.5f,1},{0.3f,0.3f,0.3f,1}} };
        MV q2[6] = { {{-0.9f,-0.9f,0.5f,1},{0.9f,0.8f,0.15f,1}}, {{ 0.9f,-0.9f,0.5f,1},{0.9f,0.8f,0.15f,1}}, {{ 0.9f, 0.9f,0.5f,1},{0.9f,0.8f,0.15f,1}}, {{-0.9f,-0.9f,0.5f,1},{0.9f,0.8f,0.15f,1}}, {{ 0.9f, 0.9f,0.5f,1},{0.9f,0.8f,0.15f,1}}, {{-0.9f, 0.9f,0.5f,1},{0.9f,0.8f,0.15f,1}} };
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        if (pso && ds && rt && dss1 && dss2) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
            rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 0x04;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:pso];
            // clear=0x04, writeMask=0x33, ref=0xFF -> result = (0x04 & ~0x33) | (0xFF & 0x33) = 0x37; low nibble = 0x07
            [e setDepthStencilState:dss1]; [e setStencilReferenceValue:0xFF];
            [e setVertexBuffer:b1 offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            // readMask=0x0F, ref=0xA7 -> (0xA7 & 0x0F)==0x07 matches inside q1!
            [e setDepthStencilState:dss2]; [e setStencilReferenceValue:0xA7];
            [e setVertexBuffer:b2 offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "415_rp_stencil_read_write_masks", rt, W, H);
        }
    }

    // ---- 416: Stencil IncrementWrap (255->0) & DecrementWrap (0->255) ----
    if (WANT13("416_rp_stencil_inc_dec_wrap")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float_Stencil8, 1, vd);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLDepthStencilDescriptor *d_dec = [MTLDepthStencilDescriptor new];
        d_dec.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d_dec.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationDecrementWrap;
        d_dec.backFaceStencil = d_dec.frontFaceStencil;
        MTLDepthStencilDescriptor *d_inc = [MTLDepthStencilDescriptor new];
        d_inc.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d_inc.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        d_inc.backFaceStencil = d_inc.frontFaceStencil;
        MTLDepthStencilDescriptor *d_eq = [MTLDepthStencilDescriptor new];
        d_eq.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d_eq.backFaceStencil = d_eq.frontFaceStencil;
        id<MTLDepthStencilState> ddec = [dev newDepthStencilStateWithDescriptor:d_dec];
        id<MTLDepthStencilState> dinc = [dev newDepthStencilStateWithDescriptor:d_inc];
        id<MTLDepthStencilState> deq  = [dev newDepthStencilStateWithDescriptor:d_eq];
        typedef struct { float p[4]; float c[4]; } MV;
        MV ql[6] = { {{-0.8f,-0.7f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{ 0.2f,-0.7f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{ 0.2f, 0.7f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{-0.8f,-0.7f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{ 0.2f, 0.7f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{-0.8f, 0.7f,0.5f,1},{0.3f,0.3f,0.3f,1}} };
        MV qr[6] = { {{-0.2f,-0.7f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{ 0.8f,-0.7f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{ 0.8f, 0.7f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{-0.2f,-0.7f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{ 0.8f, 0.7f,0.5f,1},{0.3f,0.3f,0.3f,1}}, {{-0.2f, 0.7f,0.5f,1},{0.3f,0.3f,0.3f,1}} };
        MV qf[6] = { {{-0.9f,-0.9f,0.5f,1},{0.2f,0.9f,0.5f,1}}, {{ 0.9f,-0.9f,0.5f,1},{0.2f,0.9f,0.5f,1}}, {{ 0.9f, 0.9f,0.5f,1},{0.2f,0.9f,0.5f,1}}, {{-0.9f,-0.9f,0.5f,1},{0.2f,0.9f,0.5f,1}}, {{ 0.9f, 0.9f,0.5f,1},{0.2f,0.9f,0.5f,1}}, {{-0.9f, 0.9f,0.5f,1},{0.2f,0.9f,0.5f,1}} };
        id<MTLBuffer> bl = [dev newBufferWithBytes:ql length:sizeof(ql) options:MTLResourceStorageModeShared];
        id<MTLBuffer> br = [dev newBufferWithBytes:qr length:sizeof(qr) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bf = [dev newBufferWithBytes:qf length:sizeof(qf) options:MTLResourceStorageModeShared];
        if (pso && ds && rt && ddec && dinc && deq) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
            rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 0;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:pso];
            // ql: 0 -> DecWrap -> 255; qr: overlap 255 -> IncWrap -> 0, right-only 0 -> 1
            [e setDepthStencilState:ddec]; [e setVertexBuffer:bl offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e setDepthStencilState:dinc]; [e setVertexBuffer:br offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e setDepthStencilState:deq]; [e setStencilReferenceValue:255]; [e setVertexBuffer:bf offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "416_rp_stencil_inc_dec_wrap", rt, W, H);
        }
    }

    // ---- 417: DepthClipMode Clamp vs Clip ----
    if (WANT13("417_rp_depth_clip_clamp_mode")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, vd);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLessEqual; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLTexture> dp = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        typedef struct { float p[4]; float c[4]; } MV;
        MV ql[6] = { {{-0.8f,-0.6f,-0.5f,1},{0.9f,0.2f,0.2f,1}}, {{-0.1f,-0.6f,-0.5f,1},{0.9f,0.2f,0.2f,1}}, {{-0.1f, 0.6f,-0.5f,1},{0.9f,0.2f,0.2f,1}}, {{-0.8f,-0.6f,-0.5f,1},{0.9f,0.2f,0.2f,1}}, {{-0.1f, 0.6f,-0.5f,1},{0.9f,0.2f,0.2f,1}}, {{-0.8f, 0.6f,-0.5f,1},{0.9f,0.2f,0.2f,1}} };
        MV qr[6] = { {{ 0.1f,-0.6f, 1.5f,1},{0.2f,0.9f,0.3f,1}}, {{ 0.8f,-0.6f, 1.5f,1},{0.2f,0.9f,0.3f,1}}, {{ 0.8f, 0.6f, 1.5f,1},{0.2f,0.9f,0.3f,1}}, {{ 0.1f,-0.6f, 1.5f,1},{0.2f,0.9f,0.3f,1}}, {{ 0.8f, 0.6f, 1.5f,1},{0.2f,0.9f,0.3f,1}}, {{ 0.1f, 0.6f, 1.5f,1},{0.2f,0.9f,0.3f,1}} };
        id<MTLBuffer> bl = [dev newBufferWithBytes:ql length:sizeof(ql) options:MTLResourceStorageModeShared];
        id<MTLBuffer> br = [dev newBufferWithBytes:qr length:sizeof(qr) options:MTLResourceStorageModeShared];
        if (pso && dss && dp && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
            rp.depthAttachment.texture = dp; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:pso]; [e setDepthStencilState:dss];
            [e setDepthClipMode:MTLDepthClipModeClamp];
            [e setVertexBuffer:bl offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e setDepthClipMode:MTLDepthClipModeClip];
            [e setVertexBuffer:br offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "417_rp_depth_clip_clamp_mode", rt, W, H);
        }
    }

    // ---- 418: Render directly into 2DArray slice 2 & mip level 1 ----
    if (WANT13("418_rp_color_attachment_slice_mip")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:YES];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3; td.mipmapLevelCount = 3;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt  = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_color_uv", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_vis_2da_view_w11", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (arr && rt && p1 && p2 && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (NSUInteger sl = 0; sl < 3; ++sl) {
                for (NSUInteger lv = 0; lv < 2; ++lv) {
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = arr; rp.colorAttachments[0].slice = sl; rp.colorAttachments[0].level = lv;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1 * (double)(sl + 1), 0.3 * (double)(lv + 1), 0.2, 1.0);
                    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                    if (sl == 2 && lv == 1) {
                        [e setRenderPipelineState:p1]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    }
                    [e endEncoding];
                }
            }
            id<MTLTexture> view = [arr newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2DArray
                                                              levels:NSMakeRange(0, 2) slices:NSMakeRange(1, 2)];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:view atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "418_rp_color_attachment_slice_mip", rt, W, H);
        }
    }

    // ---- 419: simd_broadcast (const & first) ----
    if (WANT13("419_comp_simd_broadcast_const_dyn")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_bcast_all_w13"] error:&err];
        id<MTLBuffer> outb = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        if (cps && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps]; [e setBuffer:outb offset:0 atIndex:0];
            [e dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "419_comp_simd_broadcast_const_dyn", outb, 16);
        }
    }

    // ---- 420: quad_broadcast, quad_shuffle_xor, quad_sum ----
    if (WANT13("420_comp_quad_ops_all")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_quad_all_w13"] error:&err];
        id<MTLBuffer> outb = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        if (cps && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps]; [e setBuffer:outb offset:0 atIndex:0];
            [e dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "420_comp_quad_ops_all", outb, 16);
        }
    }

    // ---- 421: Device atomic_fetch_min/max on uint & signed int ----
    if (WANT13("421_comp_atomic_min_max_u32_i32")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_atomic_minmax_dev_w13"] error:&err];
        uint32_t init_umin = 9999u, init_umax = 0u;
        int32_t  init_smin = 9999,  init_smax = -9999;
        id<MTLBuffer> b0 = [dev newBufferWithBytes:&init_umin length:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:&init_umax length:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:&init_smin length:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b3 = [dev newBufferWithBytes:&init_smax length:4 options:MTLResourceStorageModeShared];
        if (cps && b0 && b1 && b2 && b3) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps];
            [e setBuffer:b0 offset:0 atIndex:0]; [e setBuffer:b1 offset:0 atIndex:1];
            [e setBuffer:b2 offset:0 atIndex:2]; [e setBuffer:b3 offset:0 atIndex:3];
            [e dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            uint32_t res[4] = {
                *(uint32_t *)[b0 contents], *(uint32_t *)[b1 contents],
                (uint32_t)(*(int32_t *)[b2 contents] + 1000), (uint32_t)(*(int32_t *)[b3 contents] + 1000)
            };
            id<MTLBuffer> outb = [dev newBufferWithBytes:res length:16 options:MTLResourceStorageModeShared];
            dump_buf_u32(out_dir, "421_comp_atomic_min_max_u32_i32", outb, 4);
        }
    }

    // ---- 422: Threadgroup atomic min/max on signed int & uint ----
    if (WANT13("422_comp_atomic_tg_min_max_exch")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_atomic_minmax_tg_w13"] error:&err];
        id<MTLBuffer> outb = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        if (cps && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps]; [e setBuffer:outb offset:0 atIndex:0];
            [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "422_comp_atomic_tg_min_max_exch", outb, 4);
        }
    }

    // ---- 423: 64-bit long/ulong min, max, abs ----
    if (WANT13("423_comp_int64_min_max_clamp_abs")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_int64_minmax_abs_w13"] error:&err];
        int64_t a[16], b[16];
        for (int i = 0; i < 16; ++i) {
            a[i] = ((i & 1) ? -1LL : 1LL) * (0x100000005LL * (int64_t)(i + 1));
            b[i] = ((i & 2) ? -1LL : 1LL) * (0x080000009LL * (int64_t)(16 - i));
        }
        id<MTLBuffer> ba = [dev newBufferWithBytes:a length:sizeof(a) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithBytes:b length:sizeof(b) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        if (cps && ba && bb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps]; [e setBuffer:ba offset:0 atIndex:0]; [e setBuffer:bb offset:0 atIndex:1]; [e setBuffer:outb offset:0 atIndex:2];
            [e dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "423_comp_int64_min_max_clamp_abs", outb, 32);
        }
    }

    // ---- 424: Subword i8/i16 add_sat, sub_sat, hadd, rhadd, abs_diff ----
    if (WANT13("424_comp_subword_i8_i16_arith_sat")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_subword_sat_w13"] error:&err];
        int32_t a[16], b[16];
        for (int i = 0; i < 16; ++i) {
            a[i] = (i - 8) * 4500;
            b[i] = (8 - i) * 3700 + 123;
        }
        id<MTLBuffer> ba = [dev newBufferWithBytes:a length:sizeof(a) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithBytes:b length:sizeof(b) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        if (cps && ba && bb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps]; [e setBuffer:ba offset:0 atIndex:0]; [e setBuffer:bb offset:0 atIndex:1]; [e setBuffer:outb offset:0 atIndex:2];
            [e dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "424_comp_subword_i8_i16_arith_sat", outb, 16);
        }
    }

    // ---- 425: extract_bits & insert_bits ----
    if (WANT13("425_comp_extract_insert_bits_s_u")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_bitfield_ext_ins_w13"] error:&err];
        uint32_t in_u[16];
        for (uint32_t i = 0; i < 16; ++i) in_u[i] = 0xF0E1D2C3u ^ (i * 0x13579BDFu);
        id<MTLBuffer> inb = [dev newBufferWithBytes:in_u length:sizeof(in_u) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        if (cps && inb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps]; [e setBuffer:inb offset:0 atIndex:0]; [e setBuffer:outb offset:0 atIndex:1];
            [e dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "425_comp_extract_insert_bits_s_u", outb, 16);
        }
    }

    // ---- 426: uint4 vector clz, ctz, popcount, reverse_bits ----
    if (WANT13("426_comp_bit_ops_clz_ctz_u32_vec")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_vec_bitops_w13"] error:&err];
        uint32_t in_v[16 * 4];
        for (uint32_t i = 0; i < 16; ++i) {
            in_v[i*4+0] = i ? (i * 0x12345u) : 0u;
            in_v[i*4+1] = 0x80000001u >> (i & 15u);
            in_v[i*4+2] = 0x0F0F0F0Fu ^ (i * 0x11111111u);
            in_v[i*4+3] = (i == 15) ? 0u : (1u << i);
        }
        id<MTLBuffer> inb = [dev newBufferWithBytes:in_v length:sizeof(in_v) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        if (cps && inb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:cps]; [e setBuffer:inb offset:0 atIndex:0]; [e setBuffer:outb offset:0 atIndex:1];
            [e dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "426_comp_bit_ops_clz_ctz_u32_vec", outb, 16);
        }
    }

    // ---- 427: Compute manual MSAA4 resolve via texture2d_ms.read(gid, s) ----
    if (WANT13("427_comp_tex2d_ms_read_resolve")) {
        id<MTLTexture> ms = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 4);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_id_w11", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 4, nil);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_msaa_read_resolve_w13"] error:&err];
        if (ms && rt && p1 && cps) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ms, 0, 0, 0, 1)];
            [re setRenderPipelineState:p1]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:ms atIndex:0]; [ce setTexture:rt atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(W/8, H/8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "427_comp_tex2d_ms_read_resolve", rt, W, H);
        }
    }

    // ---- 428: E2E Shadow Map + 3x3 PCF ----
    if (WANT13("428_e2e_shadow_map_pcf_3x3")) {
        id<MTLTexture> smap = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt   = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_shadow_depth_w9"];
        rpd1.fragmentFunction = nil;
        rpd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_shadow_pcf_w13", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> cs = [dev newSamplerStateWithDescriptor:sd];
        if (smap && rt && p1 && dss && p2 && cs) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.depthAttachment.texture = smap; rp1.depthAttachment.loadAction = MTLLoadActionClear;
            rp1.depthAttachment.storeAction = MTLStoreActionStore; rp1.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:p1]; [e1 setDepthStencilState:dss];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:smap atIndex:0]; [e2 setFragmentSamplerState:cs atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "428_e2e_shadow_map_pcf_3x3", rt, W, H);
        }
    }

    #undef WANT13
}
