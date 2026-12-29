// Wave 16 differential tests: Tests 509..548 (+40 tests -> 560 total)
// Included directly by runner.m

static void run_wave16_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir,
                             const char *w_filter) {
    id<MTLFunction> vs_fsq = [lib newFunctionWithName:@"vs_fullscreen"];

    // Helper macro: run fullscreen fragment shader with optional textures & samplers
    #define RUN_FSQ_W16(NAME, FNAME, BIND_BLOCK) do { \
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
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1); \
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

    // ---- 509..517: Fragment math, half4, non-square mat, bitops, nested loops, const struct LUT ----
    RUN_FSQ_W16("509_frag_trig_vec_all", "fs_vec_trig_all_w16", {});
    RUN_FSQ_W16("510_frag_hyperbolic_vec", "fs_vec_hyperbolic_w16", {});
    RUN_FSQ_W16("511_frag_exp_log_pow_vec", "fs_vec_exp_log_pow_w16", {});
    RUN_FSQ_W16("512_frag_round_ceil_floor_rint_vec", "fs_vec_rounding_w16", {});
    RUN_FSQ_W16("513_frag_half_vec_arith_trans", "fs_half_vec_math_w16", {});
    RUN_FSQ_W16("514_frag_mat2x3_mat3x2_mat4x3", "fs_nonsquare_mat_w16", {});
    RUN_FSQ_W16("515_frag_bit_ops_vec_u32_i32", "fs_frag_vec_bitops_w16", {});
    RUN_FSQ_W16("516_frag_nested_loop_break_continue", "fs_nested_loop_bc_w16", {});
    RUN_FSQ_W16("517_frag_const_struct_lut_dyn", "fs_const_struct_lut_w16", {});

    // ---- 518: Point primitive [[point_size]] + [[point_coord]] ----
    if (!w_filter || strstr("518_frag_point_coord_and_front_facing", w_filter)) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_points_w16"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_points_w16"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.15, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:16];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "518_frag_point_coord_and_front_facing", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 519: texture2d_array sample with level(lod) & gradient2d ----
    if (!w_filter || strstr("519_tex_2d_array_sample_lod_grad", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 3; td.mipmapLevelCount = 3;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl = 0; sl < 3; ++sl) {
            for (NSUInteger lv = 0; lv < 3; ++lv) {
                NSUInteger sz = 16u >> lv;
                uint8_t buf[16 * 16 * 4];
                for (NSUInteger y = 0; y < sz; ++y) {
                    for (NSUInteger x = 0; x < sz; ++x) {
                        NSUInteger idx = (y * sz + x) * 4;
                        buf[idx + 0] = (uint8_t)(sl == 0 ? (lv * 70 + x * 10) : (lv * 40 + 30));
                        buf[idx + 1] = (uint8_t)(sl == 1 ? (lv * 70 + y * 10) : (lv * 40 + 50));
                        buf[idx + 2] = (uint8_t)(sl == 2 ? (lv * 70 + (x + y) * 5) : (lv * 50 + 40));
                        buf[idx + 3] = 255;
                    }
                }
                [tex replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:lv slice:sl withBytes:buf bytesPerRow:sz * 4 bytesPerImage:sz * sz * 4];
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear;
        sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W16("519_tex_2d_array_sample_lod_grad", "fs_sample_2da_lod_grad_w16", {
            [enc setFragmentTexture:tex atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 520: texture3d sample with level(lod) & bias(b) ----
    if (!w_filter || strstr("520_tex_3d_sample_lod_bias_offset", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 3;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        for (NSUInteger lv = 0; lv < 3; ++lv) {
            NSUInteger sz = 8u >> lv;
            uint8_t buf[8 * 8 * 8 * 4];
            for (NSUInteger z = 0; z < sz; ++z) {
                for (NSUInteger y = 0; y < sz; ++y) {
                    for (NSUInteger x = 0; x < sz; ++x) {
                        NSUInteger idx = ((z * sz + y) * sz + x) * 4;
                        buf[idx + 0] = (uint8_t)(lv * 80 + x * 24);
                        buf[idx + 1] = (uint8_t)(lv * 60 + y * 24);
                        buf[idx + 2] = (uint8_t)(lv * 40 + z * 24 + 40);
                        buf[idx + 3] = 255;
                    }
                }
            }
            [tex replaceRegion:MTLRegionMake3D(0, 0, 0, sz, sz, sz) mipmapLevel:lv slice:0 withBytes:buf bytesPerRow:sz * 4 bytesPerImage:sz * sz * 4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear;
        sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W16("520_tex_3d_sample_lod_bias_offset", "fs_sample_3d_lod_bias_w16", {
            [enc setFragmentTexture:tex atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 521: RGBA16Sint + RGBA16Uint compute write + fragment read ----
    if (!w_filter || strstr("521_tex_2d_read_write_sint16_uint16", w_filter)) {
        MTLTextureDescriptor *tds = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Sint width:32 height:32 mipmapped:NO];
        tds.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> ts = [dev newTextureWithDescriptor:tds];
        MTLTextureDescriptor *tdu = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Uint width:32 height:32 mipmapped:NO];
        tdu.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tu = [dev newTextureWithDescriptor:tdu];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_write_i16_u16_w16"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setTexture:ts atIndex:0];
        [ce setTexture:tu atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W16("521_tex_2d_read_write_sint16_uint16", "fs_read_i16_u16_w16", {
            [enc setFragmentTexture:ts atIndex:0];
            [enc setFragmentTexture:tu atIndex:1];
        });
    }

    // ---- 522: R16Unorm + RG16Unorm textures sampled ----
    if (!w_filter || strstr("522_tex_r16unorm_rg16unorm_sample", w_filter)) {
        MTLTextureDescriptor *td0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Unorm width:16 height:16 mipmapped:NO];
        td0.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td0];
        MTLTextureDescriptor *td1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Unorm width:16 height:16 mipmapped:NO];
        td1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td1];
        uint16_t b0[16 * 16], b1[16 * 16 * 2];
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                b0[y * 16 + x] = (uint16_t)((x * 4096 + y * 256) & 0xFFFF);
                b1[(y * 16 + x) * 2 + 0] = (uint16_t)(x * 4000 + 2000);
                b1[(y * 16 + x) * 2 + 1] = (uint16_t)(y * 4000 + 1000);
            }
        }
        [t0 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:b0 bytesPerRow:16 * 2];
        [t1 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:b1 bytesPerRow:16 * 4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W16("522_tex_r16unorm_rg16unorm_sample", "fs_sample_pair_r_rg_w16", {
            [enc setFragmentTexture:t0 atIndex:0];
            [enc setFragmentTexture:t1 atIndex:1];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 523: R16Float + RG32Float render targets rendered & sampled ----
    if (!w_filter || strstr("523_tex_r16float_rg32float_rt_sample", w_filter)) {
        MTLTextureDescriptor *td0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Float width:32 height:32 mipmapped:NO];
        td0.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td0];
        MTLTextureDescriptor *td1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG32Float width:32 height:32 mipmapped:NO];
        td1.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td1];
        MTLRenderPipelineDescriptor *p0d = [MTLRenderPipelineDescriptor new];
        p0d.vertexFunction = vs_fsq; p0d.fragmentFunction = [lib newFunctionWithName:@"fs_write_r16f_w16"];
        p0d.colorAttachments[0].pixelFormat = MTLPixelFormatR16Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:p0d error:nil];
        MTLRenderPipelineDescriptor *p1d = [MTLRenderPipelineDescriptor new];
        p1d.vertexFunction = vs_fsq; p1d.fragmentFunction = [lib newFunctionWithName:@"fs_write_rg32f_w16"];
        p1d.colorAttachments[0].pixelFormat = MTLPixelFormatRG32Float;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:p1d error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = t0; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e0 endEncoding];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = t1; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W16("523_tex_r16float_rg32float_rt_sample", "fs_sample_pair_r_rg_w16", {
            [enc setFragmentTexture:t0 atIndex:0];
            [enc setFragmentTexture:t1 atIndex:1];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 524: Depth32Float render + direct sample & read ----
    if (!w_filter || strstr("524_tex_depth32float_sample_and_read", w_filter)) {
        MTLTextureDescriptor *dtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        dtd.storageMode = MTLStorageModePrivate;
        dtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> dtex = [dev newTextureWithDescriptor:dtd];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_depth_slope_w16"];
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.depthAttachment.texture = dtex; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W16("524_tex_depth32float_sample_and_read", "fs_read_sample_depth_w16", {
            [enc setFragmentTexture:dtex atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 525: texture2d_array query dims/mips/array_size ----
    if (!w_filter || strstr("525_tex_2d_query_dims_mips_array", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 16; td.arrayLength = 5; td.mipmapLevelCount = 4;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        RUN_FSQ_W16("525_tex_2d_query_dims_mips_array", "fs_query_2da_w16", {
            [enc setFragmentTexture:tex atIndex:0];
        });
    }

    // ---- 526: TextureView swizzle (.bgra, .rrr1, .gbra) ----
    if (!w_filter || strstr("526_tex_view_swizzle_rgba_bgra_r", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> base = [dev newTextureWithDescriptor:td];
        uint8_t buf[16 * 16 * 4];
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                int idx = (y * 16 + x) * 4;
                buf[idx + 0] = (uint8_t)(x * 16);
                buf[idx + 1] = (uint8_t)(y * 16);
                buf[idx + 2] = 200;
                buf[idx + 3] = 255;
            }
        }
        [base replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:buf bytesPerRow:16 * 4];
        MTLTextureSwizzleChannels sw0 = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha);
        MTLTextureSwizzleChannels sw1 = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleOne);
        MTLTextureSwizzleChannels sw2 = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha);
        id<MTLTexture> v0 = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:sw0];
        id<MTLTexture> v1 = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:sw1];
        id<MTLTexture> v2 = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:sw2];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W16("526_tex_view_swizzle_rgba_bgra_r", "fs_sample_3views_w16", {
            [enc setFragmentTexture:v0 atIndex:0];
            [enc setFragmentTexture:v1 atIndex:1];
            [enc setFragmentTexture:v2 atIndex:2];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 527: Sampler ClampToBorderColor (TransparentBlack, OpaqueBlack, OpaqueWhite) ----
    if (!w_filter || strstr("527_tex_sampler_border_color_all", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t buf[8 * 8 * 4];
        for (int i = 0; i < 64; ++i) { buf[i*4+0] = 200; buf[i*4+1] = 100; buf[i*4+2] = 50; buf[i*4+3] = 255; }
        [tex replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:buf bytesPerRow:8 * 4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.sAddressMode = MTLSamplerAddressModeClampToBorderColor;
        sd.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
        sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLSamplerState> s0 = [dev newSamplerStateWithDescriptor:sd];
        sd.borderColor = MTLSamplerBorderColorOpaqueBlack;
        id<MTLSamplerState> s1 = [dev newSamplerStateWithDescriptor:sd];
        sd.borderColor = MTLSamplerBorderColorOpaqueWhite;
        id<MTLSamplerState> s2 = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W16("527_tex_sampler_border_color_all", "fs_border_colors_w16", {
            [enc setFragmentTexture:tex atIndex:0];
            [enc setFragmentSamplerState:s0 atIndex:0];
            [enc setFragmentSamplerState:s1 atIndex:1];
            [enc setFragmentSamplerState:s2 atIndex:2];
        });
    }

    // ---- 528: Sampler lodMinClamp & lodMaxClamp ----
    if (!w_filter || strstr("528_tex_sampler_lod_clamp_min_max", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t cols[4][4] = { {240, 40, 40, 255}, {40, 240, 40, 255}, {40, 40, 240, 255}, {240, 240, 40, 255} };
        for (NSUInteger lv = 0; lv < 4; ++lv) {
            NSUInteger sz = 16u >> lv;
            uint8_t buf[16 * 16 * 4];
            for (NSUInteger i = 0; i < sz * sz; ++i) memcpy(&buf[i * 4], cols[lv], 4);
            [tex replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:lv withBytes:buf bytesPerRow:sz * 4];
        }
        MTLSamplerDescriptor *sd0 = [MTLSamplerDescriptor new];
        sd0.mipFilter = MTLSamplerMipFilterNearest; sd0.lodMinClamp = 1.0f; sd0.lodMaxClamp = 2.0f;
        id<MTLSamplerState> s0 = [dev newSamplerStateWithDescriptor:sd0];
        MTLSamplerDescriptor *sd1 = [MTLSamplerDescriptor new];
        sd1.mipFilter = MTLSamplerMipFilterNearest; sd1.lodMinClamp = 2.0f; sd1.lodMaxClamp = 3.0f;
        id<MTLSamplerState> s1 = [dev newSamplerStateWithDescriptor:sd1];
        RUN_FSQ_W16("528_tex_sampler_lod_clamp_min_max", "fs_lod_clamp_w16", {
            [enc setFragmentTexture:tex atIndex:0];
            [enc setFragmentSamplerState:s0 atIndex:0];
            [enc setFragmentSamplerState:s1 atIndex:1];
        });
    }

    // ---- 529: Blit copyFromTexture mip rect to mip rect ----
    if (!w_filter || strstr("529_blit_copy_tex2d_to_tex2d_mip_rect", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:YES];
        td.mipmapLevelCount = 2; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td];
        id<MTLTexture> dst = [dev newTextureWithDescriptor:td];
        uint8_t sbuf[32 * 32 * 4], dbuf[64 * 64 * 4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            int i = (y * 32 + x) * 4;
            sbuf[i+0] = (uint8_t)(x * 8); sbuf[i+1] = (uint8_t)(y * 8); sbuf[i+2] = 220; sbuf[i+3] = 255;
        }
        for (int i = 0; i < 64 * 64; ++i) { dbuf[i*4+0] = 30; dbuf[i*4+1] = 40; dbuf[i*4+2] = 50; dbuf[i*4+3] = 255; }
        [src replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:1 withBytes:sbuf bytesPerRow:32 * 4];
        [dst replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:dbuf bytesPerRow:64 * 4];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:src sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(4, 6, 0) sourceSize:MTLSizeMake(24, 20, 1)
                  toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(16, 20, 0)];
        [be endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "529_blit_copy_tex2d_to_tex2d_mip_rect", dst, (uint32_t)W, (uint32_t)H);
    }

    // ---- 530: Blit copyFromTexture 2D array slice 2 -> slice 0 ----
    if (!w_filter || strstr("530_blit_copy_tex2da_slice_to_slice", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td];
        id<MTLTexture> dst = [dev newTextureWithDescriptor:td];
        uint8_t b2[16 * 16 * 4], bz[16 * 16 * 4];
        memset(bz, 20, sizeof(bz));
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = (y * 16 + x) * 4;
            b2[i+0] = (uint8_t)(240 - x * 12); b2[i+1] = (uint8_t)(y * 15); b2[i+2] = 180; b2[i+3] = 255;
        }
        [src replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:2 withBytes:b2 bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        for (NSUInteger s = 0; s < 3; ++s) [dst replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:s withBytes:bz bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:src sourceSlice:2 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(16, 16, 1)
                  toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        id<MTLTexture> view0 = [dst newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W16("530_blit_copy_tex2da_slice_to_slice", "fs_sample_3views_w16", {
            [enc setFragmentTexture:view0 atIndex:0];
            [enc setFragmentTexture:view0 atIndex:1];
            [enc setFragmentTexture:view0 atIndex:2];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 531: Blit fillBuffer subranges ----
    if (!w_filter || strstr("531_blit_fill_buffer_subrange_bytes", w_filter)) {
        id<MTLBuffer> src = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> dst = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        memset(src.contents, 0x11, 256);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_read_filled_buf_w16"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:src range:NSMakeRange(16, 48) value:0xA5];
        [be fillBuffer:src range:NSMakeRange(80, 64) value:0x3C];
        [be fillBuffer:src range:NSMakeRange(180, 32) value:0xF0];
        [be endEncoding];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:src offset:0 atIndex:0];
        [ce setBuffer:dst offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "531_blit_fill_buffer_subrange_bytes", dst, 64);
    }

    // ---- 532: Blit generateMipmapsForTexture on 2D array ----
    if (!w_filter || strstr("532_blit_gen_mips_2d_array", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 3; td.mipmapLevelCount = 3;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl = 0; sl < 3; ++sl) {
            uint8_t buf[16 * 16 * 4];
            for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                int i = (y * 16 + x) * 4;
                uint8_t chk = ((x ^ y) & 1) ? 240 : 40;
                buf[i+0] = (sl == 0) ? chk : 60;
                buf[i+1] = (sl == 1) ? chk : 60;
                buf[i+2] = (sl == 2) ? chk : 60;
                buf[i+3] = 255;
            }
            [tex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:sl withBytes:buf bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be generateMipmapsForTexture:tex];
        [be endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W16("532_blit_gen_mips_2d_array", "fs_sample_2da_lod_grad_w16", {
            [enc setFragmentTexture:tex atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 533: Vertex formats UChar4Normalized + Char4Normalized + UShort2Normalized ----
    if (!w_filter || strstr("533_vtx_format_uchar4_char4_norm", w_filter)) {
        typedef struct { float x, y; uint8_t u4[4]; int8_t s4[4]; uint16_t uv[2]; } VA16;
        VA16 verts[6] = {
            {-0.9f,-0.9f, {255,40,20,255},  {-127, 64, 127, 127}, {0, 0}},
            { 0.9f,-0.9f, {40,255,20,255},  { 127,-64,   0, 127}, {65535, 0}},
            { 0.9f, 0.9f, {20,40,255,255},  {   0,127,-127, 127}, {65535, 65535}},
            {-0.9f,-0.9f, {255,40,20,255},  {-127, 64, 127, 127}, {0, 0}},
            { 0.9f, 0.9f, {20,40,255,255},  {   0,127,-127, 127}, {65535, 65535}},
            {-0.9f, 0.9f, {200,200,40,255}, { 100,-100, 50, 127}, {0, 65535}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar4Normalized; vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUShort2Normalized; vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VA16);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_vfmt_a_w16"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "533_vtx_format_uchar4_char4_norm", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 534: Vertex formats Half2 + Half4 + UInt1010102Normalized ----
    if (!w_filter || strstr("534_vtx_format_half2_half4_int10", w_filter)) {
        typedef struct { __fp16 x, y; __fp16 r, g, b, a; uint32_t p10; } VB16;
        uint32_t c0 = (3u << 30) | (100u << 20) | (200u << 10) | 900u;
        uint32_t c1 = (3u << 30) | (200u << 20) | (900u << 10) | 100u;
        uint32_t c2 = (3u << 30) | (900u << 20) | (100u << 10) | 200u;
        uint32_t c3 = (3u << 30) | (700u << 20) | (700u << 10) | 300u;
        VB16 verts[6] = {
            {-0.9f,-0.9f, 0.9f,0.2f,0.1f,1.0f, c0},
            { 0.9f,-0.9f, 0.1f,0.9f,0.2f,1.0f, c1},
            { 0.9f, 0.9f, 0.2f,0.1f,0.9f,1.0f, c2},
            {-0.9f,-0.9f, 0.9f,0.2f,0.1f,1.0f, c0},
            { 0.9f, 0.9f, 0.2f,0.1f,0.9f,1.0f, c2},
            {-0.9f, 0.9f, 0.8f,0.8f,0.2f,1.0f, c3},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatHalf2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatHalf4; vd.attributes[1].offset = 4; vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUInt1010102Normalized; vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VB16);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_vfmt_b_w16"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "534_vtx_format_half2_half4_int10", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 535: Indexed UInt16 + baseVertex=2 + baseInstance=1 ----
    if (!w_filter || strstr("535_vtx_indexed_u16_base_vertex_inst", w_filter)) {
        typedef struct { float x, y, r, g, b, a; } VIdx16;
        VIdx16 verts[6] = {
            {0,0, 0,0,0,1}, {0,0, 0,0,0,1}, // skipped by baseVertex=2
            {-0.8f,-0.8f, 0.2f,0.7f,0.3f,1.0f},
            { 0.8f,-0.8f, 0.7f,0.3f,0.2f,1.0f},
            { 0.8f, 0.8f, 0.3f,0.2f,0.8f,1.0f},
            {-0.8f, 0.8f, 0.8f,0.7f,0.2f,1.0f},
        };
        uint16_t idxs[6] = { 0, 1, 2, 0, 2, 3 };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idxs length:sizeof(idxs) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VIdx16);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_idx_base_w16"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 instanceCount:4 baseVertex:2 baseInstance:1];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "535_vtx_indexed_u16_base_vertex_inst", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 536: Multi-buffer stepRate=2 + baseInstance=2 ----
    if (!w_filter || strstr("536_vtx_multi_buffer_step_rate", w_filter)) {
        float quad[12] = { -1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1 };
        float icols[6 * 4] = {
            0.1f,0.1f,0.1f,1.0f, // idx 0 (unused)
            0.2f,0.2f,0.2f,1.0f, // idx 1 (unused)
            0.9f,0.2f,0.2f,1.0f, // idx 2 -> iid 0,1
            0.2f,0.9f,0.2f,1.0f, // idx 3 -> iid 2,3
            0.2f,0.3f,0.9f,1.0f, // idx 4 -> iid 4,5
            0.9f,0.9f,0.2f,1.0f,
        };
        id<MTLBuffer> vb0 = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vb1 = [dev newBufferWithBytes:icols length:sizeof(icols) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 2;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_step_rate_w16"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb0 offset:0 atIndex:0]; [enc setVertexBuffer:vb1 offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:6 baseInstance:2];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "536_vtx_multi_buffer_step_rate", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 537: BlendOperationMin & BlendOperationMax ----
    if (!w_filter || strstr("537_rp_blend_min_max_op", w_filter)) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vec_trig_all_w16"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[0].blendingEnabled = YES;
        rpd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationMin;
        rpd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMax;
        id<MTLRenderPipelineState> pmin = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vec_hyperbolic_w16"];
        rpd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationMax;
        id<MTLRenderPipelineState> pmax = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.6, 0.5, 0.7, 1.0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pmin]; [enc setScissorRect:(MTLScissorRect){0, 0, W/2, H}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setRenderPipelineState:pmax]; [enc setScissorRect:(MTLScissorRect){W/2, 0, W/2, H}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "537_rp_blend_min_max_op", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 538: BlendColor constant factor ----
    if (!w_filter || strstr("538_rp_blend_const_color_factor", w_filter)) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vec_trig_all_w16"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[0].blendingEnabled = YES;
        rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
        rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.8, 0.4, 1.0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setBlendColorRed:0.75f green:0.35f blue:0.6f alpha:1.0f];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "538_rp_blend_const_color_factor", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 539: Two-sided stencil (front IncrementClamp, back DecrementClamp) ----
    if (!w_filter || strstr("539_rp_stencil_two_sided_front_back", w_filter)) {
        typedef struct { float x, y, r, g, b, a; } VS16;
        // Left quad CCW (front), Right quad CW (back)
        VS16 verts[12] = {
            {-0.9f,-0.9f, 0.2f,0.2f,0.2f,1.0f}, { 0.0f,-0.9f, 0.2f,0.2f,0.2f,1.0f}, { 0.0f, 0.9f, 0.2f,0.2f,0.2f,1.0f},
            {-0.9f,-0.9f, 0.2f,0.2f,0.2f,1.0f}, { 0.0f, 0.9f, 0.2f,0.2f,0.2f,1.0f}, {-0.9f, 0.9f, 0.2f,0.2f,0.2f,1.0f},
            { 0.0f,-0.9f, 0.2f,0.2f,0.2f,1.0f}, { 0.9f, 0.9f, 0.2f,0.2f,0.2f,1.0f}, { 0.9f,-0.9f, 0.2f,0.2f,0.2f,1.0f},
            { 0.0f,-0.9f, 0.2f,0.2f,0.2f,1.0f}, { 0.0f, 0.9f, 0.2f,0.2f,0.2f,1.0f}, { 0.9f, 0.9f, 0.2f,0.2f,0.2f,1.0f},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VS16);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_idx_base_w16"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso_w = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = vs_fsq; rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_vec_trig_all_w16"];
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd2.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso_r = [dev newRenderPipelineStateWithDescriptor:rpd2 error:nil];
        MTLDepthStencilDescriptor *dsd1 = [MTLDepthStencilDescriptor new];
        dsd1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsd1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
        dsd1.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsd1.backFaceStencil.depthStencilPassOperation = MTLStencilOperationDecrementClamp;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:dsd1];
        MTLDepthStencilDescriptor *dsd2 = [MTLDepthStencilDescriptor new];
        dsd2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dsd2.backFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        id<MTLDepthStencilState> dss2 = [dev newDepthStencilStateWithDescriptor:dsd2];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        MTLTextureDescriptor *std = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:W height:H mipmapped:NO];
        std.storageMode = MTLStorageModePrivate; std.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> st = [dev newTextureWithDescriptor:std];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.1, 1.0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.clearStencil = 5; rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setCullMode:MTLCullModeNone];
        [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setRenderPipelineState:pso_w]; [enc setDepthStencilState:dss1];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
        // Draw where stencil == 6 (front-incremented)
        [enc setRenderPipelineState:pso_r]; [enc setDepthStencilState:dss2]; [enc setStencilReferenceValue:6];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "539_rp_stencil_two_sided_front_back", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 540: 3-target MRT mixed formats (RGBA8Unorm + RGBA16Float + R32Float) ----
    if (!w_filter || strstr("540_rp_mrt_3_targets_mixed_formats", w_filter)) {
        MTLTextureDescriptor *td0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td0.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td0];
        MTLTextureDescriptor *td1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:W height:H mipmapped:NO];
        td1.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td1];
        MTLTextureDescriptor *td2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:W height:H mipmapped:NO];
        td2.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> t2 = [dev newTextureWithDescriptor:td2];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt3_write_w16"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        rpd.colorAttachments[2].pixelFormat = MTLPixelFormatR32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = t0; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[1].texture = t1; rp.colorAttachments[1].loadAction = MTLLoadActionClear; rp.colorAttachments[1].storeAction = MTLStoreActionStore;
        rp.colorAttachments[2].texture = t2; rp.colorAttachments[2].loadAction = MTLLoadActionClear; rp.colorAttachments[2].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W16("540_rp_mrt_3_targets_mixed_formats", "fs_mrt3_combine_w16", {
            [enc setFragmentTexture:t0 atIndex:0];
            [enc setFragmentTexture:t1 atIndex:1];
            [enc setFragmentTexture:t2 atIndex:2];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 541: device atomic_int min/max/cmpxchg ----
    if (!w_filter || strstr("541_comp_atomic_i32_min_max_cmpxchg", w_filter)) {
        id<MTLBuffer> acc = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> out = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        int32_t *ap = (int32_t *)acc.contents;
        ap[0] = 10000; ap[1] = -10000; ap[2] = 100; ap[3] = 0;
        memset(out.contents, 0, 32);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_atomic_i32_w16"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:acc offset:0 atIndex:0]; [ce setBuffer:out offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> resb = [dev newBufferWithLength:28 options:MTLResourceStorageModeShared];
        memcpy(resb.contents, acc.contents, 12);
        memcpy((uint8_t *)resb.contents + 12, out.contents, 16);
        dump_buf_u32(out_dir, "541_comp_atomic_i32_min_max_cmpxchg", resb, 7);
    }

    // ---- 542: threadgroup atomic_uint + atomic_int ----
    if (!w_filter || strstr("542_comp_tg_atomic_u32_and_i32", w_filter)) {
        id<MTLBuffer> out = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        memset(out.contents, 0, 32);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_tg_atomic_mix_w16"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:out offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "542_comp_tg_atomic_u32_and_i32", out, 6);
    }

    // ---- 543: simd_prefix_inclusive_sum & exclusive_sum ----
    if (!w_filter || strstr("543_comp_simd_prefix_incl_excl_i32_f32", w_filter)) {
        id<MTLBuffer> out = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(out.contents, 0, 64);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_prefix_w16"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:out offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "543_comp_simd_prefix_incl_excl_i32_f32", out, 16);
    }

    // ---- 544: simd_shuffle_xor & simd_broadcast ----
    if (!w_filter || strstr("544_comp_simd_shuffle_xor_and_broadcast", w_filter)) {
        id<MTLBuffer> out = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(out.contents, 0, 64);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_simd_xor_bcast_w16"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:out offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "544_comp_simd_shuffle_xor_and_broadcast", out, 16);
    }

    // ---- 545: 64-bit signed/unsigned div & rem ----
    if (!w_filter || strstr("545_comp_int64_div_rem_signed_unsigned", w_filter)) {
        id<MTLBuffer> out = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        memset(out.contents, 0, 256);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_int64_div_rem_w16"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:out offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "545_comp_int64_div_rem_signed_unsigned", out, 64);
    }

    // ---- 546: 64-bit clz/ctz/popcount/reverse_bits/rotate ----
    if (!w_filter || strstr("546_comp_int64_clz_ctz_popcount_rev", w_filter)) {
        id<MTLBuffer> out = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        memset(out.contents, 0, 256);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_int64_bitops_w16"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:out offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "546_comp_int64_clz_ctz_popcount_rev", out, 64);
    }

    // ---- 547: Packed struct SSBO (packed_float3/half4/short2/uchar4) ----
    if (!w_filter || strstr("547_comp_struct_packed_half3_float3", w_filter)) {
        typedef struct __attribute__((packed)) {
            float pos[3];
            __fp16 h4[4];
            int16_t s2[2];
            uint8_t u4[4];
        } PackedItemHostW16;
        PackedItemHostW16 items[16];
        for (int i = 0; i < 16; ++i) {
            items[i].pos[0] = (float)i * 0.5f - 2.0f;
            items[i].pos[1] = (float)i * 0.25f + 1.0f;
            items[i].pos[2] = -(float)i * 0.125f;
            items[i].h4[0] = (__fp16)(0.5f * i);
            items[i].h4[1] = (__fp16)(-0.25f * i);
            items[i].h4[2] = (__fp16)(1.5f);
            items[i].h4[3] = (__fp16)(0.75f);
            items[i].s2[0] = (int16_t)(i * 100 - 500);
            items[i].s2[1] = (int16_t)(300 - i * 40);
            items[i].u4[0] = (uint8_t)(i * 13 + 1);
            items[i].u4[1] = (uint8_t)(i * 7 + 50);
            items[i].u4[2] = (uint8_t)(200 - i * 9);
            items[i].u4[3] = (uint8_t)(i * 5 + 10);
        }
        id<MTLBuffer> ib = [dev newBufferWithBytes:items length:sizeof(items) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 256);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_packed_struct_w16"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "547_comp_struct_packed_half3_float3", ob, 64);
    }

    // ---- 548: E2E Shadow map depth pass + 4-tap PCF sample_compare ----
    if (!w_filter || strstr("548_e2e_shadow_map_depth_pcf_lit", w_filter)) {
        MTLTextureDescriptor *dtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        dtd.storageMode = MTLStorageModePrivate;
        dtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> smap = [dev newTextureWithDescriptor:dtd];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_shadow_occluder_w16"];
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.depthAttachment.texture = smap; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> scmp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W16("548_e2e_shadow_map_depth_pcf_lit", "fs_shadow_pcf_w16", {
            [enc setFragmentTexture:smap atIndex:0];
            [enc setFragmentSamplerState:scmp atIndex:0];
        });
    }

    #undef RUN_FSQ_W16
}
