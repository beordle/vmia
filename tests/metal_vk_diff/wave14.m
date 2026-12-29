// Wave 14 Metal-to-Vulkan differential tests (429..468, +40 tests -> 480 total)
static void run_wave14_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir, const char *filter) {
    NSError *err = nil;
    typedef struct { float p[4]; float c[4]; } TriVert;
#define WANT14(name) (!filter || strstr(name, filter) != NULL)

    // ---- 429: Vector rotate, extract_bits, insert_bits in fragment ----
    if (WANT14("429_frag_vec_rotate_and_bitfield")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_vec_rot_bf_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "429_frag_vec_rotate_and_bitfield", rt, W, H);
        }
    }

    // ---- 430: half2x2, half3x3, half4x4, half3x2 matrix ops & transpose ----
    if (WANT14("430_frag_half4_matrix_ops")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_half_mats_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "430_frag_half4_matrix_ops", rt, W, H);
        }
    }

    // ---- 431: max3, min3, median3 on float, float4, int, uint, half ----
    if (WANT14("431_frag_fmax3_fmin3_fmedian3")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_minmax_med3_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "431_frag_fmax3_fmin3_fmedian3", rt, W, H);
        }
    }

    // ---- 432: mulhi, mul24, mad24 on signed & unsigned scalar & vector ----
    if (WANT14("432_frag_mulhi_mul24_mad24_vec")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_mulhi_24_vec_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "432_frag_mulhi_mul24_mad24_vec", rt, W, H);
        }
    }

    // ---- 433: short4, ushort4, char4, uchar4 arithmetic & select ----
    if (WANT14("433_frag_short_ushort_vec_arith")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_subword_vec4_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "433_frag_short_ushort_vec_arith", rt, W, H);
        }
    }

    // ---- 434: Unaligned fragment SSBO byte offsets + setFragmentBufferOffset ----
    if (WANT14("434_frag_ssbo_unaligned_byte_offset")) {
        float data[128];
        for (int i = 0; i < 128; ++i) data[i] = (float)((i * 37 + 11) & 255) / 255.0f;
        id<MTLBuffer> sb = [dev newBufferWithBytes:data length:sizeof(data) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_unaligned_buf_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (sb && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso];
            NSUInteger offs[4] = { 12, 64, 260, 276 };
            for (int q = 0; q < 4; ++q) {
                MTLScissorRect sc = { (NSUInteger)((q & 1) * 32), (NSUInteger)((q >> 1) * 32), 32, 32 };
                [e setScissorRect:sc];
                if (q == 0) [e setFragmentBuffer:sb offset:offs[q] atIndex:0];
                else [e setFragmentBufferOffset:offs[q] atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "434_frag_ssbo_unaligned_byte_offset", rt, W, H);
        }
    }

    // ---- 435: Nested UBO struct with dynamic indexing ----
    if (WANT14("435_frag_ubo_nested_array_dyn_idx")) {
        struct {
            float colors[4][4];
            int32_t weights[4];
            float tints[4][3];
        } u = {
            .colors = { {0.9f, 0.2f, 0.1f, 1}, {0.2f, 0.9f, 0.2f, 1}, {0.1f, 0.3f, 0.9f, 1}, {0.9f, 0.8f, 0.1f, 1} },
            .weights = { 40, 60, 80, 100 },
            .tints = { {0.2f, 0.5f, 0.1f}, {0.6f, 0.1f, 0.4f}, {0.1f, 0.7f, 0.8f}, {0.8f, 0.4f, 0.2f} },
        };
        id<MTLBuffer> ub = [dev newBufferWithBytes:&u length:sizeof(u) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_nested_ubo_dyn_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (ub && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentBuffer:ub offset:0 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "435_frag_ubo_nested_array_dyn_idx", rt, W, H);
        }
    }

    // ---- 436: noinline helper with thread reference out-params ----
    if (WANT14("436_frag_helper_out_ref_params")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_helper_ref_out_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "436_frag_helper_out_ref_params", rt, W, H);
        }
    }

    // ---- 437: Fragment discard with conditional SSBO atomic write ----
    if (WANT14("437_frag_discard_early_vs_ssbo_write")) {
        uint32_t zero = 0;
        id<MTLBuffer> cnt = [dev newBufferWithBytes:&zero length:4 options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_discard_ssbo_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (cnt && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.1, 0.2, 0.3, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentBuffer:cnt offset:0 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "437_frag_discard_early_vs_ssbo_write", rt, W, H);
        }
    }

    // ---- 438: Point sprites with [[point_size]] and [[point_coord]] ----
    if (WANT14("438_frag_point_coord_sprite_render")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_point_sprite_w14", @"fs_point_sprite_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1)];
            [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "438_frag_point_coord_sprite_render", rt, W, H);
        }
    }

    // ---- 439: texture2d.gather all 4 components with ConstOffset ----
    if (WANT14("439_tex_2d_gather_r_g_b_a_offset")) {
        id<MTLTexture> tex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = (y * 16 + x) * 4;
            px[i+0] = (uint8_t)(x * 16); px[i+1] = (uint8_t)(y * 16);
            px[i+2] = (uint8_t)(((x + y) * 8) & 255); px[i+3] = (uint8_t)(((x ^ y) * 16) & 255);
        }
        [tex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_gather_rgba_off_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (tex && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:tex atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "439_tex_2d_gather_r_g_b_a_offset", rt, W, H);
        }
    }

    // ---- 440: texture2d_array<uint> compute write + fragment read ----
    if (WANT14("440_tex_2d_array_read_write_compute_uint")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Uint;
        td.width = 16; td.height = 16; td.arrayLength = 3;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_write_2da_uint_w14"] error:&err];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_2da_uint_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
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
            dump_tex2d_rgba8(out_dir, "440_tex_2d_array_read_write_compute_uint", rt, W, H);
        }
    }

    // ---- 441: texture3d.sample with gradient3d + ConstOffset ----
    if (WANT14("441_tex_3d_sample_grad_offset")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 3;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        for (int lv = 0; lv < 3; ++lv) {
            int s = 8 >> lv;
            uint8_t px[8*8*8*4];
            for (int z = 0; z < s; ++z) for (int y = 0; y < s; ++y) for (int x = 0; x < s; ++x) {
                int i = ((z * s + y) * s + x) * 4;
                px[i+0] = (uint8_t)((x * 255) / (s > 1 ? s - 1 : 1));
                px[i+1] = (uint8_t)((y * 255) / (s > 1 ? s - 1 : 1));
                px[i+2] = (uint8_t)((z * 255) / (s > 1 ? s - 1 : 1));
                px[i+3] = 255;
            }
            [t3 replaceRegion:MTLRegionMake3D(0, 0, 0, s, s, s) mipmapLevel:lv slice:0 withBytes:px bytesPerRow:s*4 bytesPerImage:s*s*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterLinear;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge; sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_3d_grad_off_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (t3 && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:t3 atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "441_tex_3d_sample_grad_offset", rt, W, H);
        }
    }

    // ---- 442: texture2d.sample with bias + ConstOffset ----
    if (WANT14("442_tex_2d_sample_bias_and_offset")) {
        id<MTLTexture> tex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 4, 1);
        uint8_t cols[4][4] = { {230, 40, 40, 255}, {40, 230, 40, 255}, {40, 80, 230, 255}, {230, 210, 40, 255} };
        for (int lv = 0; lv < 4; ++lv) {
            int s = 16 >> lv;
            uint8_t px[16*16*4];
            for (int i = 0; i < s*s; ++i) memcpy(px + i*4, cols[lv], 4);
            [tex replaceRegion:MTLRegionMake2D(0, 0, s, s) mipmapLevel:lv withBytes:px bytesPerRow:s*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_2d_bias_off_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (tex && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:tex atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "442_tex_2d_sample_bias_and_offset", rt, W, H);
        }
    }

    // ---- 443: texture1d<float> sample + get_width + get_num_mip_levels ----
    if (WANT14("443_tex_1d_sample_and_query")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td];
        uint8_t px[32 * 4];
        for (int x = 0; x < 32; ++x) {
            px[x*4+0] = (uint8_t)(x * 8); px[x*4+1] = (uint8_t)(255 - x * 8); px[x*4+2] = (uint8_t)((x * 13) & 255); px[x*4+3] = 255;
        }
        [t1 replaceRegion:MTLRegionMake1D(0, 32) mipmapLevel:0 withBytes:px bytesPerRow:0];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_tex1d_sample_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (t1 && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:t1 atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "443_tex_1d_sample_and_query", rt, W, H);
        }
    }

    // ---- 444: texturecube<float> explicit mip levels 0..3 + get_num_mip_levels ----
    if (WANT14("444_tex_cube_mip_lod")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t mcol[4][4] = { {240, 50, 50, 255}, {50, 240, 50, 255}, {50, 90, 240, 255}, {240, 220, 50, 255} };
        for (int lv = 0; lv < 4; ++lv) {
            int s = 16 >> lv;
            uint8_t px[16*16*4];
            for (int f = 0; f < 6; ++f) {
                for (int i = 0; i < s*s; ++i) {
                    px[i*4+0] = (uint8_t)((mcol[lv][0] + f * 15) & 255);
                    px[i*4+1] = (uint8_t)((mcol[lv][1] + f * 10) & 255);
                    px[i*4+2] = mcol[lv][2];
                    px[i*4+3] = 255;
                }
                [tc replaceRegion:MTLRegionMake2D(0, 0, s, s) mipmapLevel:lv slice:f withBytes:px bytesPerRow:s*4 bytesPerImage:s*s*4];
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_cube_mip_lod_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (tc && smp && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:tc atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "444_tex_cube_mip_lod", rt, W, H);
        }
    }

    // ---- 445: RGBA16Float blend + read & tonemap ----
    if (WANT14("445_tex_rgba16float_blend_and_read")) {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_hdr_emit_w14"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_hdr_tonemap_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> hdr = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt  = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        float t1[4] = { 1.5f, 0.4f, 0.2f, 0.8f };
        float t2[4] = { 0.3f, 1.8f, 0.9f, 0.6f };
        if (p1 && p2 && hdr && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(hdr, 0.1, 0.1, 0.1, 1)];
            [e1 setRenderPipelineState:p1];
            [e1 setFragmentBytes:t1 length:16 atIndex:0]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e1 setFragmentBytes:t2 length:16 atIndex:0]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:hdr atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "445_tex_rgba16float_blend_and_read", rt, W, H);
        }
    }

    // ---- 446: R16Uint & RG16Sint render targets + fragment read ----
    if (WANT14("446_tex_r16uint_rg16sint_rt_read")) {
        id<MTLRenderPipelineState> pu = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_r16u_w14", MTLPixelFormatR16Uint, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> ps = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_rg16s_w14", MTLPixelFormatRG16Sint, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> pv = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_read_r16u_rg16s_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> tu = make_tex2d(dev, MTLPixelFormatR16Uint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> ts = make_tex2d(dev, MTLPixelFormatRG16Sint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pu && ps && pv && tu && ts && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(tu, 0, 0, 0, 0)];
            [e1 setRenderPipelineState:pu]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ts, 0, 0, 0, 0)];
            [e2 setRenderPipelineState:ps]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            id<MTLRenderCommandEncoder> e3 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e3 setRenderPipelineState:pv]; [e3 setFragmentTexture:tu atIndex:0]; [e3 setFragmentTexture:ts atIndex:1];
            [e3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e3 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "446_tex_r16uint_rg16sint_rt_read", rt, W, H);
        }
    }

    // ---- 447: RG11B10Float RT write + sample ----
    if (WANT14("447_tex_r11g11b10float_rt_sample")) {
        id<MTLRenderPipelineState> pw = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_packed_hdr_w14", MTLPixelFormatRG11B10Float, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> ps = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_tex2d_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> t11 = make_tex2d(dev, MTLPixelFormatRG11B10Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt  = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pw && ps && t11 && rt && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t11, 0, 0, 0, 1)];
            [e1 setRenderPipelineState:pw]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:ps]; [e2 setFragmentTexture:t11 atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "447_tex_r11g11b10float_rt_sample", rt, W, H);
        }
    }

    // ---- 448: RGB10A2Unorm RT write + sample ----
    if (WANT14("448_tex_rgb10a2unorm_rt_sample")) {
        id<MTLRenderPipelineState> pw = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_packed_hdr_w14", MTLPixelFormatRGB10A2Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> ps = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_tex2d_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> t10 = make_tex2d(dev, MTLPixelFormatRGB10A2Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt  = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pw && ps && t10 && rt && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t10, 0, 0, 0, 1)];
            [e1 setRenderPipelineState:pw]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:ps]; [e2 setFragmentTexture:t10 atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "448_tex_rgb10a2unorm_rt_sample", rt, W, H);
        }
    }

    // ---- 449: Blit copyFromTexture sub-region across different mip & slice ----
    if (WANT14("449_blit_copy_tex2d_to_tex2d_mip_slice")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 64; td.height = 64; td.arrayLength = 2; td.mipmapLevelCount = 2;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td];
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, 1, 1);
        uint8_t s0[32*32*4], s1[32*32*4], bg[64*64*4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            int i = (y*32+x)*4;
            s0[i+0] = (uint8_t)(x*8); s0[i+1] = 40; s0[i+2] = (uint8_t)(y*8); s0[i+3] = 255;
            s1[i+0] = 40; s1[i+1] = (uint8_t)(x*8); s1[i+2] = (uint8_t)(255 - y*8); s1[i+3] = 255;
        }
        for (int i = 0; i < 64*64; ++i) { bg[i*4+0]=20; bg[i*4+1]=20; bg[i*4+2]=30; bg[i*4+3]=255; }
        [src replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:1 slice:0 withBytes:s0 bytesPerRow:32*4 bytesPerImage:32*32*4];
        [src replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:1 slice:1 withBytes:s1 bytesPerRow:32*4 bytesPerImage:32*32*4];
        [dst replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:bg bytesPerRow:64*4];
        if (src && dst) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromTexture:src sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(4, 4, 0) sourceSize:MTLSizeMake(24, 24, 1)
                      toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(4, 4, 0)];
            [be copyFromTexture:src sourceSlice:1 sourceLevel:1 sourceOrigin:MTLOriginMake(4, 4, 0) sourceSize:MTLSizeMake(24, 24, 1)
                      toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(36, 36, 0)];
            [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "449_blit_copy_tex2d_to_tex2d_mip_slice", dst, W, H);
        }
    }

    // ---- 450: Blit copyFromBuffer chain with non-zero offsets ----
    if (WANT14("450_blit_copy_buf_to_buf_chain")) {
        uint32_t init[32];
        for (uint32_t i = 0; i < 32; ++i) init[i] = 0x1000u + i * 17u;
        id<MTLBuffer> b0 = [dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:sizeof(init) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithLength:sizeof(init) options:MTLResourceStorageModeShared];
        memset(b1.contents, 0, sizeof(init)); memset(b2.contents, 0, sizeof(init));
        if (b0 && b1 && b2) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromBuffer:b0 sourceOffset:16 toBuffer:b1 destinationOffset:0 size:64];
            [be copyFromBuffer:b0 sourceOffset:80 toBuffer:b1 destinationOffset:64 size:48];
            [be copyFromBuffer:b1 sourceOffset:8  toBuffer:b2 destinationOffset:16 size:96];
            [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "450_blit_copy_buf_to_buf_chain", b2.contents, 32 * 4, "u32");
        }
    }

    // ---- 451: Vertex formats Half2, Half4, UChar4Normalized, Short2Normalized ----
    if (WANT14("451_vtx_format_half2_half4_uchar4norm")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatHalf2;            vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatHalf4;            vd.attributes[1].offset = 4;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUChar4Normalized; vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatShort2Normalized; vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.layouts[0].stride = 20;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fmt_half_norm_w14", @"fs_vcol_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        struct __attribute__((packed)) V451 { uint16_t px, py; uint16_t r, g, b, a; uint8_t tr, tg, tb, ta; int16_t ox, oy; };
        struct V451 vs[6] = {
            { f32_to_f16(-0.75f), f32_to_f16(-0.75f), f32_to_f16(1.0f), f32_to_f16(0.1f), f32_to_f16(0.1f), f32_to_f16(1.0f), 20, 200, 255, 255, 16384, -8192 },
            { f32_to_f16( 0.75f), f32_to_f16(-0.75f), f32_to_f16(0.1f), f32_to_f16(1.0f), f32_to_f16(0.2f), f32_to_f16(1.0f), 255, 40, 128, 255, -8192, 16384 },
            { f32_to_f16( 0.75f), f32_to_f16( 0.75f), f32_to_f16(0.2f), f32_to_f16(0.2f), f32_to_f16(1.0f), f32_to_f16(1.0f), 200, 240, 30, 255, 0, -16384 },
            { f32_to_f16(-0.75f), f32_to_f16(-0.75f), f32_to_f16(1.0f), f32_to_f16(0.1f), f32_to_f16(0.1f), f32_to_f16(1.0f), 20, 200, 255, 255, 16384, -8192 },
            { f32_to_f16( 0.75f), f32_to_f16( 0.75f), f32_to_f16(0.2f), f32_to_f16(0.2f), f32_to_f16(1.0f), f32_to_f16(1.0f), 200, 240, 30, 255, 0, -16384 },
            { f32_to_f16(-0.75f), f32_to_f16( 0.75f), f32_to_f16(0.9f), f32_to_f16(0.8f), f32_to_f16(0.2f), f32_to_f16(1.0f), 128, 60, 220, 255, 8192, 8192 },
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && vb && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1)];
            [e setRenderPipelineState:pso]; [e setVertexBuffer:vb offset:0 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "451_vtx_format_half2_half4_uchar4norm", rt, W, H);
        }
    }

    // ---- 452: Vertex formats UInt1010102Normalized & Int1010102Normalized ----
    if (WANT14("452_vtx_format_uint1010102_norm")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;                 vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUInt1010102Normalized;  vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatInt1010102Normalized;   vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = 16;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fmt_1010102_w14", @"fs_vcol_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        struct V452 { float x, y; uint32_t u10; uint32_t s10; };
#define PACK_U10(r, g, b, a) (((uint32_t)(r) & 1023u) | (((uint32_t)(g) & 1023u) << 10) | (((uint32_t)(b) & 1023u) << 20) | (((uint32_t)(a) & 3u) << 30))
#define PACK_S10(r, g, b, a) (((uint32_t)(int32_t)(r) & 1023u) | (((uint32_t)(int32_t)(g) & 1023u) << 10) | (((uint32_t)(int32_t)(b) & 1023u) << 20) | (((uint32_t)(int32_t)(a) & 3u) << 30))
        struct V452 vs[3] = {
            { -0.85f, -0.85f, PACK_U10(1023, 100, 200, 3), PACK_S10(400, -300, 200, 1) },
            {  0.85f, -0.85f, PACK_U10(100, 1023, 300, 3), PACK_S10(-400, 450, -200, 1) },
            {  0.00f,  0.85f, PACK_U10(200, 300, 1023, 3), PACK_S10(200, -200, 500, 1) },
        };
#undef PACK_U10
#undef PACK_S10
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && vb && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1)];
            [e setRenderPipelineState:pso]; [e setVertexBuffer:vb offset:0 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "452_vtx_format_uint1010102_norm", rt, W, H);
        }
    }

    // ---- 453: 3 vertex buffers: PerVertex + stepRate=1 + stepRate=2 + baseInstance ----
    if (WANT14("453_vtx_multi_buffer_step_rates")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8;  vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8;  vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_multi_step_w14", @"fs_vcol_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        float tri[6] = { -1.0f, -1.0f, 1.0f, -1.0f, 0.0f, 1.0f };
        float offs[6][2] = { {0,0}, {0,0}, {-0.55f,-0.55f}, {0.55f,-0.55f}, {-0.55f,0.55f}, {0.55f,0.55f} };
        float cols[4][4] = { {0.2f,0.2f,0.2f,1}, {0.95f,0.25f,0.2f,1}, {0.2f,0.9f,0.35f,1}, {0.2f,0.4f,0.95f,1} };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && b0 && b1 && b2 && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1)];
            [e setRenderPipelineState:pso];
            [e setVertexBuffer:b0 offset:0 atIndex:0]; [e setVertexBuffer:b1 offset:0 atIndex:1]; [e setVertexBuffer:b2 offset:0 atIndex:2];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4 baseInstance:2];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "453_vtx_multi_buffer_step_rates", rt, W, H);
        }
    }

    // ---- 454: Indexed u16 draw with baseVertex > 0, baseInstance > 0, instanceCount=4 ----
    if (WANT14("454_vtx_indexed_u16_base_vertex_inst")) {
        struct { float px, py, p0, p1; float r, g, b, a; } vs[5] = {
            { 0,0,0,0, 0,0,0,1 }, { 0,0,0,0, 0,0,0,1 },
            { -1,-1,0,0, 0.2f,0.8f,0.3f,1 }, { 1,-1,0,0, 0.3f,0.4f,0.95f,1 }, { 0,1,0,0, 0.9f,0.7f,0.1f,1 },
        };
        uint16_t idx[3] = { 0, 1, 2 };
        float ioff[6][4] = { {0,0,0,0}, {0,0,0,0}, {-0.5f,-0.5f,0,0}, {0.5f,-0.5f,0,0}, {-0.5f,0.5f,0,0}, {0.5f,0.5f,0,0} };
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithBytes:ioff length:sizeof(ioff) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_idx_base_vi_w14", @"fs_vcol_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (vb && ib && ob && pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1)];
            [e setRenderPipelineState:pso]; [e setVertexBuffer:vb offset:0 atIndex:0]; [e setVertexBuffer:ob offset:0 atIndex:1];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 instanceCount:4 baseVertex:2 baseInstance:2];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "454_vtx_indexed_u16_base_vertex_inst", rt, W, H);
        }
    }

    // ---- 455: Separate front/back stencil ops on CW vs CCW triangles ----
    if (WANT14("455_rp_front_back_separate_stencil")) {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *ds1 = [MTLDepthStencilDescriptor new];
        ds1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        ds1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
        ds1.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        ds1.backFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:ds1];
        MTLDepthStencilDescriptor *ds2 = [MTLDepthStencilDescriptor new];
        ds2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        ds2.backFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        id<MTLDepthStencilState> dss2 = [dev newDepthStencilStateWithDescriptor:ds2];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> st = make_tex2d(dev, MTLPixelFormatStencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        // Left triangle CCW (front -> inc 0->1), right triangle CW (back -> replace 3)
        TriVert tris[6] = {
            {{-0.9f,-0.8f,0,1},{0.2f,0.2f,0.2f,1}}, {{-0.1f,-0.8f,0,1},{0.2f,0.2f,0.2f,1}}, {{-0.5f, 0.8f,0,1},{0.2f,0.2f,0.2f,1}},
            {{ 0.1f,-0.8f,0,1},{0.2f,0.2f,0.2f,1}}, {{ 0.5f, 0.8f,0,1},{0.2f,0.2f,0.2f,1}}, {{ 0.9f,-0.8f,0,1},{0.2f,0.2f,0.2f,1}},
        };
        TriVert fs_g[6] = {
            {{-1,-1,0,1},{0.1f,0.9f,0.2f,1}}, {{1,-1,0,1},{0.1f,0.9f,0.2f,1}}, {{1,1,0,1},{0.1f,0.9f,0.2f,1}},
            {{-1,-1,0,1},{0.1f,0.9f,0.2f,1}}, {{1, 1,0,1},{0.1f,0.9f,0.2f,1}}, {{-1,1,0,1},{0.1f,0.9f,0.2f,1}},
        };
        TriVert fs_b[6] = {
            {{-1,-1,0,1},{0.2f,0.4f,0.95f,1}}, {{1,-1,0,1},{0.2f,0.4f,0.95f,1}}, {{1,1,0,1},{0.2f,0.4f,0.95f,1}},
            {{-1,-1,0,1},{0.2f,0.4f,0.95f,1}}, {{1, 1,0,1},{0.2f,0.4f,0.95f,1}}, {{-1,1,0,1},{0.2f,0.4f,0.95f,1}},
        };
        if (pso && dss1 && dss2 && rt && st) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1);
            rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear;
            rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:pso]; [e setFrontFacingWinding:MTLWindingCounterClockwise]; [e setCullMode:MTLCullModeNone];
            [e setDepthStencilState:dss1]; [e setStencilReferenceValue:3];
            [e setVertexBytes:tris length:sizeof(tris) atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e setDepthStencilState:dss2]; [e setStencilReferenceValue:1];
            [e setVertexBytes:fs_g length:sizeof(fs_g) atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e setStencilReferenceValue:3];
            [e setVertexBytes:fs_b length:sizeof(fs_b) atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "455_rp_front_back_separate_stencil", rt, W, H);
        }
    }

    // ---- 456: Depth bias with slopeScale resolving coplanar triangles ----
    if (WANT14("456_rp_depth_bias_slope_scale")) {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        TriVert base[6] = {
            {{-0.8f,-0.8f,0.3f,1},{0.15f,0.25f,0.85f,1}}, {{ 0.8f,-0.8f,0.7f,1},{0.15f,0.25f,0.85f,1}}, {{ 0.8f, 0.8f,0.7f,1},{0.15f,0.25f,0.85f,1}},
            {{-0.8f,-0.8f,0.3f,1},{0.15f,0.25f,0.85f,1}}, {{ 0.8f, 0.8f,0.7f,1},{0.15f,0.25f,0.85f,1}}, {{-0.8f, 0.8f,0.3f,1},{0.15f,0.25f,0.85f,1}},
        };
        TriVert decal[3] = {
            {{-0.5f,-0.5f,0.375f,1},{0.95f,0.85f,0.1f,1}}, {{ 0.5f,-0.5f,0.625f,1},{0.95f,0.85f,0.1f,1}}, {{ 0.0f, 0.5f,0.5f,1},{0.95f,0.85f,0.1f,1}},
        };
        if (pso && dss && rt && dt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1);
            rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:pso]; [e setDepthStencilState:dss];
            [e setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
            [e setVertexBytes:base length:sizeof(base) atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e setDepthBias:-4.0f slopeScale:-2.0f clamp:0.0f];
            [e setVertexBytes:decal length:sizeof(decal) atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "456_rp_depth_bias_slope_scale", rt, W, H);
        }
    }

    // ---- 457: BlendColor constant factor ----
    if (WANT14("457_rp_blend_color_constant_factor")) {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        TriVert q[6] = {
            {{-0.8f,-0.8f,0,1},{1.0f,0.9f,0.2f,1}}, {{ 0.8f,-0.8f,0,1},{1.0f,0.9f,0.2f,1}}, {{ 0.8f, 0.8f,0,1},{1.0f,0.9f,0.2f,1}},
            {{-0.8f,-0.8f,0,1},{1.0f,0.9f,0.2f,1}}, {{ 0.8f, 0.8f,0,1},{1.0f,0.9f,0.2f,1}}, {{-0.8f, 0.8f,0,1},{1.0f,0.9f,0.2f,1}},
        };
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.2, 0.4, 0.8, 1)];
            [e setRenderPipelineState:pso];
            [e setBlendColorRed:0.75f green:0.25f blue:0.5f alpha:1.0f];
            [e setVertexBytes:q length:sizeof(q) atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "457_rp_blend_color_constant_factor", rt, W, H);
        }
    }

    // ---- 458: Multiple scissor rects within one render pass ----
    if (WANT14("458_rp_scissor_per_draw_multi")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        float cs[4][4] = { {0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.3f,1}, {0.2f,0.4f,0.95f,1}, {0.95f,0.85f,0.15f,1} };
        MTLScissorRect scs[4] = { {4,4,28,28}, {32,4,28,28}, {4,32,28,28}, {18,18,28,28} };
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.08, 0.08, 0.12, 1)];
            [e setRenderPipelineState:pso];
            for (int i = 0; i < 4; ++i) {
                TriVert q[6] = {
                    {{-1,-1,0,1},{cs[i][0],cs[i][1],cs[i][2],1}}, {{1,-1,0,1},{cs[i][0],cs[i][1],cs[i][2],1}}, {{1,1,0,1},{cs[i][0],cs[i][1],cs[i][2],1}},
                    {{-1,-1,0,1},{cs[i][0],cs[i][1],cs[i][2],1}}, {{1, 1,0,1},{cs[i][0],cs[i][1],cs[i][2],1}}, {{-1,1,0,1},{cs[i][0],cs[i][1],cs[i][2],1}},
                };
                [e setScissorRect:scs[i]]; [e setVertexBytes:q length:sizeof(q) atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            }
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "458_rp_scissor_per_draw_multi", rt, W, H);
        }
    }

    // ---- 459: simd_prefix_inclusive/exclusive sum & product on float & int ----
    if (WANT14("459_comp_simd_prefix_inclusive_f32_i32")) {
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_prefix_all_w14"] error:&err];
        id<MTLBuffer> ob = [dev newBufferWithLength:32 * 8 * 4 options:MTLResourceStorageModeShared];
        if (cpso && ob) {
            memset(ob.contents, 0, 32 * 8 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setBuffer:ob offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)]; [ce endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "459_comp_simd_prefix_inclusive_f32_i32", ob.contents, 32 * 8 * 4, "u32");
        }
    }

    // ---- 460: simd_shuffle_rotate_up & simd_shuffle_rotate_down ----
    if (WANT14("460_comp_simd_shuffle_rotate_up_down")) {
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_rot_ud_w14"] error:&err];
        id<MTLBuffer> ob = [dev newBufferWithLength:32 * 4 * 4 options:MTLResourceStorageModeShared];
        if (cpso && ob) {
            memset(ob.contents, 0, 32 * 4 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setBuffer:ob offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)]; [ce endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "460_comp_simd_shuffle_rotate_up_down", ob.contents, 32 * 4 * 4, "u32");
        }
    }

    // ---- 461: Threadgroup atomic bitwise and/or/xor + exchange + CAS ----
    if (WANT14("461_comp_atomic_tg_bitwise_and_or_xor")) {
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_tg_atomic_bits_w14"] error:&err];
        id<MTLBuffer> ob = [dev newBufferWithLength:5 * 4 options:MTLResourceStorageModeShared];
        if (cpso && ob) {
            memset(ob.contents, 0, 5 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setBuffer:ob offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [ce endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "461_comp_atomic_tg_bitwise_and_or_xor", ob.contents, 5 * 4, "u32");
        }
    }

    // ---- 462: 64-bit ulong clz, ctz, popcount, reverse_bits, rotate ----
    if (WANT14("462_comp_int64_bitops_clz_ctz_popcnt")) {
        uint64_t inp[16] = {
            0x0000000000000001ULL, 0x8000000000000000ULL, 0x0000000100000000ULL, 0x0000000080000000ULL,
            0x0123456789ABCDEFULL, 0xFEDCBA9876543210ULL, 0x0000000000000000ULL, 0xFFFFFFFFFFFFFFFFULL,
            0x0000FF0000FF0000ULL, 0x000000000000F000ULL, 0x0000800000000000ULL, 0x55555555AAAAAAAAULL,
            0x0000000000000008ULL, 0x0010000000000000ULL, 0x13579BDF2468ACE0ULL, 0x8000000000000001ULL,
        };
        id<MTLBuffer> ib = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:16 * 6 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_int64_bitops_w14"] error:&err];
        if (ib && ob && cpso) {
            memset(ob.contents, 0, 16 * 6 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [ce endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "462_comp_int64_bitops_clz_ctz_popcnt", ob.contents, 16 * 6 * 4, "u32");
        }
    }

    // ---- 463: 64-bit signed & unsigned div & rem ----
    if (WANT14("463_comp_int64_div_rem_signed_unsigned")) {
        int64_t ins[32];
        uint64_t inu[32];
        for (int i = 0; i < 16; ++i) {
            ins[i*2+0] = ((i & 1) ? -1LL : 1LL) * (1000000000000LL + (int64_t)i * 98765432109LL);
            ins[i*2+1] = ((i & 2) ? -1LL : 1LL) * (1234567LL + (int64_t)i * 77777LL);
            inu[i*2+0] = 0x100000000000ULL + (uint64_t)i * 0x123456789BULL;
            inu[i*2+1] = 0x100003ULL + (uint64_t)i * 0x5555ULL;
        }
        id<MTLBuffer> bs = [dev newBufferWithBytes:ins length:sizeof(ins) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bu = [dev newBufferWithBytes:inu length:sizeof(inu) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:16 * 8 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_int64_divrem_w14"] error:&err];
        if (bs && bu && ob && cpso) {
            memset(ob.contents, 0, 16 * 8 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setBuffer:bs offset:0 atIndex:0]; [ce setBuffer:bu offset:0 atIndex:1]; [ce setBuffer:ob offset:0 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [ce endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "463_comp_int64_div_rem_signed_unsigned", ob.contents, 16 * 8 * 4, "u32");
        }
    }

    // ---- 464: Vector addsat, subsat, hadd, rhadd, absdiff ----
    if (WANT14("464_comp_vec_sat_arith_hadd_rhadd")) {
        int32_t ins[16 * 4];
        uint32_t inu[16 * 4];
        for (int i = 0; i < 8; ++i) {
            int base = i * 8;
            ins[base+0] = 2000000000 - i * 100000000; ins[base+1] = -2000000000 + i * 50000000;
            ins[base+2] = 100 + i * 33;               ins[base+3] = -500 - i * 71;
            ins[base+4] = 500000000 + i * 200000000;  ins[base+5] = -600000000 - i * 100000000;
            ins[base+6] = 201 + i * 17;               ins[base+7] = 300 - i * 91;
            inu[base+0] = 4000000000u - (uint32_t)i * 100000000u; inu[base+1] = 100u + (uint32_t)i * 25u;
            inu[base+2] = 0xFFFFFF00u;                inu[base+3] = 50u + (uint32_t)i * 10u;
            inu[base+4] = 500000000u + (uint32_t)i * 100000000u;  inu[base+5] = 200u + (uint32_t)i * 50u;
            inu[base+6] = 0x200u;                     inu[base+7] = 100u;
        }
        id<MTLBuffer> bs = [dev newBufferWithBytes:ins length:sizeof(ins) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bu = [dev newBufferWithBytes:inu length:sizeof(inu) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:8 * 8 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_vec_sat_hadd_w14"] error:&err];
        if (bs && bu && ob && cpso) {
            memset(ob.contents, 0, 8 * 8 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setBuffer:bs offset:0 atIndex:0]; [ce setBuffer:bu offset:0 atIndex:1]; [ce setBuffer:ob offset:0 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)]; [ce endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "464_comp_vec_sat_arith_hadd_rhadd", ob.contents, 8 * 8 * 4, "u32");
        }
    }

    // ---- 465: Mixed-alignment struct read/modify/write ----
    if (WANT14("465_comp_struct_packing_align_mix")) {
        struct MixAlignHostW14 {
            uint8_t tag; uint8_t pad0;
            int16_t s;
            uint16_t h; uint8_t pad1[10];
            float v[4];
            uint32_t pair[2];
            uint64_t big;
        };
        struct MixAlignHostW14 arr[8];
        memset(arr, 0, sizeof(arr));
        for (int i = 0; i < 8; ++i) {
            arr[i].tag = (uint8_t)(10 + i * 7);
            arr[i].s = (int16_t)(-300 + i * 95);
            arr[i].h = f32_to_f16(1.25f + (float)i * 0.5f);
            arr[i].v[0] = 0.5f + i * 0.1f; arr[i].v[1] = 1.0f + i * 0.2f; arr[i].v[2] = 0.25f + i * 0.3f;
            arr[i].pair[0] = 0x100u + (uint32_t)i * 19u; arr[i].pair[1] = 0x200u + (uint32_t)i * 31u;
            arr[i].big = 0x0102030405060708ULL + (uint64_t)i * 0x1111111111ULL;
        }
        id<MTLBuffer> ib = [dev newBufferWithBytes:arr length:sizeof(arr) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:8 * 4 * 4 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_mix_align_w14"] error:&err];
        if (ib && ob && cpso) {
            memset(ob.contents, 0, 8 * 4 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)]; [ce endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "465_comp_struct_packing_align_mix", ob.contents, 8 * 4 * 4, "u32");
        }
    }

    // ---- 466: 4-dispatch compute barrier chain ----
    if (WANT14("466_comp_multi_dispatch_barrier_chain")) {
        id<MTLComputePipelineState> c1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_chain1_gen_w14"] error:&err];
        id<MTLComputePipelineState> c2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_chain2_shift_w14"] error:&err];
        id<MTLComputePipelineState> c3 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_chain3_scale_w14"] error:&err];
        id<MTLComputePipelineState> c4 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_chain4_fold_w14"] error:&err];
        id<MTLBuffer> b0 = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        if (c1 && c2 && c3 && c4 && b0 && b1 && b2) {
            memset(b2.contents, 0, 32 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
            [e1 setComputePipelineState:c1]; [e1 setBuffer:b0 offset:0 atIndex:0];
            [e1 dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [e1 endEncoding];
            id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
            [e2 setComputePipelineState:c2]; [e2 setBuffer:b0 offset:0 atIndex:0]; [e2 setBuffer:b1 offset:0 atIndex:1];
            [e2 dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [e2 endEncoding];
            id<MTLComputeCommandEncoder> e3 = [cb computeCommandEncoder];
            [e3 setComputePipelineState:c3]; [e3 setBuffer:b1 offset:0 atIndex:0];
            [e3 dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [e3 endEncoding];
            id<MTLComputeCommandEncoder> e4 = [cb computeCommandEncoder];
            [e4 setComputePipelineState:c4]; [e4 setBuffer:b1 offset:0 atIndex:0]; [e4 setBuffer:b2 offset:0 atIndex:1];
            [e4 dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)]; [e4 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "466_comp_multi_dispatch_barrier_chain", b2.contents, 32 * 4, "u32");
        }
    }

    // ---- 467: Compute 3x3 box filter read tex0 -> write tex1 -> render sample ----
    if (WANT14("467_comp_tex2d_read_write_same_pass")) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> mid = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> rt  = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        uint8_t px[64*64*4];
        for (int y = 0; y < 64; ++y) for (int x = 0; x < 64; ++x) {
            int i = (y*64+x)*4;
            int chk = ((x >> 3) + (y >> 3)) & 1;
            px[i+0] = chk ? 240 : 30; px[i+1] = (uint8_t)(x * 4); px[i+2] = chk ? 40 : 220; px[i+3] = 255;
        }
        [src replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px bytesPerRow:W*4];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_box3x3_w14"] error:&err];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_tex2d_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (src && mid && rt && cpso && pso && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setTexture:src atIndex:0]; [ce setTexture:mid atIndex:1];
            [ce dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:mid atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "467_comp_tex2d_read_write_same_pass", rt, W, H);
        }
    }

    // ---- 468: E2E 3-pass MRT deferred lighting + compute vignette ----
    if (WANT14("468_e2e_mrt_deferred_pbr_lighting")) {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_gbuf_pbr_w14"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLRenderPipelineState> p2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w14", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLComputePipelineState> c3 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_vignette_w14"] error:&err];
        id<MTLTexture> alb = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> nrm = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> lit = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (p1 && p2 && c3 && alb && nrm && lit && out && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = alb; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[1].texture = nrm; rp1.colorAttachments[1].loadAction = MTLLoadActionClear; rp1.colorAttachments[1].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(lit, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:p2]; [e2 setFragmentTexture:alb atIndex:0]; [e2 setFragmentTexture:nrm atIndex:1]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:c3]; [ce setTexture:lit atIndex:0]; [ce setTexture:out atIndex:1];
            [ce dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "468_e2e_mrt_deferred_pbr_lighting", out, W, H);
        }
    }

#undef WANT14
}
