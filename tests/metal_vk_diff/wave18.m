// Wave 18 differential tests: Tests 589..628 (+40 tests -> 640 total!)
// Included directly by runner.m

static void run_wave18_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir,
                             const char *w_filter) {
    id<MTLFunction> vs_fsq = [lib newFunctionWithName:@"vs_fullscreen"];

    #define RUN_FSQ_W18(NAME, FNAME, BIND_BLOCK) do { \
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

    // ---- 589..594: precise math, sincos/pi, half4 rel/sel, int vec div/rem, sparse switch, noinline helpers ----
    RUN_FSQ_W18("589_frag_precise_trig_exp_log", "fs_precise_math_w18", {});
    RUN_FSQ_W18("590_frag_sincos_sincospi_vec3_vec4", "fs_sincos_pi_w18", {});
    RUN_FSQ_W18("591_frag_half_relational_select_cmp", "fs_half4_rel_sel_w18", {});
    RUN_FSQ_W18("592_frag_int_vec_div_rem_neg", "fs_int_vec_div_rem_w18", {});
    RUN_FSQ_W18("593_frag_switch_sparse_fallthrough", "fs_sparse_switch_w18", {});
    RUN_FSQ_W18("594_frag_noninline_multi_helper", "fs_noinline_helpers_w18", {});

    // ---- 595: centroid + noperspective + flat qualifiers ----
    if (!w_filter || strstr("595_frag_centroid_and_noperspective", w_filter)) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_interp_qual_w18"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_interp_qual_w18"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "595_frag_centroid_and_noperspective", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 596: [[front_facing]] two-sided shading ----
    if (!w_filter || strstr("596_frag_front_facing_two_sided_lit", w_filter)) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_two_sided_w18"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_front_facing_w18"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.15, 1.0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "596_frag_front_facing_two_sided_lit", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 597..598: Local float4[8] array & constant int4+half4 LUTs ----
    RUN_FSQ_W18("597_frag_local_vec4_array_dyn_rw", "fs_local_vec4_arr_w18", {});
    RUN_FSQ_W18("598_frag_const_int4_lut_and_half_lut", "fs_const_int4_half4_lut_w18", {});

    // ---- 599: texture1d_array compute write + fragment read & sample ----
    if (!w_filter || strstr("599_tex_1d_array_read_write_compute", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.arrayLength = 3; td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t1da = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_write_1da_w18"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t1da atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 4, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W18("599_tex_1d_array_read_write_compute", "fs_read_sample_1da_w18", {
            [enc setFragmentTexture:t1da atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 600: texture2d_array gather with offset & component ----
    if (!w_filter || strstr("600_tex_2d_array_gather_offset", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl = 0; sl < 3; ++sl) {
            uint8_t buf[16 * 16 * 4];
            for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                int i = (y * 16 + x) * 4;
                buf[i+0] = (uint8_t)(x * 15 + sl * 20); buf[i+1] = (uint8_t)(y * 15 + sl * 15);
                buf[i+2] = 128; buf[i+3] = 255;
            }
            [tex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:sl withBytes:buf bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W18("600_tex_2d_array_gather_offset", "fs_gather_2da_off_w18", {
            [enc setFragmentTexture:tex atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 601: depth2d_array cascaded shadow map sample_compare ----
    if (!w_filter || strstr("601_tex_2d_array_depth_sample_cmp", w_filter)) {
        MTLTextureDescriptor *dtd = [MTLTextureDescriptor new];
        dtd.textureType = MTLTextureType2DArray; dtd.pixelFormat = MTLPixelFormatDepth32Float;
        dtd.width = 32; dtd.height = 32; dtd.arrayLength = 3;
        dtd.storageMode = MTLStorageModePrivate; dtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> dtex = [dev newTextureWithDescriptor:dtd];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_shadow_occluder_w16"];
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        double clears[3] = { 0.8, 0.3, 0.9 };
        for (NSUInteger sl = 0; sl < 3; ++sl) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.depthAttachment.texture = dtex; rp.depthAttachment.slice = sl;
            rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = clears[sl];
            rp.depthAttachment.storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:pso]; [e setDepthStencilState:dss];
            if (sl != 1) [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLSamplerState> scmp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W18("601_tex_2d_array_depth_sample_cmp", "fs_depth_2da_cmp_w18", {
            [enc setFragmentTexture:dtex atIndex:0];
            [enc setFragmentSamplerState:scmp atIndex:0];
        });
    }

    // ---- 602: texture3d<int> (RGBA8Sint) compute write + fragment read ----
    if (!w_filter || strstr("602_tex_3d_read_write_sint", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Sint;
        td.width = 8; td.height = 8; td.depth = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_write_3d_sint_w18"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t3d atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 4)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W18("602_tex_3d_read_write_sint", "fs_read_3d_sint_w18", {
            [enc setFragmentTexture:t3d atIndex:0];
        });
    }

    // ---- 603: R8Unorm + RG8Unorm render targets + sample ----
    if (!w_filter || strstr("603_tex_r8unorm_rg8unorm_rt_sample", w_filter)) {
        MTLTextureDescriptor *td0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:32 height:32 mipmapped:NO];
        td0.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td0];
        MTLTextureDescriptor *td1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm width:32 height:32 mipmapped:NO];
        td1.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td1];
        MTLRenderPipelineDescriptor *p0d = [MTLRenderPipelineDescriptor new];
        p0d.vertexFunction = vs_fsq; p0d.fragmentFunction = [lib newFunctionWithName:@"fs_write_r16f_w16"];
        p0d.colorAttachments[0].pixelFormat = MTLPixelFormatR8Unorm;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:p0d error:nil];
        MTLRenderPipelineDescriptor *p1d = [MTLRenderPipelineDescriptor new];
        p1d.vertexFunction = vs_fsq; p1d.fragmentFunction = [lib newFunctionWithName:@"fs_write_rg32f_w16"];
        p1d.colorAttachments[0].pixelFormat = MTLPixelFormatRG8Unorm;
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
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W18("603_tex_r8unorm_rg8unorm_rt_sample", "fs_sample_pair_r_rg_w16", {
            [enc setFragmentTexture:t0 atIndex:0];
            [enc setFragmentTexture:t1 atIndex:1];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 604: R8Snorm + RG8Snorm textures sampled ----
    if (!w_filter || strstr("604_tex_r8snorm_rg8snorm_sample", w_filter)) {
        MTLTextureDescriptor *td0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Snorm width:16 height:16 mipmapped:NO];
        td0.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td0];
        MTLTextureDescriptor *td1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Snorm width:16 height:16 mipmapped:NO];
        td1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td1];
        int8_t b0[16 * 16], b1[16 * 16 * 2];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            b0[y * 16 + x] = (int8_t)(x * 16 - 120);
            b1[(y * 16 + x) * 2 + 0] = (int8_t)(x * 16 - 120);
            b1[(y * 16 + x) * 2 + 1] = (int8_t)(y * 16 - 120);
        }
        [t0 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:b0 bytesPerRow:16];
        [t1 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:b1 bytesPerRow:32];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W18("604_tex_r8snorm_rg8snorm_sample", "fs_sample_snorm_pair_w18", {
            [enc setFragmentTexture:t0 atIndex:0];
            [enc setFragmentTexture:t1 atIndex:1];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 605 / 606: RGBA8Unorm_sRGB & BGRA8Unorm_sRGB render target + sample ----
    #define RUN_SRGB_RT_W18(NAME, FMT) do { \
        if (!w_filter || strstr(NAME, w_filter)) { \
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(FMT) width:W height:H mipmapped:NO]; \
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; \
            id<MTLTexture> rt_s = [dev newTextureWithDescriptor:td]; \
            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new]; \
            rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_grad_color_w17"]; \
            rpd.colorAttachments[0].pixelFormat = (FMT); \
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil]; \
            id<MTLCommandBuffer> cb = [queue commandBuffer]; \
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor]; \
            rp.colorAttachments[0].texture = rt_s; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore; \
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp]; \
            [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e endEncoding]; \
            [cb commit]; [cb waitUntilCompleted]; \
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; \
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd]; \
            RUN_FSQ_W18(NAME, "fs_sample_plain_w17", { \
                [enc setFragmentTexture:rt_s atIndex:0]; \
                [enc setFragmentSamplerState:smp atIndex:0]; \
            }); \
        } \
    } while (0)
    RUN_SRGB_RT_W18("605_tex_rgba8srgb_rt_and_sample", MTLPixelFormatRGBA8Unorm_sRGB);
    RUN_SRGB_RT_W18("606_tex_bgra8srgb_rt_and_sample", MTLPixelFormatBGRA8Unorm_sRGB);
    #undef RUN_SRGB_RT_W18

    // ---- 607: TextureView with non-zero baseMipLevel=1 & baseArrayLayer=1 ----
    if (!w_filter || strstr("607_tex_view_mip_slice_subrange", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 3; td.mipmapLevelCount = 3;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> base = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl = 0; sl < 3; ++sl) for (NSUInteger lv = 0; lv < 3; ++lv) {
            NSUInteger sz = 16u >> lv;
            uint8_t buf[16 * 16 * 4];
            for (NSUInteger y = 0; y < sz; ++y) for (NSUInteger x = 0; x < sz; ++x) {
                NSUInteger i = (y * sz + x) * 4;
                buf[i+0] = (uint8_t)(sl * 80 + x * 12); buf[i+1] = (uint8_t)(lv * 80 + y * 12); buf[i+2] = 160; buf[i+3] = 255;
            }
            [base replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:lv slice:sl withBytes:buf bytesPerRow:sz * 4 bytesPerImage:sz * sz * 4];
        }
        id<MTLTexture> sub = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(1, 2) slices:NSMakeRange(1, 1)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W18("607_tex_view_mip_slice_subrange", "fs_sample_plain_w17", {
            [enc setFragmentTexture:sub atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 608: Query 3D & Cube dims/mips ----
    if (!w_filter || strstr("608_tex_query_3d_and_cube_dims", w_filter)) {
        MTLTextureDescriptor *td3 = [MTLTextureDescriptor new];
        td3.textureType = MTLTextureType3D; td3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td3.width = 16; td3.height = 8; td3.depth = 4; td3.mipmapLevelCount = 3; td3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:td3];
        MTLTextureDescriptor *tdc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        tdc.mipmapLevelCount = 4; tdc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tcb = [dev newTextureWithDescriptor:tdc];
        RUN_FSQ_W18("608_tex_query_3d_and_cube_dims", "fs_query_3d_cube_w18", {
            [enc setFragmentTexture:t3d atIndex:0];
            [enc setFragmentTexture:tcb atIndex:1];
        });
    }

    // ---- 609: Blit copyFromTexture 2D -> 2D array slice 1 ----
    if (!w_filter || strstr("609_blit_copy_tex2d_to_tex2da_slice", w_filter)) {
        MTLTextureDescriptor *td2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td2.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t2 = [dev newTextureWithDescriptor:td2];
        uint8_t b[16 * 16 * 4];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = (y * 16 + x) * 4;
            b[i+0] = (uint8_t)(x * 16); b[i+1] = (uint8_t)(240 - y * 15); b[i+2] = 200; b[i+3] = 255;
        }
        [t2 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:b bytesPerRow:16 * 4];
        MTLTextureDescriptor *tda = [MTLTextureDescriptor new];
        tda.textureType = MTLTextureType2DArray; tda.pixelFormat = MTLPixelFormatRGBA8Unorm;
        tda.width = 16; tda.height = 16; tda.arrayLength = 3; tda.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:tda];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(16, 16, 1)
                  toTexture:arr destinationSlice:1 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLTexture> v1 = [arr newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(1, 1)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W18("609_blit_copy_tex2d_to_tex2da_slice", "fs_sample_plain_w17", {
            [enc setFragmentTexture:v1 atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 610: Blit copyFromTexture 2D -> 3D depth slice z=2 ----
    if (!w_filter || strstr("610_blit_copy_tex2d_to_tex3d_slice", w_filter)) {
        MTLTextureDescriptor *td2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        td2.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t2 = [dev newTextureWithDescriptor:td2];
        uint8_t b[8 * 8 * 4], bz[8 * 8 * 4 * 4];
        memset(bz, 30, sizeof(bz));
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            int i = (y * 8 + x) * 4;
            b[i+0] = (uint8_t)(x * 32 + 10); b[i+1] = (uint8_t)(y * 32 + 10); b[i+2] = 240; b[i+3] = 255;
        }
        [t2 replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:b bytesPerRow:8 * 4];
        MTLTextureDescriptor *td3 = [MTLTextureDescriptor new];
        td3.textureType = MTLTextureType3D; td3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td3.width = 8; td3.height = 8; td3.depth = 4; td3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td3];
        [t3 replaceRegion:MTLRegionMake3D(0, 0, 0, 8, 8, 4) mipmapLevel:0 slice:0 withBytes:bz bytesPerRow:8 * 4 bytesPerImage:8 * 8 * 4];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1)
                  toTexture:t3 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 2)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W18("610_blit_copy_tex2d_to_tex3d_slice", "fs_sample_3d_lod_bias_w16", {
            [enc setFragmentTexture:t3 atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 611: Blit copyFromTexture cube face 4 -> 2D ----
    if (!w_filter || strstr("611_blit_copy_texcube_face_to_tex2d", w_filter)) {
        MTLTextureDescriptor *tdc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        tdc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:tdc];
        for (NSUInteger f = 0; f < 6; ++f) {
            uint8_t b[16 * 16 * 4];
            for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                int i = (y * 16 + x) * 4;
                b[i+0] = (uint8_t)(f * 40 + x * 4); b[i+1] = (uint8_t)(y * 15); b[i+2] = 220; b[i+3] = 255;
            }
            [cube replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:f withBytes:b bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        }
        MTLTextureDescriptor *td2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td2.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t2 = [dev newTextureWithDescriptor:td2];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:cube sourceSlice:4 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(16, 16, 1)
                  toTexture:t2 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W18("611_blit_copy_texcube_face_to_tex2d", "fs_sample_plain_w17", {
            [enc setFragmentTexture:t2 atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 612: Blit generateMipmapsForTexture on 3D texture ----
    if (!w_filter || strstr("612_blit_gen_mips_3d_texture", w_filter)) {
        MTLTextureDescriptor *td3 = [MTLTextureDescriptor new];
        td3.textureType = MTLTextureType3D; td3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td3.width = 8; td3.height = 8; td3.depth = 8; td3.mipmapLevelCount = 3;
        td3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td3];
        uint8_t b[8 * 8 * 8 * 4];
        for (int z = 0; z < 8; ++z) for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            int i = ((z * 8 + y) * 8 + x) * 4;
            uint8_t chk = ((x ^ y ^ z) & 1) ? 240 : 40;
            b[i+0] = chk; b[i+1] = (uint8_t)(y * 30); b[i+2] = (uint8_t)(z * 30 + 30); b[i+3] = 255;
        }
        [t3 replaceRegion:MTLRegionMake3D(0, 0, 0, 8, 8, 8) mipmapLevel:0 slice:0 withBytes:b bytesPerRow:8 * 4 bytesPerImage:8 * 8 * 4];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be generateMipmapsForTexture:t3];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W18("612_blit_gen_mips_3d_texture", "fs_sample_3d_lod_bias_w16", {
            [enc setFragmentTexture:t3 atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 613: Unnormalized Short4 + UShort4 vertex attributes ----
    if (!w_filter || strstr("613_vtx_format_ushort4_short4_raw", w_filter)) {
        typedef struct { float x, y; int16_t sc[4]; uint16_t uc[4]; } VS16W18;
        VS16W18 verts[6] = {
            {-0.9f,-0.9f, {-800, 600, 200, 0}, {1800, 200, 400, 0}},
            { 0.9f,-0.9f, { 800,-600, 400, 0}, { 200,1800, 400, 0}},
            { 0.9f, 0.9f, { 200, 800,-800, 0}, { 400, 200,1800, 0}},
            {-0.9f,-0.9f, {-800, 600, 200, 0}, {1800, 200, 400, 0}},
            { 0.9f, 0.9f, { 200, 800,-800, 0}, { 400, 200,1800, 0}},
            {-0.9f, 0.9f, { 600,-400, 800, 0}, {1600,1600, 400, 0}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatShort4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUShort4; vd.attributes[2].offset = 16; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VS16W18);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_vfmt_s16_w18"];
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
        dump_tex2d_rgba8(out_dir, "613_vtx_format_ushort4_short4_raw", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 614: Unnormalized Char4 + UChar4 vertex attributes ----
    if (!w_filter || strstr("614_vtx_format_uchar4_char4_raw", w_filter)) {
        typedef struct { float x, y; int8_t sc[4]; uint8_t uc[4]; } VS8W18;
        VS8W18 verts[6] = {
            {-0.9f,-0.9f, {-100, 80, 20, 0}, {240, 20, 40, 255}},
            { 0.9f,-0.9f, { 100,-80, 40, 0}, { 20,240, 40, 255}},
            { 0.9f, 0.9f, {  20,100,-100,0}, { 40, 20,240, 255}},
            {-0.9f,-0.9f, {-100, 80, 20, 0}, {240, 20, 40, 255}},
            { 0.9f, 0.9f, {  20,100,-100,0}, { 40, 20,240, 255}},
            {-0.9f, 0.9f, {  80,-50, 90, 0}, {200,200, 40, 255}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatChar4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUChar4; vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VS8W18);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_vfmt_s8_w18"];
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
        dump_tex2d_rgba8(out_dir, "614_vtx_format_uchar4_char4_raw", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 615: [[clip_distance]] [2] ----
    if (!w_filter || strstr("615_vtx_clip_distance_2_planes", w_filter)) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_clip2_w18"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_clip2_w18"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.15, 1.0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "615_vtx_clip_distance_2_planes", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 616: Indirect indexed UInt16 draw from compute ----
    if (!w_filter || strstr("616_vtx_indirect_draw_indexed_u16", w_filter)) {
        typedef struct { float x, y, r, g, b, a; } VI18;
        VI18 verts[6] = {
            {0,0, 0,0,0,1}, {0,0, 0,0,0,1},
            {-0.8f,-0.8f, 0.2f,0.8f,0.3f,1.0f}, { 0.8f,-0.8f, 0.8f,0.3f,0.2f,1.0f},
            { 0.8f, 0.8f, 0.3f,0.2f,0.9f,1.0f}, {-0.8f, 0.8f, 0.9f,0.8f,0.2f,1.0f},
        };
        uint16_t idxs[6] = { 0, 1, 2, 0, 2, 3 };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idxs length:sizeof(idxs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ind = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        memset(ind.contents, 0, 32);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_gen_idx_indirect_w18"] error:nil];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VI18);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_idx_base_w16"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ind offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 indirectBuffer:ind indirectBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "616_vtx_indirect_draw_indexed_u16", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 617: Depth compare Greater / GreaterEqual / NotEqual / Never ----
    if (!w_filter || strstr("617_rp_depth_compare_all_4_quads", w_filter)) {
        typedef struct { float x, y, z, r, g, b, a; } VD18;
        VD18 q[6] = {
            {-1,-1,0.5f, 0.2f,0.9f,0.4f,1}, { 1,-1,0.5f, 0.9f,0.4f,0.2f,1}, { 1, 1,0.5f, 0.4f,0.2f,0.9f,1},
            {-1,-1,0.5f, 0.2f,0.9f,0.4f,1}, { 1, 1,0.5f, 0.4f,0.2f,0.9f,1}, {-1, 1,0.5f, 0.9f,0.9f,0.2f,1},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VD18);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w17"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLCompareFunction cmps[4] = { MTLCompareFunctionGreater, MTLCompareFunctionGreaterEqual, MTLCompareFunctionNotEqual, MTLCompareFunctionNever };
        MTLScissorRect scs[4] = { {0,0,32,32}, {32,0,32,32}, {0,32,32,32}, {32,32,32,32} };
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        MTLTextureDescriptor *dtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        dtd.storageMode = MTLStorageModePrivate; dtd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dtd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.2, 1.0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 0.5; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        for (int i = 0; i < 4; ++i) {
            MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
            dsd.depthCompareFunction = cmps[i]; dsd.depthWriteEnabled = NO;
            [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:dsd]];
            [enc setScissorRect:scs[i]];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "617_rp_depth_compare_all_4_quads", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 618: Stencil IncrementWrap / DecrementWrap / Invert ----
    if (!w_filter || strstr("618_rp_stencil_wrap_inc_dec_invert", w_filter)) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_grad_color_w17"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLDepthStencilDescriptor *d_inc = [MTLDepthStencilDescriptor new];
        d_inc.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d_inc.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        d_inc.backFaceStencil = d_inc.frontFaceStencil;
        MTLDepthStencilDescriptor *d_inv = [MTLDepthStencilDescriptor new];
        d_inv.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d_inv.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationInvert;
        d_inv.backFaceStencil = d_inv.frontFaceStencil;
        MTLDepthStencilDescriptor *d_eq = [MTLDepthStencilDescriptor new];
        d_eq.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d_eq.backFaceStencil = d_eq.frontFaceStencil;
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
        rp.stencilAttachment.clearStencil = 255; rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        // Left half: 255 -> IncrementWrap -> 0
        [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:d_inc]];
        [enc setScissorRect:(MTLScissorRect){0, 0, W/2, H}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Right half: 255 -> Invert -> 0
        [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:d_inv]];
        [enc setScissorRect:(MTLScissorRect){W/2, 0, W/2, H}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Full screen test stencil == 0 -> both halves pass!
        [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:d_eq]];
        [enc setStencilReferenceValue:0];
        [enc setScissorRect:(MTLScissorRect){0, 0, W, H}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "618_rp_stencil_wrap_inc_dec_invert", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 619: Scissor clipping lines & triangles ----
    if (!w_filter || strstr("619_rp_scissor_clip_line_and_tri", w_filter)) {
        typedef struct { float x, y, r, g, b, a; } VL18;
        VL18 lines[4] = {
            {-1.0f, 0.0f, 1,1,0,1}, { 1.0f, 0.0f, 1,1,0,1},
            { 0.0f,-1.0f, 0,1,1,1}, { 0.0f, 1.0f, 0,1,1,1},
        };
        id<MTLBuffer> lb = [dev newBufferWithBytes:lines length:sizeof(lines) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VL18);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_grad_color_w17"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso_t = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_idx_base_w16"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd2.vertexDescriptor = vd; rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso_l = [dev newRenderPipelineStateWithDescriptor:rpd2 error:nil];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.1, 1.0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setScissorRect:(MTLScissorRect){12, 12, 40, 40}];
        [enc setRenderPipelineState:pso_t]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setRenderPipelineState:pso_l]; [enc setVertexBuffer:lb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "619_rp_scissor_clip_line_and_tri", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 620: Multi-pass Depth32Float Store -> Load ----
    if (!w_filter || strstr("620_rp_multi_pass_depth_load_store", w_filter)) {
        typedef struct { float x, y, z, r, g, b, a; } VMP18;
        VMP18 nearq[6] = {
            {-0.5f,-0.5f,0.3f, 0.9f,0.2f,0.2f,1}, { 0.5f,-0.5f,0.3f, 0.9f,0.2f,0.2f,1}, { 0.5f, 0.5f,0.3f, 0.9f,0.2f,0.2f,1},
            {-0.5f,-0.5f,0.3f, 0.9f,0.2f,0.2f,1}, { 0.5f, 0.5f,0.3f, 0.9f,0.2f,0.2f,1}, {-0.5f, 0.5f,0.3f, 0.9f,0.2f,0.2f,1},
        };
        VMP18 farq[6] = {
            {-0.9f,-0.9f,0.7f, 0.2f,0.8f,0.9f,1}, { 0.9f,-0.9f,0.7f, 0.2f,0.8f,0.9f,1}, { 0.9f, 0.9f,0.7f, 0.2f,0.8f,0.9f,1},
            {-0.9f,-0.9f,0.7f, 0.2f,0.8f,0.9f,1}, { 0.9f, 0.9f,0.7f, 0.2f,0.8f,0.9f,1}, {-0.9f, 0.9f,0.7f, 0.2f,0.8f,0.9f,1},
        };
        id<MTLBuffer> b1 = [dev newBufferWithBytes:nearq length:sizeof(nearq) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:farq length:sizeof(farq) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VMP18);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w17"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        MTLTextureDescriptor *dtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        dtd.storageMode = MTLStorageModePrivate; dtd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dtd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.clearDepth = 1.0; rp1.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso]; [e1 setDepthStencilState:dss]; [e1 setVertexBuffer:b1 offset:0 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e1 endEncoding];
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionLoad; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp2.depthAttachment.texture = dt; rp2.depthAttachment.loadAction = MTLLoadActionLoad; rp2.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso]; [e2 setDepthStencilState:dss]; [e2 setVertexBuffer:b2 offset:0 atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "620_rp_multi_pass_depth_load_store", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 621: device atomic_uint min/max/cmpxchg (> 2^31) ----
    if (!w_filter || strstr("621_comp_atomic_u32_min_max_cmpxchg", w_filter)) {
        id<MTLBuffer> acc = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> out = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        uint32_t *ap = (uint32_t *)acc.contents;
        ap[0] = 0xFFFFFFFFu; ap[1] = 0u; ap[2] = 0x80000001u; ap[3] = 0u;
        memset(out.contents, 0, 32);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_atomic_u32_minmax_w18"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:acc offset:0 atIndex:0]; [ce setBuffer:out offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> resb = [dev newBufferWithLength:28 options:MTLResourceStorageModeShared];
        memcpy(resb.contents, acc.contents, 12);
        memcpy((uint8_t *)resb.contents + 12, out.contents, 16);
        dump_buf_u32(out_dir, "621_comp_atomic_u32_min_max_cmpxchg", resb, 7);
    }

    // ---- 622: Threadgroup parallel prefix sum across 32 threads ----
    if (!w_filter || strstr("622_comp_tg_prefix_scan_32", w_filter)) {
        id<MTLBuffer> ib = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 32; ++i) ip[i] = i + 1u;
        memset(ob.contents, 0, 128);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_tg_scan32_w18"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "622_comp_tg_prefix_scan_32", ob, 32);
    }

    // ---- 623..625: SIMD prefix product, quad ops, int64 min/max/abs/clamp ----
    #define RUN_COMP_1BUF_W18(NAME, FNAME, TG_X, CNT) do { \
        if (!w_filter || strstr(NAME, w_filter)) { \
            id<MTLBuffer> out = [dev newBufferWithLength:(CNT)*4 options:MTLResourceStorageModeShared]; \
            memset(out.contents, 0, (CNT)*4); \
            id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@FNAME] error:nil]; \
            id<MTLCommandBuffer> cb = [queue commandBuffer]; \
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder]; \
            [ce setComputePipelineState:cps]; [ce setBuffer:out offset:0 atIndex:0]; \
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(TG_X, 1, 1)]; \
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted]; \
            dump_buf_u32(out_dir, NAME, out, CNT); \
        } \
    } while (0)
    RUN_COMP_1BUF_W18("623_comp_simd_prefix_prod_and_min", "cs_simd_prefix_prod_w18", 32, 16);
    RUN_COMP_1BUF_W18("624_comp_quad_shuffle_and_broadcast", "cs_quad_ops_w18", 32, 16);
    RUN_COMP_1BUF_W18("625_comp_int64_min_max_abs_clamp", "cs_int64_minmax_abs_w18", 8, 64);
    #undef RUN_COMP_1BUF_W18

    // ---- 626: device int64_t* / uint64_t* SSBO load/store ----
    if (!w_filter || strstr("626_comp_int64_ssbo_load_store_arr", w_filter)) {
        id<MTLBuffer> ib = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        int64_t *ip = (int64_t *)ib.contents;
        for (int i = 0; i < 16; ++i) ip[i] = (int64_t)(i - 8) * 10000000000LL + i * 7;
        memset(ob.contents, 0, 128);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_int64_ssbo_rw_w18"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "626_comp_int64_ssbo_load_store_arr", ob, 32);
    }

    // ---- 627: setBytes + non-zero buffer offset in compute ----
    if (!w_filter || strstr("627_comp_set_bytes_and_buf_offset", w_filter)) {
        struct { uint32_t mul, add, xorv, pad; } params = { 13u, 77u, 0x5A5Au, 0u };
        id<MTLBuffer> ib = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 64; ++i) ip[i] = i * 11u + 3u;
        memset(ob.contents, 0, 128);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_setbytes_offset_w18"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBytes:&params length:sizeof(params) atIndex:0];
        [ce setBuffer:ib offset:64 atIndex:1];
        [ce setBuffer:ob offset:0 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "627_comp_set_bytes_and_buf_offset", ob, 32);
    }

    // ---- 628: E2E HDR Bloom (RGBA16Float -> bright+blur compute -> tone-map composite) ----
    if (!w_filter || strstr("628_e2e_bloom_bright_blur_composite", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> hdr = [dev newTextureWithDescriptor:td];
        id<MTLTexture> bloom = [dev newTextureWithDescriptor:td];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_hdr_scene_w18"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_bloom_blur_w18"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = hdr; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e endEncoding];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:hdr atIndex:0]; [ce setTexture:bloom atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W18("628_e2e_bloom_bright_blur_composite", "fs_tonemap_comp_w18", {
            [enc setFragmentTexture:hdr atIndex:0];
            [enc setFragmentTexture:bloom atIndex:1];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    #undef RUN_FSQ_W18
}
