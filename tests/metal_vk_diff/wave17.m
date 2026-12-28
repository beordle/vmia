// Wave 17 differential tests: Tests 549..588 (+40 tests -> 600 total milestone!)
// Included directly by runner.m

static void run_wave17_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir,
                             const char *w_filter) {
    id<MTLFunction> vs_fsq = [lib newFunctionWithName:@"vs_fullscreen"];

    #define RUN_FSQ_W17(NAME, FNAME, BIND_BLOCK) do { \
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

    // ---- 549..552: Geometric, relational, derivatives, half matrices ----
    RUN_FSQ_W17("549_frag_geometric_vec_all", "fs_geo_vec_all_w17", {});
    RUN_FSQ_W17("550_frag_relational_vec_all", "fs_rel_vec_all_w17", {});
    RUN_FSQ_W17("551_frag_derivatives_dfdx_dfdy_fwidth", "fs_deriv_w17", {});
    RUN_FSQ_W17("552_frag_half_mat2x2_mat3x3_mul", "fs_half_mat_w17", {});

    // ---- 553: Function constants (bool, uint, float, float4) ----
    if (!w_filter || strstr("553_frag_func_const_vec_and_bool", w_filter)) {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        BOOL en = YES; uint32_t mode = 2u; float scale = 0.85f;
        float tint[4] = { 0.9f, 0.4f, 0.2f, 1.0f };
        [fcv setConstantValue:&en type:MTLDataTypeBool atIndex:70];
        [fcv setConstantValue:&mode type:MTLDataTypeUInt atIndex:71];
        [fcv setConstantValue:&scale type:MTLDataTypeFloat atIndex:72];
        [fcv setConstantValue:tint type:MTLDataTypeFloat4 atIndex:73];
        id<MTLFunction> fn = [lib newFunctionWithName:@"fs_func_const_w17" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = fn;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "553_frag_func_const_vec_and_bool", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 554..557: Early return/discard, as_type, fma+copysign half, local 2D array ----
    RUN_FSQ_W17("554_frag_early_return_discard_mix", "fs_early_ret_discard_w17", {});
    RUN_FSQ_W17("555_frag_as_type_bitcast_all", "fs_as_type_all_w17", {});
    RUN_FSQ_W17("556_frag_saturate_fma_mad_vec", "fs_fma_copysign_half_w17", {});
    RUN_FSQ_W17("557_frag_local_2d_array_dyn", "fs_local_2d_arr_w17", {});

    // ---- 558: Fragment shader reading & writing device SSBO + color RT ----
    if (!w_filter || strstr("558_frag_ssbo_struct_read_write", w_filter)) {
        typedef struct { float col[4]; float weight; float pad[3]; } FIn17;
        FIn17 in_data[8];
        for (int i = 0; i < 8; ++i) {
            in_data[i].col[0] = (float)(i + 1) / 9.0f;
            in_data[i].col[1] = 1.0f - (float)i / 8.0f;
            in_data[i].col[2] = 0.5f;
            in_data[i].col[3] = 1.0f;
            in_data[i].weight = 0.6f + 0.05f * (float)i;
            in_data[i].pad[0] = in_data[i].pad[1] = in_data[i].pad[2] = 0.0f;
        }
        id<MTLBuffer> ib = [dev newBufferWithBytes:in_data length:sizeof(in_data) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64);
        RUN_FSQ_W17("558_frag_ssbo_struct_read_write", "fs_ssbo_rw_w17", {
            [enc setFragmentBuffer:ib offset:0 atIndex:0];
            [enc setFragmentBuffer:ob offset:0 atIndex:1];
        });
    }

    // ---- 559: texture1d compute write + fragment read & sample ----
    if (!w_filter || strstr("559_tex_1d_read_write_compute", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t1d = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_write_1d_w17"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t1d atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W17("559_tex_1d_read_write_compute", "fs_read_sample_1d_w17", {
            [enc setFragmentTexture:t1d atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 560: texture2d sample with ConstOffset ----
    if (!w_filter || strstr("560_tex_2d_sample_const_offset_all", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        td.mipmapLevelCount = 3; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        for (NSUInteger lv = 0; lv < 3; ++lv) {
            NSUInteger sz = 16u >> lv;
            uint8_t buf[16 * 16 * 4];
            for (NSUInteger y = 0; y < sz; ++y) for (NSUInteger x = 0; x < sz; ++x) {
                NSUInteger i = (y * sz + x) * 4;
                buf[i+0] = (uint8_t)(x * (255 / sz)); buf[i+1] = (uint8_t)(y * (255 / sz));
                buf[i+2] = (uint8_t)(lv * 90 + 40); buf[i+3] = 255;
            }
            [tex replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:lv withBytes:buf bytesPerRow:sz * 4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W17("560_tex_2d_sample_const_offset_all", "fs_sample_2d_offsets_w17", {
            [enc setFragmentTexture:tex atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 561: texture2d gather all 4 components ----
    if (!w_filter || strstr("561_tex_2d_gather_rgba_channels", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t buf[16 * 16 * 4];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = (y * 16 + x) * 4;
            buf[i+0] = (uint8_t)(x * 16); buf[i+1] = (uint8_t)(y * 16);
            buf[i+2] = (uint8_t)(((x + y) & 15) * 16); buf[i+3] = (uint8_t)(255 - x * 12);
        }
        [tex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:buf bytesPerRow:16 * 4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W17("561_tex_2d_gather_rgba_channels", "fs_gather_all_comp_w17", {
            [enc setFragmentTexture:tex atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 562: texturecube_array sample with level(lod) ----
    if (!w_filter || strstr("562_tex_cube_array_sample_lod", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureTypeCubeArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.arrayLength = 2; td.mipmapLevelCount = 2;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        for (NSUInteger sl = 0; sl < 12; ++sl) {
            for (NSUInteger lv = 0; lv < 2; ++lv) {
                NSUInteger sz = 8u >> lv;
                uint8_t buf[8 * 8 * 4];
                for (NSUInteger y = 0; y < sz; ++y) for (NSUInteger x = 0; x < sz; ++x) {
                    NSUInteger i = (y * sz + x) * 4;
                    buf[i+0] = (uint8_t)((sl % 6) * 40 + x * 10);
                    buf[i+1] = (uint8_t)((sl / 6) * 140 + y * 15);
                    buf[i+2] = (uint8_t)(lv * 120 + 60);
                    buf[i+3] = 255;
                }
                [tex replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:lv slice:sl withBytes:buf bytesPerRow:sz * 4 bytesPerImage:sz * sz * 4];
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W17("562_tex_cube_array_sample_lod", "fs_sample_cube_arr_w17", {
            [enc setFragmentTexture:tex atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 563: RGB10A2Unorm render target + sample ----
    if (!w_filter || strstr("563_tex_rgb10a2unorm_rt_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGB10A2Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt10 = [dev newTextureWithDescriptor:td];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_grad_color_w17"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGB10A2Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt10; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W17("563_tex_rgb10a2unorm_rt_and_sample", "fs_sample_plain_w17", {
            [enc setFragmentTexture:rt10 atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 564: RG11B10Float render target + sample ----
    if (!w_filter || strstr("564_tex_rg11b10float_rt_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG11B10Float width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt11 = [dev newTextureWithDescriptor:td];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_grad_color_w17"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRG11B10Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt11; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W17("564_tex_rg11b10float_rt_and_sample", "fs_sample_plain_w17", {
            [enc setFragmentTexture:rt11 atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 565: RGBA32Sint + RGBA32Uint compute write + fragment read ----
    if (!w_filter || strstr("565_tex_rgba32sint_rgba32uint_rw", w_filter)) {
        MTLTextureDescriptor *tds = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Sint width:16 height:16 mipmapped:NO];
        tds.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> ts = [dev newTextureWithDescriptor:tds];
        MTLTextureDescriptor *tdu = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Uint width:16 height:16 mipmapped:NO];
        tdu.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tu = [dev newTextureWithDescriptor:tdu];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_write_i32_u32_w17"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:ts atIndex:0]; [ce setTexture:tu atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W17("565_tex_rgba32sint_rgba32uint_rw", "fs_read_i32_u32_w17", {
            [enc setFragmentTexture:ts atIndex:0];
            [enc setFragmentTexture:tu atIndex:1];
        });
    }

    // ---- 566: Custom MSAA4 resolve via texture2d_ms::read + get_num_samples ----
    if (!w_filter || strstr("566_tex_2d_msaa4_resolve_custom", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.textureType = MTLTextureType2DMultisample; td.sampleCount = 4;
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> mst = [dev newTextureWithDescriptor:td];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_grad_color_w17"];
        rpd.rasterSampleCount = 4;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = mst; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.1, 1.0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W17("566_tex_2d_msaa4_resolve_custom", "fs_msaa_resolve_w17", {
            [enc setFragmentTexture:mst atIndex:0];
        });
    }

    // ---- 567: TextureView pixel format reinterpretation (RGBA8Unorm -> RGBA8Uint) ----
    if (!w_filter || strstr("567_tex_view_pixel_format_reinterpret", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> base = [dev newTextureWithDescriptor:td];
        uint8_t buf[16 * 16 * 4];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = (y * 16 + x) * 4;
            buf[i+0] = (uint8_t)(x * 15 + 10); buf[i+1] = (uint8_t)(y * 15 + 5); buf[i+2] = 190; buf[i+3] = 255;
        }
        [base replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:buf bytesPerRow:16 * 4];
        id<MTLTexture> uview = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Uint];
        RUN_FSQ_W17("567_tex_view_pixel_format_reinterpret", "fs_read_u8_view_w17", {
            [enc setFragmentTexture:uview atIndex:0];
        });
    }

    // ---- 568: Unnormalized coordinates sampler ----
    if (!w_filter || strstr("568_tex_sampler_aniso_and_unnorm", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t buf[32 * 32 * 4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            int i = (y * 32 + x) * 4;
            buf[i+0] = (uint8_t)(x * 8); buf[i+1] = (uint8_t)(y * 8); buf[i+2] = (uint8_t)((x ^ y) * 8); buf[i+3] = 255;
        }
        [tex replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:buf bytesPerRow:32 * 4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.normalizedCoordinates = NO;
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W17("568_tex_sampler_aniso_and_unnorm", "fs_sample_unnorm_w17", {
            [enc setFragmentTexture:tex atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 569: Blit copyFromBuffer with non-zero offsets ----
    if (!w_filter || strstr("569_blit_copy_buf_to_buf_offsets", w_filter)) {
        id<MTLBuffer> src = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> dst = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        uint32_t *sp = (uint32_t *)src.contents;
        for (uint32_t i = 0; i < 64; ++i) sp[i] = 0x10000000u + i * 0x0101u;
        memset(dst.contents, 0xCC, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:src sourceOffset:12 toBuffer:dst destinationOffset:28 size:64];
        [be copyFromBuffer:src sourceOffset:100 toBuffer:dst destinationOffset:120 size:48];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "569_blit_copy_buf_to_buf_offsets", dst, 64);
    }

    // ---- 570: Blit copyFromTexture 3D slice z=3 -> 2D texture ----
    if (!w_filter || strstr("570_blit_copy_tex3d_slice_to_tex2d", w_filter)) {
        MTLTextureDescriptor *td3 = [MTLTextureDescriptor new];
        td3.textureType = MTLTextureType3D; td3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td3.width = 16; td3.height = 16; td3.depth = 8; td3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:td3];
        uint8_t b3[16 * 16 * 8 * 4];
        for (int z = 0; z < 8; ++z) for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = ((z * 16 + y) * 16 + x) * 4;
            b3[i+0] = (uint8_t)(z * 30 + x * 4); b3[i+1] = (uint8_t)(y * 15); b3[i+2] = (uint8_t)(240 - z * 25); b3[i+3] = 255;
        }
        [t3d replaceRegion:MTLRegionMake3D(0, 0, 0, 16, 16, 8) mipmapLevel:0 slice:0 withBytes:b3 bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        MTLTextureDescriptor *td2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td2.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t2d = [dev newTextureWithDescriptor:td2];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t3d sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 3) sourceSize:MTLSizeMake(16, 16, 1)
                  toTexture:t2d destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W17("570_blit_copy_tex3d_slice_to_tex2d", "fs_sample_plain_w17", {
            [enc setFragmentTexture:t2d atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 571: Blit copyFromTexture mip 1 -> buffer ----
    if (!w_filter || strstr("571_blit_copy_tex2d_to_buf_mip1", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        td.mipmapLevelCount = 2; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t m1[8 * 8 * 4];
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            int i = (y * 8 + x) * 4;
            m1[i+0] = (uint8_t)(x * 32 + 5); m1[i+1] = (uint8_t)(y * 32 + 7); m1[i+2] = 0xAA; m1[i+3] = 255;
        }
        [tex replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:1 withBytes:m1 bytesPerRow:8 * 4];
        id<MTLBuffer> buf = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        memset(buf.contents, 0, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1)
                   toBuffer:buf destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:256];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "571_blit_copy_tex2d_to_buf_mip1", buf, 64);
    }

    // ---- 572: Blit copyFromBuffer -> 3D texture with padded row & image strides ----
    if (!w_filter || strstr("572_blit_copy_buf_to_tex3d_stride", w_filter)) {
        const NSUInteger bpr = 48; // 8*4=32 + 16 pad
        const NSUInteger bpi = bpr * 10; // 8 rows + 2 pad rows
        id<MTLBuffer> buf = [dev newBufferWithLength:bpi * 4 options:MTLResourceStorageModeShared];
        memset(buf.contents, 0xEE, bpi * 4);
        uint8_t *bp = (uint8_t *)buf.contents;
        for (NSUInteger z = 0; z < 4; ++z) for (NSUInteger y = 0; y < 8; ++y) for (NSUInteger x = 0; x < 8; ++x) {
            uint8_t *p = bp + z * bpi + y * bpr + x * 4;
            p[0] = (uint8_t)(x * 30 + 10); p[1] = (uint8_t)(y * 30 + 10); p[2] = (uint8_t)(z * 60 + 20); p[3] = 255;
        }
        MTLTextureDescriptor *td3 = [MTLTextureDescriptor new];
        td3.textureType = MTLTextureType3D; td3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td3.width = 8; td3.height = 8; td3.depth = 4; td3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:td3];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:buf sourceOffset:0 sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:MTLSizeMake(8, 8, 4)
                 toTexture:t3d destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W17("572_blit_copy_buf_to_tex3d_stride", "fs_sample_3d_lod_bias_w16", {
            [enc setFragmentTexture:t3d atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 573: Unnormalized integer vertex attributes (Short2, Int4, UInt4) ----
    if (!w_filter || strstr("573_vtx_format_int4_uint4_short2", w_filter)) {
        typedef struct { int16_t x, y; int32_t sc[4]; uint32_t uc[4]; } VInt17;
        VInt17 verts[6] = {
            {-900,-900, {-80, 60, 20, 0}, {240, 20, 40, 255}},
            { 900,-900, { 80,-60, 40, 0}, { 20,240, 40, 255}},
            { 900, 900, { 20, 80,-80, 0}, { 40, 20,240, 255}},
            {-900,-900, {-80, 60, 20, 0}, {240, 20, 40, 255}},
            { 900, 900, { 20, 80,-80, 0}, { 40, 20,240, 255}},
            {-900, 900, { 60,-40, 80, 0}, {200,200, 40, 255}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatShort2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatInt4; vd.attributes[1].offset = 4; vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUInt4; vd.attributes[2].offset = 20; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VInt17);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_vfmt_int_w17"];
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
        dump_tex2d_rgba8(out_dir, "573_vtx_format_int4_uint4_short2", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 574: TriangleStrip with UInt32 primitive restart 0xFFFFFFFF ----
    if (!w_filter || strstr("574_vtx_indexed_u32_restart_strip", w_filter)) {
        typedef struct { float x, y, r, g, b, a; } VR17;
        VR17 verts[8] = {
            {-0.9f,-0.8f, 0.9f,0.2f,0.2f,1.0f}, {-0.2f,-0.8f, 0.9f,0.6f,0.2f,1.0f},
            {-0.9f, 0.8f, 0.2f,0.9f,0.2f,1.0f}, {-0.2f, 0.8f, 0.2f,0.9f,0.6f,1.0f},
            { 0.2f,-0.8f, 0.2f,0.2f,0.9f,1.0f}, { 0.9f,-0.8f, 0.6f,0.2f,0.9f,1.0f},
            { 0.2f, 0.8f, 0.9f,0.2f,0.8f,1.0f}, { 0.9f, 0.8f, 0.9f,0.9f,0.2f,1.0f},
        };
        uint32_t idxs[9] = { 0, 1, 2, 3, 0xFFFFFFFFu, 4, 5, 6, 7 };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idxs length:sizeof(idxs) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VR17);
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
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "574_vtx_indexed_u32_restart_strip", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 575: Multi-viewport + multi-scissor 4 quadrants ----
    if (!w_filter || strstr("575_vtx_viewport_scissor_multi", w_filter)) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_grad_color_w17"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.1, 1.0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        MTLViewport vps[4] = {
            {0, 0, 32, 32, 0, 1}, {32, 0, 32, 32, 0, 1},
            {0, 32, 32, 32, 0, 1}, {32, 32, 32, 32, 0, 1},
        };
        MTLScissorRect scs[4] = {
            {2, 2, 28, 28}, {34, 2, 28, 28},
            {2, 34, 28, 28}, {34, 34, 28, 28},
        };
        for (int q = 0; q < 4; ++q) {
            [enc setViewport:vps[q]];
            [enc setScissorRect:scs[q]];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "575_vtx_viewport_scissor_multi", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 576: Depth bias resolving coplanar z=0.5 quads ----
    if (!w_filter || strstr("576_vtx_depth_bias_polygon_offset", w_filter)) {
        typedef struct { float x, y, z, r, g, b, a; } VZ17;
        VZ17 q1[6] = {
            {-0.8f,-0.8f,0.5f, 0.9f,0.1f,0.1f,1}, { 0.8f,-0.8f,0.5f, 0.9f,0.1f,0.1f,1}, { 0.8f, 0.8f,0.5f, 0.9f,0.1f,0.1f,1},
            {-0.8f,-0.8f,0.5f, 0.9f,0.1f,0.1f,1}, { 0.8f, 0.8f,0.5f, 0.9f,0.1f,0.1f,1}, {-0.8f, 0.8f,0.5f, 0.9f,0.1f,0.1f,1},
        };
        VZ17 q2[6] = {
            {-0.4f,-0.4f,0.5f, 0.1f,0.9f,0.2f,1}, { 0.4f,-0.4f,0.5f, 0.1f,0.9f,0.2f,1}, { 0.4f, 0.4f,0.5f, 0.1f,0.9f,0.2f,1},
            {-0.4f,-0.4f,0.5f, 0.1f,0.9f,0.2f,1}, { 0.4f, 0.4f,0.5f, 0.1f,0.9f,0.2f,1}, {-0.4f, 0.4f,0.5f, 0.1f,0.9f,0.2f,1},
        };
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VZ17);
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
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBuffer:b1 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthBias:-10.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBuffer:b2 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "576_vtx_depth_bias_polygon_offset", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 577: 2-target MRT with DIFFERENT per-target blend states ----
    if (!w_filter || strstr("577_rp_mrt_per_target_blend_state", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_blend_w17"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[0].blendingEnabled = YES;
        rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rpd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[1].blendingEnabled = YES;
        rpd.colorAttachments[1].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        rpd.colorAttachments[1].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = t0; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.2, 0.2, 1.0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[1].texture = t1; rp.colorAttachments[1].loadAction = MTLLoadActionClear;
        rp.colorAttachments[1].clearColor = MTLClearColorMake(0.1, 0.8, 0.2, 1.0); rp.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W17("577_rp_mrt_per_target_blend_state", "fs_mrt2_combine_w17", {
            [enc setFragmentTexture:t0 atIndex:0];
            [enc setFragmentTexture:t1 atIndex:1];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 578: DepthClipModeClamp vs Clip ----
    if (!w_filter || strstr("578_rp_depth_clip_mode_clamp", w_filter)) {
        typedef struct { float x, y, z, r, g, b, a; } VC17;
        VC17 q[6] = {
            {-0.8f,-0.8f,-0.5f, 0.2f,0.8f,0.9f,1}, { 0.8f,-0.8f,1.5f, 0.9f,0.8f,0.2f,1}, { 0.8f, 0.8f,1.5f, 0.9f,0.2f,0.8f,1},
            {-0.8f,-0.8f,-0.5f, 0.2f,0.8f,0.9f,1}, { 0.8f, 0.8f,1.5f, 0.9f,0.2f,0.8f,1}, {-0.8f, 0.8f,-0.5f, 0.2f,0.9f,0.4f,1},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VC17);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w17"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLessEqual; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        MTLTextureDescriptor *dtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        dtd.storageMode = MTLStorageModePrivate; dtd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dtd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setDepthClipMode:MTLDepthClipModeClamp];
        [enc setVertexBuffer:vb offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "578_rp_depth_clip_mode_clamp", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 579: Stencil readMask / writeMask ----
    if (!w_filter || strstr("579_rp_stencil_mask_read_write", w_filter)) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_grad_color_w17"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLDepthStencilDescriptor *dsd1 = [MTLDepthStencilDescriptor new];
        dsd1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsd1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dsd1.frontFaceStencil.writeMask = 0xF0;
        dsd1.backFaceStencil = dsd1.frontFaceStencil;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:dsd1];
        MTLDepthStencilDescriptor *dsd2 = [MTLDepthStencilDescriptor new];
        dsd2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dsd2.frontFaceStencil.readMask = 0xFF;
        dsd2.backFaceStencil = dsd2.frontFaceStencil;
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
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.15, 0.15, 0.15, 1.0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.stencilAttachment.texture = st; rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.clearStencil = 0x05; rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        // Write 0xA0 into top nibble on left half -> stencil becomes 0xA5
        [enc setDepthStencilState:dss1]; [enc setStencilReferenceValue:0xAF];
        [enc setScissorRect:(MTLScissorRect){0, 0, W/2, H}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Now test Equal 0xA5 across full screen -> only left half should draw!
        [enc setDepthStencilState:dss2]; [enc setStencilReferenceValue:0xA5];
        [enc setScissorRect:(MTLScissorRect){0, 0, W, H}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "579_rp_stencil_mask_read_write", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 580: BlendFactorSourceAlphaSaturated + DestinationAlpha ----
    if (!w_filter || strstr("580_rp_blend_src_alpha_saturate", w_filter)) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_grad_color_w17"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[0].blendingEnabled = YES;
        rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlphaSaturated;
        rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorDestinationAlpha;
        rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusDestinationAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.4, 0.6, 0.2, 0.6); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "580_rp_blend_src_alpha_saturate", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 581: atomic_exchange_explicit (device & threadgroup) ----
    if (!w_filter || strstr("581_comp_atomic_exchange_and_load", w_filter)) {
        id<MTLBuffer> da = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> out = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        ((uint32_t *)da.contents)[0] = 7777u;
        memset(out.contents, 0, 32);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_atomic_xchg_w17"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:da offset:0 atIndex:0]; [ce setBuffer:out offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "581_comp_atomic_exchange_and_load", out, 4);
    }

    // ---- 582: 16x16 tiled matrix transpose in threadgroup ----
    if (!w_filter || strstr("582_comp_tg_mat_transpose_16x16", w_filter)) {
        id<MTLBuffer> ib = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        uint32_t *ip = (uint32_t *)ib.contents;
        for (uint32_t i = 0; i < 256; ++i) ip[i] = i * 17u + 3u;
        memset(ob.contents, 0, 1024);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_tg_transpose_w17"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "582_comp_tg_mat_transpose_16x16", ob, 256);
    }

    // ---- 583..586: SIMD shift/rot, SIMD prod/bit, int64 casts, vec mulhi/mul24/mad24 ----
    #define RUN_COMP_1BUF_W17(NAME, FNAME, TG_X, CNT) do { \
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
    RUN_COMP_1BUF_W17("583_comp_simd_shuffle_up_down_f32", "cs_simd_shift_f_i_w17", 32, 16);
    RUN_COMP_1BUF_W17("584_comp_simd_prod_and_or_xor", "cs_simd_prod_bit_w17", 32, 5);
    RUN_COMP_1BUF_W17("585_comp_int64_cast_f32_and_sext", "cs_int64_casts_w17", 8, 32);
    RUN_COMP_1BUF_W17("586_comp_vec_int4_mulhi_madhi_mul24", "cs_vec_mulhi_24_w17", 8, 32);
    #undef RUN_COMP_1BUF_W17

    // ---- 587: 6 separate device buffers ----
    if (!w_filter || strstr("587_comp_multi_buffer_6_bindings", w_filter)) {
        id<MTLBuffer> bufs[6];
        for (int b = 0; b < 6; ++b) {
            bufs[b] = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
            uint32_t *p = (uint32_t *)bufs[b].contents;
            for (uint32_t i = 0; i < 32; ++i) p[i] = (b < 5) ? ((uint32_t)(b + 1) * 100u + i * 7u) : 0u;
        }
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_multi_6buf_w17"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int b = 0; b < 6; ++b) [ce setBuffer:bufs[b] offset:0 atIndex:b];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "587_comp_multi_buffer_6_bindings", bufs[5], 32);
    }

    // ---- 588: E2E Deferred G-Buffer (Albedo + Normal + Depth) -> Lighting ----
    if (!w_filter || strstr("588_e2e_deferred_gbuffer_lighting", w_filter)) {
        MTLTextureDescriptor *tda = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        tda.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> ga = [dev newTextureWithDescriptor:tda];
        MTLTextureDescriptor *tdn = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:W height:H mipmapped:NO];
        tdn.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> gn = [dev newTextureWithDescriptor:tdn];
        MTLTextureDescriptor *tdd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        tdd.storageMode = MTLStorageModePrivate; tdd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> gd = [dev newTextureWithDescriptor:tdd];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_gbuf_write_w17"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = ga; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[1].texture = gn; rp.colorAttachments[1].loadAction = MTLLoadActionClear; rp.colorAttachments[1].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = gd; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 0.4; rp.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W17("588_e2e_deferred_gbuffer_lighting", "fs_deferred_lit_w17", {
            [enc setFragmentTexture:ga atIndex:0];
            [enc setFragmentTexture:gn atIndex:1];
            [enc setFragmentTexture:gd atIndex:2];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    #undef RUN_FSQ_W17
}
