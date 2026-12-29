// Wave 20 differential tests: Tests 669..708 (+40 tests -> 720 total!)
// Included directly by runner.m

static void run_wave20_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir,
                             const char *w_filter) {
    id<MTLFunction> vs_fsq = [lib newFunctionWithName:@"vs_fullscreen"];

    #define RUN_FSQ_W20(NAME, FNAME, BIND_BLOCK) do { \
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

    // ---- 669..677: 8/16-bit int vecs, half4 trans, fast::math, pack half, half nonsquare mat, CFG, local struct array ----
    RUN_FSQ_W20("669_frag_uchar4_char4_arith_cmp",      "fs_u8_s8_vec_w20",         {});
    RUN_FSQ_W20("670_frag_short4_arith_shift_div",      "fs_s16_vec_w20",           {});
    RUN_FSQ_W20("671_frag_half_trig_exp_log_pow",       "fs_half4_trans_w20",       {});
    RUN_FSQ_W20("672_frag_int_vec_abs_hadd_absdiff",    "fs_int_vec_abs_hadd_w20",  {});
    RUN_FSQ_W20("673_frag_fast_math_namespace",         "fs_fast_math_w20",         {});
    RUN_FSQ_W20("674_frag_pack_unpack_half_norm",       "fs_pack_unpack_half_w20",  {});
    RUN_FSQ_W20("675_frag_matrix_half_nonsquare",       "fs_half_nonsquare_mat_w20",{});
    RUN_FSQ_W20("676_frag_while_dowhile_switch_loop",   "fs_complex_cfg_w20",       {});
    RUN_FSQ_W20("677_frag_local_struct_array_dyn",      "fs_local_struct_arr_w20",  {});

    // ---- 678: Fragment [[depth(any)]] custom depth output + pass 2 depth test ----
    if (!w_filter || strstr("678_frag_depth_output_any", w_filter)) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *r1 = [MTLRenderPipelineDescriptor new];
        r1.vertexFunction = vs_fsq; r1.fragmentFunction = [lib newFunctionWithName:@"fs_write_depth_w20"];
        r1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; r1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:r1 error:nil];
        typedef struct { float p[3]; float c[4]; } VP3;
        VP3 q[6] = {
            {{-1,-1,0.5f},{0.2f,0.85f,0.3f,1}}, {{ 1,-1,0.5f},{0.2f,0.85f,0.3f,1}}, {{ 1, 1,0.5f},{0.2f,0.85f,0.3f,1}},
            {{-1,-1,0.5f},{0.2f,0.85f,0.3f,1}}, {{ 1, 1,0.5f},{0.2f,0.85f,0.3f,1}}, {{-1, 1,0.5f},{0.2f,0.85f,0.3f,1}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VP3);
        MTLRenderPipelineDescriptor *r2 = [MTLRenderPipelineDescriptor new];
        r2.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w19"];
        r2.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        r2.vertexDescriptor = vd; r2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        r2.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:r2 error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setDepthStencilState:dss];
        [enc setRenderPipelineState:pso1]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setRenderPipelineState:pso2]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "678_frag_depth_output_any", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 679: texturecube sample with bias & gradientcube ----
    if (!w_filter || strstr("679_tex_cube_sample_grad_and_bias", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t m0[16 * 16 * 4], m1[8 * 8 * 4];
        for (uint32_t f = 0; f < 6; ++f) {
            for (uint32_t i = 0; i < 256; ++i) {
                m0[i*4+0] = (uint8_t)(30 + f * 35); m0[i*4+1] = (uint8_t)((i & 15) * 16); m0[i*4+2] = (uint8_t)((i >> 4) * 16); m0[i*4+3] = 255;
            }
            for (uint32_t i = 0; i < 64; ++i) {
                m1[i*4+0] = (uint8_t)(240 - f * 30); m1[i*4+1] = 180; m1[i*4+2] = 60; m1[i*4+3] = 255;
            }
            [tc replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:f withBytes:m0 bytesPerRow:16*4 bytesPerImage:16*16*4];
            [tc replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:1 slice:f withBytes:m1 bytesPerRow:8*4 bytesPerImage:8*8*4];
            uint8_t m2[4 * 4 * 4]; memset(m2, 200, sizeof(m2));
            [tc replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:2 slice:f withBytes:m2 bytesPerRow:4*4 bytesPerImage:4*4*4];
            uint8_t m3[2 * 2 * 4]; memset(m3, 120, sizeof(m3));
            [tc replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:3 slice:f withBytes:m3 bytesPerRow:2*4 bytesPerImage:2*2*4];
            uint8_t m4[4] = {90, 90, 90, 255};
            [tc replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:4 slice:f withBytes:m4 bytesPerRow:4 bytesPerImage:4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W20("679_tex_cube_sample_grad_and_bias", "fs_cube_bias_grad_w20", {
            [enc setFragmentTexture:tc atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 680: texturecube write in compute + sample all 6 faces ----
    if (!w_filter || strstr("680_tex_cube_write_compute_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_write_cube_w20"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setTexture:tc atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2, 2, 6) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W20("680_tex_cube_write_compute_and_sample", "fs_sample_cube_6faces_w20", {
            [enc setFragmentTexture:tc atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 681: texture2d_array sample with bias+offset and level+offset ----
    if (!w_filter || strstr("681_tex_2d_array_sample_bias_and_offset", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3;
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t m0[16 * 16 * 4], m1[8 * 8 * 4];
        for (uint32_t sl = 0; sl < 3; ++sl) {
            for (uint32_t y = 0; y < 16; ++y)
                for (uint32_t x = 0; x < 16; ++x) {
                    uint32_t i = (y * 16 + x) * 4;
                    m0[i+0] = (uint8_t)(x * 16); m0[i+1] = (uint8_t)(y * 16); m0[i+2] = (uint8_t)(sl * 90 + 30); m0[i+3] = 255;
                }
            for (uint32_t y = 0; y < 8; ++y)
                for (uint32_t x = 0; x < 8; ++x) {
                    uint32_t i = (y * 8 + x) * 4;
                    m1[i+0] = (uint8_t)(240 - x * 30); m1[i+1] = (uint8_t)(y * 30 + 20); m1[i+2] = (uint8_t)(220 - sl * 70); m1[i+3] = 255;
                }
            [t replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:sl withBytes:m0 bytesPerRow:16*4 bytesPerImage:16*16*4];
            [t replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:1 slice:sl withBytes:m1 bytesPerRow:8*4 bytesPerImage:8*8*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeRepeat; sd.tAddressMode = MTLSamplerAddressModeRepeat;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W20("681_tex_2d_array_sample_bias_and_offset", "fs_sample_2da_bias_off_w20", {
            [enc setFragmentTexture:t atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 682: texture2d_ms<float> 4x MSAA + get_num_samples() + read(coord, sample) ----
    if (!w_filter || strstr("682_tex_2d_ms_read_and_num_samples", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.textureType = MTLTextureType2DMultisample; td.sampleCount = 4;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:td];
        typedef struct { float p[3]; float c[4]; } VP3;
        VP3 tri[6] = {
            {{-0.75f,-0.75f,0},{1,0.3f,0.1f,1}},
            {{ 0.75f,-0.75f,0},{0.1f,1,0.3f,1}},
            {{ 0.75f, 0.75f,0},{0.2f,0.3f,1,1}},
            {{-0.75f,-0.75f,0},{1,0.3f,0.1f,1}},
            {{ 0.75f, 0.75f,0},{0.2f,0.3f,1,1}},
            {{-0.75f, 0.75f,0},{0.9f,0.8f,0.2f,1}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VP3);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w19"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.rasterSampleCount = 4;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLBuffer> vb = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(ms, 0.05, 0.05, 0.15, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W20("682_tex_2d_ms_read_and_num_samples", "fs_msaa_read_w20", {
            [enc setFragmentTexture:ms atIndex:0];
        });
    }

    // ---- 683: texture3d sample with gradient3d ----
    if (!w_filter || strstr("683_tex_3d_sample_grad3d", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 2;
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        uint8_t m0[8*8*8*4], m1[4*4*4*4];
        for (uint32_t i = 0; i < 512; ++i) {
            m0[i*4+0] = (uint8_t)((i & 7) * 36); m0[i*4+1] = (uint8_t)(((i >> 3) & 7) * 36); m0[i*4+2] = (uint8_t)(((i >> 6) & 7) * 36); m0[i*4+3] = 255;
        }
        for (uint32_t i = 0; i < 64; ++i) {
            m1[i*4+0] = 220; m1[i*4+1] = (uint8_t)((i & 3) * 64 + 32); m1[i*4+2] = 60; m1[i*4+3] = 255;
        }
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:m0 bytesPerRow:32 bytesPerImage:256];
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:1 slice:0 withBytes:m1 bytesPerRow:16 bytesPerImage:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W20("683_tex_3d_sample_grad3d", "fs_sample_3d_grad_w20", {
            [enc setFragmentTexture:t3 atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 684: Format-reinterpreted texture view (R32Uint -> R32Float) ----
    if (!w_filter || strstr("684_tex_view_format_reinterpret_u32_f32", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tu = [dev newTextureWithDescriptor:td];
        uint32_t bits[16 * 16];
        for (uint32_t y = 0; y < 16; ++y)
            for (uint32_t x = 0; x < 16; ++x) {
                float fv = (float)(x + y) / 30.0f;
                memcpy(&bits[y * 16 + x], &fv, 4);
            }
        [tu replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:bits bytesPerRow:16 * 4];
        id<MTLTexture> tf = [tu newTextureViewWithPixelFormat:MTLPixelFormatR32Float];
        RUN_FSQ_W20("684_tex_view_format_reinterpret_u32_f32", "fs_sample_r32f_view_w20", {
            [enc setFragmentTexture:tf atIndex:0];
        });
    }

    // ---- 685: 2D texture view of slice 2 of texture2d_array rendered as RT + sample parent array ----
    if (!w_filter || strstr("685_tex_view_2da_as_2d_single_slice", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 4;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tarr = [dev newTextureWithDescriptor:td];
        uint8_t px[32 * 32 * 4];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            for (uint32_t i = 0; i < 1024; ++i) {
                px[i*4+0] = (uint8_t)(sl * 60 + 20); px[i*4+1] = (uint8_t)(220 - sl * 50); px[i*4+2] = 100; px[i*4+3] = 255;
            }
            [tarr replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:32*4 bytesPerImage:32*32*4];
        }
        id<MTLTexture> v2 = [tarr newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(2, 1)];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_proc_scene_w19"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(v2, 0, 0, 0, 1);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W20("685_tex_view_2da_as_2d_single_slice", "fs_sample_2da_4slices_w19", {
            [enc setFragmentTexture:tarr atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 686: RGBA8Snorm upload + sample ----
    if (!w_filter || strstr("686_tex_rgba8snorm_render_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Snorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        int8_t px[16 * 16 * 4];
        for (uint32_t y = 0; y < 16; ++y)
            for (uint32_t x = 0; x < 16; ++x) {
                uint32_t i = (y * 16 + x) * 4;
                px[i+0] = (int8_t)((int)x * 16 - 120);
                px[i+1] = (int8_t)((int)y * 16 - 120);
                px[i+2] = (int8_t)(((int)x - (int)y) * 8);
                px[i+3] = 127;
            }
        [t replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16 * 4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W20("686_tex_rgba8snorm_render_and_sample", "fs_sample_snorm8_w20", {
            [enc setFragmentTexture:t atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 687: R32Sint & RG16Sint integer render targets + fragment read ----
    if (!w_filter || strstr("687_tex_r32sint_rg16sint_rt_read", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG16Sint, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *r0 = [MTLRenderPipelineDescriptor new];
        r0.vertexFunction = vs_fsq; r0.fragmentFunction = [lib newFunctionWithName:@"fs_write_r32s_w20"];
        r0.colorAttachments[0].pixelFormat = MTLPixelFormatR32Sint;
        id<MTLRenderPipelineState> pso0 = [dev newRenderPipelineStateWithDescriptor:r0 error:nil];
        MTLRenderPipelineDescriptor *r1 = [MTLRenderPipelineDescriptor new];
        r1.vertexFunction = vs_fsq; r1.fragmentFunction = [lib newFunctionWithName:@"fs_write_rg16s_w20"];
        r1.colorAttachments[0].pixelFormat = MTLPixelFormatRG16Sint;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:r1 error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = make_rpd_clear(t0, 0, 0, 0, 0);
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e0 endEncoding];
        MTLRenderPassDescriptor *rp1 = make_rpd_clear(t1, 0, 0, 0, 0);
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W20("687_tex_r32sint_rg16sint_rt_read", "fs_read_int_rts_w20", {
            [enc setFragmentTexture:t0 atIndex:0];
            [enc setFragmentTexture:t1 atIndex:1];
        });
    }

    // ---- 688: RGBA16Float HDR additive blend > 1.0 + tone-map ----
    if (!w_filter || strstr("688_tex_rgba16f_hdr_blend", w_filter)) {
        id<MTLTexture> hdr = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        typedef struct { float p[3]; float c[4]; } VP3;
        VP3 q1[6] = {
            {{-0.8f,-0.8f,0},{1.8f,0.6f,0.2f,1}}, {{ 0.4f,-0.8f,0},{1.8f,0.6f,0.2f,1}}, {{ 0.4f, 0.4f,0},{1.8f,0.6f,0.2f,1}},
            {{-0.8f,-0.8f,0},{1.8f,0.6f,0.2f,1}}, {{ 0.4f, 0.4f,0},{1.8f,0.6f,0.2f,1}}, {{-0.8f, 0.4f,0},{1.8f,0.6f,0.2f,1}},
        };
        VP3 q2[6] = {
            {{-0.4f,-0.4f,0},{0.4f,2.2f,1.5f,1}}, {{ 0.8f,-0.4f,0},{0.4f,2.2f,1.5f,1}}, {{ 0.8f, 0.8f,0},{0.4f,2.2f,1.5f,1}},
            {{-0.4f,-0.4f,0},{0.4f,2.2f,1.5f,1}}, {{ 0.8f, 0.8f,0},{0.4f,2.2f,1.5f,1}}, {{-0.4f, 0.8f,0},{0.4f,2.2f,1.5f,1}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VP3);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w19"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
        rpd.colorAttachments[0].blendingEnabled = YES;
        rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(hdr, 0.1, 0.1, 0.2, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:b1 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setVertexBuffer:b2 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W20("688_tex_rgba16f_hdr_blend", "fs_hdr_tonemap_w20", {
            [enc setFragmentTexture:hdr atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 689: Blit copyFromBuffer -> 4 slices of texture2d_array ----
    if (!w_filter || strstr("689_blit_copy_buf_to_tex2da_all_slices", w_filter)) {
        uint8_t raw[64 + 4 * 16 * 16 * 4];
        memset(raw, 0, sizeof(raw));
        for (uint32_t sl = 0; sl < 4; ++sl) {
            uint8_t *dst = raw + 64 + sl * 16 * 16 * 4;
            for (uint32_t y = 0; y < 16; ++y)
                for (uint32_t x = 0; x < 16; ++x) {
                    uint32_t i = (y * 16 + x) * 4;
                    dst[i+0] = (uint8_t)(x * 15 + sl * 10); dst[i+1] = (uint8_t)(y * 15); dst[i+2] = (uint8_t)(sl * 75 + 20); dst[i+3] = 255;
                }
        }
        id<MTLBuffer> buf = [dev newBufferWithBytes:raw length:sizeof(raw) options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            [bl copyFromBuffer:buf sourceOffset:64 + sl * 16 * 16 * 4 sourceBytesPerRow:16 * 4 sourceBytesPerImage:16 * 16 * 4
                    sourceSize:MTLSizeMake(16, 16, 1) toTexture:t destinationSlice:sl destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W20("689_blit_copy_buf_to_tex2da_all_slices", "fs_sample_2da_4slices_w19", {
            [enc setFragmentTexture:t atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 690: Blit copyFromTexture mip 1 -> mip 1 ----
    if (!w_filter || strstr("690_blit_copy_tex2d_mip_to_mip", w_filter)) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 3, 1);
        uint8_t m1[8 * 8 * 4];
        for (uint32_t y = 0; y < 8; ++y)
            for (uint32_t x = 0; x < 8; ++x) {
                uint32_t i = (y * 8 + x) * 4;
                m1[i+0] = (uint8_t)(x * 32 + 16); m1[i+1] = (uint8_t)(240 - y * 30); m1[i+2] = 180; m1[i+3] = 255;
            }
        [src replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:1 withBytes:m1 bytesPerRow:8 * 4];
        uint8_t z1[8 * 8 * 4]; memset(z1, 30, sizeof(z1));
        [dst replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:1 withBytes:z1 bytesPerRow:8 * 4];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:src sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(1, 1, 0) sourceSize:MTLSizeMake(6, 6, 1)
                  toTexture:dst destinationSlice:0 destinationLevel:1 destinationOrigin:MTLOriginMake(1, 1, 0)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W20("690_blit_copy_tex2d_mip_to_mip", "fs_sample_mip1_w20", {
            [enc setFragmentTexture:dst atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 691: Blit copyFromTexture 3D sub-box ----
    if (!w_filter || strstr("691_blit_copy_tex3d_subregion", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> s3 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> d3 = [dev newTextureWithDescriptor:td];
        uint8_t spx[8*8*8*4], dpx[8*8*8*4];
        for (uint32_t i = 0; i < 512; ++i) {
            spx[i*4+0] = (uint8_t)((i & 7) * 32 + 20); spx[i*4+1] = (uint8_t)(((i >> 3) & 7) * 32 + 20); spx[i*4+2] = (uint8_t)(((i >> 6) & 7) * 32 + 20); spx[i*4+3] = 255;
            dpx[i*4+0] = 20; dpx[i*4+1] = 30; dpx[i*4+2] = 60; dpx[i*4+3] = 255;
        }
        [s3 replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:spx bytesPerRow:32 bytesPerImage:256];
        [d3 replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:dpx bytesPerRow:32 bytesPerImage:256];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:s3 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(1, 1, 1) sourceSize:MTLSizeMake(4, 4, 4)
                  toTexture:d3 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2, 2, 2)];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W20("691_blit_copy_tex3d_subregion", "fs_sample_3d_z_w20", {
            [enc setFragmentTexture:d3 atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 692: Blit generateMipmapsForTexture on texture2d_array ----
    if (!w_filter || strstr("692_blit_gen_mips_2d_array", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[16 * 16 * 4];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            for (uint32_t y = 0; y < 16; ++y)
                for (uint32_t x = 0; x < 16; ++x) {
                    uint32_t i = (y * 16 + x) * 4;
                    px[i+0] = (uint8_t)(x * 16); px[i+1] = (uint8_t)(y * 16); px[i+2] = (uint8_t)(sl * 80 + 15); px[i+3] = 255;
                }
            [t replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:16*4 bytesPerImage:16*16*4];
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:t];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W20("692_blit_gen_mips_2d_array", "fs_sample_2da_mip2_w20", {
            [enc setFragmentTexture:t atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 693: Vertex formats UChar2Normalized, Char2Normalized, Int2, UInt2 ----
    if (!w_filter || strstr("693_vtx_format_uchar2n_char2n_int2_uint2", w_filter)) {
        typedef struct { float p[2]; uint8_t u2n[2]; int8_t c2n[2]; int32_t i2[2]; uint32_t u2[2]; } VF20;
        VF20 vs[6] = {
            {{-0.9f,-0.9f},{255, 50},{-100,  50},{-80,  40},{220,  60}},
            {{ 0.9f,-0.9f},{ 50,255},{ 100, -50},{ 80, -40},{ 60, 220}},
            {{ 0.9f, 0.9f},{200,200},{  60,  80},{ 40,  60},{180, 180}},
            {{-0.9f,-0.9f},{255, 50},{-100,  50},{-80,  40},{220,  60}},
            {{ 0.9f, 0.9f},{200,200},{  60,  80},{ 40,  60},{180, 180}},
            {{-0.9f, 0.9f},{100,180},{ -40, 100},{  0,  80},{100, 240}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar2Normalized; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar2Normalized; vd.attributes[2].offset = 10; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatInt2; vd.attributes[3].offset = 12; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatUInt2; vd.attributes[4].offset = 20; vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VF20);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_vfmt_w20"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "693_vtx_format_uchar2n_char2n_int2_uint2", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 694: Float3 + UChar4Normalized + setVertexBufferOffset mid-encoder ----
    if (!w_filter || strstr("694_vtx_float3_set_offset_mid_enc", w_filter)) {
        typedef struct { float p[3]; uint8_t c[4]; } VF3;
        VF3 vs[12] = {
            {{-0.9f,-0.8f,0},{240,40,40,255}}, {{-0.1f,-0.8f,0},{240,40,40,255}}, {{-0.1f,0.8f,0},{240,140,40,255}},
            {{-0.9f,-0.8f,0},{240,40,40,255}}, {{-0.1f,0.8f,0},{240,140,40,255}}, {{-0.9f,0.8f,0},{240,140,40,255}},
            {{ 0.1f,-0.8f,0},{40,220,80,255}}, {{ 0.9f,-0.8f,0},{40,220,80,255}}, {{ 0.9f,0.8f,0},{40,120,240,255}},
            {{ 0.1f,-0.8f,0},{40,220,80,255}}, {{ 0.9f,0.8f,0},{40,120,240,255}}, {{ 0.1f,0.8f,0},{40,120,240,255}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VF3);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_f3_u4_w20"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLBuffer> vb = [dev newBufferWithBytes:vs length:sizeof(vs) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setVertexBufferOffset:6 * sizeof(VF3) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "694_vtx_float3_set_offset_mid_enc", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 695: Indirect non-indexed instanced draw ----
    if (!w_filter || strstr("695_vtx_indirect_draw_nonindexed_inst", w_filter)) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_indirect_inst_w20"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        // MTLDrawPrimitivesIndirectArguments: {vertexCount, instanceCount, vertexStart, baseInstance}
        uint32_t args[8] = {0, 0, 0, 0, 6u, 4u, 6u, 2u}; // at offset 16 bytes
        id<MTLBuffer> ib = [dev newBufferWithBytes:args length:sizeof(args) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ib indirectBufferOffset:16];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "695_vtx_indirect_draw_nonindexed_inst", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 696: Two vertex buffers (VB0 per-vertex, VB1 per-instance) + offset update ----
    if (!w_filter || strstr("696_vtx_two_vbs_inst_offset", w_filter)) {
        float quad[12] = {-1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1};
        float insts[16] = {
            -0.5f, -0.5f, 0.9f, 0.2f,
             0.5f, -0.5f, 0.2f, 0.9f,
            -0.5f,  0.5f, 0.9f, 0.8f,
             0.5f,  0.5f, 0.3f, 0.4f,
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_two_vb_w20"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLBuffer> vb0 = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vb1 = [dev newBufferWithBytes:insts length:sizeof(insts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb0 offset:0 atIndex:0];
        [enc setVertexBuffer:vb1 offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:2];
        [enc setVertexBufferOffset:32 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:2];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "696_vtx_two_vbs_inst_offset", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 697: All 4 non-Add blend operations (Subtract, ReverseSubtract, Min, Max) ----
    if (!w_filter || strstr("697_rp_blend_sub_revsub_min_max", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VP3;
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VP3);
        MTLBlendOperation ops[4] = {MTLBlendOperationSubtract, MTLBlendOperationReverseSubtract, MTLBlendOperationMin, MTLBlendOperationMax};
        float x0[4] = {-0.9f, 0.05f, -0.9f, 0.05f};
        float x1[4] = {-0.05f, 0.9f, -0.05f, 0.9f};
        float y0[4] = {-0.9f, -0.9f, 0.05f, 0.05f};
        float y1[4] = {-0.05f, -0.05f, 0.9f, 0.9f};
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.5, 0.4, 0.7, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        for (int k = 0; k < 4; ++k) {
            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
            rpd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w19"];
            rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
            rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            rpd.colorAttachments[0].blendingEnabled = YES;
            rpd.colorAttachments[0].rgbBlendOperation = ops[k];
            rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
            rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
            VP3 q[6] = {
                {{x0[k],y0[k],0},{0.8f,0.2f,0.4f,1}}, {{x1[k],y0[k],0},{0.8f,0.2f,0.4f,1}}, {{x1[k],y1[k],0},{0.8f,0.2f,0.4f,1}},
                {{x0[k],y0[k],0},{0.8f,0.2f,0.4f,1}}, {{x1[k],y1[k],0},{0.8f,0.2f,0.4f,1}}, {{x0[k],y1[k],0},{0.8f,0.2f,0.4f,1}},
            };
            [enc setRenderPipelineState:pso];
            [enc setVertexBytes:q length:sizeof(q) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "697_rp_blend_sub_revsub_min_max", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 698: Separate frontFaceStencil & backFaceStencil ----
    if (!w_filter || strstr("698_rp_stencil_separate_front_back", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VP3;
        // Left quad CCW (front -> write stencil=3), Right quad CW (back -> write stencil=7)
        VP3 q_setup[12] = {
            {{-0.8f,-0.8f,0},{0.4f,0.1f,0.1f,1}}, {{-0.1f,-0.8f,0},{0.4f,0.1f,0.1f,1}}, {{-0.1f, 0.8f,0},{0.4f,0.1f,0.1f,1}},
            {{-0.8f,-0.8f,0},{0.4f,0.1f,0.1f,1}}, {{-0.1f, 0.8f,0},{0.4f,0.1f,0.1f,1}}, {{-0.8f, 0.8f,0},{0.4f,0.1f,0.1f,1}},
            {{ 0.1f,-0.8f,0},{0.1f,0.1f,0.4f,1}}, {{ 0.8f, 0.8f,0},{0.1f,0.1f,0.4f,1}}, {{ 0.8f,-0.8f,0},{0.1f,0.1f,0.4f,1}},
            {{ 0.1f,-0.8f,0},{0.1f,0.1f,0.4f,1}}, {{ 0.1f, 0.8f,0},{0.1f,0.1f,0.4f,1}}, {{ 0.8f, 0.8f,0},{0.1f,0.1f,0.4f,1}},
        };
        VP3 q_full[6] = {
            {{-1,-1,0},{0.9f,0.9f,0.1f,1}}, {{ 1,-1,0},{0.9f,0.9f,0.1f,1}}, {{ 1, 1,0},{0.9f,0.9f,0.1f,1}},
            {{-1,-1,0},{0.9f,0.9f,0.1f,1}}, {{ 1, 1,0},{0.9f,0.9f,0.1f,1}}, {{-1, 1,0},{0.9f,0.9f,0.1f,1}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VP3);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w19"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        rpd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.backFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> dss2 = [dev newDepthStencilStateWithDescriptor:d2];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 0; rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setCullMode:MTLCullModeNone];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss1]; [enc setStencilReferenceValue:3];
        [enc setVertexBytes:q_setup length:sizeof(q_setup) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
        // Yellow overlay only where stencil == 1 (the back-facing CW quad incremented 0->1!)
        [enc setDepthStencilState:dss2]; [enc setStencilReferenceValue:1];
        [enc setVertexBytes:q_full length:sizeof(q_full) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "698_rp_stencil_separate_front_back", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 699: setDepthClipMode Clamp vs Clip ----
    if (!w_filter || strstr("699_rp_depth_clip_clamp_mode", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VP3;
        // Left quad extends from z=-0.5 to z=1.5 with Clip; Right quad same with Clamp
        VP3 qL[6] = {
            {{-0.9f,-0.8f,-0.5f},{0.9f,0.3f,0.2f,1}}, {{-0.1f,-0.8f,-0.5f},{0.9f,0.3f,0.2f,1}}, {{-0.1f, 0.8f,1.5f},{0.9f,0.3f,0.2f,1}},
            {{-0.9f,-0.8f,-0.5f},{0.9f,0.3f,0.2f,1}}, {{-0.1f, 0.8f,1.5f},{0.9f,0.3f,0.2f,1}}, {{-0.9f, 0.8f,1.5f},{0.9f,0.3f,0.2f,1}},
        };
        VP3 qR[6] = {
            {{ 0.1f,-0.8f,-0.5f},{0.2f,0.8f,0.4f,1}}, {{ 0.9f,-0.8f,-0.5f},{0.2f,0.8f,0.4f,1}}, {{ 0.9f, 0.8f,1.5f},{0.2f,0.8f,0.4f,1}},
            {{ 0.1f,-0.8f,-0.5f},{0.2f,0.8f,0.4f,1}}, {{ 0.9f, 0.8f,1.5f},{0.2f,0.8f,0.4f,1}}, {{ 0.1f, 0.8f,1.5f},{0.2f,0.8f,0.4f,1}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VP3);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w19"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthClipMode:MTLDepthClipModeClip];
        [enc setVertexBytes:qL length:sizeof(qL) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthClipMode:MTLDepthClipModeClamp];
        [enc setVertexBytes:qR length:sizeof(qR) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "699_rp_depth_clip_clamp_mode", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 700: 4-MRT mixed formats ----
    if (!w_filter || strstr("700_rp_mrt4_mixed_formats", w_filter)) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRG16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t3 = make_tex2d(dev, MTLPixelFormatR32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_write_w20"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        rpd.colorAttachments[2].pixelFormat = MTLPixelFormatRG16Float;
        rpd.colorAttachments[3].pixelFormat = MTLPixelFormatR32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> rts[4] = {t0, t1, t2, t3};
        for (int k = 0; k < 4; ++k) {
            rp.colorAttachments[k].texture = rts[k];
            rp.colorAttachments[k].loadAction = MTLLoadActionClear;
            rp.colorAttachments[k].storeAction = MTLStoreActionStore;
        }
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W20("700_rp_mrt4_mixed_formats", "fs_mrt4_combine_w20", {
            [enc setFragmentTexture:t0 atIndex:0];
            [enc setFragmentTexture:t1 atIndex:1];
            [enc setFragmentTexture:t2 atIndex:2];
            [enc setFragmentTexture:t3 atIndex:3];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 701: Signed device atomic_int add/sub/exchange/cmpxchg ----
    if (!w_filter || strstr("701_comp_atomic_i32_add_sub_xchg_cmpxchg", w_filter)) {
        int32_t init[4] = {100, -100, 4321, -50};
        id<MTLBuffer> acc = [dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared];
        id<MTLBuffer> out = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset(out.contents, 0, 16);
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_atomic_i32_all_w20"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:acc offset:0 atIndex:0]; [ce setBuffer:out offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[7];
        memcpy(res, acc.contents, 16);
        memcpy(res + 4, out.contents, 12);
        id<MTLBuffer> bres = [dev newBufferWithBytes:res length:sizeof(res) options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "701_comp_atomic_i32_add_sub_xchg_cmpxchg", bres, 7);
    }

    // ---- 702: 2D threadgroup shared tile 3x3 stencil convolution ----
    if (!w_filter || strstr("702_comp_tg_2d_shared_tile_conv", w_filter)) {
        float in_f[64];
        for (uint32_t i = 0; i < 64; ++i) in_f[i] = (float)(i % 13) * 0.25f + 0.1f;
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_f length:sizeof(in_f) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_tg_2d_conv_w20"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "702_comp_tg_2d_shared_tile_conv", bo, 64);
    }

    // ---- 703..706: SIMD min/max, prefix product, int64 add/sub/neg/abs, int64 casts/select ----
    #define RUN_COMP_OUT_W20(NAME, FNAME, NTHREADS, NWORDS) do { \
        if (!w_filter || strstr(NAME, w_filter)) { \
            id<MTLBuffer> bo = [dev newBufferWithLength:(NWORDS)*4 options:MTLResourceStorageModeShared]; \
            memset(bo.contents, 0, (NWORDS)*4); \
            id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@FNAME] error:nil]; \
            id<MTLCommandBuffer> cb = [queue commandBuffer]; \
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder]; \
            [ce setComputePipelineState:cpso]; \
            [ce setBuffer:bo offset:0 atIndex:0]; \
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(NTHREADS, 1, 1)]; \
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted]; \
            dump_buf_u32(out_dir, NAME, bo, NWORDS); \
        } \
    } while (0)

    RUN_COMP_OUT_W20("703_comp_simd_min_max_f32_i32_u32",     "cs_simd_minmax_w20",      32, 6);
    RUN_COMP_OUT_W20("704_comp_simd_prefix_inc_exc_prod_i32", "cs_simd_prefix_prod_w20", 32, 16);
    RUN_COMP_OUT_W20("705_comp_int64_add_sub_neg_abs",        "cs_int64_add_sub_w20",    16, 64);
    RUN_COMP_OUT_W20("706_comp_int64_to_u32_i32_and_back",    "cs_int64_casts_sel_w20",  16, 32);

    #undef RUN_COMP_OUT_W20

    // ---- 707: Indirect 2D compute dispatch ----
    if (!w_filter || strstr("707_comp_indirect_dispatch_2d", w_filter)) {
        uint32_t args[6] = {0, 0, 0, 2u, 2u, 1u}; // 2x2x1 groups at offset 12 bytes
        id<MTLBuffer> ind = [dev newBufferWithBytes:args length:sizeof(args) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 256);
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_indirect_2d_w20"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:bo offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ind indirectBufferOffset:12 threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "707_comp_indirect_dispatch_2d", bo, 64);
    }

    // ---- 708: E2E compute particle update -> vertex point-sprite render ----
    if (!w_filter || strstr("708_e2e_particle_sim_and_render", w_filter)) {
        typedef struct { float pos[2]; float vel[2]; float col[4]; } PartH;
        PartH ps[16];
        for (uint32_t i = 0; i < 16; ++i) {
            uint32_t gx = i % 4u, gy = i / 4u;
            ps[i].pos[0] = -0.625f + (float)gx * 0.4375f;
            ps[i].pos[1] = -0.625f + (float)gy * 0.4375f;
            ps[i].vel[0] = ((gx & 1u) ? 0.125f : -0.125f);
            ps[i].vel[1] = ((gy & 1u) ? -0.125f : 0.125f);
            ps[i].col[0] = 0.25f + (float)gx * 0.2f;
            ps[i].col[1] = 0.25f + (float)gy * 0.2f;
            ps[i].col[2] = 0.7f; ps[i].col[3] = 1.0f;
        }
        id<MTLBuffer> pb = [dev newBufferWithBytes:ps length:sizeof(ps) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_update_particles_w20"] error:nil];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_draw_particles_w20"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_draw_particles_w20"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso]; [ce setBuffer:pb offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:rpso]; [re setVertexBuffer:pb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:16];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "708_e2e_particle_sim_and_render", rt, (uint32_t)W, (uint32_t)H);
    }

    #undef RUN_FSQ_W20
}
