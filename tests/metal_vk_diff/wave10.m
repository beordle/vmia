// Wave 10 differential tests (Tests 269..308, +40 subtests -> 320 total).
// Included by tests/metal_vk_diff/runner.m.

static void run_fs_simple_w10(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *tname, NSString *vs_name, NSString *fs_name) {
    id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, vs_name, fs_name,
                                                 MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
    if (!pso || !rt) return;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.1, 0.12, 0.18, 1.0)];
    [enc setRenderPipelineState:pso];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
    dump_tex2d_rgba8(out_dir, tname, rt, W, H);
}

static void run_wave10_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *filter) {
    NSError *err = nil;
    #define WANT10(name) (!filter || strncmp((name), filter, strlen(filter)) == 0)

    // ---- 269..278: Shader language, math, UBO alignment, CFG ----
    if (WANT10("269_frag_f16_pack_unpack_as_type"))
        run_fs_simple_w10(dev, queue, lib, out_dir, "269_frag_f16_pack_unpack_as_type", @"vs_fullscreen", @"fs_f16_pack_w10");
    if (WANT10("270_frag_sincos_modf_frexp_pair"))
        run_fs_simple_w10(dev, queue, lib, out_dir, "270_frag_sincos_modf_frexp_pair", @"vs_fullscreen", @"fs_sincos_modf_frexp_w10");

    if (WANT10("271_frag_nested_struct_ubo_align")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_nested_ubo_w10", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            struct {
                float v3[4];    // offset 0 (float3 padded to 16B)
                float pv3[3];   // offset 16 (packed_float3 = 12B)
                uint32_t pad0;  // offset 28 (align uint2 to 8B -> offset 32)
                uint32_t u2[2]; // offset 32 (8B)
                uint32_t pad1[2];// offset 40..47 (align OuterW10.inner to 16B -> size 48)
                uint16_t h4[4]; // offset 48 (half4 = 8B)
                float m2[4];    // offset 56 (float2x2 = 16B)
            } ubo;
            memset(&ubo, 0, sizeof(ubo));
            ubo.v3[0] = 0.8f; ubo.v3[1] = 0.3f; ubo.v3[2] = 0.5f;
            ubo.pv3[0] = 0.2f; ubo.pv3[1] = 0.9f; ubo.pv3[2] = 0.4f;
            ubo.u2[0] = 80; ubo.u2[1] = 100;
            ubo.h4[0] = 0x3800; ubo.h4[1] = 0x3400; ubo.h4[2] = 0x3C00; ubo.h4[3] = 0x3C00; // 0.5, 0.25, 1.0, 1.0
            ubo.m2[0] = 0.7f; ubo.m2[1] = 0.2f; ubo.m2[2] = -0.2f; ubo.m2[3] = 0.8f;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso];
            [enc setFragmentBytes:&ubo length:sizeof(ubo) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "271_frag_nested_struct_ubo_align", rt, W, H);
        }
    }

    if (WANT10("272_frag_multiple_return_paths"))
        run_fs_simple_w10(dev, queue, lib, out_dir, "272_frag_multiple_return_paths", @"vs_fullscreen", @"fs_multi_ret_w10");
    if (WANT10("273_frag_select_vec_ternary_mix"))
        run_fs_simple_w10(dev, queue, lib, out_dir, "273_frag_select_vec_ternary_mix", @"vs_fullscreen", @"fs_select_vec_w10");
    if (WANT10("274_frag_r32f_r32i_r32u_bitcast"))
        run_fs_simple_w10(dev, queue, lib, out_dir, "274_frag_r32f_r32i_r32u_bitcast", @"vs_fullscreen", @"fs_float_bitcast_w10");
    if (WANT10("275_frag_atan_asin_acos_exact"))
        run_fs_simple_w10(dev, queue, lib, out_dir, "275_frag_atan_asin_acos_exact", @"vs_fullscreen", @"fs_inv_hyp_trig_w10");
    if (WANT10("276_frag_powr_rsqrt_exp2_log2"))
        run_fs_simple_w10(dev, queue, lib, out_dir, "276_frag_powr_rsqrt_exp2_log2", @"vs_fullscreen", @"fs_powr_exp10_w10");
    if (WANT10("277_frag_const_addr_array_lut"))
        run_fs_simple_w10(dev, queue, lib, out_dir, "277_frag_const_addr_array_lut", @"vs_fullscreen", @"fs_const_lut2d_w10");
    if (WANT10("278_frag_do_while_nested_cond"))
        run_fs_simple_w10(dev, queue, lib, out_dir, "278_frag_do_while_nested_cond", @"vs_fullscreen", @"fs_dowhile_w10");

    // ---- 279: texture2d.sample with gradient2d ----
    if (WANT10("279_tex_2d_sample_grad_aniso")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        const uint8_t mc[4][3] = {{230, 40, 40}, {40, 220, 50}, {50, 70, 235}, {235, 210, 40}};
        for (int m = 0; m < 4; ++m) {
            int sz = 32 >> m;
            uint8_t *b = (uint8_t *)malloc((size_t)(sz * sz * 4));
            for (int i = 0; i < sz * sz; ++i) { b[i*4+0]=mc[m][0]; b[i*4+1]=mc[m][1]; b[i*4+2]=mc[m][2]; b[i*4+3]=255; }
            [tex replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)sz, (NSUInteger)sz) mipmapLevel:(NSUInteger)m withBytes:b bytesPerRow:(NSUInteger)(sz*4)];
            free(b);
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_grad2d_w10", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (tex && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:tex atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "279_tex_2d_sample_grad_aniso", rt, W, H);
        }
    }

    // ---- 280: texture2d_array.sample with bias ----
    if (WANT10("280_tex_2d_array_sample_bias")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3; td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        for (int sl = 0; sl < 3; ++sl) {
            for (int m = 0; m < 3; ++m) {
                int sz = 16 >> m;
                uint8_t *b = (uint8_t *)malloc((size_t)(sz * sz * 4));
                for (int i = 0; i < sz * sz; ++i) {
                    b[i*4+0] = (uint8_t)(40 + sl * 90);
                    b[i*4+1] = (uint8_t)(40 + m * 95);
                    b[i*4+2] = (uint8_t)(220 - sl * 60);
                    b[i*4+3] = 255;
                }
                [tex replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)sz, (NSUInteger)sz) mipmapLevel:(NSUInteger)m slice:(NSUInteger)sl withBytes:b bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
                free(b);
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_2da_sample_bias_w10", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (tex && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:tex atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "280_tex_2d_array_sample_bias", rt, W, H);
        }
    }

    // ---- 281: texture3d.sample with fractional level(lod) ----
    if (WANT10("281_tex_3d_sample_level_trilin")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        const uint8_t mc[3][3] = {{230, 50, 50}, {50, 220, 60}, {60, 80, 235}};
        for (int m = 0; m < 3; ++m) {
            int sz = 8 >> m;
            uint8_t *b = (uint8_t *)malloc((size_t)(sz * sz * sz * 4));
            for (int i = 0; i < sz * sz * sz; ++i) { b[i*4+0]=mc[m][0]; b[i*4+1]=mc[m][1]; b[i*4+2]=mc[m][2]; b[i*4+3]=255; }
            [tex replaceRegion:MTLRegionMake3D(0, 0, 0, (NSUInteger)sz, (NSUInteger)sz, (NSUInteger)sz) mipmapLevel:(NSUInteger)m slice:0 withBytes:b bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
            free(b);
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_3d_sample_level_w10", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (tex && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:tex atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "281_tex_3d_sample_level_trilin", rt, W, H);
        }
    }

    // ---- 282: texturecube.sample with bias ----
    if (WANT10("282_tex_cube_sample_bias_mip")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        const uint8_t mc[3][3] = {{220, 60, 60}, {60, 210, 80}, {70, 90, 230}};
        for (int f = 0; f < 6; ++f) {
            for (int m = 0; m < 3; ++m) {
                int sz = 16 >> m;
                uint8_t *b = (uint8_t *)malloc((size_t)(sz * sz * 4));
                for (int i = 0; i < sz * sz; ++i) { b[i*4+0]=mc[m][0]; b[i*4+1]=mc[m][1]; b[i*4+2]=mc[m][2]; b[i*4+3]=255; }
                [tex replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)sz, (NSUInteger)sz) mipmapLevel:(NSUInteger)m slice:(NSUInteger)f withBytes:b bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
                free(b);
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_cube_sample_bias_w10", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (tex && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:tex atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "282_tex_cube_sample_bias_mip", rt, W, H);
        }
    }

    // ---- 283: RG16Sint RT write & read ----
    if (WANT10("283_tex_r16sint_rg16sint_rt")) {
        id<MTLTexture> rti = make_tex2d(dev, MTLPixelFormatRG16Sint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_rg16sint_w10", MTLPixelFormatRG16Sint, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_rg16sint_w10", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (rti && rt && p1 && p2) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rti, 0, 0, 0, 0)];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:rti atIndex:0]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "283_tex_r16sint_rg16sint_rt", rt, W, H);
        }
    }

    // ---- 284: RGBA16Uint RT write & read ----
    if (WANT10("284_tex_rgba16uint_rt_read")) {
        id<MTLTexture> rtu = make_tex2d(dev, MTLPixelFormatRGBA16Uint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_rgba16uint_w10", MTLPixelFormatRGBA16Uint, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_rgba16uint_w10", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (rtu && rt && p1 && p2) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rtu, 0, 0, 0, 0)];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:rtu atIndex:0]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "284_tex_rgba16uint_rt_read", rt, W, H);
        }
    }

    // ---- 285: RGBA32Sint RT write & read ----
    if (WANT10("285_tex_rgba32sint_rt_read")) {
        id<MTLTexture> rti = make_tex2d(dev, MTLPixelFormatRGBA32Sint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_rgba32sint_w10", MTLPixelFormatRGBA32Sint, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_rgba32sint_w10", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (rti && rt && p1 && p2) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rti, 0, 0, 0, 0)];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:rti atIndex:0]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "285_tex_rgba32sint_rt_read", rt, W, H);
        }
    }

    // ---- 286: RG11B10Float HDR RT + tonemap ----
    if (WANT10("286_tex_rg11b10float_rt_sample")) {
        id<MTLTexture> hdr = make_tex2d(dev, MTLPixelFormatRG11B10Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_hdr_write", MTLPixelFormatRG11B10Float, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_hdr_tonemap", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (hdr && rt && p1 && p2 && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(hdr, 0, 0, 0, 1)];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:hdr atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "286_tex_rg11b10float_rt_sample", rt, W, H);
        }
    }

    // ---- 287: Blit copyFromTexture:toBuffer: -> copyFromBuffer:toTexture: with non-zero offset ----
    if (WANT10("287_blit_tex2d_to_buf_and_back")) {
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead, 1, 1);
        id<MTLBuffer> tmp = [dev newBufferWithLength:256 + W * H * 4 options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> p1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_color_uv", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (t1 && t2 && tmp && p1) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0, 0, 0, 1)];
            [re setRenderPipelineState:p1]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromTexture:t1 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(W,H,1)
                       toBuffer:tmp destinationOffset:128 destinationBytesPerRow:W*4 destinationBytesPerImage:W*H*4];
            [bl copyFromBuffer:tmp sourceOffset:128 sourceBytesPerRow:W*4 sourceBytesPerImage:W*H*4 sourceSize:MTLSizeMake(W,H,1)
                     toTexture:t2 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
            [bl endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "287_blit_tex2d_to_buf_and_back", t2, W, H);
        }
    }

    // ---- 288: generateMipmaps on 3-slice 2DArray ----
    if (WANT10("288_blit_generate_mipmaps_2da")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3; td.mipmapLevelCount = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:td];
        uint8_t px[32 * 32 * 4];
        for (int sl = 0; sl < 3; ++sl) {
            for (int y = 0; y < 32; ++y)
                for (int x = 0; x < 32; ++x) {
                    int o = (y * 32 + x) * 4;
                    px[o+0] = (uint8_t)((x * 8 + sl * 50) & 255);
                    px[o+1] = (uint8_t)((y * 8 + (2 - sl) * 50) & 255);
                    px[o+2] = (uint8_t)(60 + sl * 80);
                    px[o+3] = 255;
                }
            [arr replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 slice:(NSUInteger)sl withBytes:px bytesPerRow:32*4 bytesPerImage:sizeof(px)];
        }
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_2da_mip2_w10", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (arr && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl generateMipmapsForTexture:arr];
            [bl endEncoding];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:arr atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "288_blit_generate_mipmaps_2da", rt, W, H);
        }
    }

    // ---- 289: Depth bias positive vs negative on coplanar quads ----
    if (WANT10("289_rp_depth_bias_clamp_slope")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dp = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, vd);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        if (rt && dp && pso && dss) {
            typedef struct { float p[4]; float c[4]; } MV;
            MV q1[6] = {
                {{-0.7f,-0.7f,0.5f,1},{0.85f,0.2f,0.2f,1}}, {{ 0.7f,-0.7f,0.5f,1},{0.85f,0.2f,0.2f,1}}, {{ 0.7f, 0.7f,0.5f,1},{0.85f,0.2f,0.2f,1}},
                {{-0.7f,-0.7f,0.5f,1},{0.85f,0.2f,0.2f,1}}, {{ 0.7f, 0.7f,0.5f,1},{0.85f,0.2f,0.2f,1}}, {{-0.7f, 0.7f,0.5f,1},{0.85f,0.2f,0.2f,1}},
            };
            MV q2[6] = {
                {{-0.5f,-0.5f,0.5f,1},{0.2f,0.9f,0.3f,1}}, {{ 0.0f,-0.5f,0.5f,1},{0.2f,0.9f,0.3f,1}}, {{ 0.0f, 0.5f,0.5f,1},{0.2f,0.9f,0.3f,1}},
                {{-0.5f,-0.5f,0.5f,1},{0.2f,0.9f,0.3f,1}}, {{ 0.0f, 0.5f,0.5f,1},{0.2f,0.9f,0.3f,1}}, {{-0.5f, 0.5f,0.5f,1},{0.2f,0.9f,0.3f,1}},
            };
            MV q3[6] = {
                {{ 0.0f,-0.5f,0.5f,1},{0.2f,0.3f,0.95f,1}}, {{ 0.5f,-0.5f,0.5f,1},{0.2f,0.3f,0.95f,1}}, {{ 0.5f, 0.5f,0.5f,1},{0.2f,0.3f,0.95f,1}},
                {{ 0.0f,-0.5f,0.5f,1},{0.2f,0.3f,0.95f,1}}, {{ 0.5f, 0.5f,0.5f,1},{0.2f,0.3f,0.95f,1}}, {{ 0.0f, 0.5f,0.5f,1},{0.2f,0.3f,0.95f,1}},
            };
            id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b3 = [dev newBufferWithBytes:q3 length:sizeof(q3) options:MTLResourceStorageModeShared];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08, 0.08, 0.12, 1.0);
            rp.depthAttachment.texture = dp; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
            [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
            [enc setVertexBuffer:b1 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            // Negative bias pulls q2 closer -> passes Less!
            [enc setDepthBias:-10.0f slopeScale:0.0f clamp:0.0f];
            [enc setVertexBuffer:b2 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            // Positive bias pushes q3 farther -> fails Less!
            [enc setDepthBias:10.0f slopeScale:0.0f clamp:0.0f];
            [enc setVertexBuffer:b3 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "289_rp_depth_bias_clamp_slope", rt, W, H);
        }
    }

    // ---- 290: Blend RGB=Min, Alpha=Max + alpha readback ----
    if (WANT10("290_rp_blend_rgb_min_alpha_max")) {
        id<MTLTexture> mid = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w8"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[0].blendingEnabled = YES;
        rpd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationMin;
        rpd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMax;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_vis_rgba_alpha_w10", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (mid && rt && p1 && p2 && smp) {
            float col[4] = {0.3f, 0.85f, 0.4f, 0.9f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(mid, 0.7, 0.4, 0.8, 0.25)];
            [e1 setRenderPipelineState:p1]; [e1 setFragmentBytes:col length:16 atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:mid atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "290_rp_blend_rgb_min_alpha_max", rt, W, H);
        }
    }

    // ---- 291: Stencil IncrementClamp (255) & DecrementClamp (0) ----
    if (WANT10("291_rp_stencil_incr_decr_clamp")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w8"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        rpd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        MTLDepthStencilDescriptor *d_inc = [MTLDepthStencilDescriptor new];
        d_inc.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d_inc.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
        d_inc.backFaceStencil = d_inc.frontFaceStencil;
        id<MTLDepthStencilState> s_inc = [dev newDepthStencilStateWithDescriptor:d_inc];
        MTLDepthStencilDescriptor *d_dec = [MTLDepthStencilDescriptor new];
        d_dec.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d_dec.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationDecrementClamp;
        d_dec.backFaceStencil = d_dec.frontFaceStencil;
        id<MTLDepthStencilState> s_dec = [dev newDepthStencilStateWithDescriptor:d_dec];
        MTLDepthStencilDescriptor *d_eq = [MTLDepthStencilDescriptor new];
        d_eq.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d_eq.backFaceStencil = d_eq.frontFaceStencil;
        id<MTLDepthStencilState> s_eq = [dev newDepthStencilStateWithDescriptor:d_eq];
        if (rt && ds && pso && s_inc && s_dec && s_eq) {
            float c0[4] = {0.2f, 0.2f, 0.3f, 1.0f};
            float c_max[4] = {0.9f, 0.3f, 0.2f, 1.0f};
            float c_min[4] = {0.2f, 0.85f, 0.4f, 1.0f};
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.1, 0.1, 0.15, 1.0);
            rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 254;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            // Left half: 254 + 1 + 1 -> clamped at 255
            [enc setScissorRect:(MTLScissorRect){0, 0, 32, 64}];
            [enc setDepthStencilState:s_inc]; [enc setFragmentBytes:c0 length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            // Right half: 254 - 1 = 253
            [enc setScissorRect:(MTLScissorRect){32, 0, 32, 64}];
            [enc setDepthStencilState:s_dec];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            // Draw where stencil == 255 (left) and stencil == 253 (right)
            [enc setScissorRect:(MTLScissorRect){0, 0, 64, 64}];
            [enc setDepthStencilState:s_eq];
            [enc setStencilReferenceValue:255]; [enc setFragmentBytes:c_max length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc setStencilReferenceValue:253]; [enc setFragmentBytes:c_min length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "291_rp_stencil_incr_decr_clamp", rt, W, H);
        }
    }

    // ---- 292: MSAA 4x with alphaToOneEnabled ----
    if (WANT10("292_rp_msaa4_alpha_to_one")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.textureType = MTLTextureType2DMultisample; td.sampleCount = 4;
        td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:td];
        id<MTLTexture> res = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w8"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.rasterSampleCount = 4;
        rpd.alphaToCoverageEnabled = YES;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_vis_rgba_alpha_w10", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (ms && res && rt && p1 && p2 && smp) {
            float col[4] = {0.4f, 0.7f, 0.2f, 0.5f}; // alpha=0.5 -> 50% MSAA sample coverage!
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = ms;
            rp1.colorAttachments[0].resolveTexture = res;
            rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp1.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            rp1.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:p1]; [e1 setFragmentBytes:col length:16 atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:res atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "292_rp_msaa4_alpha_to_one", rt, W, H);
        }
    }

    // ---- 293: Integer vertex attributes passed [[flat]] ----
    if (WANT10("293_vtx_int_sint_attrib_flat")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatInt2;   vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUInt2;  vd.attributes[2].offset = 16; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = 24; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_int_flat_w10", @"fs_int_flat_w10", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            typedef struct { float px, py; int32_t ix, iy; uint32_t ux, uy; } IV;
            IV v[6] = {
                {-0.8f,-0.8f, -30,  20,  40,  60}, { 0.0f,-0.8f, -30,  20,  40,  60}, { 0.0f, 0.8f, -30,  20,  40,  60},
                { 0.0f,-0.8f,  40, -40, 100,  80}, { 0.8f,-0.8f,  40, -40, 100,  80}, { 0.8f, 0.8f,  40, -40, 100,  80},
            };
            id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "293_vtx_int_sint_attrib_flat", rt, W, H);
        }
    }

    // ---- 294: drawIndexedPrimitives with baseVertex + baseInstance ----
    if (WANT10("294_vtx_draw_indexed_base_vtx_inst")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_base_vtx_inst_w10", @"fs_vcol_uv_w9", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            float pts[12] = {
                0,0, 0,0, // skipped by baseVertex=2
                -0.6f,-0.6f, 0.6f,-0.6f, 0.6f,0.6f, -0.6f,0.6f,
            };
            uint16_t idx[6] = {0, 1, 2, 0, 2, 3};
            id<MTLBuffer> vb = [dev newBufferWithBytes:pts length:sizeof(pts) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
                           indexBuffer:ib indexBufferOffset:0 instanceCount:3 baseVertex:2 baseInstance:4];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "294_vtx_draw_indexed_base_vtx_inst", rt, W, H);
        }
    }

    // ---- 295: 3 sequential render passes chaining A -> B -> C ----
    if (WANT10("295_rp_multi_subpass_mrt_chain")) {
        id<MTLTexture> tA = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> tB = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> tC = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_color_uv", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_plain", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> p3 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_combine_2tex", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (tA && tB && tC && p1 && p2 && p3 && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(tA, 0, 0, 0, 1)];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(tB, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:tA atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            id<MTLRenderCommandEncoder> e3 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(tC, 0, 0, 0, 1)];
            [e3 setRenderPipelineState:p3]; [e3 setFragmentTexture:tA atIndex:0]; [e3 setFragmentTexture:tB atIndex:1]; [e3 setFragmentSamplerState:smp atIndex:0];
            [e3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e3 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "295_rp_multi_subpass_mrt_chain", tC, W, H);
        }
    }

    // ---- 296: Indirect draw from 2 offsets in same buffer ----
    if (WANT10("296_rp_indirect_draw_multi_off")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            typedef struct { float p[4]; float c[4]; } MV;
            MV v[6] = {
                {{-0.8f,-0.6f,0,1},{0.9f,0.2f,0.2f,1}}, {{-0.1f,-0.6f,0,1},{0.9f,0.2f,0.2f,1}}, {{-0.45f,0.6f,0,1},{0.9f,0.7f,0.2f,1}},
                {{ 0.1f,-0.6f,0,1},{0.2f,0.8f,0.9f,1}}, {{ 0.8f,-0.6f,0,1},{0.2f,0.8f,0.9f,1}}, {{ 0.45f,0.6f,0,1},{0.2f,0.3f,0.9f,1}},
            };
            MTLDrawPrimitivesIndirectArguments args[2] = {
                {3, 1, 0, 0},
                {3, 1, 3, 0},
            };
            id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ind = [dev newBufferWithBytes:args length:sizeof(args) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ind indirectBufferOffset:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ind indirectBufferOffset:sizeof(MTLDrawPrimitivesIndirectArguments)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "296_rp_indirect_draw_multi_off", rt, W, H);
        }
    }

    // ---- 297: SIMD prefix product + simd_product ----
    if (WANT10("297_comp_simd_prefix_prod_mul")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_prod_w10"] error:&err];
        id<MTLBuffer> outb = [dev newBufferWithLength:32 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        if (cps && outb) {
            memset(outb.contents, 0, 32 * sizeof(uint32_t));
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps]; [enc setBuffer:outb offset:0 atIndex:0];
            [enc dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "297_comp_simd_prefix_prod_mul", outb, 32);
        }
    }

    // ---- 298: SIMD bitwise reductions (and/or/xor) ----
    if (WANT10("298_comp_simd_and_or_xor_reduce")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_bitwise_w10"] error:&err];
        id<MTLBuffer> outb = [dev newBufferWithLength:32 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        if (cps && outb) {
            memset(outb.contents, 0, 32 * sizeof(uint32_t));
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps]; [enc setBuffer:outb offset:0 atIndex:0];
            [enc dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "298_comp_simd_and_or_xor_reduce", outb, 32);
        }
    }

    // ---- 299: Unsigned 32-bit atomic min/max (> 0x80000000) ----
    if (WANT10("299_comp_atomic_min_max_u32")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_atomic_uminmax_w10"] error:&err];
        uint32_t in_d[16] = {
            0x80000005u, 0x90000000u, 0xF0000001u, 0x7FFFFFFFu,
            0x00001234u, 0xFFFFFFFFu, 0x80000000u, 0x12345678u,
            0xABCDEF00u, 0x00000100u, 0xDEADBEEFu, 0x40000000u,
            0xCAFEBABEu, 0x00000042u, 0xB0000000u, 0x01020304u,
        };
        uint32_t init_mm[2] = { 0xFFFFFFFFu, 0u };
        id<MTLBuffer> inb = [dev newBufferWithBytes:in_d length:sizeof(in_d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithBytes:init_mm length:sizeof(init_mm) options:MTLResourceStorageModeShared];
        if (cps && inb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps]; [enc setBuffer:inb offset:0 atIndex:0]; [enc setBuffer:outb offset:0 atIndex:1];
            [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "299_comp_atomic_min_max_u32", outb, 2);
        }
    }

    // ---- 300: Device atomic_fetch_and / or / xor ----
    if (WANT10("300_comp_atomic_xor_and_or_u32")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_atomic_bitops_w10"] error:&err];
        uint32_t init_b[3] = { 0u, 0xFFFFFFFFu, 0x55555555u };
        id<MTLBuffer> outb = [dev newBufferWithBytes:init_b length:sizeof(init_b) options:MTLResourceStorageModeShared];
        if (cps && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps]; [enc setBuffer:outb offset:0 atIndex:0];
            [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "300_comp_atomic_xor_and_or_u32", outb, 3);
        }
    }

    // ---- 301: 64-thread threadgroup float tree reduction ----
    if (WANT10("301_comp_tg_float_reduce_tree")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_tg_f32_reduce_w10"] error:&err];
        float in_f[64];
        for (int i = 0; i < 64; ++i) in_f[i] = 0.25f * (float)(i + 1);
        id<MTLBuffer> inb = [dev newBufferWithBytes:in_f length:sizeof(in_f) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:sizeof(uint32_t) options:MTLResourceStorageModeShared];
        if (cps && inb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps]; [enc setBuffer:inb offset:0 atIndex:0]; [enc setBuffer:outb offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "301_comp_tg_float_reduce_tree", outb, 1);
        }
    }

    // ---- 302: AoS -> SoA across 3 buffers ----
    if (WANT10("302_comp_struct_aoS_to_soA")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_aos_to_soa_w10"] error:&err];
        typedef struct { uint32_t id; uint32_t mask; uint32_t pad[2]; float val[4]; } AoS;
        AoS src[16];
        for (uint32_t i = 0; i < 16; ++i) {
            src[i].id = 1000u + i * 7u; src[i].mask = i * 13u; src[i].pad[0] = 0; src[i].pad[1] = 0;
            src[i].val[0] = 0.5f * i; src[i].val[1] = 0.25f * i; src[i].val[2] = 1.0f; src[i].val[3] = 0.125f * i;
        }
        id<MTLBuffer> sb = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b3 = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        if (cps && sb && b1 && b2 && b3) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps];
            [enc setBuffer:sb offset:0 atIndex:0]; [enc setBuffer:b1 offset:0 atIndex:1];
            [enc setBuffer:b2 offset:0 atIndex:2]; [enc setBuffer:b3 offset:0 atIndex:3];
            [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            uint32_t comb[48];
            memcpy(comb, b1.contents, 64); memcpy(comb + 16, b2.contents, 64); memcpy(comb + 32, b3.contents, 64);
            id<MTLBuffer> cbout = [dev newBufferWithBytes:comb length:sizeof(comb) options:MTLResourceStorageModeShared];
            dump_buf_u32(out_dir, "302_comp_struct_aoS_to_soA", cbout, 48);
        }
    }

    // ---- 303: Compute unaligned char/uchar/short/ushort RW ----
    if (WANT10("303_comp_char_short_uchar_rw")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_subword_rw_w10"] error:&err];
        uint8_t in8[128]; int16_t in16[64];
        for (int i = 0; i < 128; ++i) in8[i] = (uint8_t)(i * 7 + 5);
        for (int i = 0; i < 64; ++i) in16[i] = (int16_t)(i * 11 - 300);
        id<MTLBuffer> b0 = [dev newBufferWithBytes:in8 length:sizeof(in8) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:in16 length:sizeof(in16) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b3 = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        if (cps && b0 && b1 && b2 && b3) {
            memset(b1.contents, 0, 128); memset(b3.contents, 0, 128);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps];
            [enc setBuffer:b0 offset:0 atIndex:0]; [enc setBuffer:b1 offset:0 atIndex:1];
            [enc setBuffer:b2 offset:0 atIndex:2]; [enc setBuffer:b3 offset:0 atIndex:3];
            [enc dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            uint32_t comb[64];
            memcpy(comb, b1.contents, 128); memcpy(comb + 32, b3.contents, 128);
            id<MTLBuffer> cbout = [dev newBufferWithBytes:comb length:sizeof(comb) options:MTLResourceStorageModeShared];
            dump_buf_u32(out_dir, "303_comp_char_short_uchar_rw", cbout, 64);
        }
    }

    // ---- 304: Compute storage write to R32Uint & R32Float textures ----
    if (WANT10("304_comp_tex2d_rw_r32ui_r32f")) {
        id<MTLTexture> tu = make_tex2d(dev, MTLPixelFormatR32Uint, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> tf = make_tex2d(dev, MTLPixelFormatR32Float, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_write_r32_tex_w10"] error:&err];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_vis_r32_tex_w10", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (tu && tf && rt && cps && pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tu atIndex:0]; [ce setTexture:tf atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(W / 8, H / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:tu atIndex:0]; [re setFragmentTexture:tf atIndex:1];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "304_comp_tex2d_rw_r32ui_r32f", rt, W, H);
        }
    }

    // ---- 305: 4-step chained compute ping-pong ----
    if (WANT10("305_comp_multi_kernel_barrier_4")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_pingpong_step_w10"] error:&err];
        uint32_t init[32];
        for (uint32_t i = 0; i < 32; ++i) init[i] = i * 5u + 7u;
        id<MTLBuffer> bA = [dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithLength:sizeof(init) options:MTLResourceStorageModeShared];
        if (cps && bA && bB) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (uint32_t step = 0; step < 4; ++step) {
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cps];
                [ce setBuffer:(step & 1) ? bB : bA offset:0 atIndex:0];
                [ce setBuffer:(step & 1) ? bA : bB offset:0 atIndex:1];
                uint32_t k = step * 17u + 3u;
                [ce setBytes:&k length:4 atIndex:2];
                [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [ce endEncoding];
            }
            [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "305_comp_multi_kernel_barrier_4", bA, 32);
        }
    }

    // ---- 306: Signed & unsigned div/mod edge cases ----
    if (WANT10("306_comp_int_div_mod_signed_edge")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_divmod_edge_w10"] error:&err];
        int32_t a[8] = { -17, -17,  17,  17, -100,  100, -1,  0 };
        int32_t b[8] = {   5,  -5,  -5,   5,    7,   -7,  3, -9 };
        id<MTLBuffer> ba = [dev newBufferWithBytes:a length:sizeof(a) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithBytes:b length:sizeof(b) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        if (cps && ba && bb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps];
            [enc setBuffer:ba offset:0 atIndex:0]; [enc setBuffer:bb offset:0 atIndex:1]; [enc setBuffer:outb offset:0 atIndex:2];
            [enc dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "306_comp_int_div_mod_signed_edge", outb, 16);
        }
    }

    // ---- 307: addsat, subsat, absdiff, hadd, rhadd ----
    if (WANT10("307_comp_clamp_sat_add_sub_int")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_sat_hadd_w10"] error:&err];
        uint32_t a[16], b[16];
        for (uint32_t i = 0; i < 16; ++i) {
            a[i] = (i & 1) ? (0xFFFFFFF0u + i) : (i * 1000u + 5u);
            b[i] = (i & 2) ? (0x00000050u + i) : (i * 700u + 99u);
        }
        id<MTLBuffer> ba = [dev newBufferWithBytes:a length:sizeof(a) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithBytes:b length:sizeof(b) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        if (cps && ba && bb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps];
            [enc setBuffer:ba offset:0 atIndex:0]; [enc setBuffer:bb offset:0 atIndex:1]; [enc setBuffer:outb offset:0 atIndex:2];
            [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "307_comp_clamp_sat_add_sub_int", outb, 16);
        }
    }

    // ---- 308: E2E Compute -> Vertex -> Fragment particle renderer ----
    if (WANT10("308_e2e_compute_particle_render")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_gen_particles_w10"] error:&err];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_draw_particles_w10", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLBuffer> parts = [dev newBufferWithLength:16 * 32 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (cps && pso && parts && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setBuffer:parts offset:0 atIndex:0];
            [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [re setRenderPipelineState:pso]; [re setVertexBuffer:parts offset:0 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:16];
            [re endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "308_e2e_compute_particle_render", rt, W, H);
        }
    }

    #undef WANT10
}
