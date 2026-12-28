// Wave 11 differential tests (Tests 309..348, +40 subtests -> 360 total).
// Included by tests/metal_vk_diff/runner.m.

static void run_fs_simple_w11(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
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

static void run_wave11_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *filter) {
    NSError *err = nil;
    #define WANT11(name) (!filter || strncmp((name), filter, strlen(filter)) == 0)

    // ---- 309..316: Math, 3x3 inverse, 3-level noinline, deep phi, fma, half, int4, bool4 ----
    if (WANT11("309_frag_atan2pi_sinpi_cospi_tanpi"))
        run_fs_simple_w11(dev, queue, lib, out_dir, "309_frag_atan2pi_sinpi_cospi_tanpi", @"vs_fullscreen", @"fs_trig_pi_all_w11");
    if (WANT11("310_frag_matrix_inverse_det_3x3"))
        run_fs_simple_w11(dev, queue, lib, out_dir, "310_frag_matrix_inverse_det_3x3", @"vs_fullscreen", @"fs_mat3_inv_w11");
    if (WANT11("311_frag_recursive_like_call_graph"))
        run_fs_simple_w11(dev, queue, lib, out_dir, "311_frag_recursive_like_call_graph", @"vs_fullscreen", @"fs_noinline_3lvl_w11");
    if (WANT11("312_frag_ternary_nested_phi_chain"))
        run_fs_simple_w11(dev, queue, lib, out_dir, "312_frag_ternary_nested_phi_chain", @"vs_fullscreen", @"fs_deep_phi_w11");
    if (WANT11("313_frag_fma_precise_cancellation"))
        run_fs_simple_w11(dev, queue, lib, out_dir, "313_frag_fma_precise_cancellation", @"vs_fullscreen", @"fs_fma_geom_w11");
    if (WANT11("314_frag_half_transcendentals"))
        run_fs_simple_w11(dev, queue, lib, out_dir, "314_frag_half_transcendentals", @"vs_fullscreen", @"fs_half_trans_w11");
    if (WANT11("315_frag_int_vec_arithmetic_all"))
        run_fs_simple_w11(dev, queue, lib, out_dir, "315_frag_int_vec_arithmetic_all", @"vs_fullscreen", @"fs_int4_vec_frag_w11");
    if (WANT11("316_frag_bool_any_all_vec4_ops"))
        run_fs_simple_w11(dev, queue, lib, out_dir, "316_frag_bool_any_all_vec4_ops", @"vs_fullscreen", @"fs_bool_vec_ops_w11");

    // ---- 317: [[sample_id]] per-sample MSAA4 ----
    if (WANT11("317_frag_sample_id_per_sample_msaa")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.textureType = MTLTextureType2DMultisample; td.sampleCount = 4;
        td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:td];
        id<MTLTexture> res = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_id_w11", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 4, nil);
        if (ms && res && pso) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].resolveTexture = res;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "317_frag_sample_id_per_sample_msaa", res, W, H);
        }
    }

    // ---- 318: [[sample_mask]] output on MSAA4 ----
    if (WANT11("318_frag_sample_mask_out_msaa4")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.textureType = MTLTextureType2DMultisample; td.sampleCount = 4;
        td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:td];
        id<MTLTexture> res = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_mask_w11", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 4, nil);
        if (ms && res && pso) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].resolveTexture = res;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.9, 1.0);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "318_frag_sample_mask_out_msaa4", res, W, H);
        }
    }

    // ---- 319: texture2d_array.sample with gradient2d ----
    if (WANT11("319_tex_2d_array_sample_grad")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3; td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        for (int sl = 0; sl < 3; ++sl) {
            for (int m = 0; m < 3; ++m) {
                int sz = 16 >> m;
                uint8_t *b = (uint8_t *)malloc((size_t)(sz * sz * 4));
                for (int i = 0; i < sz * sz; ++i) {
                    b[i*4+0] = (uint8_t)(40 + sl * 90); b[i*4+1] = (uint8_t)(50 + m * 95); b[i*4+2] = (uint8_t)(220 - sl * 60); b[i*4+3] = 255;
                }
                [tex replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)sz, (NSUInteger)sz) mipmapLevel:(NSUInteger)m slice:(NSUInteger)sl withBytes:b bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
                free(b);
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_2da_sample_grad_w11", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (tex && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:tex atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "319_tex_2d_array_sample_grad", rt, W, H);
        }
    }

    // ---- 320: texture3d.sample with gradient3d ----
    if (WANT11("320_tex_3d_sample_grad")) {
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
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_3d_sample_grad_w11", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (tex && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:tex atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "320_tex_3d_sample_grad", rt, W, H);
        }
    }

    // ---- 321: texture2d.sample with BOTH bias AND offset ----
    if (WANT11("321_tex_2d_sample_offset_bias")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        for (int m = 0; m < 4; ++m) {
            int sz = 32 >> m;
            uint8_t *b = (uint8_t *)malloc((size_t)(sz * sz * 4));
            for (int y = 0; y < sz; ++y)
                for (int x = 0; x < sz; ++x) {
                    int o = (y * sz + x) * 4;
                    b[o+0] = (uint8_t)(40 + m * 60); b[o+1] = (uint8_t)((x * 255) / (sz > 1 ? sz - 1 : 1)); b[o+2] = (uint8_t)((y * 255) / (sz > 1 ? sz - 1 : 1)); b[o+3] = 255;
                }
            [tex replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)sz, (NSUInteger)sz) mipmapLevel:(NSUInteger)m withBytes:b bytesPerRow:(NSUInteger)(sz*4)];
            free(b);
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_off_bias_w11", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (tex && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:tex atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "321_tex_2d_sample_offset_bias", rt, W, H);
        }
    }

    // ---- 322: texture1d compute write + fragment read ----
    if (WANT11("322_tex_1d_read_write_compute")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 64; td.height = 1; td.depth = 1;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t1d = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_write_tex1d_w11"] error:&err];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_tex1d_w11", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (t1d && rt && cps && pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:t1d atIndex:0];
            [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [ce endEncoding];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:t1d atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "322_tex_1d_read_write_compute", rt, W, H);
        }
    }

    // ---- 323: RG16Unorm RT write & sample ----
    if (WANT11("323_tex_r16unorm_rg16unorm_rt")) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRG16Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_color_uv", MTLPixelFormatRG16Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_plain", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (t && rt && p1 && p2 && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t, 0, 0, 0, 1)];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:t atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "323_tex_r16unorm_rg16unorm_rt", rt, W, H);
        }
    }

    // ---- 324: RG16Snorm upload & signed-normalized sample ----
    if (WANT11("324_tex_r16snorm_rg16snorm_rt")) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRG16Snorm, W, H, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_vis_snorm_w11", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (t && rt && p2 && smp) {
            int16_t *b = (int16_t *)malloc((size_t)(W * H * 2) * sizeof(int16_t));
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    int o = (y * W + x) * 2;
                    float fx = ((float)x + 0.5f) / (float)W * 2.0f - 1.0f;
                    float fy = ((float)y + 0.5f) / (float)H * 2.0f - 1.0f;
                    b[o+0] = (int16_t)(fx * 32767.0f);
                    b[o+1] = (int16_t)(fy * 32767.0f);
                }
            [t replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:b bytesPerRow:(NSUInteger)(W * 4)];
            free(b);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:t atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "324_tex_r16snorm_rg16snorm_rt", rt, W, H);
        }
    }

    // ---- 325: RG8Snorm upload & signed-normalized sample ----
    if (WANT11("325_tex_r8snorm_rg8snorm_rt")) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRG8Snorm, W, H, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_vis_snorm_w11", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (t && rt && p2 && smp) {
            int8_t *b = (int8_t *)malloc((size_t)(W * H * 2));
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    int o = (y * W + x) * 2;
                    float fx = ((float)x + 0.5f) / (float)W * 2.0f - 1.0f;
                    float fy = ((float)y + 0.5f) / (float)H * 2.0f - 1.0f;
                    b[o+0] = (int8_t)(fx * 127.0f);
                    b[o+1] = (int8_t)(fy * 127.0f);
                }
            [t replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:b bytesPerRow:(NSUInteger)(W * 2)];
            free(b);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:t atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "325_tex_r8snorm_rg8snorm_rt", rt, W, H);
        }
    }

    // ---- 326: Sub-mip & sub-slice texture2d_array view ----
    if (WANT11("326_tex_view_sub_mip_sub_slice")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 4; td.mipmapLevelCount = 3;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> base = [dev newTextureWithDescriptor:td];
        for (int sl = 0; sl < 4; ++sl) {
            for (int m = 0; m < 3; ++m) {
                int sz = 16 >> m;
                uint8_t *b = (uint8_t *)malloc((size_t)(sz * sz * 4));
                for (int i = 0; i < sz * sz; ++i) {
                    b[i*4+0] = (uint8_t)(30 + sl * 70); b[i*4+1] = (uint8_t)(50 + m * 90); b[i*4+2] = (uint8_t)(230 - sl * 50); b[i*4+3] = 255;
                }
                [base replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)sz, (NSUInteger)sz) mipmapLevel:(NSUInteger)m slice:(NSUInteger)sl withBytes:b bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
                free(b);
            }
        }
        id<MTLTexture> view = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2DArray
                                                          levels:NSMakeRange(1, 2) slices:NSMakeRange(1, 2)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_vis_2da_view_w11", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (view && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:view atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "326_tex_view_sub_mip_sub_slice", rt, W, H);
        }
    }

    // ---- 327: Blit copyFromTexture subregion with non-zero origins ----
    if (WANT11("327_blit_copy_tex2d_subregion")) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_color_uv", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (src && dst && p1) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(src, 0, 0, 0, 1)];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(dst, 0.1, 0.15, 0.25, 1.0)];
            [e2 endEncoding];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(8, 12, 0) sourceSize:MTLSizeMake(24, 20, 1)
                      toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(20, 16, 0)];
            [bl endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "327_blit_copy_tex2d_subregion", dst, W, H);
        }
    }

    // ---- 328: Blit copyFromTexture across 2DArray slices ----
    if (WANT11("328_blit_copy_tex2d_array_slices")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:td];
        uint8_t px[32 * 32 * 4];
        for (int sl = 0; sl < 3; ++sl) {
            for (int i = 0; i < 32 * 32; ++i) { px[i*4+0]=(uint8_t)(40+sl*90); px[i*4+1]=(uint8_t)(220-sl*70); px[i*4+2]=(uint8_t)(60+sl*60); px[i*4+3]=255; }
            [arr replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 slice:(NSUInteger)sl withBytes:px bytesPerRow:32*4 bytesPerImage:sizeof(px)];
        }
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_2da_slices_w9", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (arr && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromTexture:arr sourceSlice:1 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1)
                      toTexture:arr destinationSlice:2 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
            [bl endEncoding];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:arr atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "328_blit_copy_tex2d_array_slices", rt, W, H);
        }
    }

    // ---- 329: Blend ReverseSubtract RGB + Subtract Alpha ----
    if (WANT11("329_rp_blend_rev_sub_alpha_sub")) {
        id<MTLTexture> mid = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col_w8"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[0].blendingEnabled = YES;
        rpd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationReverseSubtract;
        rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rpd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationSubtract;
        rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_vis_rgba_alpha_w10", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (mid && rt && p1 && p2 && smp) {
            float col[4] = {0.25f, 0.4f, 0.15f, 0.85f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(mid, 0.9, 0.7, 0.5, 0.3)];
            [e1 setRenderPipelineState:p1]; [e1 setFragmentBytes:col length:16 atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:mid atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "329_rp_blend_rev_sub_alpha_sub", rt, W, H);
        }
    }

    // ---- 330: Winding CW + Cull Front vs Back ----
    if (WANT11("330_rp_cull_front_vs_back_cw")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_two_tri_winding_w9", @"fs_front_facing_w9", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.08, 0.08, 0.15, 1.0)];
            [enc setRenderPipelineState:pso];
            [enc setFrontFacingWinding:MTLWindingClockwise];
            [enc setCullMode:MTLCullModeBack];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "330_rp_cull_front_vs_back_cw", rt, W, H);
        }
    }

    // ---- 331: Depth compare Never / Always / NotEqual / GreaterEqual / LessEqual ----
    if (WANT11("331_rp_depth_never_always_neq")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dp = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, vd);
        MTLCompareFunction fns[5] = { MTLCompareFunctionNever, MTLCompareFunctionAlways, MTLCompareFunctionNotEqual, MTLCompareFunctionGreaterEqual, MTLCompareFunctionLessEqual };
        id<MTLDepthStencilState> dss[5];
        for (int i = 0; i < 5; ++i) {
            MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
            d.depthCompareFunction = fns[i]; d.depthWriteEnabled = NO;
            dss[i] = [dev newDepthStencilStateWithDescriptor:d];
        }
        if (rt && dp && pso) {
            typedef struct { float p[4]; float c[4]; } MV;
            MV q[6] = {
                {{-1,-1,0.5f,1},{0.9f,0.75f,0.2f,1}}, {{1,-1,0.5f,1},{0.9f,0.75f,0.2f,1}}, {{1,1,0.5f,1},{0.9f,0.75f,0.2f,1}},
                {{-1,-1,0.5f,1},{0.9f,0.75f,0.2f,1}}, {{1, 1,0.5f,1},{0.9f,0.75f,0.2f,1}}, {{-1,1,0.5f,1},{0.9f,0.75f,0.2f,1}},
            };
            id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.1, 0.15, 0.35, 1.0);
            rp.depthAttachment.texture = dp; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 0.5;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            for (int i = 0; i < 5; ++i) {
                [enc setScissorRect:(MTLScissorRect){(NSUInteger)(i * 12), 0, 12, 64}];
                [enc setDepthStencilState:dss[i]];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            }
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "331_rp_depth_never_always_neq", rt, W, H);
        }
    }

    // ---- 332: Stencil sfail (DecrWrap) vs zfail (Replace) vs pass (IncrWrap) ----
    if (WANT11("332_rp_stencil_fail_vs_zfail_ops")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_pos_col_attr"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        rpd.vertexDescriptor = vd;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        rpd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        MTLDepthStencilDescriptor *d_op = [MTLDepthStencilDescriptor new];
        d_op.depthCompareFunction = MTLCompareFunctionLess; d_op.depthWriteEnabled = NO;
        d_op.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d_op.frontFaceStencil.stencilFailureOperation = MTLStencilOperationDecrementWrap;
        d_op.frontFaceStencil.depthFailureOperation = MTLStencilOperationReplace;
        d_op.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        d_op.backFaceStencil = d_op.frontFaceStencil;
        id<MTLDepthStencilState> s_op = [dev newDepthStencilStateWithDescriptor:d_op];
        MTLDepthStencilDescriptor *d_chk = [MTLDepthStencilDescriptor new];
        d_chk.depthCompareFunction = MTLCompareFunctionAlways;
        d_chk.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d_chk.backFaceStencil = d_chk.frontFaceStencil;
        id<MTLDepthStencilState> s_chk = [dev newDepthStencilStateWithDescriptor:d_chk];
        if (rt && ds && pso && s_op && s_chk) {
            typedef struct { float p[4]; float c[4]; } MV;
            MV q_far[6]  = {{{-1,-1,0.8f,1},{0.2,0.2,0.2,1}},{{1,-1,0.8f,1},{0.2,0.2,0.2,1}},{{1,1,0.8f,1},{0.2,0.2,0.2,1}},{{-1,-1,0.8f,1},{0.2,0.2,0.2,1}},{{1,1,0.8f,1},{0.2,0.2,0.2,1}},{{-1,1,0.8f,1},{0.2,0.2,0.2,1}}};
            MV q_near[6] = {{{-1,-1,0.2f,1},{0.2,0.2,0.2,1}},{{1,-1,0.2f,1},{0.2,0.2,0.2,1}},{{1,1,0.2f,1},{0.2,0.2,0.2,1}},{{-1,-1,0.2f,1},{0.2,0.2,0.2,1}},{{1,1,0.2f,1},{0.2,0.2,0.2,1}},{{-1,1,0.2f,1},{0.2,0.2,0.2,1}}};
            MV q_red[6]  = {{{-1,-1,0.5f,1},{0.9,0.2,0.2,1}},{{1,-1,0.5f,1},{0.9,0.2,0.2,1}},{{1,1,0.5f,1},{0.9,0.2,0.2,1}},{{-1,-1,0.5f,1},{0.9,0.2,0.2,1}},{{1,1,0.5f,1},{0.9,0.2,0.2,1}},{{-1,1,0.5f,1},{0.9,0.2,0.2,1}}};
            MV q_grn[6]  = {{{-1,-1,0.5f,1},{0.2,0.9,0.3,1}},{{1,-1,0.5f,1},{0.2,0.9,0.3,1}},{{1,1,0.5f,1},{0.2,0.9,0.3,1}},{{-1,-1,0.5f,1},{0.2,0.9,0.3,1}},{{1,1,0.5f,1},{0.2,0.9,0.3,1}},{{-1,1,0.5f,1},{0.2,0.9,0.3,1}}};
            id<MTLBuffer> bf = [dev newBufferWithBytes:q_far length:sizeof(q_far) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bn = [dev newBufferWithBytes:q_near length:sizeof(q_near) options:MTLResourceStorageModeShared];
            id<MTLBuffer> br = [dev newBufferWithBytes:q_red length:sizeof(q_red) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bg = [dev newBufferWithBytes:q_grn length:sizeof(q_grn) options:MTLResourceStorageModeShared];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.1, 0.1, 0.15, 1.0);
            rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 0.5;
            rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 10;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            // Left half: stencil==10 passes, z=0.2 < 0.5 passes -> IncrWrap -> 11
            [enc setScissorRect:(MTLScissorRect){0, 0, 32, 64}];
            [enc setDepthStencilState:s_op]; [enc setStencilReferenceValue:10];
            [enc setVertexBuffer:bn offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            // Right half: stencil==9 fails -> DecrWrap -> 9
            [enc setScissorRect:(MTLScissorRect){32, 0, 32, 64}];
            [enc setStencilReferenceValue:9];
            [enc setVertexBuffer:bf offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            // Check stencil==11 (left -> red) and stencil==9 (right -> green)
            [enc setScissorRect:(MTLScissorRect){0, 0, 64, 64}];
            [enc setDepthStencilState:s_chk];
            [enc setStencilReferenceValue:11]; [enc setVertexBuffer:br offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setStencilReferenceValue:9];  [enc setVertexBuffer:bg offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "332_rp_stencil_fail_vs_zfail_ops", rt, W, H);
        }
    }

    // ---- 333: 3-MRT with 3 different writeMasks ----
    if (WANT11("333_rp_mrt_3_diff_write_masks")) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_wmask_w11"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rpd.colorAttachments[0].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskGreen;
        rpd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm; rpd.colorAttachments[1].writeMask = MTLColorWriteMaskGreen | MTLColorWriteMaskBlue;
        rpd.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm; rpd.colorAttachments[2].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskBlue;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_mrt3_combine_w11", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (t0 && t1 && t2 && rt && p1 && p2 && smp) {
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = t0; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore; rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 1);
            rp1.colorAttachments[1].texture = t1; rp1.colorAttachments[1].loadAction = MTLLoadActionClear; rp1.colorAttachments[1].storeAction = MTLStoreActionStore; rp1.colorAttachments[1].clearColor = MTLClearColorMake(0.2, 0.3, 0.1, 1);
            rp1.colorAttachments[2].texture = t2; rp1.colorAttachments[2].loadAction = MTLLoadActionClear; rp1.colorAttachments[2].storeAction = MTLStoreActionStore; rp1.colorAttachments[2].clearColor = MTLClearColorMake(0.3, 0.1, 0.2, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:t0 atIndex:0]; [e2 setFragmentTexture:t1 atIndex:1]; [e2 setFragmentTexture:t2 atIndex:2]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "333_rp_mrt_3_diff_write_masks", rt, W, H);
        }
    }

    // ---- 334: Multi-stream vertex buffers (per-vertex, stepRate=1, stepRate=2) ----
    if (WANT11("334_vtx_multi_stream_step_rates")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8;  vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8;  vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_multi_stream_w11", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            float q[12] = {-0.125f,-0.125f, 0.125f,-0.125f, 0.125f,0.125f, -0.125f,-0.125f, 0.125f,0.125f, -0.125f,0.125f};
            float offs[8] = {-0.5f,-0.5f, 0.5f,-0.5f, -0.5f,0.5f, 0.5f,0.5f};
            float cols[8] = {0.9f,0.25f,0.2f,1.0f,  0.2f,0.85f,0.35f,1.0f};
            id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [enc setRenderPipelineState:pso];
            [enc setVertexBuffer:b0 offset:0 atIndex:0]; [enc setVertexBuffer:b1 offset:0 atIndex:1]; [enc setVertexBuffer:b2 offset:0 atIndex:2];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "334_vtx_multi_stream_step_rates", rt, W, H);
        }
    }

    // ---- 335: Line & LineStrip primitives ----
    if (WANT11("335_vtx_line_list_and_line_strip")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            typedef struct { float p[4]; float c[4]; } MV;
            // Exact pixel-center horizontal & vertical lines (y = -0.5 + 1/64, x = 0.0 + 1/64)
            MV lines[4] = {
                {{-0.75f, -0.484375f, 0, 1}, {0.95f, 0.2f, 0.2f, 1}}, {{0.75f, -0.484375f, 0, 1}, {0.95f, 0.2f, 0.2f, 1}},
                {{-0.484375f, -0.75f, 0, 1}, {0.2f, 0.95f, 0.3f, 1}}, {{-0.484375f, 0.75f, 0, 1}, {0.2f, 0.95f, 0.3f, 1}},
            };
            MV strip[3] = {
                {{0.015625f, 0.484375f, 0, 1}, {0.2f, 0.5f, 0.95f, 1}},
                {{0.734375f, 0.484375f, 0, 1}, {0.2f, 0.5f, 0.95f, 1}},
                {{0.734375f, -0.234375f, 0, 1}, {0.95f, 0.85f, 0.2f, 1}},
            };
            id<MTLBuffer> bl = [dev newBufferWithBytes:lines length:sizeof(lines) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bs = [dev newBufferWithBytes:strip length:sizeof(strip) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [enc setRenderPipelineState:pso];
            [enc setVertexBuffer:bl offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4];
            [enc setVertexBuffer:bs offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "335_vtx_line_list_and_line_strip", rt, W, H);
        }
    }

    // ---- 336: Depth write Pass 1 -> read-only depth sample Pass 2 ----
    if (WANT11("336_rp_depth_readonly_sample_rt")) {
        id<MTLTexture> dp = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_shadow_depth_w9"];
        rpd1.fragmentFunction = nil;
        rpd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_depth_ro_sample_w11", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (dp && rt && p1 && dss && p2 && smp) {
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.depthAttachment.texture = dp; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionStore; rp1.depthAttachment.clearDepth = 0.85;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:p1]; [e1 setDepthStencilState:dss];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:dp atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "336_rp_depth_readonly_sample_rt", rt, W, H);
        }
    }

    // ---- 337: simd_shuffle_up / down ----
    if (WANT11("337_comp_simd_shuffle_up_down")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_shuf_ud_w11"] error:&err];
        id<MTLBuffer> outb = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        if (cps && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps]; [enc setBuffer:outb offset:0 atIndex:0];
            [enc dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "337_comp_simd_shuffle_up_down", outb, 32);
        }
    }

    // ---- 338: Floating-point SIMD prefix scan ----
    if (WANT11("338_comp_simd_prefix_f32_scan")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_f32_scan_w11"] error:&err];
        id<MTLBuffer> outb = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        if (cps && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps]; [enc setBuffer:outb offset:0 atIndex:0];
            [enc dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "338_comp_simd_prefix_f32_scan", outb, 32);
        }
    }

    // ---- 339: Signed atomic_int add / sub / exchange ----
    if (WANT11("339_comp_atomic_i32_add_sub_exch")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_atomic_i32_w11"] error:&err];
        int32_t init[34]; init[0] = 100; init[1] = 200;
        for (int i = 0; i < 32; ++i) init[2 + i] = i * 5 - 50;
        id<MTLBuffer> stb = [dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        if (cps && stb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps]; [enc setBuffer:stb offset:0 atIndex:0]; [enc setBuffer:outb offset:0 atIndex:1];
            [enc dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            uint32_t comb[66];
            memcpy(comb, stb.contents, 34 * 4); memcpy(comb + 34, outb.contents, 32 * 4);
            id<MTLBuffer> cbout = [dev newBufferWithBytes:comb length:sizeof(comb) options:MTLResourceStorageModeShared];
            dump_buf_u32(out_dir, "339_comp_atomic_i32_add_sub_exch", cbout, 66);
        }
    }

    // ---- 340: 2D threadgroup float tile[10][10] Laplace stencil ----
    if (WANT11("340_comp_tg_2d_array_stencil5")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_tg_2d_stencil_w11"] error:&err];
        float in_f[64];
        for (int i = 0; i < 64; ++i) in_f[i] = (float)((i * 7 + 3) % 19) * 0.25f;
        id<MTLBuffer> inb = [dev newBufferWithBytes:in_f length:sizeof(in_f) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        if (cps && inb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps]; [enc setBuffer:inb offset:0 atIndex:0]; [enc setBuffer:outb offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "340_comp_tg_2d_array_stencil5", outb, 64);
        }
    }

    // ---- 341: 64-bit comparisons, sext, ashr, select ----
    if (WANT11("341_comp_int64_div_mod_cmp_sext")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_int64_cmp_ashr_w11"] error:&err];
        int32_t in_s[32];
        for (int i = 0; i < 32; ++i) in_s[i] = (i * 13 - 200);
        id<MTLBuffer> inb = [dev newBufferWithBytes:in_s length:sizeof(in_s) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        if (cps && inb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps]; [enc setBuffer:inb offset:0 atIndex:0]; [enc setBuffer:outb offset:0 atIndex:1];
            [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "341_comp_int64_div_mod_cmp_sext", outb, 32);
        }
    }

    // ---- 342: clz, ctz, popcount, reverse_bits on ushort & uchar ----
    if (WANT11("342_comp_ctz_clz_popcount_i16")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_subword_bitops_w11"] error:&err];
        uint32_t in_u[16];
        for (uint32_t i = 0; i < 16; ++i) in_u[i] = (i == 0) ? 0u : ((i * 0x1357u) ^ 0xA501u);
        id<MTLBuffer> inb = [dev newBufferWithBytes:in_u length:sizeof(in_u) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        if (cps && inb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps]; [enc setBuffer:inb offset:0 atIndex:0]; [enc setBuffer:outb offset:0 atIndex:1];
            [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "342_comp_ctz_clz_popcount_i16", outb, 16);
        }
    }

    // ---- 343: rotate on uint, ushort, uchar ----
    if (WANT11("343_comp_rotate_u32_u16_u8")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_rotate_all_w11"] error:&err];
        uint32_t in_u[16];
        for (uint32_t i = 0; i < 16; ++i) in_u[i] = 0x12345678u ^ (i * 0x9E3779B9u);
        id<MTLBuffer> inb = [dev newBufferWithBytes:in_u length:sizeof(in_u) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        if (cps && inb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps]; [enc setBuffer:inb offset:0 atIndex:0]; [enc setBuffer:outb offset:0 atIndex:1];
            [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "343_comp_rotate_u32_u16_u8", outb, 16);
        }
    }

    // ---- 344: Compute pack/unpack unorm4x8 & snorm4x8 ----
    if (WANT11("344_comp_float_pack_unorm4x8_all")) {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_pack_4x8_w11"] error:&err];
        float in_v[16 * 4];
        for (int i = 0; i < 16; ++i) {
            in_v[i*4+0] = (float)i / 15.0f; in_v[i*4+1] = 1.0f - (float)i / 15.0f;
            in_v[i*4+2] = 0.25f + (float)(i & 3) * 0.2f; in_v[i*4+3] = 0.8f;
        }
        id<MTLBuffer> inb = [dev newBufferWithBytes:in_v length:sizeof(in_v) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        if (cps && inb && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps]; [enc setBuffer:inb offset:0 atIndex:0]; [enc setBuffer:outb offset:0 atIndex:1];
            [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "344_comp_float_pack_unorm4x8_all", outb, 32);
        }
    }

    // ---- 345: Compute write 3 slices of RGBA16Float 2DArray ----
    if (WANT11("345_comp_tex2d_array_rw_rgba16f")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:32 height:32 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_write_2da_f16_w11"] error:&err];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_2da_slices_w9", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (arr && rt && cps && pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:arr atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(4, 4, 3) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:arr atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "345_comp_tex2d_array_rw_rgba16f", rt, W, H);
        }
    }

    // ---- 346: Compute write RGBA8Unorm texture3d ----
    if (WANT11("346_comp_tex3d_rw_rgba8unorm")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_write_tex3d_w11"] error:&err];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_tex3d_w11", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (t3d && rt && cps && pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:t3d atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(2, 2, 2) threadsPerThreadgroup:MTLSizeMake(4, 4, 4)];
            [ce endEncoding];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:t3d atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "346_comp_tex3d_rw_rgba8unorm", rt, W, H);
        }
    }

    // ---- 347: Compute function constants (bool, int, uint, float + is_defined) ----
    if (WANT11("347_comp_fc_int_float_bool_all")) {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool fb = true; int32_t fi = -25; uint32_t fu = 77; float ff = 3.5f;
        [fcv setConstantValue:&fb type:MTLDataTypeBool atIndex:20];
        [fcv setConstantValue:&fi type:MTLDataTypeInt atIndex:21];
        [fcv setConstantValue:&fu type:MTLDataTypeUInt atIndex:22];
        [fcv setConstantValue:&ff type:MTLDataTypeFloat atIndex:23];
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_fc_all_w11" constantValues:fcv error:&err];
        id<MTLComputePipelineState> cps = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
        id<MTLBuffer> outb = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        if (cps && outb) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps]; [enc setBuffer:outb offset:0 atIndex:0];
            [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "347_comp_fc_int_float_bool_all", outb, 16);
        }
    }

    // ---- 348: E2E Compute Raytracer ----
    if (WANT11("348_e2e_raytrace_spheres_compute")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_raytrace_w11"] error:&err];
        if (rt && cps) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:rt atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(W / 8, H / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "348_e2e_raytrace_spheres_compute", rt, W, H);
        }
    }

    #undef WANT11
}
