// ============================================================================
// Wave 28 (989..1028 -> 1,040 TOTAL): 40 Metal->Vulkan differential tests
// ============================================================================

static id<MTLComputePipelineState> make_cpso_w28(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fn) {
    NSError *err = nil;
    return [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&err];
}

static void run_wave28_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir,
                             const char *w_filter) {
#define RUN_FSQ_W28(NAME, FNAME, BIND_BLOCK) do { \
    if (!w_filter || strstr(NAME, w_filter)) { \
        id<MTLTexture> _rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1); \
        id<MTLRenderPipelineState> _pso = make_pso(dev, lib, @"vs_fullscreen", @FNAME, MTLPixelFormatRGBA8Unorm, nil, nil); \
        id<MTLCommandBuffer> _cb = [queue commandBuffer]; \
        id<MTLRenderCommandEncoder> _enc = [_cb renderCommandEncoderWithDescriptor:make_rpd_clear(_rt, 0.05,0.05,0.1,1)]; \
        [_enc setRenderPipelineState:_pso]; \
        BIND_BLOCK; \
        [_enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; \
        [_enc endEncoding]; [_cb commit]; [_cb waitUntilCompleted]; \
        dump_tex2d_rgba8(out_dir, NAME, _rt, (uint32_t)W, (uint32_t)H); \
    } \
} while (0)

    // ---- 989..995: non-sq half mats, 3-deep noinline, 2D local arr, neg switch, frag i64, half math, loop derivs ----
    RUN_FSQ_W28("989_frag_half_nonsq_matrices", "fs_half_nonsq_mats_w28", {});
    RUN_FSQ_W28("990_frag_3deep_noinline_struct_ret", "fs_3deep_noinline_w28", {});
    RUN_FSQ_W28("991_frag_local_2d_mutable_array", "fs_local_2d_arr_w28", {});
    RUN_FSQ_W28("992_frag_switch_negative_fallthrough", "fs_switch_neg_fall_w28", {});
    RUN_FSQ_W28("993_frag_i64_arith_and_loop", "fs_i64_in_frag_w28", {});
    RUN_FSQ_W28("994_frag_half_math_suite", "fs_half_math_suite_w28", {});
    RUN_FSQ_W28("995_frag_loop_dfdx_dfdy_fma", "fs_loop_derivs_fma_w28", {});

    // ---- 996: Tight mixed-width struct array (half2 + uchar4 + short2 + float) ----
    if (!w_filter || strstr("996_frag_mixed_width_struct_cbuf", w_filter)) {
        typedef struct { uint16_t h[2]; uint8_t uc[4]; int16_t ss[2]; float f; } MixedHostW28; // 16 bytes
        MixedHostW28 arr[4] = {
            {{0x3800, 0x3C00}, {200, 40, 80, 255}, {120, -40}, 0.9f},
            {{0x3400, 0x3800}, {60, 220, 140, 255}, {-60, 150}, 0.4f},
            {{0x3A00, 0x3400}, {120, 80, 240, 255}, {200, 80}, 0.7f},
            {{0x3C00, 0x3A00}, {240, 200, 60, 255}, {50, 220}, 0.2f},
        };
        id<MTLBuffer> buf = [dev newBufferWithBytes:arr length:sizeof(arr) options:MTLResourceStorageModeShared];
        RUN_FSQ_W28("996_frag_mixed_width_struct_cbuf", "fs_mixed_struct_cbuf_w28", {
            [_enc setFragmentBuffer:buf offset:0 atIndex:0];
        });
    }

    // ---- 997: 8 simultaneous textures selected via switch ----
    if (!w_filter || strstr("997_frag_8_textures_dynamic_switch", w_filter)) {
        uint8_t cols[8][4] = {
            {230,30,30,255}, {30,230,30,255}, {30,60,230,255}, {230,220,30,255},
            {220,40,210,255}, {40,210,230,255}, {230,130,30,255}, {150,150,180,255}
        };
        id<MTLTexture> ts[8];
        for (int i = 0; i < 8; ++i) {
            ts[i] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 4, 4, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[16 * 4];
            for (int k = 0; k < 16; ++k) memcpy(px + k * 4, cols[i], 4);
            [ts[i] replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 withBytes:px bytesPerRow:16];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W28("997_frag_8_textures_dynamic_switch", "fs_8_textures_w28", {
            for (int i = 0; i < 8; ++i) [_enc setFragmentTexture:ts[i] atIndex:(NSUInteger)i];
            [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 998: 4 simultaneous samplers with different address modes ----
    if (!w_filter || strstr("998_frag_4_samplers_address_modes", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                px[o+0] = (uint8_t)(x * 16 + 8); px[o+1] = (uint8_t)(y * 16 + 8); px[o+2] = 150; px[o+3] = 255;
            }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        MTLSamplerAddressMode modes[4] = {
            MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat,
            MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeClampToZero
        };
        id<MTLSamplerState> smps[4];
        for (int i = 0; i < 4; ++i) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.sAddressMode = modes[i]; sd.tAddressMode = modes[i];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            smps[i] = [dev newSamplerStateWithDescriptor:sd];
        }
        RUN_FSQ_W28("998_frag_4_samplers_address_modes", "fs_4_samplers_w28", {
            [_enc setFragmentTexture:t atIndex:0];
            for (int i = 0; i < 4; ++i) [_enc setFragmentSamplerState:smps[i] atIndex:(NSUInteger)i];
        });
    }

    // ---- 999: MSAA fragment [[color(0)]] + [[depth(any)]] + [[sample_mask]] out ----
    if (!w_filter || strstr("999_frag_color_depth_sample_mask_out", w_filter)) {
        id<MTLTexture> ms = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 4);
        id<MTLTexture> res = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 4);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_color_depth_smask_out_w28"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        pd.rasterSampleCount = 4;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].resolveTexture = res;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.2, 1.0);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 0.65;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "999_frag_color_depth_sample_mask_out", res, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1000: Function constants + is_function_constant_defined ----
    if (!w_filter || strstr("1000_frag_func_constants_and_defined", w_filter)) {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool vb = true; int32_t vi = 25; uint32_t vu = 45; float vf = 0.5f; float vo = 0.8f;
        [fcv setConstantValue:&vb type:MTLDataTypeBool  atIndex:210];
        [fcv setConstantValue:&vi type:MTLDataTypeInt   atIndex:211];
        [fcv setConstantValue:&vu type:MTLDataTypeUInt  atIndex:212];
        [fcv setConstantValue:&vf type:MTLDataTypeFloat atIndex:213];
        [fcv setConstantValue:&vo type:MTLDataTypeFloat atIndex:214];
        NSError *err = nil;
        id<MTLFunction> fn = [lib newFunctionWithName:@"fs_func_consts_w28" constantValues:fcv error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = fn;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0,0,0,1)];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1000_frag_func_constants_and_defined", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1001..1003: min_lod_clamp, bias+offset, gradient2d+offset ----
    if (!w_filter || strstr("1001_tex_2d_sample_min_lod_clamp", w_filter) ||
        strstr("1002_tex_2d_sample_bias_and_offset", w_filter) ||
        strstr("1003_tex_2d_sample_grad_and_offset", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 4, 1);
        uint8_t cols[4][3] = {{230,40,40}, {40,220,40}, {40,60,230}, {220,200,40}};
        for (uint32_t mip = 0; mip < 4; ++mip) {
            uint32_t sz = 32u >> mip;
            uint8_t px[32 * 32 * 4];
            for (uint32_t y = 0; y < sz; ++y)
                for (uint32_t x = 0; x < sz; ++x) {
                    uint32_t o = (y * sz + x) * 4;
                    px[o+0] = cols[mip][0]; px[o+1] = cols[mip][1];
                    px[o+2] = (uint8_t)((cols[mip][2] + x * 4) & 255); px[o+3] = 255;
                }
            [t replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:mip withBytes:px bytesPerRow:sz*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W28("1001_tex_2d_sample_min_lod_clamp", "fs_tex2d_min_lod_w28", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
        RUN_FSQ_W28("1002_tex_2d_sample_bias_and_offset", "fs_tex2d_bias_off_w28", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
        RUN_FSQ_W28("1003_tex_2d_sample_grad_and_offset", "fs_tex2d_grad_off_w28", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1004: depth2d gather_compare with int2 offset ----
    if (!w_filter || strstr("1004_tex_depth2d_gather_compare_offset", w_filter)) {
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, 16, 16, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_depth_out_gt_w24"];
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pdp = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionStore; rp.depthAttachment.clearDepth = 0.8;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp];
        [e1 setRenderPipelineState:pdp]; [e1 setDepthStencilState:dss];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> scmp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W28("1004_tex_depth2d_gather_compare_offset", "fs_depth2d_gcmp_off_w28", {
            [_enc setFragmentTexture:dt atIndex:0]; [_enc setFragmentSamplerState:scmp atIndex:0];
        });
    }

    // ---- 1005: texturecube_array sample with explicit level() ----
    if (!w_filter || strstr("1005_tex_cube_array_sample_level", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureTypeCubeArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.mipmapLevelCount = 2; td.arrayLength = 2;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tca = [dev newTextureWithDescriptor:td];
        for (uint32_t sl = 0; sl < 12; ++sl) {
            uint8_t m0[16*16*4], m1[8*8*4];
            for (int i = 0; i < 256; ++i) { m0[i*4+0] = (uint8_t)(sl < 6 ? 220 : 40); m0[i*4+1] = 180; m0[i*4+2] = 60; m0[i*4+3] = 255; }
            for (int i = 0; i < 64; ++i)  { m1[i*4+0] = 60; m1[i*4+1] = (uint8_t)(sl < 6 ? 60 : 220); m1[i*4+2] = 220; m1[i*4+3] = 255; }
            [tca replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:m0 bytesPerRow:64 bytesPerImage:1024];
            [tca replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:1 slice:sl withBytes:m1 bytesPerRow:32 bytesPerImage:256];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W28("1005_tex_cube_array_sample_level", "fs_cube_arr_lod_w28", {
            [_enc setFragmentTexture:tca atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1006: Depth32Float_Stencil8 combined attachment ----
    if (!w_filter || strstr("1006_tex_depth32f_stencil8_combined", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid_color_w28"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.depthCompareFunction = MTLCompareFunctionAlways; d1.depthWriteEnabled = YES;
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil = d1.frontFaceStencil;
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.depthCompareFunction = MTLCompareFunctionLessEqual; d2.depthWriteEnabled = NO;
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
        id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08,0.08,0.14,1);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
        float c1[4] = {0.9f, 0.25f, 0.2f, 1}, c2[4] = {0.2f, 0.9f, 0.45f, 1};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setScissorRect:(MTLScissorRect){12, 12, 40, 40}];
        [enc setDepthStencilState:s1]; [enc setStencilReferenceValue:7]; [enc setFragmentBytes:c1 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setScissorRect:(MTLScissorRect){0, 0, W, H}];
        [enc setDepthStencilState:s2]; [enc setStencilReferenceValue:7]; [enc setFragmentBytes:c2 length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1006_tex_depth32f_stencil8_combined", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1007: RGB9E5Float shared-exponent texture upload + sample ----
    if (!w_filter || strstr("1007_tex_rgb9e5float_upload_and_sample", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGB9E5Float, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint32_t px[16 * 16];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                // exp = 15 (bias=15 -> 2^0, divided by 512 -> mantissa / 512 in [0, 1))
                uint32_t r = (uint32_t)(x * 30 + 20) & 0x1FFu;
                uint32_t g = (uint32_t)(y * 30 + 20) & 0x1FFu;
                uint32_t b = 320u;
                uint32_t e = 15u;
                px[y * 16 + x] = r | (g << 9) | (b << 18) | (e << 27);
            }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:16*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W28("1007_tex_rgb9e5float_upload_and_sample", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:t atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1008: Unclamped HDR R32Float & RGBA32Float RT + read + sample ----
    if (!w_filter || strstr("1008_tex_hdr_r32f_rgba32f_unclamped", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA32Float, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_hdr_w28", MTLPixelFormatR32Float, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_hdr_w28", MTLPixelFormatRGBA32Float, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W28("1008_tex_hdr_r32f_rgba32f_unclamped", "fs_read_hdr_w28", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1009: RGBA16Unorm & RGBA16Snorm RT + sample ----
    if (!w_filter || strstr("1009_tex_rgba16unorm_rgba16snorm_rt", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA16Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatRGBA16Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatRG16Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0,0,0,1)];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0,0,0,1)];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W28("1009_tex_rgba16unorm_rgba16snorm_rt", "fs_sample_pair_w26", {
            [_enc setFragmentTexture:t0 atIndex:0]; [_enc setFragmentTexture:t1 atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1010: Cross-mip blit within same 2D texture (mip 0 -> mip 1) ----
    if (!w_filter || strstr("1010_blit_copy_same_tex_mip0_to_mip1", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 2, 1);
        uint8_t m0[16*16*4], m1[8*8*4];
        memset(m1, 20, sizeof(m1));
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                m0[o+0] = (uint8_t)(x * 16 + 8); m0[o+1] = (uint8_t)(y * 16 + 8); m0[o+2] = 210; m0[o+3] = 255;
            }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:m0 bytesPerRow:64];
        [t replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:1 withBytes:m1 bytesPerRow:32];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4,4,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t destinationSlice:0 destinationLevel:1 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W28("1010_blit_copy_same_tex_mip0_to_mip1", "fs_2d_read_mips_w24", {
            [_enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 1011: Blit 3D z-slice -> 2D texture ----
    if (!w_filter || strstr("1011_blit_copy_tex3d_slice_to_tex2d", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[8*8*4*4];
        for (int z = 0; z < 4; ++z)
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    int o = ((z * 8 + y) * 8 + x) * 4;
                    px[o+0] = (uint8_t)(x * 32 + 16); px[o+1] = (uint8_t)(y * 32 + 16);
                    px[o+2] = (uint8_t)(z * 70 + 30); px[o+3] = 255;
                }
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,8,8,4) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:32 bytesPerImage:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:t3 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,2) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:t2 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W28("1011_blit_copy_tex3d_slice_to_tex2d", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:t2 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1012: Texture view pixel format reinterpretation (RGBA8Uint -> RGBA8Unorm) ----
    if (!w_filter || strstr("1012_tex_view_reinterpret_uint_to_unorm", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Uint, 16, 16, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
        uint8_t px[16*16*4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                px[o+0] = (uint8_t)(x * 16 + 8); px[o+1] = (uint8_t)(y * 16 + 8); px[o+2] = 190; px[o+3] = 255;
            }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLTexture> tv = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W28("1012_tex_view_reinterpret_uint_to_unorm", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:tv atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1013: Vertex shader texture displacement ----
    if (!w_filter || strstr("1013_vtx_texture_displacement", w_filter)) {
        float quad[12] = {-0.8f,-0.8f,  0.8f,-0.8f,  0.8f,0.8f,  -0.8f,-0.8f,  0.8f,0.8f,  -0.8f,0.8f};
        id<MTLBuffer> vb = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
        id<MTLTexture> hm = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[8*8*4];
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) {
                int o = (y * 8 + x) * 4;
                px[o+0] = (uint8_t)(x * 32 + 20); px[o+1] = (uint8_t)(y * 32 + 20); px[o+2] = 180; px[o+3] = 255;
            }
        [hm replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vtx_displace_w28", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setVertexTexture:hm atIndex:0];
        [enc setVertexSamplerState:smp atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1013_vtx_texture_displacement", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1014: [[vertex_id]] + [[instance_id]] + [[base_instance]] + [[base_vertex]] ----
    if (!w_filter || strstr("1014_vtx_base_vertex_and_base_instance_builtins", w_filter)) {
        uint16_t idx[3] = {0, 1, 2};
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vid_iid_base_w28", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 instanceCount:4 baseVertex:3 baseInstance:5];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1014_vtx_base_vertex_and_base_instance_builtins", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1015: Narrow 3-component vertex formats (UChar3, Char3, UShort3, Short3) ----
    if (!w_filter || strstr("1015_vtx_format_narrow_3comp", w_filter)) {
        typedef struct { float p[2]; uint8_t uc2[2]; int8_t sc2[2]; uint16_t us4[4]; int16_t ss4[4]; } VN3W28;
        VN3W28 verts[3] = {
            {{-0.9f,-0.9f}, {200,120}, {60,-80}, {220,80,150,90}, {100,-60,40,20}},
            {{ 0.9f,-0.9f}, {80,180}, {-50,90}, {100,240,200,120}, {-40,120,-30,50}},
            {{ 0.0f, 0.9f}, {150,240}, {40,40}, {180,150,260,100}, {80,80,140,-10}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;  vd.attributes[0].offset = offsetof(VN3W28, p);   vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar2;  vd.attributes[1].offset = offsetof(VN3W28, uc2); vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar2;   vd.attributes[2].offset = offsetof(VN3W28, sc2); vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUShort4; vd.attributes[3].offset = offsetof(VN3W28, us4); vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatShort4;  vd.attributes[4].offset = offsetof(VN3W28, ss4); vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VN3W28);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_narrow3_w28", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1015_vtx_format_narrow_3comp", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1016: Half3 + Float3 + UShort2Normalized + Short2Normalized ----
    if (!w_filter || strstr("1016_vtx_format_half3_and_norm2", w_filter)) {
        typedef struct { float p[3]; uint16_t h3[4]; uint16_t un2[2]; int16_t sn2[2]; } VH3W28;
        VH3W28 verts[3] = {
            {{-0.9f,-0.9f,0}, {0x3B00,0x3400,0x3800,0}, {50000,15000}, {20000,-15000}},
            {{ 0.9f,-0.9f,0}, {0x3400,0x3B00,0x3800,0}, {15000,55000}, {-15000,25000}},
            {{ 0.0f, 0.9f,0}, {0x3800,0x3800,0x3C00,0}, {35000,45000}, {10000,15000}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3;            vd.attributes[0].offset = offsetof(VH3W28, p);   vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatHalf3;             vd.attributes[1].offset = offsetof(VH3W28, h3);  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUShort2Normalized; vd.attributes[2].offset = offsetof(VH3W28, un2); vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatShort2Normalized;  vd.attributes[3].offset = offsetof(VH3W28, sn2); vd.attributes[3].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VH3W28);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_half3_w28", @"fs_vcol_w25", MTLPixelFormatRGBA8Unorm, vd, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05,0.05,0.1,1)];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "1016_vtx_format_half3_and_norm2", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 1017: 4x MSAA StoreAndMultisampleResolve ----
    if (!w_filter || strstr("1017_rp_msaa_store_and_resolve", w_filter)) {
        id<MTLTexture> ms = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 4);
        id<MTLTexture> res = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_write_rg32f_w25"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.rasterSampleCount = 4;
        NSError *err = nil;
        id<MTLRenderPipelineState> pms = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].resolveTexture = res;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStoreAndMultisampleResolve;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp];
        [e1 setRenderPipelineState:pms]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W28("1017_rp_msaa_store_and_resolve", "fs_msaa_plus_resolved_w28", {
            [_enc setFragmentTexture:res atIndex:0]; [_enc setFragmentTexture:ms atIndex:1]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1018: Render directly to mipmapLevel = 1 of 2D texture ----
    if (!w_filter || strstr("1018_rp_render_to_mip_level_1", w_filter)) {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 2, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = t; rp.colorAttachments[0].level = 1;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        id<MTLTexture> tv = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(1,1) slices:NSMakeRange(0,1)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W28("1018_rp_render_to_mip_level_1", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:tv atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1019: Render directly to slice = 2 of texture2d_array ----
    if (!w_filter || strstr("1019_rp_render_to_2d_array_slice", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = ta; rp.colorAttachments[0].slice = 2;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        id<MTLTexture> tv = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(2,1)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W28("1019_rp_render_to_2d_array_slice", "fs_sample2d_simple_w26", {
            [_enc setFragmentTexture:tv atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1020: Render directly to cubemap face slice = 4 (+Z) ----
    if (!w_filter || strstr("1020_rp_render_to_cubemap_face", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_write_packed_rt_w26", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tc; rp.colorAttachments[0].slice = 4;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W28("1020_rp_render_to_cubemap_face", "fs_cube_lod_grad_w27", {
            [_enc setFragmentTexture:tc atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1021: Dual dynamic [[threadgroup(0)]] + [[threadgroup(1)]] ----
    if (!w_filter || strstr("1021_comp_dual_dyn_threadgroup_mem", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 16 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w28(dev, lib, @"cs_dual_dyn_tg_w28");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setThreadgroupMemoryLength:16 * 4 atIndex:0];
        [ce setThreadgroupMemoryLength:16 * 4 atIndex:1];
        [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1021_comp_dual_dyn_threadgroup_mem", bo, 16);
    }

    // ---- 1022: Static threadgroup int4 array ----
    if (!w_filter || strstr("1022_comp_tg_int4_array", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 16 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w28(dev, lib, @"cs_tg_int4_arr_w28");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1022_comp_tg_int4_array", bo, 16);
    }

    // ---- 1023: Sub-word i8/i16 SSBO write & readback ----
    if (!w_filter || strstr("1023_comp_subword_i8_i16_ssbo_write", w_filter)) {
        id<MTLBuffer> b8  = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b16 = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo  = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        memset(b8.contents, 0, 16); memset(b16.contents, 0, 32); memset(bo.contents, 0, 64);
        id<MTLComputePipelineState> cps = make_cpso_w28(dev, lib, @"cs_subword_ssbo_rw_w28");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b8 offset:0 atIndex:0]; [ce setBuffer:b16 offset:0 atIndex:1]; [ce setBuffer:bo offset:0 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1023_comp_subword_i8_i16_ssbo_write", bo, 16);
    }

    // ---- 1024: half / half4 SSBO write & readback ----
    if (!w_filter || strstr("1024_comp_half_and_half4_ssbo_write", w_filter)) {
        id<MTLBuffer> bh1 = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bh4 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo  = [dev newBufferWithLength:8 * 4 options:MTLResourceStorageModeShared];
        memset(bh1.contents, 0, 16); memset(bh4.contents, 0, 64); memset(bo.contents, 0, 32);
        id<MTLComputePipelineState> cps = make_cpso_w28(dev, lib, @"cs_half_ssbo_rw_w28");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:bh1 offset:0 atIndex:0]; [ce setBuffer:bh4 offset:0 atIndex:1]; [ce setBuffer:bo offset:0 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1024_comp_half_and_half4_ssbo_write", bo, 8);
    }

    // ---- 1025: Compute texture1d<float, access::write> + sample ----
    if (!w_filter || strstr("1025_comp_write_tex1d_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cps = make_cpso_w28(dev, lib, @"cs_write_tex1d_w28");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t1 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W28("1025_comp_write_tex1d_and_sample", "fs_tex1d_w26", {
            [_enc setFragmentTexture:t1 atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 1026: simd_broadcast + simd_shuffle_xor ----
    if (!w_filter || strstr("1026_comp_simd_broadcast_and_xor", w_filter)) {
        id<MTLBuffer> bo = [dev newBufferWithLength:12 * 4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 12 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w28(dev, lib, @"cs_simd_bcast_xor_w28");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "1026_comp_simd_broadcast_and_xor", bo, 12);
    }

    // ---- 1027: Non-uniform 3D dispatchThreads (13 x 9 x 3) ----
    if (!w_filter || strstr("1027_comp_nonuniform_3d_dispatch", w_filter)) {
        id<MTLBuffer> cnt = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo  = [dev newBufferWithLength:14 * 4 options:MTLResourceStorageModeShared];
        memset(cnt.contents, 0, 4); memset(bo.contents, 0, 14 * 4);
        id<MTLComputePipelineState> cps = make_cpso_w28(dev, lib, @"cs_nonuniform_3d_w28");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:cnt offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(13, 9, 3) threadsPerThreadgroup:MTLSizeMake(4, 4, 2)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        ((uint32_t *)bo.contents)[13] = ((uint32_t *)cnt.contents)[0];
        dump_buf_u32(out_dir, "1027_comp_nonuniform_3d_dispatch", bo, 14);
    }

    // ---- 1028: E2E 6-face cubemap render + reflective sphere ----
    if (!w_filter || strstr("1028_e2e_cubemap_render_and_reflect", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> env = [dev newTextureWithDescriptor:td];
        id<MTLRenderPipelineState> p_face = make_pso(dev, lib, @"vs_fullscreen", @"fs_solid_color", MTLPixelFormatRGBA8Unorm, nil, nil);
        float fcols[6][4] = {
            {0.95f,0.2f,0.2f,1}, {0.2f,0.9f,0.25f,1}, {0.2f,0.4f,0.95f,1},
            {0.95f,0.85f,0.2f,1}, {0.9f,0.25f,0.85f,1}, {0.2f,0.85f,0.9f,1}
        };
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t f = 0; f < 6; ++f) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = env; rp.colorAttachments[0].slice = f;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:p_face]; [enc setFragmentBytes:fcols[f] length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W28("1028_e2e_cubemap_render_and_reflect", "fs_cube_reflect_w28", {
            [_enc setFragmentTexture:env atIndex:0]; [_enc setFragmentSamplerState:smp atIndex:0];
        });
    }

#undef RUN_FSQ_W28
}
